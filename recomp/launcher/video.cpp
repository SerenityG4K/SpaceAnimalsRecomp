// Fond vidéo du launcher : les extraits MP4 enregistrés par le jeu recompilé (launcher/extraits), lus en
// boucle dans un ordre aléatoire par Media Foundation, sur un fil à part. Le dessin prend la dernière image.
// Linux : extraits en MPEG-1 (.mpg, convertis depuis les MP4 à la construction du paquet), décodés par pl_mpeg.
#include "lanceur.h"

#ifdef _WIN32
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#else
#define PL_MPEG_IMPLEMENTATION
#include "third_party/pl_mpeg.h"
#endif

#include <algorithm>
#include <chrono>
#include <random>
#include <thread>

namespace lz {
namespace {

// Fils de la vidéo : jamais attendus par la fenêtre (issue GitHub n° 122). Jusqu'à la 1.3.1, video_arreter attendait
// le fil de la vidéo (join) sans limite ; un décodeur Media Foundation bloqué dans ReadSample (PC saturé par une
// construction) figeait alors le launcher, juste à la fin de la construction (fond_relancer). Chaque fil a son numéro
// de génération ; arrêter la vidéo change le numéro courant, et l'ancien fil finit seul, sans plus écrire d'image. Les
// données partagées ne sont jamais détruites (un ancien fil peut encore les lire pendant la fermeture du launcher).
struct Partage {
    std::mutex lk;
    std::vector<uint8_t> px;
    uint32_t w = 0, h = 0;
    uint64_t numero = 0;
    double t = 0, duree = 0;
};
Partage& g_v = *new Partage;
std::atomic<uint64_t> g_generation{0};   // celle du fil qui doit tourner ; 0 : aucun
std::atomic<bool> g_marche{false};
std::atomic<int> g_nombre{0};
bool en_cours(uint64_t gen) { return g_generation.load() == gen; }

#ifdef _WIN32
template <class T> void liberer(T*& p) { if (p) p->Release(), p = nullptr; }

void lire(const std::wstring& chemin, std::vector<uint8_t>& px, uint64_t gen) {
    IMFAttributes* at = nullptr;
    MFCreateAttributes(&at, 1);
    at->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);   // conversion en RGB32
    IMFSourceReader* rd = nullptr;
    HRESULT hr = MFCreateSourceReaderFromURL(chemin.c_str(), at, &rd);
    liberer(at);
    if (FAILED(hr)) return;
    IMFMediaType* t = nullptr;
    MFCreateMediaType(&t);
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    hr = rd->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, t);
    liberer(t);
    IMFMediaType* cur = nullptr;
    UINT32 w = 0, h = 0;
    if (SUCCEEDED(hr)) hr = rd->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur);
    if (SUCCEEDED(hr)) MFGetAttributeSize(cur, MF_MT_FRAME_SIZE, &w, &h);
    LONG pas = (LONG)w * 4;
    if (cur) {
        UINT32 s = 0;
        if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &s))) pas = (LONG)(INT32)s;
    }
    liberer(cur);
    if (FAILED(hr) || !w || !h) {
        liberer(rd);
        return;
    }
    double duree = 0;
    PROPVARIANT v;
    PropVariantInit(&v);
    if (SUCCEEDED(rd->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &v))) {
        duree = v.uhVal.QuadPart / 1e7;
        PropVariantClear(&v);
    }
    px.resize((size_t)w * h * 4);
    const auto t0 = std::chrono::steady_clock::now();
    while (en_cours(gen)) {
        DWORD idx = 0, drapeaux = 0;
        LONGLONG ts = 0;
        IMFSample* s = nullptr;
        if (FAILED(rd->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &idx, &drapeaux, &ts, &s))) break;
        if (drapeaux & MF_SOURCE_READERF_ENDOFSTREAM) {
            liberer(s);
            break;
        }
        if (!s) continue;
        const double du = ts / 1e7;
        while (en_cours(gen)) {   // attente de l'instant de l'image
            const double maintenant = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            if (maintenant >= du) break;
            Sleep((DWORD)std::clamp((du - maintenant) * 1000.0, 1.0, 20.0));
        }
        IMFMediaBuffer* b = nullptr;
        if (SUCCEEDED(s->ConvertToContiguousBuffer(&b))) {
            IMF2DBuffer* b2 = nullptr;
            BYTE* p = nullptr;
            LONG pitch = 0;
            if (SUCCEEDED(b->QueryInterface(IID_PPV_ARGS(&b2))) && SUCCEEDED(b2->Lock2D(&p, &pitch))) {
                for (UINT32 y = 0; y < h; y++) memcpy(px.data() + (size_t)y * w * 4, p + (ptrdiff_t)y * pitch, (size_t)w * 4);
                b2->Unlock2D();
            } else {
                DWORD n = 0;
                if (SUCCEEDED(b->Lock(&p, nullptr, &n))) {
                    for (UINT32 y = 0; y < h; y++) {
                        const BYTE* ligne = pas >= 0 ? p + (size_t)y * pas : p + (size_t)(h - 1 - y) * (size_t)(-pas);
                        memcpy(px.data() + (size_t)y * w * 4, ligne, (size_t)w * 4);
                    }
                    b->Unlock();
                }
            }
            liberer(b2);
            liberer(b);
            // RGB32 de Media Foundation : 4e octet à 0 ; les effets Direct2D le liraient comme transparent
            for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
            std::lock_guard<std::mutex> l(g_v.lk);
            if (en_cours(gen)) {   // (vidéo arrêtée pendant le décodage : l'image n'est plus montrée)
                g_v.px = px;
                g_v.w = w, g_v.h = h, g_v.t = du, g_v.duree = duree;
                g_v.numero++;
            }
        }
        liberer(s);
    }
    liberer(rd);
}
#else
void lire(const std::wstring& chemin, std::vector<uint8_t>& px, uint64_t gen) {
    plm_t* plm = plm_create_with_filename(plat_chemin(chemin).c_str());
    if (!plm) return;
    plm_set_audio_enabled(plm, 0);
    const int w = plm_get_width(plm), h = plm_get_height(plm);
    if (w <= 0 || h <= 0 || !plm_get_video_enabled(plm)) {
        plm_destroy(plm);
        return;
    }
    const double duree = plm_get_duration(plm);
    px.assign((size_t)w * h * 4, 255);   // (plm_frame_to_bgra laisse l'alpha : opaque)
    const auto t0 = std::chrono::steady_clock::now();
    while (en_cours(gen)) {
        plm_frame_t* f = plm_decode_video(plm);
        if (!f) break;
        const double du = f->time;
        while (en_cours(gen)) {   // attente de l'instant de l'image
            const double maintenant = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            if (maintenant >= du) break;
            Sleep((DWORD)std::clamp((du - maintenant) * 1000.0, 1.0, 20.0));
        }
        plm_frame_to_bgra(f, px.data(), w * 4);
        std::lock_guard<std::mutex> l(g_v.lk);
        if (!en_cours(gen)) break;   // (vidéo arrêtée pendant le décodage : l'image n'est plus montrée)
        g_v.px = px;
        g_v.w = (uint32_t)w, g_v.h = (uint32_t)h, g_v.t = du, g_v.duree = duree;
        g_v.numero++;
    }
    plm_destroy(plm);
}
#endif

void boucle(std::wstring dossier, uint64_t gen) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#ifdef _WIN32
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
#endif
    std::vector<std::wstring> extraits;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dossier + MOTIF_EXTRAITS).c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do extraits.push_back(dossier + SEP + fd.cFileName);
        while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (en_cours(gen)) g_nombre = (int)extraits.size();
    std::mt19937 alea((unsigned)GetTickCount64());
    std::shuffle(extraits.begin(), extraits.end(), alea);
    std::vector<uint8_t> px;
    for (size_t k = 0; en_cours(gen) && !extraits.empty(); k++) lire(extraits[k % extraits.size()], px, gen);
#ifdef _WIN32
    MFShutdown();
#endif
    CoUninitialize();
}

}  // namespace

void video_demarrer(const std::wstring& dossier) {
    if (g_marche) return;
    g_marche = true;
    static uint64_t prochaine = 0;   // (appelée par le fil de la fenêtre seulement)
    g_generation = ++prochaine;
    std::thread(boucle, dossier, prochaine).detach();
}

void video_arreter() {
    g_marche = false;
    g_generation = 0;   // le fil en cours s'arrête de lui-même, au plus une image plus tard ; il n'est plus attendu
    std::lock_guard<std::mutex> l(g_v.lk);
    g_v.px.clear();
    g_v.numero++;
}

int video_nombre() { return g_nombre; }

bool video_image(uint64_t& numero, std::vector<uint8_t>& px, uint32_t& w, uint32_t& h, double& t, double& duree) {
    std::lock_guard<std::mutex> l(g_v.lk);
    if (numero == g_v.numero) return false;
    numero = g_v.numero;
    if (g_v.px.empty()) {
        px.clear();
        return true;
    }
    px = g_v.px;
    w = g_v.w, h = g_v.h, t = g_v.t, duree = g_v.duree;
    return true;
}

}  // namespace lz
