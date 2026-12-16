// Crochet sur AK::SoundEngine::PostEvent (Wwise 2024.1.13, intégré statiquement dans main).
//
// Le jeu passe ses événements audio par main+0xbc3cc80 (w0 = AkUniqueID, x1 = AkGameObjectID).
// L'adresse est ajoutée à recomp/hooks.txt pour que les appels directs du code recompilé passent
// par la table de dispatch.
//  - RECOMP_WWISE_LOG=1 : journalise chaque événement après exécution de la fonction d'origine.
//  - Sous Windows, avec renhdrum_snd.bin à côté de l'exécutable : classe l'événement, interroge
//    rh_game_audio_route(cls) et, si RENHDRUM_ROUTE_PAD est actif, enfile une variante vers un fil
//    de diffusion dédié qui décode le WEM (Opus ou Platinum ADPCM), met le PCM en cache (~64 Mo) et
//    le pousse en temps réel vers le haut-parleur de la manette via rh_game_audio_push(). Le fil du
//    jeu n'est jamais bloqué et la sortie principale Wwise reste intacte.
#include "hos.h"

#include <cstdlib>
#include <cstring>

#ifdef _WIN32
#include "ptadpcm.h"
#include "renhdrum_recomp_bridge.h"

#ifdef HAVE_OPUS
#include "opus.h"
#include "opus_multistream.h"
#endif

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#endif

namespace hos {
namespace {

constexpr uint64_t OFFSET_POST_EVENT = 0xbc3cc80;

RecompFn g_orig_post_event = nullptr;
bool g_log_wwise = false;

#ifdef _WIN32

constexpr uint32_t kCodecOpus = 0x3041;
constexpr uint32_t kCodecPtadpcm = 0x8311;
constexpr size_t kFileCap = 64;
constexpr size_t kCacheMaxOctets = 64u * 1024u * 1024u;
constexpr size_t kMaxVoix = 16;         // même plafond que MAX_VOICES dans le cœur RenHDrum
constexpr int kPreTamponMs = 40;        // avance de tampon contre la granularité du sommeil Windows
constexpr int kPasDiffusionMs = 5;      // cadence de réveil du fil de diffusion

struct EvEntry {
    uint32_t event_id;
    uint8_t cls;
    uint8_t n_var;
    uint32_t first_var;
};

struct SrcEntry {
    uint32_t source_id;
    uint32_t codec;
    uint32_t offset;
    uint32_t size;
};

struct TacheSon {
    uint8_t cls;
    uint32_t src_idx;
};

struct CacheItem {
    uint32_t source_id;
    int channels;
    int rate;
    std::shared_ptr<const std::vector<float>> pcm;
    size_t octets;
};

struct VoixActive {
    uint32_t voice_id;
    uint8_t cls;
    std::shared_ptr<const std::vector<float>> pcm;
    int channels;
    int rate;
    size_t total_frames;
    size_t poussees;
    std::chrono::steady_clock::time_point debut;
};

// Table immuable chargée une fois au démarrage (lecture sans verrou depuis le fil du jeu).
std::vector<EvEntry> g_events;
std::vector<uint32_t> g_vars;
std::vector<SrcEntry> g_sources;
uint64_t g_data_base = 0;
FILE* g_fichier = nullptr;

// État du fil de décodage et file circulaire fixe (aucune allocation sur le fil du jeu).
std::atomic<bool> g_actif{false};
std::atomic<bool> g_ferme{false};
std::atomic<uint32_t> g_rng{0x9E3779B9u};

std::mutex g_file_lk;
std::condition_variable g_file_cv;
TacheSon g_file[kFileCap];
size_t g_file_lit = 0;
size_t g_file_ecrit = 0;
size_t g_file_nb = 0;
bool g_arret = false;
std::thread g_fil;

inline uint16_t lire_u16le(const uint8_t* p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

inline uint32_t lire_u32le(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

uint32_t suivant_hasard() {
    uint32_t x = g_rng.load(std::memory_order_relaxed);
    for (;;) {
        uint32_t y = x ? x : 0x6D2B79F5u;
        y ^= y << 13;
        y ^= y >> 17;
        y ^= y << 5;
        if (g_rng.compare_exchange_weak(x, y, std::memory_order_relaxed)) return y;
    }
}

// Réduit les sources multicanaux (> 2 canaux) vers stéréo ou mono pour rh_game_audio_push().
void reduire_canaux(std::vector<float>& pcm, int& channels) {
    if (channels <= 2 || pcm.empty()) return;
    const size_t frames = pcm.size() / (size_t)channels;
    if (channels == 4) {
        std::vector<float> stereo(frames * 2);
        for (size_t i = 0; i < frames; ++i) {
            const float* s = &pcm[i * 4];
            stereo[i * 2 + 0] = 0.5f * (s[0] + s[2]);
            stereo[i * 2 + 1] = 0.5f * (s[1] + s[3]);
        }
        pcm.swap(stereo);
        channels = 2;
        return;
    }
    std::vector<float> mono(frames);
    const float inv = 1.0f / (float)channels;
    for (size_t i = 0; i < frames; ++i) {
        float acc = 0.0f;
        const float* s = &pcm[i * (size_t)channels];
        for (int c = 0; c < channels; ++c) acc += s[c];
        mono[i] = acc * inv;
    }
    pcm.swap(mono);
    channels = 1;
}

bool decoder_wem(const uint8_t* raw, size_t raw_size, uint32_t expected_codec,
                 std::vector<float>& pcm_out, int& ch_out, int& rate_out) {
    pcm_out.clear();
    ch_out = 0;
    rate_out = 0;
    if (!raw || raw_size < 12) return false;
    if (std::memcmp(raw, "RIFF", 4) != 0 || std::memcmp(raw + 8, "WAVE", 4) != 0) return false;

    const uint8_t* fmt_p = nullptr;
    size_t fmt_sz = 0;
    const uint8_t* seek_p = nullptr;
    size_t seek_sz = 0;
    const uint8_t* data_p = nullptr;
    size_t data_sz = 0;

    size_t pos = 12;
    while (pos + 8 <= raw_size) {
        const uint32_t csz = lire_u32le(raw + pos + 4);
        if (pos + 8 + csz > raw_size) break;
        const uint8_t* cd = raw + pos + 8;
        if (std::memcmp(raw + pos, "fmt ", 4) == 0) {
            fmt_p = cd;
            fmt_sz = csz;
        } else if (std::memcmp(raw + pos, "seek", 4) == 0) {
            seek_p = cd;
            seek_sz = csz;
        } else if (std::memcmp(raw + pos, "data", 4) == 0) {
            data_p = cd;
            data_sz = csz;
        }
        pos += 8 + (size_t)csz + (csz & 1u);
    }

    if (!fmt_p || fmt_sz < 16 || !data_p || data_sz == 0) return false;

    const uint16_t tag = lire_u16le(fmt_p + 0);
    const int channels = (int)lire_u16le(fmt_p + 2);
    const int sample_rate = (int)lire_u32le(fmt_p + 4);
    const uint16_t block_align = lire_u16le(fmt_p + 12);
    if (channels <= 0 || channels > 8 || sample_rate <= 0) return false;

    const uint32_t codec = expected_codec ? expected_codec : (uint32_t)tag;

    if (codec == kCodecPtadpcm) {
        const size_t frame_size = (block_align >= (uint16_t)(channels * 6))
                                      ? (size_t)(block_align / channels)
                                      : 36u;
        size_t num_samples = 0;
        if (fmt_sz >= 28) num_samples = (size_t)lire_u32le(fmt_p + 24);
        const size_t frames = ptadpcm_decode(data_p, data_sz, channels, frame_size, num_samples, pcm_out);
        if (frames == 0) return false;
        ch_out = channels;
        rate_out = sample_rate;
        reduire_canaux(pcm_out, ch_out);
        return !pcm_out.empty();
    }

    if (codec == kCodecOpus) {
#ifdef HAVE_OPUS
        if (!seek_p || seek_sz < 2) return false;
        int frame_size = 960;
        size_t num_samples = 0;
        size_t pre_skip = 312;
        if (fmt_sz >= 36) {
            const uint16_t spf = lire_u16le(fmt_p + 18);
            if (spf > 0) frame_size = (int)spf;
            num_samples = (size_t)lire_u32le(fmt_p + 24);
            pre_skip = (size_t)lire_u16le(fmt_p + 32);
        }
        const size_t n_pkts = seek_sz / 2;
        std::vector<float> tmp((size_t)frame_size * (size_t)channels);
        pcm_out.reserve(n_pkts * (size_t)frame_size * (size_t)channels);

        int err = OPUS_OK;
        OpusDecoder* dec = nullptr;
        OpusMSDecoder* ms = nullptr;
        if (channels == 1 || channels == 2) {
            dec = opus_decoder_create(48000, channels, &err);
            if (!dec || err != OPUS_OK) {
                if (dec) opus_decoder_destroy(dec);
                return false;
            }
        } else if (channels == 4) {
            // Disposition Wwise 4 canaux (quad) : 2 flux couplés [0, 1, 2, 3].
            const unsigned char mapping[4] = {0, 1, 2, 3};
            ms = opus_multistream_decoder_create(48000, 4, 2, 2, mapping, &err);
            if (!ms || err != OPUS_OK) {
                if (ms) opus_multistream_decoder_destroy(ms);
                return false;
            }
        } else {
            return false;
        }

        size_t off = 0;
        bool ok = true;
        for (size_t i = 0; i < n_pkts; ++i) {
            const uint16_t plen = lire_u16le(seek_p + i * 2);
            if (plen == 0 || off + plen > data_sz) {
                ok = false;
                break;
            }
            int decoded = 0;
            if (dec) {
                decoded = opus_decode_float(dec, data_p + off, (opus_int32)plen, tmp.data(), frame_size, 0);
            } else {
                decoded = opus_multistream_decode_float(ms, data_p + off, (opus_int32)plen, tmp.data(), frame_size, 0);
            }
            off += plen;
            if (decoded < 0) {
                ok = false;
                break;
            }
            if (decoded > 0) {
                pcm_out.insert(pcm_out.end(), tmp.begin(), tmp.begin() + (size_t)decoded * (size_t)channels);
            }
        }
        if (dec) opus_decoder_destroy(dec);
        if (ms) opus_multistream_decoder_destroy(ms);
        if (!ok || pcm_out.empty()) {
            pcm_out.clear();
            return false;
        }

        // Retrait des échantillons d'amorce (pre_skip) et du bourrage final au-delà de num_samples.
        const size_t total_frames = pcm_out.size() / (size_t)channels;
        if (pre_skip > 0) {
            if (pre_skip >= total_frames) {
                pcm_out.clear();
                return false;
            }
            pcm_out.erase(pcm_out.begin(), pcm_out.begin() + pre_skip * (size_t)channels);
        }
        if (num_samples > 0) {
            const size_t rem_frames = pcm_out.size() / (size_t)channels;
            if (rem_frames > num_samples) pcm_out.resize(num_samples * (size_t)channels);
        }
        ch_out = channels;
        rate_out = 48000;
        reduire_canaux(pcm_out, ch_out);
        return !pcm_out.empty();
#else
        return false;
#endif
    }

    return false;
}

void boucle_diffusion() {
    std::list<CacheItem> lru;
    std::unordered_map<uint32_t, std::list<CacheItem>::iterator> index;
    size_t cache_octets = 0;
    std::vector<uint8_t> raw;
    std::vector<VoixActive> voix;
    voix.reserve(kMaxVoix);
    uint32_t prochain_voice_id = 1;
    uint64_t nb_lectures = 0;
    bool erreur_signalee = false;
    TacheSon lot[kFileCap];

    for (;;) {
        size_t nb_lot = 0;
        {
            std::unique_lock<std::mutex> lk(g_file_lk);
            if (voix.empty()) {
                g_file_cv.wait(lk, [] { return g_arret || g_file_nb > 0; });
            } else {
                g_file_cv.wait_for(lk, std::chrono::milliseconds(kPasDiffusionMs),
                                   [] { return g_arret || g_file_nb > 0; });
            }
            if (g_arret) break;
            while (g_file_nb > 0 && nb_lot < kFileCap) {
                lot[nb_lot++] = g_file[g_file_lit];
                g_file_lit = (g_file_lit + 1) % kFileCap;
                --g_file_nb;
            }
        }

        for (size_t i = 0; i < nb_lot; ++i) {
            const TacheSon& t = lot[i];
            if (t.src_idx >= g_sources.size()) continue;
            const SrcEntry& src = g_sources[t.src_idx];

            std::shared_ptr<const std::vector<float>> pcm;
            int ch = 0, rate = 0;

            auto it = index.find(src.source_id);
            if (it != index.end()) {
                lru.splice(lru.begin(), lru, it->second);
                const CacheItem& c = *it->second;
                pcm = c.pcm;
                ch = c.channels;
                rate = c.rate;
            } else {
                if (!g_fichier || src.size == 0) continue;
                raw.resize(src.size);
                if (_fseeki64(g_fichier, (long long)(g_data_base + src.offset), SEEK_SET) != 0 ||
                    std::fread(raw.data(), 1, src.size, g_fichier) != src.size) {
                    continue;
                }

                auto dec = std::make_shared<std::vector<float>>();
                if (!decoder_wem(raw.data(), raw.size(), src.codec, *dec, ch, rate)) {
                    if (!erreur_signalee) {
                        erreur_signalee = true;
                        HLOG("wwise", "controller speaker decode failed for source %u (codec 0x%04x)", src.source_id, src.codec);
                    }
                    continue;
                }
                pcm = dec;

                const size_t octets = pcm->size() * sizeof(float);
                if (octets > 0 && octets <= kCacheMaxOctets) {
                    while (!lru.empty() && cache_octets + octets > kCacheMaxOctets) {
                        const CacheItem& vieux = lru.back();
                        cache_octets -= vieux.octets;
                        index.erase(vieux.source_id);
                        lru.pop_back();
                    }
                    lru.push_front(CacheItem{src.source_id, ch, rate, pcm, octets});
                    index[src.source_id] = lru.begin();
                    cache_octets += octets;
                }
            }

            if (!g_actif.load(std::memory_order_acquire) || !pcm || pcm->empty() || ch <= 0 || rate <= 0) {
                continue;
            }
            const size_t total_frames = pcm->size() / (size_t)ch;
            if (total_frames == 0) continue;

            // Plafonné à kMaxVoix (16) : si la liste est pleine, la lecture la plus ancienne est retirée.
            if (voix.size() >= kMaxVoix) voix.erase(voix.begin());
            const uint32_t vid = prochain_voice_id++;
            if (prochain_voice_id == 0) prochain_voice_id = 1;
            voix.push_back(VoixActive{
                vid,
                t.cls,
                std::move(pcm),
                ch,
                rate,
                total_frames,
                0,
                std::chrono::steady_clock::now(),
            });
            ++nb_lectures;
        }

        if (voix.empty()) continue;
        if (!g_actif.load(std::memory_order_acquire)) {
            voix.clear();
            continue;
        }

        // Diffusion en flux réel d'après steady_clock (indépendante des écarts de réveil Windows).
        const auto maintenant = std::chrono::steady_clock::now();
        size_t w = 0;
        for (size_t r = 0; r < voix.size(); ++r) {
            VoixActive& v = voix[r];
            const auto ecoule_us =
                std::chrono::duration_cast<std::chrono::microseconds>(maintenant - v.debut).count();
            const double sec = (ecoule_us > 0 ? (double)ecoule_us * 1e-6 : 0.0) + (double)kPreTamponMs * 1e-3;
            const double cible_d = sec * (double)v.rate;
            const size_t cible = (cible_d >= (double)v.total_frames) ? v.total_frames : (size_t)cible_d;
            if (cible > v.poussees) {
                const size_t a_pousser = std::min(cible - v.poussees, v.total_frames - v.poussees);
                if (a_pousser > 0) {
                    const float* ptr = v.pcm->data() + v.poussees * (size_t)v.channels;
                    rh_game_audio_push(v.voice_id, (int)v.cls, ptr, a_pousser, v.channels, v.rate);
                    v.poussees += a_pousser;
                }
            }
            if (v.poussees < v.total_frames) {
                if (w != r) voix[w] = std::move(v);
                ++w;
            }
        }
        voix.resize(w);
    }

    if (nb_lectures > 0) {
        HLOG("wwise", "controller speaker stopped (%llu playback(s))", (unsigned long long)nb_lectures);
    }
}

FILE* ouvrir_table_sons(std::string& chemin_log) {
    wchar_t wexe[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, wexe, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        std::wstring wp(wexe, n);
        const size_t sep = wp.find_last_of(L"\\/");
        if (sep != std::wstring::npos) {
            wp.resize(sep + 1);
            wp += L"renhdrum_snd.bin";
            if (FILE* f = _wfopen(wp.c_str(), L"rb")) {
                chemin_log = "renhdrum_snd.bin";
                return f;
            }
        }
    }
    chemin_log = "renhdrum_snd.bin";
    return std::fopen("renhdrum_snd.bin", "rb");
}

void charger_table_sons() {
    std::string nom;
    FILE* f = ouvrir_table_sons(nom);
    if (!f) {
        HLOG("wwise", "controller speaker sound table not found (%s): disabled", nom.c_str());
        return;
    }

    if (_fseeki64(f, 0, SEEK_END) != 0) {
        std::fclose(f);
        return;
    }
    const long long fsize_ll = _ftelli64(f);
    if (fsize_ll < 20 || _fseeki64(f, 0, SEEK_SET) != 0) {
        HLOG("wwise", "controller speaker sound table unreadable (%s): disabled", nom.c_str());
        std::fclose(f);
        return;
    }
    const uint64_t fsize = (uint64_t)fsize_ll;

    uint8_t hdr[20];
    if (std::fread(hdr, 1, sizeof hdr, f) != sizeof hdr ||
        std::memcmp(hdr, "RHSND1\0\0", 8) != 0) {
        HLOG("wwise", "controller speaker sound table invalid header (%s): disabled", nom.c_str());
        std::fclose(f);
        return;
    }

    const uint32_t n_ev = lire_u32le(hdr + 8);
    const uint32_t n_var = lire_u32le(hdr + 12);
    const uint32_t n_src = lire_u32le(hdr + 16);
    const uint64_t table_sz = 20ull + (uint64_t)n_ev * 12ull + (uint64_t)n_var * 4ull + (uint64_t)n_src * 16ull;
    if (n_ev == 0 || n_src == 0 || table_sz > fsize) {
        HLOG("wwise", "controller speaker sound table truncated (%s): disabled", nom.c_str());
        std::fclose(f);
        return;
    }

    std::vector<uint8_t> buf((size_t)(table_sz - 20ull));
    if (std::fread(buf.data(), 1, buf.size(), f) != buf.size()) {
        HLOG("wwise", "controller speaker sound table read error (%s): disabled", nom.c_str());
        std::fclose(f);
        return;
    }

    const uint64_t data_sz = fsize - table_sz;
    g_events.resize(n_ev);
    g_vars.resize(n_var);
    g_sources.resize(n_src);

    size_t off = 0;
    for (uint32_t i = 0; i < n_ev; ++i, off += 12) {
        g_events[i].event_id = lire_u32le(&buf[off + 0]);
        g_events[i].cls = buf[off + 4];
        g_events[i].n_var = buf[off + 5];
        g_events[i].first_var = lire_u32le(&buf[off + 8]);
        if ((i > 0 && g_events[i].event_id <= g_events[i - 1].event_id) ||
            (uint64_t)g_events[i].first_var + g_events[i].n_var > n_var) {
            HLOG("wwise", "controller speaker sound table corrupted events (%s): disabled", nom.c_str());
            g_events.clear();
            g_vars.clear();
            g_sources.clear();
            std::fclose(f);
            return;
        }
    }
    for (uint32_t i = 0; i < n_var; ++i, off += 4) {
        g_vars[i] = lire_u32le(&buf[off]);
        if (g_vars[i] >= n_src) {
            HLOG("wwise", "controller speaker sound table corrupted variants (%s): disabled", nom.c_str());
            g_events.clear();
            g_vars.clear();
            g_sources.clear();
            std::fclose(f);
            return;
        }
    }
    bool a_decodeur = false;
    for (uint32_t i = 0; i < n_src; ++i, off += 16) {
        g_sources[i].source_id = lire_u32le(&buf[off + 0]);
        g_sources[i].codec = lire_u32le(&buf[off + 4]);
        g_sources[i].offset = lire_u32le(&buf[off + 8]);
        g_sources[i].size = lire_u32le(&buf[off + 12]);
        if ((uint64_t)g_sources[i].offset + g_sources[i].size > data_sz) {
            HLOG("wwise", "controller speaker sound table corrupted sources (%s): disabled", nom.c_str());
            g_events.clear();
            g_vars.clear();
            g_sources.clear();
            std::fclose(f);
            return;
        }
        if (g_sources[i].codec == kCodecPtadpcm) a_decodeur = true;
#ifdef HAVE_OPUS
        if (g_sources[i].codec == kCodecOpus) a_decodeur = true;
#endif
    }

    if (!a_decodeur) {
        HLOG("wwise", "controller speaker sound table has no supported codec (%s): disabled", nom.c_str());
        g_events.clear();
        g_vars.clear();
        g_sources.clear();
        std::fclose(f);
        return;
    }

    g_data_base = table_sz;
    g_fichier = f;
    g_arret = false;
    g_ferme.store(false, std::memory_order_release);
    g_actif.store(true, std::memory_order_release);
    g_fil = std::thread(boucle_diffusion);
#ifdef HAVE_OPUS
    HLOG("wwise", "controller speaker sound table loaded (%u events, %u sources, Opus + PTADPCM)", n_ev, n_src);
#else
    HLOG("wwise", "controller speaker sound table loaded (%u events, %u sources, PTADPCM only)", n_ev, n_src);
#endif
}

void poster_son_manette(uint32_t event_id) {
    if (!g_actif.load(std::memory_order_acquire)) return;

    auto it = std::lower_bound(g_events.begin(), g_events.end(), event_id,
                               [](const EvEntry& e, uint32_t id) { return e.event_id < id; });
    if (it == g_events.end() || it->event_id != event_id) return;
    if (it->cls == RENHDRUM_SND_NONE || it->n_var == 0) return;

    const int route = rh_game_audio_route((int)it->cls);
    if ((route & RENHDRUM_ROUTE_PAD) == 0) return;

    const uint32_t pick = (it->n_var > 1) ? (suivant_hasard() % it->n_var) : 0u;
    const uint32_t src_idx = g_vars[it->first_var + pick];

    // Verrou non bloquant : le fil audio du jeu ne doit jamais attendre le fil de diffusion.
    std::unique_lock<std::mutex> lk(g_file_lk, std::try_to_lock);
    if (!lk.owns_lock() || g_arret || g_file_nb >= kFileCap) return;
    g_file[g_file_ecrit] = TacheSon{it->cls, src_idx};
    g_file_ecrit = (g_file_ecrit + 1) % kFileCap;
    ++g_file_nb;
    lk.unlock();
    g_file_cv.notify_one();
}

#endif  // _WIN32

void hle_post_event(CPUState* ctx) {
    // Sauvegarde des arguments avant l'appel d'origine (qui écrase x0 avec le PlayingID retourné).
    const uint32_t id = (uint32_t)ctx->x[0];
    const uint64_t obj = ctx->x[1];
    if (g_orig_post_event) g_orig_post_event(ctx);
    if (g_log_wwise) HLOG("wwise", "event 0x%08x obj 0x%llx", id, (unsigned long long)obj);
#ifdef _WIN32
    poster_son_manette(id);
#endif
}

}  // namespace

void hle_wwise_init() {
    const char* env = std::getenv("RECOMP_WWISE_LOG");
    g_log_wwise = (env && std::strcmp(env, "1") == 0);
#ifdef _WIN32
    charger_table_sons();
#endif
    for (const auto& m : g_modules) {
        if (m.name != "main") continue;
        const uint64_t a = m.base + OFFSET_POST_EVENT;
        // Parcours direct de la table avant rt_dispatch_finalize() : évite d'appeler rt_lookup()
        // prématurément, car son std::sort dérangerait l'ordre d'inscription attendu par plugin_charger().
        RecompFn orig = nullptr;
        for (const auto& [addr, fn] : rt_dispatch_table())
            if (addr == a) orig = fn;
        if (!orig) return;
        g_orig_post_event = orig;
        const RecompFn fn = hle_post_event;
        rt_register_functions(&a, &fn, 1);
        return;
    }
}

bool hle_wwise_son_actif() {
#ifdef _WIN32
    return g_actif.load(std::memory_order_acquire);
#else
    return false;
#endif
}

void hle_wwise_fermer() {
#ifdef _WIN32
    if (g_ferme.exchange(true, std::memory_order_acq_rel)) return;
    g_actif.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(g_file_lk);
        g_arret = true;
    }
    g_file_cv.notify_all();
    if (g_fil.joinable()) g_fil.join();
    if (g_fichier) {
        std::fclose(g_fichier);
        g_fichier = nullptr;
    }
#endif
}

}  // namespace hos
