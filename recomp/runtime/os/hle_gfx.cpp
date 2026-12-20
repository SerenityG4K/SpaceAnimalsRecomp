// HLE graphique, niveau API :
//  * nn::gs::sdk (démarrage du système graphique Switch 2 : gsv, nvsrv, syncpt…) : court-circuité ;
//  * nn::vi (affichage, couche, fenêtre native) : un affichage et une couche fictifs ;
//  * NVN : nvnBootstrapLoader / nvnDeviceGetProcAddress renvoient des fonctions natives. Les objets
//    NVN du jeu (device, queue, pools, textures, fenêtres…) sont suivis dans des tables côté hôte,
//    indexées par un identifiant écrit dans les 8 premiers octets de l'objet (le moteur copie des
//    objets initialisés). Fonctions non écrites : bouchons nommés qui journalisent leur premier
//    appel (arguments) et renvoient 0 (--trace-nvn : tous les appels).
//
// Le rendu réel (commandes, shaders) n'est pas encore traduit : la présentation affiche, dans une
// fenêtre hôte, la dernière couleur d'effacement de la texture présentée (preuve de la boucle).
#include "gfx.h"
#include "nvn.h"
#include "settings.h"
#include "vk_render.h"

#ifdef _WIN32
#include <direct.h>
#else
#include "plat_linux.h"
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <map>
#include <mutex>
#include <unordered_map>
#include <utility>

// runtime.cpp : horloge virtuelle de l'oracle (RECOMP_VIRTUAL_CLOCK_HZ). Déclarées ici plutôt que
// dans cpu.h, dont l'empreinte recompile tout le jeu (même motif que rt_stall_begin, vk_render.cpp).
double rt_vclock_hz();
void rt_vclock_frame_boundary();
void rt_vclock_note_present_thread(uint64_t tid);   // runtime.cpp — disque virtuel (svc_fs.cpp)

namespace hos {
namespace {
using namespace nvn;

inline uint64_t htrace_now_us() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ================================================================ nn::gs
void gs_boot(CPUState* ctx) {
    HLOG("gfx", "nn::gs::sdk::BootGraphicsSystem(memory 0x%llx, 0x%llx): bypassed (NVN in HLE)",
         (unsigned long long)A(0), (unsigned long long)A(1));
}
void gs_nop(CPUState*) {}
// nn::camera (webcam USB, via gsdrv) : bibliothèque initialisée, mais aucun périphérique branché.
// Le moteur traite 0x7c4 (module 196, description 3) comme « No camera device detected. ».
// (0xdc4, « plateforme sans caméra », mène à un chemin non éprouvé qui déréférence un pointeur nul.)
constexpr uint32_t CAM_NO_DEVICE = 0x7c4;
void camera_ok(CPUState* ctx) { R(ctx, 0); }
void camera_no_device(CPUState* ctx) { R(ctx, CAM_NO_DEVICE); }
void camera_init(CPUState* ctx) {
    HLOG("gfx", "nn::camera::Initialize: no camera connected");
    R(ctx, 0);
}
void camera_conn_event(CPUState* ctx) {   // (SystemEventType*) : jamais signalé
    hle_make_system_event(ctx, A(0));
    R(ctx, 0);
}
void gs_true(CPUState* ctx) { R(ctx, 1); }

// ================================================================ nn::vi
alignas(16) uint8_t g_vi_display[0x100], g_vi_layer[0x100], g_native_window[0x100];

void vi_ok(CPUState* ctx) { R(ctx, 0); }
void vi_open_default_display(CPUState* ctx) {
    *P<uint64_t>(A(0)) = (uint64_t)g_vi_display;
    HLOG("gfx", "nn::vi::OpenDefaultDisplay");
    R(ctx, 0);
}
void vi_create_layer(CPUState* ctx) {
    *P<uint64_t>(A(0)) = (uint64_t)g_vi_layer;
    HLOG("gfx", "nn::vi::CreateLayer");
    R(ctx, 0);
}
void vi_get_native_window(CPUState* ctx) {
    *P<uint64_t>(A(0)) = (uint64_t)g_native_window;
    R(ctx, 0);
}
// Résolution d'affichage émulée : RECOMP_RESOLUTION = 720 | 1080 (défaut) | 1440 | 2160 | auto.
// Index = valeur de nn::vi::BufferMaxResolution (table du moteur : 720p, 1080p, 1440p, 2160p).
// auto : classe de hauteur d'après les POINTS de l'écran principal (choix conservateur voulu,
// DEV-NOTES 2026-11-12 : un écran Retina ou mis à l'échelle ne rend pas 4 fois plus de pixels
// par défaut) ; le plafond, lui, mesure toujours la grille de présentation en pixels réels.
const uint32_t kDisplayW[4] = {1280, 1920, 2560, 3840}, kDisplayH[4] = {720, 1080, 1440, 2160};
int display_mode() {
    static int m = [] {
        int v = settings().resolution;   // recomp.ini : resolution (0 = auto, ou hauteur d'une taille exacte)
        if (v <= 0) {   // auto : plus grand mode qui tient dans l'écran principal de l'hôte (en points)
            int sw = 0, sh = 0;
            gfx_screen_size(&sw, &sh);
            v = sw >= 3840 && sh >= 2160 ? 2160 : sw >= 2560 && sh >= 1440 ? 1440 : sw >= 1920 && sh >= 1080 ? 1080 : 720;
        }
        int mode = v >= 2160 ? 3 : v >= 1440 ? 2 : v >= 1080 ? 1 : 0;
        HLOG("gfx", "display table mode: %ux%u at %d Hz", kDisplayW[mode], kDisplayH[mode], settings().refresh_rate);
        return mode;
    }();
    return m;
}

// Format de l'image (réglage aspect_ratio, 2026-11-19) et plafond de résolution (2026-12-11,
// docs/plans/2026-12-11-exact-resolution-design.md). Le moteur prend la taille de l'écran (ListDisplays)
// comme taille de sa swapchain, ramenée à la résolution maximale du mode (QueryDisplayBufferMaxResolution,
// table 16:9 : 1280 × 720 … 3840 × 2160). Plus large que 16:9, recomp_cvars (svc_fs.cpp) donne le format à la
// caméra (render.aspect_ratio_x/_y) et l'interface reste en 16:9 au centre.
//
// Taille demandée S0 : exacte « WxH » (réglage resolution, bornée à l'analyse), ou la hauteur du mode
// élargie par le format. Le plafond réduit ensuite S0 pour tenir dans la grille de présentation de
// l'écran principal (gfx_screen_pixels : la swapchain est créée à la taille de la fenêtre, une image
// plus grande serait rétrécie par la présentation : du gaspillage, pas de la netteté). Échelle
// uniforme, en entiers (produits croisés int64 : un double peut perdre 4 pixels d'un coup, le test
// 2240 × 960 du verify le prouve). Chaque dimension finit alignée sur 4 (les demi-résolutions du
// moteur restent paires) ; jamais au-dessus de la grille.
//
// auto + auto (résolution et format) : à densité 1, la grille de présentation EST l'écran physique,
// l'écran virtuel la prend exactement (ou, sur un écran plus haut que 16:9, un cadre 16:9 pleine
// largeur, net au pixel près). À densité > 1 (Retina ou mode mis à l'échelle), le réglage auto reste
// le choix conservateur d'avant (classe de hauteur d'après les points : DEV-NOTES 2026-11-12 : rendre
// le jeu plus lourd après une mise à jour, sur les portables surtout, non).
struct TailleEcran {
    int w = 0, h = 0;
    bool valide = false;   // grille exploitable (>= 16 chaque côté : tout plafond ou cadre garde >= 4)
};
static TailleEcran grille_presentation() {
    TailleEcran n;
    gfx_screen_pixels(&n.w, &n.h);
    n.valide = n.w >= 16 && n.h >= 16;
    return n;
}
static int aligne4(int64_t v) { return v > 0 ? (int)(v & ~3LL) : 0; }   // multiple de 4, jamais au-dessus
// élargir seulement au-delà de 16:9 + 0,01 (l'hystérésis du préexistent) : 900*ax > 1609*ay en int64.
// Un ratio à peine sous le seuil (1366:768, 1787:1000) ne touche pas la largeur du mode : sans lui, la
// largeur glissait d'un pixel et le plafond la rattrapait en rognant la HAUTEUR (4 lignes noires).
static bool depasse_16_9(int64_t ax, int64_t ay) { return ax * 900 > ay * 1609; }
bool wide_display(int* w, int* h) {
    static const std::pair<int, int> wh = [] {
        const Settings& s = settings();
        const TailleEcran n = grille_presentation();
        int64_t sw = 0, sh = 0;   // taille demandée, en entiers dès le départ
        const bool auto_res = s.resolution <= 0, auto_fmt = !s.aspect_x && !s.aspect_y;
        const char* provenance = "table mode";
        if (s.resolution_w > 0) {   // taille exacte « WxH » : le format n'élargit pas, la taille porte le sien
            sw = s.resolution_w;
            sh = s.resolution;
            provenance = "exact WxH";
        } else if (auto_res && auto_fmt && gfx_screen_density() <= 1.0f && n.valide &&
                   (int64_t)n.w <= (int64_t)4 * n.h) {
            // auto + auto à densité 1, dans 16:9..4:1 (native) : la grille exacte, ou un cadre 16:9
            // pleine largeur si l'écran est plus haut (la présentation letterboxe sans déformer :
            // vk_render.cpp, bandes noires centrées). Un écran étendu au-delà de 4:1 passe dessous,
            // dans le chemin de table clampé à 4:1. À densité > 1 (Retina, mode mis à l'échelle,
            // RECOMP_DPI simulé) : non, le choix conservateur d'avant (DEV-NOTES 2026-11-12).
            if ((int64_t)n.w * 9 >= (int64_t)n.h * 16) {
                sw = n.w, sh = n.h;
            } else {
                sw = n.w;
                sh = (int64_t)n.w * 9 / 16;
            }
            provenance = "exact";
        } else {
            const int mode = display_mode();
            sh = (int64_t)kDisplayH[mode];
            // format demandé : explicite, sinon celui de l'écran en PIXELS (les points sont arrondis :
            // à 133 % le ratio glisse ; n est déjà chargée). Plus étroit que 16:9 : la largeur du mode
            // est gardée (la vue ne se rétrécit pas : le moteur n'a que Hor+).
            int64_t ax = 16, ay = 9;
            if (!auto_fmt) {
                ax = s.aspect_x;
                ay = s.aspect_y;
            } else if (n.w > 0 && n.h > 0) {
                ax = n.w;
                ay = n.h;
            }
            if (ax > 4 * ay) ax = 4 * ay;   // comme parse_ratio : 4:1 au plus (débordement, écrans étendus)
            int64_t dw = (int64_t)kDisplayW[mode];
            const int64_t aw = (int64_t)ax * sh / ay;   // largeur du format pour cette hauteur
            if (depasse_16_9(ax, ay) && aw > dw) dw = aw;   // seulement élargir, hystérésis comprise
            sw = dw;
        }
        char capde[48] = "";   // trace « (capped from AxB) » de la ligne finale
        if (!s.resolution_oversample && n.valide && (sw > n.w || sh > n.h)) {
            // réduction pour tenir : échelle uniforme en produits croisés, la forme est gardée.
            // La provenance d'ORIGINE est gardée (« table mode », « exact WxH ») : la trace dit
            // « capped » une seule fois, la ligne finale ne se répète pas.
            char depuis[32];
            snprintf(depuis, sizeof depuis, "%lldx%lld", (long long)sw, (long long)sh);
            const int64_t s0w = sw, s0h = sh;
            if ((int64_t)n.w * s0h <= (int64_t)n.h * s0w) sw = n.w, sh = (int64_t)n.w * s0h / s0w;
            else sw = (int64_t)n.h * s0w / s0h, sh = n.h;
            // une seule ligne à la fin, après l'alignement : taille vraie et d'où elle vient
            snprintf(capde, sizeof capde, " (capped from %s)", depuis);
        }
        // alignement sur 4, toujours (même exact : 1366 -> 1364 ; <= 3 pixels de bord noir, net au pixel près)
        sw = aligne4(sw);
        sh = aligne4(sh);
        const bool elargi = (double)sw / (double)sh > 16.0 / 9 + 0.01;   // format à la caméra (Hor+)
        HLOG("gfx", "virtual display: %dx%d (%s%s%s)", (int)sw, (int)sh, provenance, capde,
             elargi ? ", wider than 16:9" : "");
        return std::make_pair((int)sw, (int)sh);
    }();
    if (w) *w = wh.first;
    if (h) *h = wh.second;
    return (double)wh.first / (double)wh.second > 16.0 / 9 + 0.01;   // la forme finale, pas la largeur du mode
}

void vi_list_displays(CPUState* ctx) {   // DisplayInfo (0x60 o) : nom[0x40], bool limite, i64 nb calques, i64 l, i64 h
    if (A(0) && (int32_t)A(1) > 0) {
        uint8_t* d = P<uint8_t>(A(0));
        memset(d, 0, 0x60);
        memcpy(d, "Default", 8);
        d[0x40] = 1;
        *(int64_t*)(d + 0x48) = 1;
        int w = 0, h = 0;
        wide_display(&w, &h);
        *(int64_t*)(d + 0x50) = w;   // lu par le moteur : taille de l'écran
        *(int64_t*)(d + 0x58) = h;
    }
    R(ctx, 1);
}
void vi_latest_frame(CPUState* ctx) {
    *P<uint64_t>(A(0)) = g_frame.load();
    R(ctx, 0);
}
void vi_zero_count(CPUState* ctx) { R(ctx, 0); }

// ---------------------------------------------------------------- écran virtuel (cadence)
// Fréquence annoncée au jeu : RECOMP_REFRESH (60 par défaut). Le régulateur de cadence du moteur
// cale ses présentations sur l'historique nn::vi::ListFrameHistory : sans lui il ajoute une
// période entière après le travail de l'image (≈ 20 ms → 50 img/s).
uint32_t refresh_hz() { return (uint32_t)settings().refresh_rate; }   // recomp.ini : refresh_rate
uint64_t vblank_period() { return rt_cntfrq() / refresh_hz(); }   // en ticks du compteur invité (31,25 MHz)
// FrameInfo (0x28 o) : u64 état (2 = affichée), u64 numéro d'image, u64 ?, Tick, Tick
struct FrameRec { uint64_t num = 0, queued = 0, shown = 0; };
std::mutex g_hist_lk;
FrameRec g_hist[16];
uint64_t g_hist_n = 0;
}  // namespace
uint64_t vi_vblank_period() { return vblank_period(); }
bool gfx_virtual_display(int* w, int* h) { return wide_display(w, h); }
void vi_frame_displayed(uint64_t frame, uint64_t queued_tick, uint64_t shown_tick) {
    std::lock_guard<std::mutex> lk(g_hist_lk);
    g_hist[g_hist_n++ % 16] = {frame, queued_tick, shown_tick};
}
namespace {
void vi_frame_history(CPUState* ctx) {   // (FrameInfo* out, int count, Layer const*) → nombre
    // FrameInfo (0x28 o) : u64 état (2 = affichée), u64 numéro d'image, u64 0, Tick affichage, Tick fin.
    // Le régulateur du moteur compte les vblanks entre affichages successifs. RECOMP_FH_MODE=9 : vide.
    static const bool off = getenv("RECOMP_FH_MODE") && atoi(getenv("RECOMP_FH_MODE")) == 9;
    std::lock_guard<std::mutex> lk(g_hist_lk);
    uint64_t avail = off ? 0 : std::min<uint64_t>(g_hist_n, 16);
    int32_t n = (int32_t)A(1);
    if (!A(0) || n <= 0) {
        R(ctx, avail);
        return;
    }
    uint64_t k = std::min<uint64_t>((uint64_t)n, avail);
    uint64_t now = rt_cntvct(), per = vblank_period();
    uint64_t* o = P<uint64_t>(A(0));
    uint32_t written = 0;
    for (uint64_t i = 0; i < k; i++) {   // du plus ancien au plus récent
        const FrameRec& r = g_hist[(g_hist_n - k + i) % 16];
        if (r.shown > now) continue;   // pas encore affichée (vblank futur)
        uint64_t* e = o + 5 * written++;
        e[0] = 2, e[1] = r.num, e[2] = 0, e[3] = r.shown, e[4] = r.shown + per;
    }
    R(ctx, written);
}
void vi_120hz(CPUState* ctx) {   // (Display*, bool) : option 120 Hz du jeu
    HLOG("gfx", "nn::vi::SetDisplay120HzRefreshRateCapability(%d) (virtual display: %u Hz, RECOMP_REFRESH)",
         (int)(A(1) & 1), refresh_hz());
    R(ctx, 0);
}
void vi_swap_interval(CPUState* ctx) {   // (Layer*, int, int)
    static int n = 0;
    if (n++ < 20) HLOG("gfx", "nn::vi::SetLayerExtendedSwapInterval(%d, %d)", (int32_t)A(1), (int32_t)A(2));
    R(ctx, 0);
}
// Écran HDR ? Non : la fenêtre du jeu est en sRGB 8 bits (vk_render.cpp). Le jeu a pourtant tout un rendu HDR
// (render.hdr_*, nvnWindowSetHdrContentMetadata) qu'il n'active que si cette fonction dit oui.
// RECOMP_HDR_PROBE=format,nits (essai, issue n° 30) : répond « HDR actif » avec ce format (nn::vi::HdrOutputFormat) et
// cette valeur, pour voir ce que le jeu change ; l'image n'est PAS présentée en HDR, elle sera donc fausse à l'écran.
void vi_hdr_status(CPUState* ctx) {   // (bool*, HdrOutputFormat*, u16*, Display const*)
    static unsigned sonde_fmt = 0, sonde_nits = 0;
    static const bool sonde = [] {
        const char* e = getenv("RECOMP_HDR_PROBE");
        return e && sscanf(e, "%u,%u", &sonde_fmt, &sonde_nits) == 2;
    }();
    static int dits = 0;
    if (dits++ < 3)
        HLOG("vi", "the game asks whether the display is HDR: %s", sonde ? "yes (RECOMP_HDR_PROBE)" : "no");
    if (A(0)) *P<uint8_t>(A(0)) = sonde ? 1 : 0;
    if (A(1)) *P<uint32_t>(A(1)) = sonde ? sonde_fmt : 0;
    if (A(2)) *P<uint16_t>(A(2)) = sonde ? (uint16_t)sonde_nits : 0;
    R(ctx, 0);
}
void vi_paper_white(CPUState* ctx) {
    if (A(0)) *P<uint16_t>(A(0)) = 203;
    R(ctx, 0);
}
void vi_refresh_rate(CPUState* ctx) {   // nn::vi::RefreshRate : u32 en Hz (le moteur pré-remplit 60)
    if (A(0)) *P<uint32_t>(A(0)) = refresh_hz();
    R(ctx, 0);
}
void vi_max_resolution(CPUState* ctx) {   // nn::vi::BufferMaxResolution : énumération u32 (0..3)
    // 2026-12-11 : ne répond le mode m que si la taille virtuelle EST l'entrée m de la table (le plafond est
    // alors l'identité). Toute autre taille (réduite, exacte hors table, élargie) : 0xC72 (vi, non pris en
    // charge) ; le moteur garde la taille de l'écran (ListDisplays), documenté et éprouvé en production
    // depuis le 2026-12-10 pour les tailles élargies, même mécanisme pour les autres.
    int w = 0, h = 0;
    wide_display(&w, &h);
    for (int m = 0; m < 4; m++)
        if (w == (int)kDisplayW[m] && h == (int)kDisplayH[m]) {
            if (A(0)) *P<uint32_t>(A(0)) = (uint32_t)m;
            R(ctx, 0);
            return;
        }
    R(ctx, 0xC72);
}

// ================================================================ NVN : registre des fonctions
std::unordered_map<std::string, uint64_t> g_nvn_addr;   // nom → adresse native
std::mutex g_nvn_lock;

constexpr int NSTUB = 1024;
struct StubInfo {
    std::string name;
    std::atomic<uint64_t> calls{0};
};
StubInfo g_stub[NSTUB];
uint64_t g_stub_addr[NSTUB];
int g_nstub = 0;

void nvn_trace_impl(const char* name, CPUState* ctx, bool stub) {
    HLOG("nvn", "%s%s(0x%llx, 0x%llx, 0x%llx, 0x%llx) from %s [thread %u]", stub ? "[stub] " : "", name,
         (unsigned long long)A(0), (unsigned long long)A(1), (unsigned long long)A(2), (unsigned long long)A(3),
         symbolize(ctx->x[30]).c_str(), (unsigned)current_thread_id());
}

void stub_call(int i, CPUState* ctx) {
    uint64_t n = g_stub[i].calls++;
    if (g_trace_nvn) {
        nvn_trace_impl(g_stub[i].name.c_str(), ctx, true);
    } else if (n == 0 || g_verbose >= 2)
        HLOG("nvn", "[stub] %s(0x%llx, 0x%llx, 0x%llx, 0x%llx)", g_stub[i].name.c_str(),
             (unsigned long long)A(0), (unsigned long long)A(1), (unsigned long long)A(2),
             (unsigned long long)A(3));
    R(ctx, 0);
}
template <int I>
void stub_fn(CPUState* ctx) { stub_call(I, ctx); }
template <int... I>
std::array<RecompFn, sizeof...(I)> make_stubs(std::integer_sequence<int, I...>) {
    return {{stub_fn<I>...}};
}

uint64_t nvn_resolve(const char* name) {
    if (!name || strncmp(name, "nvn", 3)) return 0;
    std::lock_guard<std::mutex> lk(g_nvn_lock);
    auto it = g_nvn_addr.find(name);
    if (it != g_nvn_addr.end()) return it->second;
    if (g_nstub >= NSTUB) {
        HLOG("nvn", "stub pool exhausted (%s)", name);
        return 0;
    }
    int i = g_nstub++;
    g_stub[i].name = name;
    rename_native(g_stub_addr[i], std::string("nvn:") + name + " (bouchon)");
    g_nvn_addr[name] = g_stub_addr[i];
    return g_stub_addr[i];
}

void nvn_bootstrap_loader(CPUState* ctx) {
    const char* n = S(A(0));
    uint64_t a = nvn_resolve(n);
    HLOG("nvn", "nvnBootstrapLoader(%s) → %s", n, a ? "native" : "missing");
    R(ctx, a);
}
void nvn_get_proc_address(CPUState* ctx) { R(ctx, nvn_resolve(S(A(1)))); }



// ---------------------------------------------------------------- device
NVN(nvnDeviceBuilderSetDefaults) { (void)ctx; }
static uint32_t g_dev_flags = 0;
NVN(nvnDeviceBuilderSetFlags) {
    g_dev_flags = (uint32_t)A(1);
    HLOG("nvn", "nvnDeviceBuilderSetFlags(0x%x)", g_dev_flags);
}
NVN(nvnDeviceBuilderGetFlags) { R(ctx, g_dev_flags); }
NVN(nvnDeviceInitialize) {
    HLOG("nvn", "nvnDeviceInitialize(0x%llx)", (unsigned long long)A(0));
    R(ctx, 1);
}
NVN(nvnDeviceFinalize) { (void)ctx; }
NVN(nvnDeviceSetDebugLabel) { (void)ctx; }
NVN(nvnDeviceGetProcAddress) { nvn_get_proc_address(ctx); }
NVN(nvnDeviceGetInteger) {   // (device, pname, int*)
    int32_t pname = (int32_t)A(1);
    static std::mutex m;
    static std::map<int32_t, int> seen;
    int32_t v = 0x100;   // défaut prudent (alignements, nombres de liaisons…)
    {
        std::lock_guard<std::mutex> lk(m);
        if (!seen.count(pname)) HLOG("nvn", "nvnDeviceGetInteger(%d) → %d (default value)", pname, v);
        seen[pname]++;
    }
    if (A(2)) *P<int32_t>(A(2)) = v;
}
NVN(nvnDeviceGetCurrentTimestampInNanoseconds) {
    R(ctx, (uint64_t)((unsigned __int128)rt_cntvct() * 1000000000ull / rt_cntfrq()));
}
NVN(nvnDeviceGetTimestampInNanoseconds) {   // (device, const NVNcounterData*)
    uint64_t v = A(1) ? *P<uint64_t>(A(1) + 8) : 0;
    static const long tl = getenv("RECOMP_TS_LOG") ? atol(getenv("RECOMP_TS_LOG")) : 0;
    if (tl && g_frame.load() >= (uint64_t)tl && g_frame.load() < (uint64_t)tl + 4)
        HLOG("ts", "frame %llu: counter %llx = %.3f ms (now %.3f ms)", (unsigned long long)g_frame.load(),
             (unsigned long long)A(1), v / 1e6, rt_cntvct() * 1e3 / rt_cntfrq());
    R(ctx, v);
}
NVN(nvnDeviceInstallDebugCallback) { (void)ctx; }
NVN(nvnDeviceSetWindowOriginMode) {   // 0 bas-gauche (convention GL), 1 haut-gauche
    g_origin_upper_left = A(1) == 1;
    HLOG("nvn", "window origin: %s", g_origin_upper_left ? "top-left" : "bottom-left");
}
NVN(nvnDeviceSetDepthMode) {   // 0 [-w, w] (GL), 1 [0, w]
    g_depth_zero_one = A(1) == 1;
    HLOG("nvn", "depth: %s", g_depth_zero_one ? "[0, 1]" : "[-1, 1]");
}

// ---------------------------------------------------------------- queue / sync
NVN(nvnQueueInitialize) {
    HLOG("nvn", "nvnQueueInitialize(0x%llx)", (unsigned long long)A(0));
    R(ctx, 1);
}
NVN(nvnQueueFinalize) { (void)ctx; }
NVN(nvnQueueFlush) { (void)ctx; }
NVN(nvnQueueFinish) {
    const bool tr = g_svc_timing.load(std::memory_order_relaxed);
    const uint64_t t0 = tr ? htrace_now_us() : 0;
    if (tr)
        HLOG("hwait", "enter nvnQueueFinish tid %llu lr %s", (unsigned long long)current_thread_id(),
             symbolize(ctx->x[30]).c_str());
    gpu_finish();
    if (tr)
        HLOG("hwait", "exit nvnQueueFinish tid %llu after %.3f ms", (unsigned long long)current_thread_id(),
             (htrace_now_us() - t0) / 1000.0);
}
NVN(nvnQueueFenceSync) {   // (queue, sync, condition, flags)
    if (g_svc_timing.load(std::memory_order_relaxed))
        HLOG("hwait", "nvnQueueFenceSync sync %llx tid %llu lr %s", (unsigned long long)A(1),
             (unsigned long long)current_thread_id(), symbolize(ctx->x[30]).c_str());
    gpu_fence(A(1));
}
NVN(nvnQueueWaitSync) {                       // (queue, sync)
    if (g_svc_timing.load(std::memory_order_relaxed))
        HLOG("hwait", "nvnQueueWaitSync sync %llx tid %llu lr %s", (unsigned long long)A(1),
             (unsigned long long)current_thread_id(), symbolize(ctx->x[30]).c_str());
    gpu_wait_sync(A(1));
    R(ctx, 1);
}
NVN(nvnQueueGetError) { R(ctx, 0); }
NVN(nvnSyncInitialize) {   // (sync, device)
    sync_reset(A(0));
    R(ctx, 1);
}
NVN(nvnSyncFinalize) { (void)ctx; }
NVN(nvnSyncSetDebugLabel) { (void)ctx; }
NVN(nvnSyncWait) {   // (sync, délai ns)
    const bool tr = g_svc_timing.load(std::memory_order_relaxed);
    const uint64_t t0 = tr ? htrace_now_us() : 0;
    if (tr)
        HLOG("hwait", "enter nvnSyncWait sync %llx timeout %lld tid %llu lr %s", (unsigned long long)A(0),
             (long long)A(1), (unsigned long long)current_thread_id(), symbolize(ctx->x[30]).c_str());
    const uint32_t r = (uint32_t)sync_wait(A(0), (int64_t)A(1));
    if (tr)
        HLOG("hwait", "exit nvnSyncWait sync %llx res %u after %.3f ms tid %llu", (unsigned long long)A(0), r,
             (htrace_now_us() - t0) / 1000.0, (unsigned long long)current_thread_id());
    R(ctx, r);
}

NVN(nvnQueuePresentTexture) {   // (queue, window, index)
    // Horloge virtuelle de l'oracle : la frontière d'image que le jeu observe réellement est le
    // retour de cette présentation — le compteur invité avance d'un budget entier ici, nulle part
    // ailleurs (runtime.cpp). Sans effet quand RECOMP_VIRTUAL_CLOCK_HZ n'est pas posée.
    rt_vclock_frame_boundary();
    rt_vclock_note_present_thread(current_thread_id());   // disque virtuel : ce fil ne peut pas attendre d'échéance d'image
    uint64_t f = ++g_frame;
    hid_frame_sample(f);   // mode RECOMP_KEY_SCRIPT_FRAMES : un échantillon Npad par image, sur ce fil
    {   // diagnostic : RECOMP_FRAME_TRACE=N[-M] trace les svc longs pendant la production des images N..M
        // (N+3 par défaut, comportement historique). La ligne de l'image N mesure la production APRÈS la
        // présentation de N−1 : pour couvrir le trou de la ligne 1790 il faut donc commencer à 1789 ou avant.
        static uint64_t ft0 = 0, ft1 = 0;
        static bool analyse = false;
        if (!analyse) {
            analyse = true;
            if (const char* e = getenv("RECOMP_FRAME_TRACE")) {
                char* fin = nullptr;
                ft0 = strtoull(e, &fin, 10);
                ft1 = fin && *fin == '-' ? strtoull(fin + 1, nullptr, 10) : ft0 + 3;
                if (ft1 < ft0) ft1 = ft0;
            }
        }
        if (ft0 && f == ft0) g_svc_timing = true;
        if (ft0 && f == ft1 + 1) g_svc_timing = false;
        if (ft0 && f >= ft0 && f <= ft1 + 1)
            HLOG("ftrace", "--- presenting frame %llu (thread %llu)", (unsigned long long)f,
                 (unsigned long long)current_thread_id());
    }
    Win& w = g_win[A(1)];
    int idx = (int32_t)A(2);
    uint64_t t = idx >= 0 && idx < (int)w.tex.size() ? w.tex[idx] : 0;
    float c[4] = {0, 0, 0, 1};
    if (t) memcpy(c, g_tex[t].clear, sizeof c);
    {
        static const long tl = getenv("RECOMP_TS_LOG") ? atol(getenv("RECOMP_TS_LOG")) : 0;
        if (tl && f >= (uint64_t)tl && f < (uint64_t)tl + 4)
            HLOG("ts", "presenting frame %llu at %.3f ms", (unsigned long long)f, rt_cntvct() * 1e3 / rt_cntfrq());
    }
    gpu_present(t ? obj_key(t) : 0, f, w.crop, c);   // exécutée par le thread GPU, dans l'ordre
    if (f == 1 || f == 2 || f == 10 || f % 600 == 0)
        HLOG("nvn", "frame %llu presented (texture %d/%zu, color %.2f %.2f %.2f)",
             (unsigned long long)f, idx, w.tex.size(), c[0], c[1], c[2]);
    // RECOMP_FRAME_CAP_HZ=hz (oracle inter-vitesses, essai de mesure — jamais posée en jeu) : la
    // présentation ne rend la main qu'à l'échéance de la grille cntvct, donc le fil du jeu ne peut
    // pas commencer l'image suivante plus tôt. La frontière que le jeu observe réellement — le retour
    // de nvnQueuePresentTexture, pas l'affichage à l'écran — est ainsi calée sur la même grille dans
    // tous les bras cadencés : les progression rythmées par l'horloge murale (rt_cntvct, script du
    // didacticiel) se résolvent aux mêmes numéros d'image, et les entrées indexées par image
    // (RECOMP_KEY_SCRIPT_FRAMES) y rencontrent le même état de simulation. Grille à rattrapage : un
    // retard de moins d'une période est résorbé par la marge des images suivantes ; au-delà
    // (compilation de pipelines, chargement), la grille est réancrée — le décalage constant qui en
    // résulte entre bras s'annule dans les mesures de durée du script (start lu dans le même bras).
    {
        static const double cap_hz = [] {
            const char* e = getenv("RECOMP_FRAME_CAP_HZ");
            if (!e || !*e) return 0.0;
            char* fin = nullptr;
            const double x = strtod(e, &fin);   // strict : atof acceptait un préfixe numérique (« 60xyz »), inf et nan
            if (fin == e || *fin || !std::isfinite(x) || x <= 0.0 || x > 1000.0) {
                HLOG("nvn", "RECOMP_FRAME_CAP_HZ=%s ignored: use a finite positive cap in Hz (<= 1000)", e);
                return 0.0;
            }
            return x;
        }();
        if (cap_hz > 0 && rt_vclock_hz() <= 0.0) {   // ignorée sous horloge virtuelle : sa grille lirait une horloge qui n'avance plus en dormant
            static uint64_t next_tick = 0;   // échéance cntvct de fin de la présente image (fil du jeu)
            const uint64_t per = (uint64_t)((double)rt_cntfrq() / cap_hz);
            uint64_t now = rt_cntvct();
            if (!next_tick) next_tick = now + per;
            while (now < next_tick) {
                const uint64_t ns = (next_tick - now) * 1000000000ull / rt_cntfrq();
                if (ns > 300000) plat_sleep_ns((int64_t)ns - 250000);
                else YieldProcessor();
                now = rt_cntvct();
            }
            if (now >= next_tick + per) next_tick = now + per;   // retard d'une période ou plus : réancrage
            else next_tick += per;   // grille tenue ; les petits dépassements sont résorbés par la marge
        }
    }
}

// ---------------------------------------------------------------- pools / buffers
NVN(nvnMemoryPoolBuilderSetDefaults) { g_poolb.create(A(0)); }
NVN(nvnMemoryPoolBuilderSetDevice) { (void)ctx; }
NVN(nvnMemoryPoolBuilderSetStorage) {   // (builder, void* memory, size_t size)
    auto& b = g_poolb[A(0)];
    b.storage = A(1);
    b.size = A(2);
}
NVN(nvnMemoryPoolBuilderSetFlags) { g_poolb[A(0)].flags = (uint32_t)A(1); }
NVN(nvnMemoryPoolBuilderGetMemory) { R(ctx, g_poolb[A(0)].storage); }
NVN(nvnMemoryPoolBuilderGetSize) { R(ctx, g_poolb[A(0)].size); }
NVN(nvnMemoryPoolBuilderGetFlags) { R(ctx, g_poolb[A(0)].flags); }
NVN(nvnMemoryPoolInitialize) {   // (pool, builder)
    PoolBuilder b = g_poolb[A(1)];
    g_pool.create(A(0), Pool{b.storage, b.size, b.flags});
    static const bool plog = getenv("RECOMP_POOL_LOG") != nullptr;
    if (plog)
        HLOG("nvn", "pool 0x%llx created: memory 0x%llx, 0x%llx bytes, flags 0x%x", (unsigned long long)A(0),
             (unsigned long long)b.storage, (unsigned long long)b.size, b.flags);
    R(ctx, 1);
}
NVN(nvnMemoryPoolFinalize) {
    static const bool plog = getenv("RECOMP_POOL_LOG") != nullptr;
    Pool p;
    const bool known = g_pool.find(A(0), &p);
    if (plog && known)
        HLOG("nvn", "pool 0x%llx destroyed: memory 0x%llx, 0x%llx bytes, flags 0x%x", (unsigned long long)A(0),
             (unsigned long long)p.storage, (unsigned long long)p.size, p.flags);
    g_pool.erase(A(0));
    // Imports Vulkan de cette mémoire retirés : un pool créé plus tard aux mêmes adresses (mémoire démappée puis
    // remappée au changement de niveau) doit être réimporté, sinon le GPU lit les anciennes pages.
    if (known && p.storage && p.size) gpu_pool_released(p.storage, p.size);
}
NVN(nvnMemoryPoolSetDebugLabel) { (void)ctx; }
NVN(nvnMemoryPoolMap) { R(ctx, g_pool[A(0)].storage); }
// (pool, décalage, taille) : le jeu annonce qu'il a écrit cette plage du pool. Sur la console le GPU lit la mémoire
// du jeu ; ici les textures sont copiées en mémoire vidéo : celles que la plage touche sont revérifiées (vk_render.cpp).
NVN(nvnMemoryPoolFlushMappedRange) {
    Pool p;
    if (g_svc_timing.load(std::memory_order_relaxed))
        HLOG("hwait", "nvnMemoryPoolFlushMappedRange pool %llx off %llx size %llx tid %llu lr %s",
             (unsigned long long)A(0), (unsigned long long)A(1), (unsigned long long)A(2),
             (unsigned long long)current_thread_id(), symbolize(ctx->x[30]).c_str());
    if (g_pool.find(A(0), &p) && p.storage && A(2)) vkr::pool_flushed(p.storage + A(1), A(2));
}
NVN(nvnMemoryPoolInvalidateMappedRange) { (void)ctx; }
NVN(nvnMemoryPoolGetBufferAddress) { R(ctx, g_pool[A(0)].storage); }   // adresse GPU = adresse CPU
NVN(nvnMemoryPoolGetSize) { R(ctx, g_pool[A(0)].size); }
NVN(nvnMemoryPoolGetFlags) { R(ctx, g_pool[A(0)].flags); }

NVN(nvnBufferBuilderSetDefaults) { g_bufb.create(A(0)); }
NVN(nvnBufferBuilderSetDevice) { (void)ctx; }
NVN(nvnBufferBuilderSetStorage) {   // (builder, pool, offset, size)
    g_bufb[A(0)] = BufBuilder{A(1), A(2), A(3)};
}
NVN(nvnBufferBuilderGetMemoryPool) { R(ctx, g_bufb[A(0)].pool); }
NVN(nvnBufferBuilderGetMemoryOffset) { R(ctx, g_bufb[A(0)].offset); }
NVN(nvnBufferBuilderGetSize) { R(ctx, g_bufb[A(0)].size); }
NVN(nvnBufferInitialize) {   // (buffer, builder)
    BufBuilder b = g_bufb[A(1)];
    uint64_t addr = pool_ptr(b.pool, b.offset);
    g_buf.create(A(0), Buf{addr, b.size});
    if (!addr) {
        Pool pl;
        bool known = g_pool.find(b.pool, &pl);
        HLOG("nvn", "nvnBufferInitialize(0x%llx): pool 0x%llx %s (memory 0x%llx, flags 0x%x), "
             "offset 0x%llx, size 0x%llx → null address", (unsigned long long)A(0),
             (unsigned long long)b.pool, known ? "known" : "UNKNOWN", (unsigned long long)pl.storage, pl.flags,
             (unsigned long long)b.offset, (unsigned long long)b.size);
    }
    R(ctx, 1);
}
NVN(nvnBufferFinalize) { g_buf.erase(A(0)); }
NVN(nvnBufferSetDebugLabel) { (void)ctx; }
NVN(nvnBufferMap) { R(ctx, g_buf[A(0)].addr); }
NVN(nvnBufferGetAddress) { R(ctx, g_buf[A(0)].addr); }
NVN(nvnBufferGetSize) { R(ctx, g_buf[A(0)].size); }
NVN(nvnBufferFlushMappedRange) { (void)ctx; }
NVN(nvnBufferInvalidateMappedRange) { (void)ctx; }

// ---------------------------------------------------------------- textures
NVN(nvnTextureBuilderSetDefaults) { g_texb.create(A(0)); }
NVN(nvnTextureBuilderSetDevice) { (void)ctx; }
NVN(nvnTextureBuilderSetFlags) { g_texb[A(0)].flags = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetTarget) { g_texb[A(0)].target = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetWidth) { g_texb[A(0)].w = (int32_t)A(1); }
NVN(nvnTextureBuilderSetHeight) { g_texb[A(0)].h = (int32_t)A(1); }
NVN(nvnTextureBuilderSetDepth) { g_texb[A(0)].d = (int32_t)A(1); }
NVN(nvnTextureBuilderSetSize1D) { g_texb[A(0)].w = (int32_t)A(1); }
NVN(nvnTextureBuilderSetSize2D) {
    auto& b = g_texb[A(0)];
    b.w = (int32_t)A(1);
    b.h = (int32_t)A(2);
}
NVN(nvnTextureBuilderSetSize3D) {
    auto& b = g_texb[A(0)];
    b.w = (int32_t)A(1);
    b.h = (int32_t)A(2);
    b.d = (int32_t)A(3);
}
NVN(nvnTextureBuilderSetLevels) { g_texb[A(0)].levels = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetFormat) { g_texb[A(0)].format = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetSamples) { g_texb[A(0)].samples = (uint32_t)A(1); }
NVN(nvnTextureBuilderSetStorage) {   // (builder, pool, offset)
    auto& b = g_texb[A(0)];
    b.pool = A(1);
    b.offset = A(2);
}
NVN(nvnTextureBuilderSetStride) { g_texb[A(0)].stride = (int64_t)A(1); }
NVN(nvnTextureBuilderSetSwizzle) {   // (builder, r, g, b, a)
    auto& b = g_texb[A(0)];
    for (int i = 0; i < 4; i++) b.swizzle[i] = (uint8_t)A(1 + i);
}
NVN(nvnTextureBuilderSetPackagedTextureLayout) {   // (builder, const NVNpackagedTextureLayout*) : 8 octets
    auto& b = g_texb[A(0)];
    if (A(1)) {
        memcpy(b.layout, P<const void>(A(1)), 8);
        b.packaged = true;
    } else {
        memset(b.layout, 0, 8);
        b.packaged = false;
    }
}
NVN(nvnTextureGetFlags) { R(ctx, g_tex[A(0)].b.flags); }
NVN(nvnTextureGetStride) { R(ctx, (uint64_t)g_tex[A(0)].b.stride); }
NVN(nvnTextureGetZCullStorageSize) { R(ctx, 0); }
NVN(nvnTextureBuilderGetWidth) { R(ctx, (uint32_t)g_texb[A(0)].w); }
NVN(nvnTextureBuilderGetHeight) { R(ctx, (uint32_t)g_texb[A(0)].h); }
NVN(nvnTextureBuilderGetDepth) { R(ctx, (uint32_t)g_texb[A(0)].d); }
NVN(nvnTextureBuilderGetLevels) { R(ctx, g_texb[A(0)].levels); }
NVN(nvnTextureBuilderGetFormat) { R(ctx, g_texb[A(0)].format); }
NVN(nvnTextureBuilderGetTarget) { R(ctx, g_texb[A(0)].target); }
NVN(nvnTextureBuilderGetStorageSize) {
    // format inconnu : 8 octets par texel, ×2 si mipmaps (surestimation sans danger)
    TexBuilder b = g_texb[A(0)];
    uint64_t n = (uint64_t)std::max(b.w, 1) * std::max(b.h, 1) * std::max(b.d, 1) * 8;
    if (b.levels > 1) n *= 2;
    if (b.samples > 1) n *= b.samples;
    R(ctx, (n + 0xFFFF) & ~0xFFFFull);
}
NVN(nvnTextureBuilderGetStorageAlignment) { R(ctx, 0x10000); }
NVN(nvnTextureInitialize) {   // (texture, builder)
    TexBuilder b = g_texb[A(1)];
    Tex& t = g_tex.create(A(0));
    t.b = b;
    t.addr = pool_ptr(b.pool, b.offset);
    vkr::probe_tex_init(t.addr);   // diagnostic RECOMP_LEAD_PROBE (délai création -> premier envoi)
    HDBG("nvn", "texture 0x%llx: %dx%dx%d, format %u, target %u", (unsigned long long)A(0), b.w, b.h,
         b.d, b.format, b.target);
    static const bool texlog = getenv("RECOMP_TEX_LOG") != nullptr;
    if (texlog)
        HLOG("tex", "init %llx @%llx %dx%dx%d lvl %u fmt %u target %u flags 0x%x stride %lld swz %u%u%u%u %s %02x%02x%02x%02x%02x%02x%02x%02x",
             (unsigned long long)obj_key(A(0)), (unsigned long long)t.addr, b.w, b.h, b.d, b.levels, b.format, b.target,
             b.flags, (long long)b.stride, b.swizzle[0], b.swizzle[1], b.swizzle[2], b.swizzle[3],
             b.packaged ? "packaged" : "-", b.layout[0], b.layout[1], b.layout[2], b.layout[3], b.layout[4],
             b.layout[5], b.layout[6], b.layout[7]);
    R(ctx, 1);
}
NVN(nvnTextureFinalize) {
    const uint64_t k = obj_key(A(0));
    const bool known = g_tex.find(A(0), nullptr);
    g_tex.erase(A(0));
    if (known && k) gpu_texture_released(k);   // l'image Vulkan perd une référence, dans l'ordre de la file GPU
}
NVN(nvnTextureSetDebugLabel) { (void)ctx; }
NVN(nvnTextureGetWidth) { R(ctx, (uint32_t)g_tex[A(0)].b.w); }
NVN(nvnTextureGetHeight) { R(ctx, (uint32_t)g_tex[A(0)].b.h); }
NVN(nvnTextureGetDepth) { R(ctx, (uint32_t)g_tex[A(0)].b.d); }
NVN(nvnTextureGetFormat) { R(ctx, g_tex[A(0)].b.format); }
NVN(nvnTextureGetTarget) { R(ctx, g_tex[A(0)].b.target); }
NVN(nvnTextureGetLevels) { R(ctx, g_tex[A(0)].b.levels); }
NVN(nvnTextureGetTextureAddress) { R(ctx, g_tex[A(0)].addr); }

// ---------------------------------------------------------------- fenêtres
NVN(nvnWindowBuilderSetDefaults) { g_winb.create(A(0)); }
NVN(nvnWindowBuilderSetDevice) { (void)ctx; }
NVN(nvnWindowBuilderSetNativeWindow) { g_winb[A(0)].native = A(1); }
NVN(nvnWindowBuilderSetTextures) {   // (builder, int n, NVNtexture* const* textures)
    auto& b = g_winb[A(0)];
    b.tex.clear();
    for (int i = 0; i < (int32_t)A(1); i++) b.tex.push_back(P<uint64_t>(A(2))[i]);
}
NVN(nvnWindowBuilderSetPresentInterval) { g_winb[A(0)].interval = (int32_t)A(1); }
NVN(nvnWindowBuilderGetNumTextures) { R(ctx, (uint32_t)g_winb[A(0)].tex.size()); }
NVN(nvnWindowInitialize) {   // (window, builder)
    WinBuilder b = g_winb[A(1)];
    Win& w = g_win.create(A(0));
    w.tex = b.tex;
    w.interval = b.interval;
    w.active = (int32_t)b.tex.size();
    if (!b.tex.empty()) {
        Tex& t = g_tex[b.tex[0]];
        // 2026-12-11 : la fenêtre hôte prend TOUJOURS la taille virtuelle finale (l'ancien chemin
        // étroit ouvait la taille de la texture initiale du moteur, 3840 × 2160, plus grande que
        // l'écran virtuel plafonné). La garde couvre une taille dégénérée (jamais produite : la
        // grille de présentation a un repli, défense quand même).
        int vw = 0, vh = 0;
        wide_display(&vw, &vh);
        gfx_open_window(vw > 1 ? vw : 1280, vh > 1 ? vh : 720);
        HLOG("nvn", "nvnWindowInitialize: %zu textures %dx%d (format %u)", b.tex.size(), t.b.w, t.b.h, t.b.format);
    }
    R(ctx, 1);
}
NVN(nvnWindowFinalize) { g_win.erase(A(0)); }
NVN(nvnWindowSetDebugLabel) { (void)ctx; }
NVN(nvnWindowAcquireTexture) {   // (window, sync, int* index) → NVN_WINDOW_ACQUIRE_TEXTURE_RESULT_SUCCESS
    const bool tr = g_svc_timing.load(std::memory_order_relaxed);
    const uint64_t t0 = tr ? htrace_now_us() : 0;
    if (tr)
        HLOG("hwait", "enter nvnWindowAcquireTexture window %llx sync %llx tid %llu lr %s",
             (unsigned long long)A(0), (unsigned long long)A(1), (unsigned long long)current_thread_id(),
             symbolize(ctx->x[30]).c_str());
    gpu_acquire_wait();             // au plus N présentations en file
    if (A(1)) sync_signal_now(A(1));
    Win& w = g_win[A(0)];
    int n = w.active > 0 ? w.active : 1;
    if (A(2)) *P<int32_t>(A(2)) = w.next;
    w.next = (w.next + 1) % n;
    if (tr)
        HLOG("hwait", "exit nvnWindowAcquireTexture window %llx index %d after %.3f ms tid %llu",
             (unsigned long long)A(0), n ? (w.next - 1 + n) % n : -1,
             (htrace_now_us() - t0) / 1000.0, (unsigned long long)current_thread_id());
    R(ctx, 0);
}
NVN(nvnWindowGetNumTextures) { R(ctx, (uint32_t)g_win[A(0)].tex.size()); }
NVN(nvnWindowGetNumActiveTextures) { R(ctx, (uint32_t)g_win[A(0)].active); }
NVN(nvnWindowSetNumActiveTextures) { g_win[A(0)].active = (int32_t)A(1); }
NVN(nvnWindowGetPresentInterval) { R(ctx, (uint32_t)g_win[A(0)].interval); }
NVN(nvnWindowSetPresentInterval) { g_win[A(0)].interval = (int32_t)A(1); }
NVN(nvnWindowSetCrop) {   // (window, x, y, w, h) : zone de la texture présentée
    Win& w = g_win[A(0)];
    w.crop[0] = (int32_t)A(1), w.crop[1] = (int32_t)A(2), w.crop[2] = (int32_t)A(3), w.crop[3] = (int32_t)A(4);
    HLOG("nvn", "window: crop %d,%d %dx%d", w.crop[0], w.crop[1], w.crop[2], w.crop[3]);
}

}  // namespace

// ---------------------------------------------------------------- état NVN partagé (nvn.h)
std::map<std::string, RecompFn>& nvn_impls() {
    static std::map<std::string, RecompFn> m;
    return m;
}
void nvn_trace(const char* name, CPUState* ctx, bool stub) { nvn_trace_impl(name, ctx, stub); }
namespace nvn {
std::atomic<uint32_t> g_obj_id{1};
Table<PoolBuilder> g_poolb;
Table<Pool> g_pool;
Table<BufBuilder> g_bufb;
Table<Buf> g_buf;
Table<TexBuilder> g_texb;
Table<Tex> g_tex;
Table<WinBuilder> g_winb;
Table<Win> g_win;
std::atomic<uint64_t> g_frame{0};
// Profondeur [0, 1] par défaut : le jeu n'appelle pas nvnDeviceSetDepthMode et sa projection
// (Z inversé infini, z/w dans ]0, 1]) n'a de sens qu'avec cette convention ; [-1, 1] la ramenait à
// [0,5, 1]. Origine : réglée par le jeu (haut-gauche).
bool g_origin_upper_left = false, g_depth_zero_one = true;
uint64_t pool_ptr(uint64_t pool, uint64_t off) {
    Pool& p = g_pool[pool];
    return p.storage ? p.storage + off : 0;
}
}  // namespace nvn

// ================================================================ initialisation
void gfx_init() {
    static const auto stubs = make_stubs(std::make_integer_sequence<int, NSTUB>{});
    for (int i = 0; i < NSTUB; i++) g_stub_addr[i] = register_native("nvn:bouchon libre", stubs[i]);
    for (auto& [n, f] : nvn_impls()) g_nvn_addr[n] = register_native(("nvn:" + n).c_str(), f);
    HLOG("gfx", "NVN: %zu native functions, %d stubs in reserve", nvn_impls().size(), NSTUB);

    struct O { const char* sym; RecompFn fn; };
    const O ov[] = {
        {"_ZN2nn2gs3sdk18BootGraphicsSystemEPvm", gs_boot},
        {"_ZN2nn2gs3sdk30CheckGraphicsSystemInitializedEPKcm", gs_nop},
        {"_ZN2nn6camera10InitializeEv", camera_init},
        {"_ZN2nn6camera8FinalizeEv", camera_ok},
        {"_ZN2nn6camera8ActivateEv", camera_ok},
        {"_ZN2nn6camera10DeactivateEv", camera_ok},
        {"_ZN2nn6camera31GetDeviceConnectionChangedEventEPNS_2os15SystemEventTypeE", camera_conn_event},
        {"_ZN2nn6camera21QueryDeviceConnectionERKNS0_13DeviceRequestE", camera_no_device},
        {"_ZN2nn6camera10OpenCameraEPNS0_12DeviceHandleERKNS0_13DeviceRequestE", camera_no_device},   // gs court-circuité : toujours prêt
        {"_ZN2nn2gs14WaitNativeSyncERKNS0_16NativeSyncHandleE", gs_nop},
        {"_ZN2nn2gs17TryWaitNativeSyncERKNS0_16NativeSyncHandleE", gs_true},
        {"_ZN2nn2gs19TimedWaitNativeSyncERKNS0_16NativeSyncHandleENS_8TimeSpanE", gs_true},
        {"nvnBootstrapLoader", nvn_bootstrap_loader},
        {"_ZN2nn2vi10InitializeEv", vi_ok},
        {"_ZN2nn2vi8FinalizeEv", vi_ok},
        {"_ZN2nn2vi18OpenDefaultDisplayEPPNS0_7DisplayE", vi_open_default_display},
        {"_ZN2nn2vi12CloseDisplayEPNS0_7DisplayE", vi_ok},
        {"_ZN2nn2vi11CreateLayerEPPNS0_5LayerEPNS0_7DisplayE", vi_create_layer},
        {"_ZN2nn2vi12DestroyLayerEPNS0_5LayerE", vi_ok},
        {"_ZN2nn2vi15GetNativeWindowEPPvPNS0_5LayerE", vi_get_native_window},
        {"_ZN2nn2vi12ListDisplaysEPNS0_11DisplayInfoEi", vi_list_displays},
        {"_ZN2nn2vi16ListFrameHistoryEPNS0_9FrameInfoEiPKNS0_5LayerE", vi_frame_history},
        {"_ZN2nn2vi20GetLatestFrameNumberEPmPKNS0_5LayerE", vi_latest_frame},
        {"_ZN2nn2vi21QueryDisplayHdrStatusEPbPNS0_15HdrOutputFormatEPtPKNS0_7DisplayE", vi_hdr_status},
        {"_ZN2nn2vi25QueryDisplayHdrPaperWhiteEPtPKNS0_7DisplayE", vi_paper_white},
        {"_ZN2nn2vi28SetLayerExtendedSwapIntervalEPNS0_5LayerEii", vi_swap_interval},
        {"_ZN2nn2vi30ClearLayerExtendedSwapIntervalEPNS0_5LayerE", vi_ok},
        {"_ZN2nn2vi30QueryDisplayCurrentRefreshRateEPNS0_11RefreshRateEPKNS0_7DisplayE", vi_refresh_rate},
        {"_ZN2nn2vi31QueryDisplayBufferMaxResolutionEPNS0_19BufferMaxResolutionEPKNS0_7DisplayE", vi_max_resolution},
        {"_ZN2nn2vi36SetDisplay120HzRefreshRateCapabilityEPNS0_7DisplayEb", vi_120hz},
        {"_ZN2nn2vi52SetLayerNextHdrExtendedContentLuminanceRangeMetadataEPNS0_5LayerEtt", vi_ok},
        {"_ZN2nn2vi52SetLayerNextHdrStandardContentLuminanceRangeMetadataEPNS0_5LayerEtt", vi_ok},
    };
    int n = 0;
    for (auto& o : ov) n += override_export(o.sym, o.fn);
    HLOG("gfx", "%d gs/vi/nvn functions replaced", n);
}

}  // namespace hos
