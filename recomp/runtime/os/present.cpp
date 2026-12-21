// Présentation hôte provisoire : fenêtre Win32 (GDI) qui affiche la couleur d'effacement de la
// dernière image présentée par le jeu et le compteur d'images. Sert à vérifier que la boucle de
// rendu tourne ; sera remplacée par le moteur de rendu (Vulkan) quand les commandes NVN seront
// traduites. Fermer la fenêtre termine le processus.
#ifdef _WIN32
#include "gfx.h"
#include "menu.h"
#include "settings.h"

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>

namespace hos {
namespace vkr {
void save_caches();   // vk_render.cpp : écrit pipelines.cache
}
namespace {

std::once_flag g_once;
HWND g_hwnd = nullptr;
std::atomic<bool> g_vulkan{false};
std::mutex g_lk;
float g_color[4] = {0, 0, 0, 1};
uint64_t g_frame = 0;
int g_w = 1280, g_h = 720;
std::chrono::steady_clock::time_point g_last;
std::chrono::steady_clock::time_point g_fps_t0;
uint64_t g_fps_f0 = 0;
double g_fps = 0;

// Mise à l'échelle de Windows de l'écran principal (1 = 100 %, 1,5 = 150 %). Le jeu est compatible DPI depuis le
// 2026-11-12 (host_main.cpp, dpi_compatible) : ses tailles sont en pixels réels. RECOMP_DPI=<ppp> (essais : 144 pour
// 150 %) simule une mise à l'échelle pour le choix de resolution = auto et la taille de la fenêtre.
double echelle_ecran() {
    static const double k = [] {
        UINT ppp = GetDpiForSystem();
        if (const char* e = getenv("RECOMP_DPI")) {
            const long v = atol(e);   // borné : atoi("-1") en UINT devenait 4294967295 (échelle absurde)
            if (v >= 48 && v <= 9600) ppp = (UINT)v;
        }
        return ppp >= 48 ? ppp / 96.0 : 1.0;
    }();
    return k;
}

// Plein écran sans bordure (recomp.ini : window_mode) : fenêtre sans cadre couvrant l'écran où elle se
// trouve, pour présenter l'image pixel pour pixel. Une fenêtre à cadre de la taille de l'écran n'a
// qu'une zone utile plus petite (2560×1421 sur un écran 1440p) : l'image y était réduite, donc floue.
std::atomic<bool> g_borderless{false};   // écrit par le fil de la fenêtre, lu aussi par le menu en jeu
constexpr UINT WM_PLEIN_ECRAN = WM_APP + 1;   // menu en jeu (menu.cpp) : wp = 1 plein écran sans bordure, 0 fenêtré
WINDOWPLACEMENT g_wp_windowed{sizeof(WINDOWPLACEMENT)};
void set_borderless(HWND h, bool on) {
    if (on == g_borderless) return;
    if (on) {
        GetWindowPlacement(h, &g_wp_windowed);
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTOPRIMARY), &mi);
        SetWindowLongW(h, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
    } else {
        SetWindowLongW(h, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        SetWindowPlacement(h, &g_wp_windowed);
        SetWindowPos(h, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER);
    }
    g_borderless = on;
    HLOG("gfx", "window: %s", on ? "borderless fullscreen" : "windowed");
}

// Touche enfoncée, donnée au menu en jeu (menu.h) : touche virtuelle, scancode (0xE0xx : touche étendue), répétition
bool touche_menu(WPARAM wp, LPARAM lp) {
    const unsigned sc = (unsigned)((lp >> 16) & 0xFF) | ((lp & (1 << 24)) ? 0xE000u : 0u);
    return menu::touche((unsigned)wp, sc, (lp & (1 << 30)) != 0);
}

LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    intptr_t res = 0;
    if (kbm_wndproc(h, msg, wp, lp, &res)) return res;   // souris du jeu (hle_kbm.cpp, réglage mouse_keyboard)
    switch (msg) {
    case WM_PAINT: {
        if (g_vulkan) {   // la swapchain Vulkan dessine la fenêtre
            ValidateRect(h, nullptr);
            return 0;
        }
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        float c[4];
        uint64_t f;
        double fps;
        {
            std::lock_guard<std::mutex> lk(g_lk);
            memcpy(c, g_color, sizeof c);
            f = g_frame;
            fps = g_fps;
        }
        auto to8 = [](float v) { return (int)(std::min(1.0f, std::max(0.0f, v)) * 255.0f + 0.5f); };
        RECT rc;
        GetClientRect(h, &rc);
        HBRUSH br = CreateSolidBrush(RGB(to8(c[0]), to8(c[1]), to8(c[2])));
        FillRect(dc, &rc, br);
        DeleteObject(br);
        char txt[160];
        snprintf(txt, sizeof txt, "frame %llu  -  %.1f fps  -  NVN rendering not translated (clear color)",
                 (unsigned long long)f, fps);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        TextOutA(dc, 12, 12, txt, (int)strlen(txt));
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_SYSKEYDOWN:   // Alt+Entrée : plein écran sans bordure ↔ fenêtré
        if (wp == VK_RETURN && (lp & (1 << 29))) {
            set_borderless(h, !g_borderless);
            return 0;
        }
        if (touche_menu(wp, lp)) return 0;
        break;
    case WM_KEYDOWN:
        if (wp == VK_F11) {
            set_borderless(h, !g_borderless);
            return 0;
        }
        if (touche_menu(wp, lp)) return 0;   // menu en jeu : F1 ou Inser l'ouvrent ; ouvert, il prend le clavier
        break;
    case WM_MOUSEWHEEL: {   // menu en jeu : la molette fait défiler ses lignes (crans entiers, le reste est gardé)
        static int reste = 0;
        reste += GET_WHEEL_DELTA_WPARAM(wp);
        const int crans = reste / WHEEL_DELTA;
        reste -= crans * WHEEL_DELTA;
        menu::molette(crans);
        return 0;
    }
    case WM_LBUTTONDOWN:
        menu::clic(0);
        break;
    case WM_RBUTTONDOWN:
        menu::clic(1);
        break;
    case WM_PLEIN_ECRAN:
        set_borderless(h, wp != 0);
        return 0;
    case WM_DPICHANGED: {   // fenêtre passée sur un écran à une autre mise à l'échelle (compatible DPI par écran)
        const RECT* r = (const RECT*)lp;
        if (g_borderless) {   // plein écran : couvrir le nouvel écran, pixel pour pixel
            MONITORINFO mi{sizeof mi};
            GetMonitorInfoW(MonitorFromRect(r, MONITOR_DEFAULTTONEAREST), &mi);
            SetWindowPos(h, nullptr, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOZORDER | SWP_NOACTIVATE);
        } else {   // fenêtré : taille apparente gardée (rectangle proposé par Windows)
            SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        HLOG("gfx", "window moved to a screen with %u %% display scaling", (unsigned)(LOWORD(wp) * 100 / 96));
        return 0;
    }
    case WM_CLOSE:
        HLOG("gfx", "window closed: process exiting");
        vkr::save_caches();   // pipelines créés pendant la partie
        fflush(nullptr);
        kbm_release();
        ExitProcess(0);
    }
    return DefWindowProcW(h, msg, wp, lp);
}

void window_thread() {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    // icône du jeu, tirée de la copie du joueur et intégrée à l'exécutable à l'édition de liens (link.py)
    wc.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                   GetSystemMetrics(SM_CYSMICON), 0);
    wc.lpszClassName = L"recomp_main";
    RegisterClassExW(&wc);
    {   // fenêtré : taille apparente d'avant la compatibilité DPI (2/3 de la sortie, en points), passée en pixels réels.
        // À 100 %, rien ne change : trop grande pour l'écran, Windows la réduit à sa création, comme avant (2560×1421 sur
        // un écran 1440p). Sur un écran mis à l'échelle, Windows ne réduisait que sa hauteur (3840×1421 sur un écran
        // 2560×1440 à 150 %, plus large que l'écran) : elle tient maintenant dans la zone de travail, cadre compris,
        // proportions gardées.
        const double e = echelle_ecran();
        if (e != 1.0) {
            g_w = (int)lround(g_w * e);
            g_h = (int)lround(g_h * e);
            RECT zt{}, cadre{0, 0, 0, 0};
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &zt, 0);
            AdjustWindowRectExForDpi(&cadre, WS_OVERLAPPEDWINDOW, FALSE, 0, GetDpiForSystem());
            const int mw = (zt.right - zt.left) - (cadre.right - cadre.left), mh = (zt.bottom - zt.top) - (cadre.bottom - cadre.top);
            if (mw > 0 && mh > 0 && (g_w > mw || g_h > mh)) {
                const double r = std::min((double)mw / g_w, (double)mh / g_h);
                g_w = (int)lround(g_w * r);
                g_h = (int)lround(g_h * r);
            }
        }
        HLOG("gfx", "host window %dx%d (Windows display scaling %.0f %%)", g_w, g_h, e * 100);
    }
    RECT r{0, 0, g_w, g_h};
    AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, GetDpiForSystem());
    g_hwnd = CreateWindowW(L"recomp_main", L"StarFox Remake [recompiled]", WS_OVERLAPPEDWINDOW,
                           CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr,
                           nullptr, inst, nullptr);
    // RECOMP_WINDOW_HIDDEN=1 : la fenêtre existe (Vulkan y présente ses images) mais n'est jamais montrée, ni dans la
    // barre des tâches. Sert au relevé des shaders de la construction (launcher/preparer.py) : voir le jeu s'ouvrir
    // tout seul pendant la première construction déroutait (demande de l'utilisateur, 2026-11-11).
    static const bool cachee = getenv("RECOMP_WINDOW_HIDDEN") != nullptr;
    if (cachee) {
        HLOG("gfx", "window hidden (RECOMP_WINDOW_HIDDEN)");
    } else {
        ShowWindow(g_hwnd, SW_SHOWNOACTIVATE);
        if (settings().borderless) set_borderless(g_hwnd, true);
        kbm_window_created(g_hwnd);
    }
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

}  // namespace

void gfx_open_window(int width, int height) {
    std::call_once(g_once, [&] {
        // fenêtre à l'échelle 2/3 pour une sortie 1080p
        g_w = width >= 1920 ? width * 2 / 3 : width;
        g_h = width >= 1920 ? height * 2 / 3 : height;
        g_last = g_fps_t0 = std::chrono::steady_clock::now();
        std::thread(window_thread).detach();   // taille en pixels réels : window_thread
    });
}

void* gfx_window_handle() { return g_hwnd; }

void gfx_status(const char* text) {
    char title[160];
    snprintf(title, sizeof title, "StarFox Remake [recompiled]  -  %s", text);
    if (g_hwnd) SetWindowTextA(g_hwnd, title);
}

void gfx_screen_size(int* w, int* h) {
    // en points (pixels réels ÷ mise à l'échelle de Windows) : resolution = auto garde le choix d'avant la compatibilité
    // DPI, par exemple 1080p pour un écran 4K à 200 %, plutôt qu'un rendu plus lourd après une mise à jour
    const double k = echelle_ecran();
    *w = (int)lround(GetSystemMetrics(SM_CXSCREEN) / k);
    *h = (int)lround(GetSystemMetrics(SM_CYSCREEN) / k);
}
void gfx_screen_pixels(int* w, int* h) {
    // pixels réels (compatible DPI, host_main.cpp) : grille de présentation du plafond de résolution
    *w = GetSystemMetrics(SM_CXSCREEN);
    *h = GetSystemMetrics(SM_CYSCREEN);
}
float gfx_screen_density() {
    // densité de la grille : l'échelle de Windows (RECOMP_DPI l'outrepasse pour les essais). À 100 %
    // elle vaut 1 (l'auto+auto exact s'applique) ; à 150/200 % l'auto+auto reste conservateur, comme
    // le veut DEV-NOTES 2026-11-12 (les tailles du jeu sont déjà en pixels réels : la grille, elle,
    // ne change pas).
    return (float)echelle_ecran();
}

void gfx_count_frame(uint64_t frame) {
    using namespace std::chrono;
    g_vulkan = true;
    auto now = steady_clock::now();
    std::lock_guard<std::mutex> lk(g_lk);
    g_frame = frame;
    double dt = duration<double>(now - g_fps_t0).count();
    if (dt >= 1.0) {
        g_fps = (frame - g_fps_f0) / dt;
        g_fps_t0 = now;
        g_fps_f0 = frame;
        static int n = 0;
        if (++n % 10 == 0) HLOG("gfx", "%.1f fps (frame %llu, Vulkan)", g_fps, (unsigned long long)frame);
        char title[96];
        snprintf(title, sizeof title, "StarFox Remake [recompiled]  -  %.0f fps", g_fps);
        if (g_hwnd) SetWindowTextA(g_hwnd, title);
    }
}

bool gfx_window_focused() {
    HWND f = GetForegroundWindow();
    return g_hwnd && f == g_hwnd;
}

// ---------------------------------------------------------------- services pour le menu en jeu (menu.h)
namespace menu {
namespace hote {

std::string nom_touche(unsigned scancode) {
    // nom de la touche sur le clavier du joueur, dans la langue de Windows (« A », « Espace », « Flèche haut »)
    wchar_t w[64] = {};
    const LONG lp = (LONG)((scancode & 0xFF) << 16) | ((scancode & 0xFF00) == 0xE000 ? (1 << 24) : 0);
    const int n = GetKeyNameTextW(lp, w, 63);
    char u[200] = {};
    if (n > 0 && WideCharToMultiByte(CP_UTF8, 0, w, n, u, sizeof u - 1, nullptr, nullptr) > 0) return u;
    snprintf(u, sizeof u, "0x%X", scancode);
    return u;
}
bool plein_ecran() { return g_borderless; }
void plein_ecran(bool oui) {   // la fenêtre est changée par son propre fil
    if (g_hwnd) PostMessageW(g_hwnd, WM_PLEIN_ECRAN, oui ? 1 : 0, 0);
}
void quitter() {   // comme la croix de la fenêtre (WM_CLOSE : caches écrits, puis fin du processus)
    if (g_hwnd) PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
}
bool souris(float* x, float* y) {
    POINT p;
    RECT rc;
    if (!g_hwnd || !gfx_window_focused() || !GetCursorPos(&p) || !ScreenToClient(g_hwnd, &p) || !GetClientRect(g_hwnd, &rc)) return false;
    if (p.x < 0 || p.y < 0 || p.x >= rc.right || p.y >= rc.bottom) return false;
    *x = (float)p.x, *y = (float)p.y;
    return true;
}
double images_par_seconde() {
    std::lock_guard<std::mutex> lk(g_lk);
    return g_fps;
}

}  // namespace hote
}  // namespace menu

void gfx_present(const float rgba[4], uint64_t frame) {
    using namespace std::chrono;
    auto now = steady_clock::now();
    {
        std::lock_guard<std::mutex> lk(g_lk);
        memcpy(g_color, rgba, sizeof g_color);
        g_frame = frame;
        double dt = duration<double>(now - g_fps_t0).count();
        if (dt >= 1.0) {
            g_fps = (frame - g_fps_f0) / dt;
            g_fps_t0 = now;
            g_fps_f0 = frame;
            static int n = 0;
            if (++n % 10 == 0) HLOG("gfx", "%.1f fps (frame %llu)", g_fps, (unsigned long long)frame);
        }
    }
    if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
    // synchro verticale simulée : au plus 60 images par seconde, attente au minuteur haute
    // résolution (précis à ~0,5 ms quelle que soit la résolution du minuteur système)
    static const bool novsync = getenv("RECOMP_NOVSYNC") != nullptr;   // diagnostic
    auto next = g_last + microseconds(16667);
    if (now < next && !novsync) {
        thread_local HANDLE tm = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                        TIMER_ALL_ACCESS);
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)(duration_cast<nanoseconds>(next - now).count() / 100);
        if (tm && SetWaitableTimer(tm, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(tm, INFINITE);
        else std::this_thread::sleep_until(next);
    }
    // pas de rattrapage en rafale après un retard : la cadence repart de maintenant
    g_last = std::max(next, now);
}

// Souris USB émulée (gfx.h, svc_hid.cpp) : pas encore alimentée sous Windows — la souris du jeu y est
// déjà prise en charge par Raw Input (hle_kbm.cpp) ; les menus de débogage restent à brancher ici.
HostMouse host_poll_mouse() { return {}; }

}  // namespace hos
#else  // !_WIN32
// ---------------------------------------------------------------- Linux : fenêtre SDL3
// La vidéo de SDL est initialisée et ses événements traités sur le fil principal du processus (gfx_boucle_principale,
// appelée par run_main_thread pendant que le jeu tourne sur son propre fil) : c'est ce que SDL demande sous X11 et
// Wayland. Les autres fils lui passent leurs demandes (ouverture de la fenêtre, titre, plein écran) par un événement
// utilisateur. La surface Vulkan est créée par SDL (gfx_vk_surface), sur le fil du rendu.
#include "gfx.h"
#include "menu.h"
#include "scancodes.h"
#include "settings.h"
#include "plat_linux.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#ifdef __APPLE__
#include <dlfcn.h>   // dladdr : post-load dispatch-owner readback (P1-T3 seam)
#endif

// Icône du jeu (JPEG tiré de la copie du joueur par preparer.py) : décodée par stb_image (domaine public / MIT,
// third_party/stb_image.h, v2.32), JPEG seulement.
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_JPEG
#define STBI_NO_LINEAR
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#include "stb_image.h"
#pragma GCC diagnostic pop

namespace hos {
namespace vkr {
void save_caches();   // vk_render.cpp : écrit pipelines.cache
}
namespace {

SDL_Surface* g_icone_jeu = nullptr;   // icône du jeu (fenêtre), nullptr sans elle

// Icône du jeu : build/full/icone_jeu.jpg, à côté de recomp_main (preparer.py, tirée de votre copie du jeu ; elle
// reste sur ce PC). C'est l'icône de recomp_main.exe sous Windows. nullptr si elle manque ou ne se décode pas.
SDL_Surface* icone_jeu() {
    int w = 0, h = 0, n = 0;
    unsigned char* px = nullptr;
    // RECOMP_DATA_DIR d'abord (paquet .app : SDL_GetBasePath vaut Contents/Resources, vide), puis le dossier hôte.
    if (const char* e = getenv("RECOMP_DATA_DIR"); e && *e) {
        std::string d = e;
        if (d.back() != '/' && d.back() != '\\') d += '/';
        px = stbi_load((d + "icone_jeu.jpg").c_str(), &w, &h, &n, 4);
    }
    if (!px) {
        const char* base = SDL_GetBasePath();
        if (base) px = stbi_load((std::string(base) + "icone_jeu.jpg").c_str(), &w, &h, &n, 4);
    }
    if (!px) return nullptr;
    SDL_Surface* s = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32);
    if (s)
        for (int y = 0; y < h; y++)
            memcpy((uint8_t*)s->pixels + (size_t)y * s->pitch, px + (size_t)y * w * 4, (size_t)w * 4);
    stbi_image_free(px);
    return s;
}

bool lire_fichier(const std::string& p, std::string& out) {
    FILE* f = fopen(p.c_str(), "rb");
    if (!f) return false;
    char b[65536];
    size_t n;
    out.clear();
    while ((n = fread(b, 1, sizeof b, f)) > 0) out.append(b, n);
    fclose(f);
    return true;
}
bool ecrire_si_change(const std::string& p, const std::string& contenu) {   // vrai si le fichier a changé
    std::string actuel;
    if (lire_fichier(p, actuel) && actuel == contenu) return false;
    const std::string tmp = p + ".new";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return false;
    const bool ok = fwrite(contenu.data(), 1, contenu.size(), f) == contenu.size();
    if (fclose(f) != 0 || !ok || rename(tmp.c_str(), p.c_str()) != 0) {
        remove(tmp.c_str());
        return false;
    }
    return true;
}
void creer_dossiers(const std::string& d) {   // mkdir -p
    for (size_t i = 1; i <= d.size(); i++)
        if (i == d.size() || d[i] == '/') mkdir(d.substr(0, i).c_str(), 0755);
}

// Entrée de bureau du jeu (AppImage seulement, comme celle du launcher posée par AppRun) : GNOME (Wayland) ne prend
// l'icône d'une fenêtre que dans le .desktop au nom de son identifiant ; sans lui, un engrenage dans le dock. Entrée
// cachée du menu (NoDisplay : le menu lance le launcher), refaite si l'icône ou la place de l'AppImage ont changé,
// retirée par DÉSINSTALLER (desinstaller_linux.py). Jamais bloquante.
void integrer_bureau(SDL_Surface* icone) {
    const char* appimage = getenv("APPIMAGE");
    if (!appimage || !*appimage) return;
    const char* xdg = getenv("XDG_DATA_HOME");
    const char* home = getenv("HOME");
    std::string donnees;
    if (xdg && *xdg) donnees = xdg;
    else if (home && *home) donnees = std::string(home) + "/.local/share";
    else return;
    const std::string theme = donnees + "/icons/hicolor", apps = donnees + "/applications";
    const std::string png = theme + "/256x256/apps/spaceanimalsrecomp-game.png";
    creer_dossiers(theme + "/256x256/apps");
    creer_dossiers(apps);
    // icône : PNG 256 × 256 (taille du dossier hicolor)
    SDL_Surface* s = icone->w == 256 && icone->h == 256 ? icone : SDL_ScaleSurface(icone, 256, 256, SDL_SCALEMODE_LINEAR);
    if (s) {
        const std::string tmp = png + ".tmp";
        std::string donnees_png;
        if (SDL_SavePNG(s, tmp.c_str()) && lire_fichier(tmp, donnees_png) && ecrire_si_change(png, donnees_png)) {
            // cache d'icônes plus ancien que l'icône : rendu périmé (GTK ne s'y fie que s'il est plus récent que le
            // dossier hicolor, que l'ajout d'une icône dans un sous-dossier ne date pas ; voir AppRun)
            struct stat c{};
            if (stat((theme + "/icon-theme.cache").c_str(), &c) == 0) utimensat(AT_FDCWD, theme.c_str(), nullptr, 0);
        }
        remove(tmp.c_str());
        if (s != icone) SDL_DestroySurface(s);
    }
    // Exec : chemin entre guillemets, échappé selon la spécification Desktop Entry (comme AppRun)
    std::string exec;
    for (const char* c = appimage; *c; c++) {
        if (*c == '\\') exec += "\\\\\\\\";
        else if (*c == '"' || *c == '`' || *c == '$') exec += "\\\\", exec += *c;
        else if (*c == '%') exec += "%%";
        else exec += *c;
    }
    ecrire_si_change(apps + "/spaceanimalsrecomp-game.desktop",
                     "[Desktop Entry]\n"
                     "Type=Application\n"
                     "Name=StarFox Remake [recompiled]\n"
                     "Comment=Native port of Star Fox (Switch 2), built on your PC from your own copy\n"
                     "Exec=\"" + exec + "\"\n"
                     "Icon=spaceanimalsrecomp-game\n"
                     "StartupWMClass=spaceanimalsrecomp-game\n"
                     "Categories=Game;\n"
                     "NoDisplay=true\n"
                     "Terminal=false\n");
}

std::mutex g_lk;
std::condition_variable g_cv;
bool g_video = false, g_video_echec = false;   // SDL_INIT_VIDEO fait (ou refusé)
std::atomic<SDL_Window*> g_win{nullptr};
std::atomic<bool> g_vulkan{false}, g_focus{false};
bool g_demande = false;   // ouverture de la fenêtre demandée
std::string g_titre;      // titre à poser (fil principal)
bool g_titre_neuf = false;
uint32_t g_ev_reveil = 0;   // événement utilisateur : une demande attend le fil principal
float g_color[4] = {0, 0, 0, 1};
uint64_t g_frame = 0;
int g_w = 1280, g_h = 720;
std::chrono::steady_clock::time_point g_last, g_fps_t0;
uint64_t g_fps_f0 = 0;
double g_fps = 0;
std::atomic<bool> g_borderless{false};   // écrit par le fil principal, lu aussi par le menu en jeu
// menu en jeu (menu.h) : ses demandes au fil principal, et ce que ce fil sait de la souris et du clavier
std::atomic<int> g_plein_ecran_demande{-1};   // 1 plein écran sans bordure, 0 fenêtré, -1 rien
std::atomic<bool> g_souris_dedans{false};
std::atomic<float> g_souris_x{0}, g_souris_y{0};   // curseur dans la fenêtre, en pixels
std::atomic<uint32_t> g_souris_boutons{0};   // bit 0 gauche, 1 droit, 2 milieu (souris USB émulée, svc_hid.cpp)
std::atomic<float> g_souris_molette{0};      // crans accumulés pour elle, consommés par host_poll_mouse
std::mutex g_noms_lk;
std::vector<std::pair<unsigned, std::string>> g_noms_touches;   // scancode PC → nom sur le clavier du joueur

// Écran principal, mesuré UNE FOIS par le fil principal juste après l'initialisation vidéo (SDL : les appels
// d'affichage ne sont pas sûrs hors de ce fil ; hle_gfx.cpp les lit depuis le fil invité). Points (réglage auto
// conservateur, cf. DEV-NOTES 2026-11-12), pixels réels (grille de présentation : plafond de résolution) et
// densité (> 1 : Retina ou mode mis à l'échelle, l'auto+auto exact n'y s'applique pas).
int g_ecran_px_w = 0, g_ecran_px_h = 0, g_ecran_pt_w = 0, g_ecran_pt_h = 0;
float g_ecran_densite = 1.0f;
void mesurer_ecran() {
    // tout est calculé en variables locales, publié UNE FOIS à la fin : un lecteur réveillé par g_cv
    // (l'ordre d'appel garantit que personne n'est réveillé avant la fin de cette fonction) ne peut pas
    // voir un état à moitié écrit.
    int px_w = 1920, px_h = 1080, pt_w = 1920, pt_h = 1080;
    float densite = 4.0f;   // inconnue par défaut : l'auto+auto exact ne s'applique pas tant qu'on n'a pas mesuré
    bool mesure_fiable = true;
    const char* cause = "";   // pourquoi le conservateur : la ligne finale dit la vérité, pas un repli fantôme
    const SDL_DisplayID d = SDL_GetPrimaryDisplay();
    const SDL_DisplayMode* m = d ? SDL_GetDesktopDisplayMode(d) : nullptr;
    if (!m || m->w <= 0 || m->h <= 0) {
        mesure_fiable = false;   // repli 1920x1080, densité inconnue : l'auto+auto reste au choix de table
        cause = " (measure failed: fallback 1920x1080, conservative auto)";
    } else {
        // densité de la grille : pixel_density du mode (X11 la laisse à 1 et met la mise à l'échelle dans
        // le content scale ; Windows la met dans echelle_ecran : la branche _WIN32 ci-dessus) ; le maximum
        // des deux ferme les deux trous. Une lecture cassée (<= 0.5) n'autorise pas l'auto+auto exact :
        // la grille vaut le mode brut, la densité est traitée comme inconnue.
        const bool dens_ok = m->pixel_density > 0.5f;
        const float dens = dens_ok ? m->pixel_density : 1.0f;
        px_w = (int)lround((double)m->w * dens);
        px_h = (int)lround((double)m->h * dens);
        float k = SDL_GetDisplayContentScale(d);
        if (!(k >= 0.5f)) k = 1.0f;
        if (const char* e = getenv("RECOMP_DPI")) {
            const float dpi = (float)atoi(e) / 96.0f;
            if (dpi >= 0.5f) k = dpi;   // RECOMP_DPI = 0 ou absurde : garde l'échelle réelle (pas de division par zéro)
        }
        pt_w = (int)lround((double)px_w / k);
        pt_h = (int)lround((double)px_h / k);
        // la densité fait la porte de l'auto+auto exact (hle_gfx.cpp) : RECOMP_DPI simulé ou écran X11 mis
        // à l'échelle comptent comme un écran Retina, l'essai de DEV-NOTES (RECOMP_DPI=144 -> 720p) tient.
        densite = dens_ok ? std::max(dens, k) : 4.0f;
        if (!dens_ok) {
            mesure_fiable = false;
            cause = " (density unreadable: conservative auto, raw-mode grid)";
        }
    }
    g_ecran_px_w = px_w, g_ecran_px_h = px_h, g_ecran_pt_w = pt_w, g_ecran_pt_h = pt_h, g_ecran_densite = densite;
    HLOG("gfx", "primary display: %dx%d px (%.1fx density), %dx%d points%s", px_w, px_h, (double)densite, pt_w, pt_h,
         cause);
}

void reveiller() {
    if (!g_ev_reveil) return;
    SDL_Event e{};
    e.type = g_ev_reveil;
    SDL_PushEvent(&e);
}

// Noms des touches sur le clavier du joueur (« A », « Space », « Up ») : demandés à SDL par le fil principal (ses
// fonctions de clavier ne sont pas faites pour un autre fil), à l'ouverture de la fenêtre et quand la disposition change
void noms_touches() {
    std::vector<std::pair<unsigned, std::string>> v;
    for (const scancodes::Paire& p : scancodes::TABLE) {
        const char* n = SDL_GetKeyName(SDL_GetKeyFromScancode((SDL_Scancode)p.sdl, SDL_KMOD_NONE, false));
        if (n && *n) v.push_back({p.pc, n});
    }
    std::lock_guard<std::mutex> lk(g_noms_lk);
    g_noms_touches.swap(v);
}

// Touche enfoncée, donnée au menu en jeu (menu.h) comme sous Windows : la touche virtuelle de Windows de celles que le
// menu lit (menu.cpp, TV_*) et le scancode PC de la touche (scancodes.h, celui de recomp.ini)
bool touche_menu(const SDL_KeyboardEvent& k) {
    unsigned tv = 0;
    switch (k.scancode) {
    case SDL_SCANCODE_BACKSPACE: tv = 0x08; break;
    case SDL_SCANCODE_TAB: tv = 0x09; break;
    case SDL_SCANCODE_RETURN:
    case SDL_SCANCODE_KP_ENTER: tv = 0x0D; break;
    case SDL_SCANCODE_ESCAPE: tv = 0x1B; break;
    case SDL_SCANCODE_SPACE: tv = 0x20; break;
    case SDL_SCANCODE_PAGEUP: tv = 0x21; break;
    case SDL_SCANCODE_PAGEDOWN: tv = 0x22; break;
    case SDL_SCANCODE_LEFT: tv = 0x25; break;
    case SDL_SCANCODE_UP: tv = 0x26; break;
    case SDL_SCANCODE_RIGHT: tv = 0x27; break;
    case SDL_SCANCODE_DOWN: tv = 0x28; break;
    case SDL_SCANCODE_INSERT: tv = 0x2D; break;
    case SDL_SCANCODE_DELETE: tv = 0x2E; break;
    case SDL_SCANCODE_F1: tv = 0x70; break;
    default:   // lettres : celle que la touche écrit sur le clavier du joueur, comme les touches virtuelles de Windows
        if (k.key >= SDLK_A && k.key <= SDLK_Z) tv = 0x41 + (unsigned)(k.key - SDLK_A);
        break;
    }
    return menu::touche(tv, scancodes::depuis_sdl((int)k.scancode), k.repeat);
}

void set_borderless(SDL_Window* w, bool on) {
    if (on == g_borderless) return;
    SDL_SetWindowFullscreenMode(w, nullptr);   // plein écran « bureau » : sans changement de mode de l'écran
    SDL_SetWindowFullscreen(w, on);
    g_borderless = on;
    HLOG("gfx", "window: %s", on ? "borderless fullscreen" : "windowed");
}

void creer_fenetre() {   // fil principal
    static const bool cachee = getenv("RECOMP_WINDOW_HIDDEN") != nullptr;
    SDL_WindowFlags f = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (cachee) f |= SDL_WINDOW_HIDDEN;
    // fenêtré : la fenêtre tient dans la zone utilisable de l'écran, barre de titre comprise, proportions gardées
    // (comme sous Windows, window_thread). Pour une sortie 3840×2160 elle mesurait 2560×1440, plus que l'écran 1080p :
    // GNOME la ramenait à la taille de l'écran (on aurait dit du plein écran), et sous Wayland l'image disparaissait.
    // Tailles en points (l'échelle de l'écran est appliquée par SDL : SDL_WINDOW_HIGH_PIXEL_DENSITY).
    {
        SDL_Rect zt{};
        if (SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &zt) && zt.w > 0 && zt.h > 0) {
            const int cadre_h = 48, marge = 16;   // barre de titre du bureau (libdecor, GNOME) et bords
            const int mw = zt.w - marge, mh = zt.h - cadre_h - marge;
            if (mw > 0 && mh > 0 && (g_w > mw || g_h > mh)) {
                const double r = std::min((double)mw / g_w, (double)mh / g_h);
                g_w = (int)lround(g_w * r);
                g_h = (int)lround(g_h * r);
            }
        }
    }
    SDL_Window* w = SDL_CreateWindow("StarFox Remake [recompiled]", g_w, g_h, f);
    if (!w) {
        HLOG("gfx", "SDL_CreateWindow failed: %s", SDL_GetError());
        return;
    }
    HLOG("gfx", "host window %dx%d (SDL %s video driver)", g_w, g_h, SDL_GetCurrentVideoDriver());
    if (cachee) HLOG("gfx", "window hidden (RECOMP_WINDOW_HIDDEN)");
    else if (settings().borderless) set_borderless(w, true);
    // icône de la fenêtre : celle du jeu (icone_jeu, comme recomp_main.exe sous Windows), à défaut lanceur.png de
    // l'installation (recomp_main est dans <installation>/recomp/build/full). X11 et KDE la montrent ; GNOME prend
    // celle du .desktop au nom de l'identifiant de la fenêtre (integrer_bureau, ou spaceanimalsrecomp d'AppRun)
    if (g_icone_jeu) {
        SDL_SetWindowIcon(w, g_icone_jeu);
    } else if (const char* base = SDL_GetBasePath()) {
        if (SDL_Surface* icone = SDL_LoadPNG((std::string(base) + "../../../lanceur.png").c_str())) {
            SDL_SetWindowIcon(w, icone);
            SDL_DestroySurface(icone);
        }
    }
    g_focus = (SDL_GetWindowFlags(w) & SDL_WINDOW_INPUT_FOCUS) != 0;
    noms_touches();
    g_win = w;
}

}  // namespace

#ifdef __APPLE__
// P1-T3 seam (design v3 A): select the Vulkan dispatch library BEFORE any SDL Vulkan use. Explicit arms
// hand SDL the pinned absolute dylib path; auto keeps the legacy nullptr search. The post-load dladdr
// readback of SDL's vkGetInstanceProcAddr proves which image owns dispatch: if Vulkan was already loaded
// (SDL ignores the path argument in that case) or the load resolved elsewhere, the owner differs from the
// pin and an explicit arm fails the launch — the first-load invariant is verified, never assumed.
bool vulkan_load_selection() {
    const char* sel = nullptr;
    const int arm = gfx_vulkan_driver_arm(&sel);
    if (arm < 0) {
        HLOG("gfx", "RECOMP_VULKAN_DRIVER: unknown mode — refusing Vulkan load (explicit arms never fall back)");
        return false;
    }
    if (arm && (!sel || !*sel)) {
        HLOG("gfx", "RECOMP_VULKAN_DRIVER=%s without its absolute dylib pin (RECOMP_MOLTENVK_PATH / "
                    "RECOMP_VULKAN_LOADER_PATH) — refusing Vulkan load", gfx_vulkan_driver_arm_name(arm));
        return false;
    }
    if (!SDL_Vulkan_LoadLibrary(arm ? sel : nullptr)) return false;
    void (*gipa)() = SDL_Vulkan_GetVkGetInstanceProcAddr();
    Dl_info info{};
    const char* owner = (gipa && dladdr((void*)gipa, &info)) ? info.dli_fname : nullptr;
    HLOG("gfx", "vulkan dispatch: %s (driver arm %s%s)", owner ? owner : "(unresolved)",
         gfx_vulkan_driver_arm_name(arm), arm ? "" : ", legacy search");
    if (arm) {
        char want[4096], got[4096];
        const char* rw = realpath(sel, want);
        const char* rg = owner ? realpath(owner, got) : nullptr;
        if (!rw || !rg || strcmp(rw, rg)) {
            HLOG("gfx", "vulkan dispatch owner '%s' does not match the selected '%s' — first-load invariant "
                        "violated, aborting", rg ? rg : "(unresolvable)", rw ? rw : sel);
            return false;
        }
    }
    return true;
}
#else
bool vulkan_load_selection() { return SDL_Vulkan_LoadLibrary(nullptr); }
#endif

// Fil principal : vidéo de SDL et boucle d'événements jusqu'à la fin du jeu (fini(arg) vrai)
void gfx_boucle_principale(bool (*fini)(void*), void* arg) {
    SDL_SetHint(SDL_HINT_APP_NAME, "StarFox Remake [recompiled]");
    // Le jeu a son icône et son identifiant (spaceanimalsrecomp-game), le launcher les siens (spaceanimalsrecomp) :
    // le dock montre l'icône de l'application active, comme la barre des tâches de Windows. Sans icône du jeu,
    // l'identifiant du launcher (son entrée de menu existe, pas d'engrenage dans le dock).
    g_icone_jeu = icone_jeu();
    if (g_icone_jeu) integrer_bureau(g_icone_jeu);
    SDL_SetHint(SDL_HINT_APP_ID, g_icone_jeu ? "spaceanimalsrecomp-game" : "spaceanimalsrecomp");
    SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "0");
    const bool ok = SDL_InitSubSystem(SDL_INIT_VIDEO) && vulkan_load_selection();
    // l'écran est mesuré AVANT de réveiller les lecteurs (g_video/g_cv) : le verrou pris juste après
    // publie l'écriture des globales, et personne ne peut lire un état à moitié mesuré. Mesurer après
    // le réveil laissait un lecteur franchir g_cv.wait et cacher pour toujours le repli 1920x1080.
    if (ok) mesurer_ecran();   // fil principal, dès la vidéo prête : les getters ne touchent plus SDL
    {
        std::lock_guard<std::mutex> lk(g_lk);
        g_video = ok;
        g_video_echec = !ok;
        if (ok) g_ev_reveil = SDL_RegisterEvents(1);
    }
    g_cv.notify_all();
    if (!ok) {
        HLOG("gfx", "SDL video unavailable (%s): no window", SDL_GetError());
        while (!fini(arg)) Sleep(50);
        return;
    }
    while (!fini(arg)) {
        {
            std::unique_lock<std::mutex> lk(g_lk);
            if (g_demande && !g_win.load()) {
                g_demande = false;
                lk.unlock();
                creer_fenetre();
                g_cv.notify_all();
                lk.lock();
            }
            if (g_titre_neuf && g_win.load()) {
                g_titre_neuf = false;
                SDL_SetWindowTitle(g_win.load(), g_titre.c_str());
            }
        }
        if (const int pe = g_plein_ecran_demande.exchange(-1); pe >= 0 && g_win.load())   // menu en jeu
            set_borderless(g_win.load(), pe == 1);
        SDL_Event e;
        if (!SDL_WaitEventTimeout(&e, 50)) continue;
        do {
            SDL_Window* w = g_win.load();
            switch (e.type) {
            case SDL_EVENT_QUIT:
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                HLOG("gfx", "window closed: process exiting");
                vkr::save_caches();   // pipelines créés pendant la partie
                fflush(nullptr);
                _exit(0);
            case SDL_EVENT_WINDOW_FOCUS_GAINED: g_focus = true; break;
            case SDL_EVENT_WINDOW_FOCUS_LOST: g_focus = false; break;
            case SDL_EVENT_KEY_DOWN:   // Alt+Entrée, F11 : plein écran sans bordure ↔ fenêtré
                if (e.key.scancode == SDL_SCANCODE_F11 ||
                    ((e.key.scancode == SDL_SCANCODE_RETURN || e.key.scancode == SDL_SCANCODE_KP_ENTER) &&
                     (e.key.mod & SDL_KMOD_ALT))) {
                    if (w && !e.key.repeat) set_borderless(w, !g_borderless);
                    break;
                }
                touche_menu(e.key);   // menu en jeu : F1 ou Inser l'ouvrent ; ouvert, il prend le clavier
                break;
            case SDL_EVENT_KEYMAP_CHANGED: noms_touches(); break;
            case SDL_EVENT_MOUSE_WHEEL: {   // menu en jeu : la molette fait défiler ses lignes (crans entiers)
                static float reste = 0;
                reste += e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -e.wheel.y : e.wheel.y;
                g_souris_molette.store(g_souris_molette.load() + (e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -e.wheel.y : e.wheel.y));
                const int crans = (int)reste;
                reste -= (float)crans;
                menu::molette(crans);
                break;
            }
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_UP: {
                // l'état et la position (souris USB émulée) viennent aussi des clics : un clic synthétique
                // sans mouvement préalable doit tout de même porter sa position
                const float d = w ? SDL_GetWindowPixelDensity(w) : 1.0f;
                g_souris_x = e.button.x * (d > 0 ? d : 1.0f);
                g_souris_y = e.button.y * (d > 0 ? d : 1.0f);
                g_souris_dedans = true;
                uint32_t bit = 0;
                if (e.button.button == SDL_BUTTON_LEFT) bit = 1u;
                else if (e.button.button == SDL_BUTTON_RIGHT) bit = 2u;
                else if (e.button.button == SDL_BUTTON_MIDDLE) bit = 4u;
                if (bit) {
                    const uint32_t v = g_souris_boutons.load();
                    g_souris_boutons.store(e.type == SDL_EVENT_MOUSE_BUTTON_DOWN ? v | bit : v & ~bit);
                }
                HLOG("gfx", "sdl mouse button event type=0x%x button=%d at (%.0f,%.0f)",
                     e.type, e.button.button, e.button.x, e.button.y);
                if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
                    if (e.button.button == SDL_BUTTON_LEFT) menu::clic(0);
                    else if (e.button.button == SDL_BUTTON_RIGHT) menu::clic(1);
                }
                break;
            }
            case SDL_EVENT_MOUSE_MOTION: {   // en points : passés en pixels de la fenêtre, ceux du menu
                const float d = w ? SDL_GetWindowPixelDensity(w) : 1.0f;
                g_souris_x = e.motion.x * (d > 0 ? d : 1.0f);
                g_souris_y = e.motion.y * (d > 0 ? d : 1.0f);
                g_souris_dedans = true;
                {   // diagnostic souris (RECOMP-2461) : les premiers événements, puis un sur 300
                    static int n = 0;
                    if (n < 3 || ++n % 300 == 0) HLOG("gfx", "sdl mouse motion event (%.0f,%.0f) n=%d", e.motion.x, e.motion.y, n);
                }
                break;
            }
            case SDL_EVENT_WINDOW_MOUSE_ENTER: g_souris_dedans = true; HLOG("gfx", "sdl mouse enter"); break;
            case SDL_EVENT_WINDOW_MOUSE_LEAVE: g_souris_dedans = false; HLOG("gfx", "sdl mouse leave"); break;
            default: break;
            }
        } while (SDL_PollEvent(&e));
    }
}

void gfx_open_window(int width, int height) {
    std::unique_lock<std::mutex> lk(g_lk);
    if (g_demande || g_win.load()) return;
    // fenêtre à l'échelle 2/3 pour une sortie 1080p
    g_w = width >= 1920 ? width * 2 / 3 : width;
    g_h = width >= 1920 ? height * 2 / 3 : height;
    g_last = g_fps_t0 = std::chrono::steady_clock::now();
    g_cv.wait(lk, [] { return g_video || g_video_echec; });
    if (!g_video) return;
    g_demande = true;
    lk.unlock();
    reveiller();
}

void* gfx_window_handle() { return g_win.load(); }

#ifdef __APPLE__
void (*gfx_vk_get_proc())() {
    std::unique_lock<std::mutex> lk(g_lk);
    g_cv.wait(lk, [] { return g_video || g_video_echec; });
    return g_video ? SDL_Vulkan_GetVkGetInstanceProcAddr() : nullptr;
}
#endif

bool gfx_vk_extensions(std::vector<const char*>& ext) {
    Uint32 n = 0;
    const char* const* e = SDL_Vulkan_GetInstanceExtensions(&n);
    if (!e) return false;
    for (Uint32 i = 0; i < n; i++) ext.push_back(e[i]);
    return n > 0;
}

bool gfx_vk_surface(void* instance, void*, uint64_t* surface) {
#ifdef __APPLE__
    struct SurfaceRequest {
        VkInstance instance;
        VkSurfaceKHR surface{};
        bool ok = false;
    } request{(VkInstance)instance};
    // The Cocoa window's Metal layer belongs to the SDL event thread.
    if (!SDL_RunOnMainThread([](void* data) {
            auto& r = *static_cast<SurfaceRequest*>(data);
            if (SDL_Window* window = g_win.load()) {
                r.ok = SDL_Vulkan_CreateSurface(window, r.instance, nullptr, &r.surface);
                if (!r.ok) HLOG("gfx", "SDL Vulkan surface: %s", SDL_GetError());
            }
        }, &request, true) || !request.ok) return false;
    *surface = (uint64_t)request.surface;
#else
    VkSurfaceKHR s = 0;
    if (!g_win.load() || !SDL_Vulkan_CreateSurface(g_win.load(), (VkInstance)instance, nullptr, &s)) return false;
    *surface = (uint64_t)s;
#endif
    return true;
}

void gfx_window_pixels(int* w, int* h) {
    *w = *h = 0;
    if (SDL_Window* win = g_win.load()) SDL_GetWindowSizeInPixels(win, w, h);
}

void gfx_status(const char* text) {
    char title[160];
    snprintf(title, sizeof title, "StarFox Remake [recompiled]  -  %s", text);
    {
        std::lock_guard<std::mutex> lk(g_lk);
        g_titre = title;
        g_titre_neuf = true;
    }
    reveiller();
}

void gfx_screen_size(int* w, int* h) {
    // points, mesuré une fois par le fil principal (mesurer_ecran) ; RECOMP_DPI y est déjà appliqué
    *w = 1920, *h = 1080;
    {
        std::unique_lock<std::mutex> lk(g_lk);
        g_cv.wait(lk, [] { return g_video || g_video_echec; });
        if (!g_video) return;
    }
    if (g_ecran_pt_w > 0 && g_ecran_pt_h > 0) *w = g_ecran_pt_w, *h = g_ecran_pt_h;
}
void gfx_screen_pixels(int* w, int* h) {
    // pixels réels du bureau (grille de présentation), mesuré une fois par le fil principal
    *w = 1920, *h = 1080;
    {
        std::unique_lock<std::mutex> lk(g_lk);
        g_cv.wait(lk, [] { return g_video || g_video_echec; });
        if (!g_video) return;
    }
    if (g_ecran_px_w > 0 && g_ecran_px_h > 0) *w = g_ecran_px_w, *h = g_ecran_px_h;
}
float gfx_screen_density() {
    // densité de la grille de présentation : 1 = écran simple, > 1 = Retina ou mode mis à l'échelle
    // (l'auto+auto exact ne s'applique qu'à densité 1, où la grille EST l'écran physique)
    {
        std::unique_lock<std::mutex> lk(g_lk);
        g_cv.wait(lk, [] { return g_video || g_video_echec; });
        if (!g_video) return 1.0f;
    }
    return g_ecran_densite > 0.5f ? g_ecran_densite : 1.0f;
}

void gfx_count_frame(uint64_t frame) {
    using namespace std::chrono;
    g_vulkan = true;
    auto now = steady_clock::now();
    bool titre = false;
    {
        std::lock_guard<std::mutex> lk(g_lk);
        g_frame = frame;
        double dt = duration<double>(now - g_fps_t0).count();
        if (dt >= 1.0) {
            g_fps = (frame - g_fps_f0) / dt;
            g_fps_t0 = now;
            g_fps_f0 = frame;
            static int n = 0;
            if (++n % 10 == 0) HLOG("gfx", "%.1f fps (frame %llu, Vulkan)", g_fps, (unsigned long long)frame);
            char t[96];
            snprintf(t, sizeof t, "StarFox Remake [recompiled]  -  %.0f fps", g_fps);
            g_titre = t;
            g_titre_neuf = titre = true;
        }
    }
    if (titre) reveiller();
}

bool gfx_window_focused() { return g_win.load() && g_focus.load(); }

// Souris de l'hôte pour la souris USB émulée (gfx.h ; svc_hid.cpp l'alimente à 60 Hz).
HostMouse host_poll_mouse() {
    HostMouse r;
    r.x = g_souris_x.load();
    r.y = g_souris_y.load();
    r.inside = g_souris_dedans.load() && g_win.load() != nullptr;
    r.buttons = g_souris_boutons.load();
    r.wheel = g_souris_molette.exchange(0.0f);
    {   // diagnostic (RECOMP-2461) : état SDL interrogé directement contre les atomes des événements, toutes les 5 s
        static int n = 0;
        if (++n % 300 == 0) {
            float mx = -1, my = -1;
            const uint32_t mb = SDL_GetMouseState(&mx, &my);
            HLOG("gfx", "mouse diag: atomics (%.0f,%.0f) inside=%d buttons=0x%x | SDL_GetMouseState (%.0f,%.0f) buttons=0x%x win=%p focus=%d",
                 r.x, r.y, (int)r.inside, r.buttons, mx, my, mb, (void*)g_win.load(), (int)g_focus.load());
        }
    }
    return r;
}

// ---------------------------------------------------------------- services pour le menu en jeu (menu.h)
namespace menu {
namespace hote {

std::string nom_touche(unsigned scancode) {
    {
        std::lock_guard<std::mutex> lk(g_noms_lk);
        for (const auto& [pc, nom] : g_noms_touches)
            if (pc == scancode) return nom;
    }
    char u[16];
    snprintf(u, sizeof u, "0x%X", scancode);
    return u;
}
bool plein_ecran() { return g_borderless; }
void plein_ecran(bool oui) {   // la fenêtre est changée par le fil principal
    g_plein_ecran_demande = oui ? 1 : 0;
    reveiller();
}
void quitter() {   // comme la croix de la fenêtre (caches écrits, puis fin du processus)
    SDL_Event e{};
    e.type = SDL_EVENT_QUIT;
    SDL_PushEvent(&e);
}
bool souris(float* x, float* y) {
    if (!g_win.load() || !g_focus.load() || !g_souris_dedans.load()) return false;
    *x = g_souris_x.load(), *y = g_souris_y.load();
    return true;
}
double images_par_seconde() {
    std::lock_guard<std::mutex> lk(g_lk);
    return g_fps;
}

}  // namespace hote
}  // namespace menu

void gfx_present(const float rgba[4], uint64_t frame) {   // sans Vulkan : cadence seule (rien n'est dessiné)
    using namespace std::chrono;
    auto now = steady_clock::now();
    {
        std::lock_guard<std::mutex> lk(g_lk);
        memcpy(g_color, rgba, sizeof g_color);
        g_frame = frame;
    }
    static const bool novsync = getenv("RECOMP_NOVSYNC") != nullptr;   // diagnostic
    auto next = g_last + microseconds(16667);
    if (now < next && !novsync) plat_sleep_ns(duration_cast<nanoseconds>(next - now).count());
    g_last = std::max(next, now);
}

}  // namespace hos
#endif  // _WIN32
