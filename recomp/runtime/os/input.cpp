// Entrées hôte pour la manette émulée (svc_hid.cpp) : clavier et manettes, fusionnés, lus seulement si la fenêtre du
// jeu a le focus. Manettes : SDL3 (SDL3.dll, chargée dynamiquement, fournie avec le paquet) reconnaît les manettes
// Xbox, PlayStation 4 et 5 (DualShock 4, DualSense), Pro de la Switch et bien d'autres, branchées ou en Bluetooth ;
// sans SDL3.dll, première manette XInput (xinput1_4.dll, Xbox seulement). Toutes les manettes branchées pilotent le
// joueur 1. Les vibrations du jeu (nn::hid::SendVibrationValue, svc_hid.cpp) passent par SDL_RumbleGamepad ou
// XInputSetState.
//
// Clavier : une touche par action (settings().keys, clés key_… de recomp.ini, changées depuis la page Contrôles du
// launcher), par position des touches (scancodes). Sans réglage, les positions de toujours, identiques en QWERTY et
// en AZERTY :
//   stick gauche   W A S D   (AZERTY : Z Q S D)        stick droit  I J K L
//   croix          flèches                              clics sticks F (gauche), H (droit)
//   A  C      B  X      X  V      Y  Z (AZERTY : W)
//   L  Q (AZERTY : A)   R  E      ZL  R      ZR  T      +  M (AZERTY : ,)      -  N
// En plus, pour les menus : Entrée = A, Retour arrière = B, Échap = +, Tab = -, tant que le joueur n'a pas donné
// cette touche à une autre action.
// Manettes, disposition par position (comme une manette Nintendo) : bouton du bas = B, droite = A, gauche = Y,
// haut = X ; LB/RB (L1/R1) = L/R ; gâchettes = ZL/ZR ; Start/Options/+ = +, Back/Share/Create/- = -.
// Sur une manette Pro de la Switch, chaque bouton fait donc ce qui est écrit dessus. Chaque bouton de la Switch peut
// être donné à une autre entrée de la manette (settings().pad, clés pad_… de recomp.ini, page Contrôles du launcher,
// onglet Manette) ; les sticks restent les sticks.
// SDL3.dll est fournie depuis la version qui suit la 1.0.3 (launcher/outils.py, outils\sdl3) : avant, elle n'était
// cherchée que là, sans y être, et seules les manettes Xbox marchaient. Joy-Con : une paire est réunie en une manette
// (SDL_JOYSTICK_HIDAPI_COMBINE_JOY_CONS) ; un Joy-Con seul se tient à l'horizontale, comme une petite manette.
#include "gfx.h"
#include "menu.h"
#include "settings.h"
#include <csignal>
#include <chrono>
#include <condition_variable>
#include <thread>
#include <atomic>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <xinput.h>
#else
// Linux : SDL3 est liée au jeu (fenêtre, son) : ses fonctions sont prises dans le processus ; clavier lu par SDL, en
// scancodes (scancodes.h fait la correspondance avec ceux de recomp.ini) ; pas de XInput
#include "plat_linux.h"
#include "scancodes.h"
#include <SDL3/SDL_keyboard.h>
#include <dlfcn.h>
#include <unistd.h>   // usleep : attente courte du gestionnaire de signal (sûr en contexte signal)
#define XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE 7849
#define XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE 8689
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <type_traits>
#include <string>
#include <vector>

namespace hos {
namespace {

enum : uint64_t {
    BTN_A = 1ull << 0, BTN_B = 1ull << 1, BTN_X = 1ull << 2, BTN_Y = 1ull << 3,
    BTN_LSTICK = 1ull << 4, BTN_RSTICK = 1ull << 5, BTN_L = 1ull << 6, BTN_R = 1ull << 7,
    BTN_ZL = 1ull << 8, BTN_ZR = 1ull << 9, BTN_PLUS = 1ull << 10, BTN_MINUS = 1ull << 11,
    BTN_LEFT = 1ull << 12, BTN_UP = 1ull << 13, BTN_RIGHT = 1ull << 14, BTN_DOWN = 1ull << 15,
    // directions des sticks (16-19 gauche, 20-23 droit : gauche, haut, droite, bas)
    BTN_LS_LEFT = 1ull << 16, BTN_RS_LEFT = 1ull << 20,
    // SL et SR du Joy-Con gauche (24, 25) et du droit (26, 27), ordre K_LSL … K_RSR de Settings
    BTN_LEFT_SL = 1ull << 24,
};
constexpr int32_t STICK_MAX = 0x7FFF;
// bits des boutons de la Switch, dans l'ordre K_A … K_RIGHT de Settings (touches du clavier, boutons de la manette)
const uint64_t kBoutons[16] = {BTN_A, BTN_B, BTN_X, BTN_Y, BTN_L, BTN_R, BTN_ZL, BTN_ZR, BTN_PLUS, BTN_MINUS,
                               BTN_LSTICK, BTN_RSTICK, BTN_UP, BTN_DOWN, BTN_LEFT, BTN_RIGHT};

#ifdef _WIN32
typedef DWORD(WINAPI* XInputGetStateFn)(DWORD, XINPUT_STATE*);
typedef DWORD(WINAPI* XInputSetStateFn)(DWORD, XINPUT_VIBRATION*);
XInputGetStateFn g_xget = nullptr;
XInputSetStateFn g_xset = nullptr;
#else
void* g_xget = nullptr;   // (pas de XInput sous Linux)
#endif
std::once_flag g_once;

// ---------------------------------------------------------------- SDL3 (prototypes de l'ABI stable de SDL 3)
namespace sdl {
struct Gamepad;
typedef uint32_t JoystickID;
constexpr uint32_t INIT_GAMEPAD = 0x2000;
enum Button {
    SOUTH, EAST, WEST, NORTH, BACK, GUIDE, START, LEFT_STICK, RIGHT_STICK, LEFT_SHOULDER, RIGHT_SHOULDER,
    DPAD_UP, DPAD_DOWN, DPAD_LEFT, DPAD_RIGHT, MISC1, RIGHT_PADDLE1, LEFT_PADDLE1, RIGHT_PADDLE2, LEFT_PADDLE2, TOUCHPAD,
};
enum Axis { LEFTX, LEFTY, RIGHTX, RIGHTY, LEFT_TRIGGER, RIGHT_TRIGGER };
constexpr int TYPE_SWITCH_PRO = 7;
const char* const kTypes[] = {"unknown", "standard", "Xbox 360", "Xbox One/Series", "PS3", "PS4", "PS5", "Switch Pro",
                              "left Joy-Con", "right Joy-Con", "Joy-Con pair", "GameCube"};
bool (*Init)(uint32_t);
bool (*SetHint)(const char*, const char*);
const char* (*GetError)();
int (*GetVersion)();
void (*PumpEvents)();
void (*UpdateGamepads)();
JoystickID* (*GetGamepads)(int*);
Gamepad* (*OpenGamepad)(JoystickID);
void (*CloseGamepad)(Gamepad*);
bool (*GamepadConnected)(Gamepad*);
bool (*GetGamepadButton)(Gamepad*, int);
int16_t (*GetGamepadAxis)(Gamepad*, int);
bool (*RumbleGamepad)(Gamepad*, uint16_t, uint16_t, uint32_t);
const char* (*GetGamepadName)(Gamepad*);
int (*GetGamepadType)(Gamepad*);
void (*Free)(void*);
}  // namespace sdl

struct Pad {
    sdl::Gamepad* g = nullptr;
    sdl::JoystickID id = 0;
    std::string nom;
    int type = 0;
    uint16_t vib[2] = {0, 0};   // dernière vibration envoyée (bande basse, bande haute)
    uint64_t t_vib = 0;
};
bool g_sdl = false;
std::vector<Pad> g_pads;
std::mutex g_pads_lk;   // mutations (suivre_pads) et copie de la liste par le fil d'écriture des vibrations
struct VibBoite {
    std::mutex lk;
    std::condition_variable cv;
    uint16_t b = 0, h = 0;
    uint64_t seq = 0;
    bool quit = false;
};
VibBoite g_vibboite;
std::thread* g_fil_vib = nullptr;
std::atomic<bool> g_vib_exiting{false};   // mis par le gestionnaire de signal (sans verrou : sûr en contexte signal)
std::atomic<bool> g_vib_fin{false};       // le fil a écrit l'arrêt répété et se termine
void fil_vibrations();

#ifdef _WIN32
std::string utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

// SDL3.dll : à côté de l'exécutable, puis dans les outils du paquet (<racine>\outils\sdl3), puis dans ceux des sources
// (<racine>\recomp\outils\sdl3). L'exécutable est dans <racine>\recomp\build\full.
std::wstring chercher_sdl() {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir = exe;
    dir = dir.substr(0, dir.find_last_of(L"\\/"));
    std::wstring racine = dir;
    for (int i = 0; i < 3 && racine.find_last_of(L"\\/") != std::wstring::npos; i++)
        racine = racine.substr(0, racine.find_last_of(L"\\/"));
    for (const std::wstring& c : {dir + L"\\SDL3.dll", racine + L"\\outils\\sdl3\\SDL3.dll",
                                  racine + L"\\recomp\\outils\\sdl3\\SDL3.dll"})
        if (GetFileAttributesW(c.c_str()) != INVALID_FILE_ATTRIBUTES) return c;
    return L"";
}

#else
std::string utf8(const std::string& s) { return s; }
#define GetProcAddress dlsym
#endif

bool charger_sdl() {
#ifdef _WIN32
    if (getenv("RECOMP_NO_SDL")) {
        HLOG("input", "SDL3 disabled (RECOMP_NO_SDL): XInput controller only");
        return false;
    }
    const std::wstring chemin = chercher_sdl();
    HMODULE m = chemin.empty() ? nullptr : LoadLibraryExW(chemin.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) {
        HLOG("input", "SDL3.dll %s: PlayStation and Switch Pro controllers not recognized, XInput controller only",
             chemin.empty() ? "not found (neither next to the game nor in outils\\sdl3)" : "refused at load time");
        return false;
    }
#else
    if (getenv("RECOMP_NO_SDL")) {
        HLOG("input", "controllers disabled (RECOMP_NO_SDL): keyboard only");
        return false;
    }
    Dl_info di{};
    const std::string chemin = dladdr((void*)&SDL_GetKeyboardState, &di) && di.dli_fname ? di.dli_fname : "libSDL3.so.0";
    void* m = RTLD_DEFAULT;
#endif
    bool ok = true;
    auto f = [&](auto& ptr, const char* nom) {
        ptr = reinterpret_cast<std::remove_reference_t<decltype(ptr)>>((void*)GetProcAddress(m, nom));
        if (!ptr) {
            HLOG("input", "SDL3.dll: function %s missing", nom);
            ok = false;
        }
    };
    f(sdl::Init, "SDL_Init");
    f(sdl::SetHint, "SDL_SetHint");
    f(sdl::GetError, "SDL_GetError");
    f(sdl::GetVersion, "SDL_GetVersion");
    f(sdl::PumpEvents, "SDL_PumpEvents");
    f(sdl::UpdateGamepads, "SDL_UpdateGamepads");
    f(sdl::GetGamepads, "SDL_GetGamepads");
    f(sdl::OpenGamepad, "SDL_OpenGamepad");
    f(sdl::CloseGamepad, "SDL_CloseGamepad");
    f(sdl::GamepadConnected, "SDL_GamepadConnected");
    f(sdl::GetGamepadButton, "SDL_GetGamepadButton");
    f(sdl::GetGamepadAxis, "SDL_GetGamepadAxis");
    f(sdl::RumbleGamepad, "SDL_RumbleGamepad");
    f(sdl::GetGamepadName, "SDL_GetGamepadName");
    f(sdl::GetGamepadType, "SDL_GetGamepadType");
    f(sdl::Free, "SDL_free");
    if (!ok) return false;
    const int v = sdl::GetVersion();
    if (v / 1000000 != 3) {
        HLOG("input", "SDL3.dll: unexpected version %d, skipped", v);
        return false;
    }
    // Aucune fenêtre SDL : la manette est lue même sans « focus » SDL (le jeu filtre lui-même sur sa fenêtre), et la
    // détection des branchements tourne dans un fil de SDL (pas de boucle d'événements SDL dans le jeu).
    sdl::SetHint("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1");
    sdl::SetHint("SDL_JOYSTICK_THREAD", "1");
    // Joy-Con : les deux d'une paire forment une seule manette (valeur par défaut de SDL 3, écrite pour le dire) ; un
    // Joy-Con seul, à l'horizontale
    sdl::SetHint("SDL_JOYSTICK_HIDAPI_COMBINE_JOY_CONS", "1");
    sdl::SetHint("SDL_JOYSTICK_HIDAPI_VERTICAL_JOY_CONS", "0");
    if (!sdl::Init(sdl::INIT_GAMEPAD)) {
        HLOG("input", "SDL_Init (controllers) failed: %s; XInput controller only", sdl::GetError());
        return false;
    }
    HLOG("input", "SDL %d.%d.%d loaded (%s): Xbox, PlayStation 4 and 5, Switch Pro and Joy-Con controllers…",
         v / 1000000, v / 1000 % 1000, v % 1000, utf8(chemin).c_str());
    return true;
}

// Entrée d'une manette SDL (Settings::P_*) appuyée ? Boutons : P_SUD … P_PAVE = SDL_GAMEPAD_BUTTON_SOUTH … TOUCHPAD ;
// gâchettes : au-delà d'un quart de course.
bool entree_sdl(sdl::Gamepad* g, int e) {
    if (e >= Settings::P_SUD && e <= Settings::P_PAVE) return sdl::GetGamepadButton(g, e - Settings::P_SUD);
    if (e == Settings::P_GACHETTE_G) return sdl::GetGamepadAxis(g, sdl::LEFT_TRIGGER) > 8000;
    if (e == Settings::P_GACHETTE_D) return sdl::GetGamepadAxis(g, sdl::RIGHT_TRIGGER) > 8000;
    return false;
}

#ifdef _WIN32
// Entrées appuyées d'une manette XInput (sans SDL3.dll), une par bit Settings::P_*
uint32_t entrees_xinput(const XINPUT_GAMEPAD& x) {
    static const struct { WORD x; int e; } map[] = {
        {XINPUT_GAMEPAD_A, Settings::P_SUD}, {XINPUT_GAMEPAD_B, Settings::P_EST}, {XINPUT_GAMEPAD_X, Settings::P_OUEST},
        {XINPUT_GAMEPAD_Y, Settings::P_NORD}, {XINPUT_GAMEPAD_BACK, Settings::P_BACK},
        {XINPUT_GAMEPAD_START, Settings::P_START}, {XINPUT_GAMEPAD_LEFT_THUMB, Settings::P_STICK_G},
        {XINPUT_GAMEPAD_RIGHT_THUMB, Settings::P_STICK_D}, {XINPUT_GAMEPAD_LEFT_SHOULDER, Settings::P_EPAULE_G},
        {XINPUT_GAMEPAD_RIGHT_SHOULDER, Settings::P_EPAULE_D}, {XINPUT_GAMEPAD_DPAD_UP, Settings::P_HAUT},
        {XINPUT_GAMEPAD_DPAD_DOWN, Settings::P_BAS}, {XINPUT_GAMEPAD_DPAD_LEFT, Settings::P_GAUCHE},
        {XINPUT_GAMEPAD_DPAD_RIGHT, Settings::P_DROITE},
    };
    uint32_t m = 0;
    for (auto& e : map)
        if (x.wButtons & e.x) m |= 1u << e.e;
    if (x.bLeftTrigger > 30) m |= 1u << Settings::P_GACHETTE_G;
    if (x.bRightTrigger > 30) m |= 1u << Settings::P_GACHETTE_D;
    return m;
}
#endif

// Manettes branchées ou débranchées (toutes les 0,5 s) : chaque changement est noté dans le journal.
void suivre_pads() {
    std::lock_guard<std::mutex> pads_lk(g_pads_lk);   // le fil des vibrations copie la liste sous ce même verrou
    int n = 0;
    sdl::JoystickID* ids = sdl::GetGamepads(&n);
    std::vector<sdl::JoystickID> vus;
    if (ids) {
        vus.assign(ids, ids + n);
        sdl::Free(ids);
    }
    for (size_t i = 0; i < g_pads.size();) {
        Pad& p = g_pads[i];
        if (std::find(vus.begin(), vus.end(), p.id) == vus.end() || !sdl::GamepadConnected(p.g)) {
            HLOG("input", "controller disconnected: %s", p.nom.c_str());
            sdl::CloseGamepad(p.g);
            g_pads.erase(g_pads.begin() + i);
        } else {
            i++;
        }
    }
    for (sdl::JoystickID id : vus) {
        if (std::any_of(g_pads.begin(), g_pads.end(), [&](const Pad& p) { return p.id == id; })) continue;
        Pad p;
        p.g = sdl::OpenGamepad(id);
        if (!p.g) {
            HLOG("input", "controller %u: cannot open (%s)", id, sdl::GetError());
            continue;
        }
        p.id = id;
        const char* nom = sdl::GetGamepadName(p.g);
        p.nom = nom ? nom : "?";
        p.type = sdl::GetGamepadType(p.g);
        const bool vib = sdl::RumbleGamepad(p.g, 0, 0, 0);
        HLOG("input", "controller connected: %s (type %s, rumble %s)", p.nom.c_str(),
             p.type >= 0 && p.type < (int)(sizeof sdl::kTypes / sizeof *sdl::kTypes) ? sdl::kTypes[p.type] : "?",
             vib ? "yes" : "no");
        g_pads.push_back(p);
    }
}

void init() {
    g_sdl = charger_sdl();
#ifdef _WIN32
    if (!g_sdl) {
        HMODULE m = LoadLibraryW(L"xinput1_4.dll");
        if (!m) m = LoadLibraryW(L"xinput9_1_0.dll");
        if (m) {
            g_xget = (XInputGetStateFn)(void*)GetProcAddress(m, "XInputGetState");
            g_xset = (XInputSetStateFn)(void*)GetProcAddress(m, "XInputSetState");
        }
    } else {
        suivre_pads();
    }
#else
    if (g_sdl) suivre_pads();
#endif
    // À la sortie : moteurs à zéro — sinon la dernière trame reste dans la manette et elle vibre encore après la
    // fermeture du jeu (SDL ne remet pas les moteurs à zéro tout seul). TOUTES les écritures SDL passent par le fil
    // dédié, qui écrit l'arrêt trois fois (une trame peut se perdre). Sortie normale : atexit pose quit et joint le
    // fil. Signaux : le gestionnaire ne fait que poser un drapeau atomique et attendre que le fil ait écrit l'arrêt
    // (aucun appel SDL en contexte signal — il pourrait interloquer avec le fil et bloquer le processus mourant).
    if (g_sdl) {
        g_fil_vib = new std::thread(fil_vibrations);
        atexit(+[] {
            g_vib_exiting = true;
            {
                std::lock_guard<std::mutex> lk(g_vibboite.lk);
                g_vibboite.quit = true;
            }
            g_vibboite.cv.notify_one();
            if (g_fil_vib) g_fil_vib->join();   // le fil écrit l'arrêt répété puis se termine
        });
        for (int sig : {SIGTERM, SIGINT})
            signal(sig, +[](int s) {
                g_vib_exiting = true;                              // atomique : sûr en contexte signal
                for (int i = 0; i < 60 && !g_vib_fin.load(); i++) {   // ≤ ~600 ms : le fil écrit l'arrêt répété
#ifdef _WIN32
                    Sleep(10);
#else
                    usleep(10000);
#endif
                }
                signal(s, SIG_DFL);
                raise(s);
            });
    }
    HLOG("input", "inputs: keyboard%s, read when the window is active%s; rumble %d %%",
         g_sdl ? " + controllers (SDL3)" : g_xget ? " + XInput controller" : "",
         getenv("RECOMP_BACKGROUND_INPUT") ? " (controller also in the background: RECOMP_BACKGROUND_INPUT)" : "",
         settings().vibration);
}

// ---------------------------------------------------------------- vibrations
// Dernière valeur envoyée par le jeu pour chaque côté de la manette (0 gauche, 1 droite) : amplitude et fréquence des
// bandes basse (≈ 160 Hz) et haute (≈ 320 Hz) de la vibration HD. Une manette à deux moteurs reçoit la bande basse sur
// son gros moteur (basse fréquence) et la bande haute sur le petit ; SDL fait de même avec les deux moteurs linéaires
// de la manette Pro. Les fréquences exactes de la vibration HD ne passent pas : SDL n'en donne pas l'accès.
std::mutex g_vib_lk;
float g_vib[2][4] = {};
uint64_t g_vib_n = 0;

uint16_t amplitude(float a, bool lineaire) {
    if (!(a > 0.0f)) return 0;
    a = std::min(a, 1.0f);
    // RECOMP_RUMBLE_DEMO : paliers linéaires pleine échelle, sans la courbe ni le réglage — mesure franche de la
    // chaîne SDL → manette (sinon les paliers 0,15-1,0 s'écrasent dans 16-50 % de la pleine échelle : indiscernables)
    if (getenv("RECOMP_RUMBLE_DEMO")) return (uint16_t)(a * 65535.0f);
    // moteurs classiques comme linéaires : l'amplitude du jeu passe telle quelle — la courbe relevée d'avant
    // (0,5·(a + a^0,35)) écrasait tout vers le maximum : les variations étaient imperceptibles au toucher
    // (mesure RECOMP_RUMBLE_DEMO du 2026-12-10 : paliers linéaires francs, SDL → DS4 BT fidèle)
    const float v = a;
    return (uint16_t)std::min(65535.0f, v * 65535.0f * (float)settings().vibration / 100.0f);
}
// ------------------------------------------------- écritures des vibrations : fil dédié
// Derrière SDL_RumbleGamepad en Bluetooth, IOHIDDeviceSetReport est synchrone : mesuré 5-20 ms par écriture, pics
// à 78-142 ms (macos-sdl3-gamepad-rumble §7). Sur le fil du jeu, chaque vibration volait des frames entières — les
// creux de fps « en combat » étaient en grande partie des creux « pendant que ça vibre ». Le jeu ne publie donc que
// la dernière valeur voulue dans une boîte à une place (la dernière gagne, jamais de file) ; ce fil écrit :
//   - les transitions rien↔actif aussitôt (départs et arrêts francs),
//   - les changements de valeurs en actif au plus à 10 Hz (pulsations fondues, la dernière gagne),
//   - un maintien toutes les 150 ms tant que c'est actif (durée 250 ms ; une trame Bluetooth perdue ne doit pas
//     taire un effet soutenu),
//   - l'arrêt répété trois fois (une trame Bluetooth peut se perdre ; une manette sans trame d'arrêt valide vibre
//     indéfiniment).
void fil_vibrations() {
    const bool trace = getenv("RECOMP_RUMBLE_TRACE") != nullptr;
    uint64_t vu = 0, t_ecrit = 0;
    uint16_t cur_b = 0, cur_h = 0;
    int arrets_a_refaire = 0;
    uint64_t mesure_t = GetTickCount64(), mesure_n = 0, mesure_ms = 0, mesure_max = 0;
    for (;;) {
        uint16_t b, h;
        bool quit;
        {
            std::unique_lock<std::mutex> lk(g_vibboite.lk);
            g_vibboite.cv.wait_for(lk, std::chrono::milliseconds(100),
                                   [&] { return g_vibboite.seq != vu || g_vibboite.quit; });
            b = g_vibboite.b;
            h = g_vibboite.h;
            quit = g_vibboite.quit;
            vu = g_vibboite.seq;
        }
        if (quit || g_vib_exiting.load()) {
            // arrêt répété trois fois : une trame (surtout Bluetooth) peut se perdre ; sans arrêt valide la manette
            // vibre indéfiniment. Le fil fait TOUTES les écritures SDL — le gestionnaire de signal ne fait que poser
            // le drapeau et attendre (aucun appel SDL en contexte signal, qui pourrait interloquer avec ce fil).
            std::vector<sdl::Gamepad*> gs;
            {
                std::lock_guard<std::mutex> lk(g_pads_lk);
                for (Pad& p : g_pads) gs.push_back(p.g);
            }
            for (int i = 0; i < 3; i++) {
                for (sdl::Gamepad* g : gs) sdl::RumbleGamepad(g, 0, 0, 0);
                if (trace) HLOG("input", "rumble-hw: low=0 high=0 dur=0 (stop %d/3)", i + 1);
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
            }
            g_vib_fin = true;
            break;
        }
        const uint64_t t = GetTickCount64();
        const bool actif = b || h, avant = cur_b || cur_h;
        bool ecrire = false;
        if (actif && !avant) ecrire = true;                                    // départ franc, aussitôt
        if (!actif && avant) { ecrire = true; arrets_a_refaire = 2; }          // arrêt franc, aussitôt puis répété
        if (actif && (b != cur_b || h != cur_h) && t - t_ecrit >= 100) ecrire = true;   // variations fondues à 10 Hz
        if (actif && t - t_ecrit >= 150) ecrire = true;                        // maintien
        if (actif) arrets_a_refaire = 0;
        if (!actif && !avant && arrets_a_refaire > 0 && t - t_ecrit >= 100) { ecrire = true; arrets_a_refaire--; }
        if (ecrire) {
            std::vector<sdl::Gamepad*> gs;
            {
                std::lock_guard<std::mutex> lk(g_pads_lk);
                for (Pad& p : g_pads) gs.push_back(p.g);
            }
            // la manette peut être fermée par suivre_pads pendant l'écriture ci-dessous (bref, rare) : accepté,
            // le coût d'un verrou tenu pendant l'écriture serait pire (le fil du jeu attendrait 5-20 ms)
            bool une = false;
            for (sdl::Gamepad* g : gs) {
                const uint64_t t0 = GetTickCount64();
                sdl::RumbleGamepad(g, b, h, 250);
                const uint64_t d = GetTickCount64() - t0;
                mesure_n++, mesure_ms += d, mesure_max = std::max(mesure_max, d);
                une = true;
            }
            if (une) {
                cur_b = b, cur_h = h, t_ecrit = t;
                if (trace) HLOG("input", "rumble-hw: low=%u high=%u dur=250", b, h);
            }
        }
        if (trace && t - mesure_t >= 1000) {
            if (mesure_n)
                HLOG("input", "hid-rumble: %llu writes/s, avg %.1f ms, max %llu ms", (unsigned long long)mesure_n,
                     (double)mesure_ms / mesure_n, (unsigned long long)mesure_max);
            mesure_t = t, mesure_n = mesure_ms = mesure_max = 0;
        }
    }
}


void appliquer_vibrations(bool actif) {
    float v[2][4];
    {
        std::lock_guard<std::mutex> lk(g_vib_lk);
        memcpy(v, g_vib, sizeof v);
    }
    if (!actif || settings().vibration <= 0) memset(v, 0, sizeof v);   // fenêtre en arrière-plan : rien
    // RECOMP_RUMBLE_DEMO=1 : rampe d'amplitude scénarisée injectée dans le redirecteur, sans le jeu — pour vérifier
    // au toucher si la chaîne SDL → manette préserve les paliers d'intensité (triage par couches, indépendant du jeu)
    static const char* demo = getenv("RECOMP_RUMBLE_DEMO");
    if (demo) {
        static const float paliers[] = {0.15f, 0.30f, 0.50f, 0.70f, 1.00f, 0.50f, 0.15f, 0.0f};
        static int avant = -1;
        const int phase = (int)((GetTickCount64() / 1200) % 8);
        const float a = paliers[phase];
        memset(v, 0, sizeof v);
        v[0][0] = v[1][0] = a;   // bande basse → gros moteur
        v[0][2] = v[1][2] = a;   // bande haute → petit moteur
        if (phase != avant)
            HLOG("input", "rumble-demo: step %d/8 amplitude %.2f", phase + 1, a), avant = phase;
    }
    const float bas = std::max(v[0][0], v[1][0]), haut = std::max(v[0][2], v[1][2]);
    if (g_sdl) {
        // aucune écriture ici (synchrones, 5-20 ms : elles volaient des frames) — la dernière valeur voulue part dans
        // la boîte à une place du fil dédié, seulement quand elle change ; cadence et maintien sont son affaire
        const uint16_t b = amplitude(bas, false), h = amplitude(haut, false);
        static uint16_t pb = 0xFFFF, ph = 0xFFFF;
        if (b != pb || h != ph) {
            pb = b, ph = h;
            {
                std::lock_guard<std::mutex> lk(g_vibboite.lk);
                g_vibboite.b = b, g_vibboite.h = h;
                ++g_vibboite.seq;
            }
            g_vibboite.cv.notify_one();
        }
        return;
    }
#ifdef _WIN32
    static uint16_t avant[2] = {0, 0};
    if (g_xset) {
        XINPUT_VIBRATION x{amplitude(bas, false), amplitude(haut, false)};
        if (x.wLeftMotorSpeed != avant[0] || x.wRightMotorSpeed != avant[1]) {
            g_xset(0, &x);
            avant[0] = x.wLeftMotorSpeed, avant[1] = x.wRightMotorSpeed;
        }
    }
#endif
}

#ifndef _WIN32
// Linux : état du clavier tenu par SDL (fil principal, present.cpp), par scancode
bool sdl_appuyee(int s) {
    int n = 0;
    const bool* k = SDL_GetKeyboardState(&n);
    return k && s > 0 && s < n && k[s];
}
bool key_sc(unsigned sc) { return sc && sdl_appuyee(scancodes::vers_sdl(sc)); }
enum { VK_RETURN, VK_BACK, VK_ESCAPE, VK_TAB, VK_SHIFT, VK_LCONTROL, VK_RCONTROL, VK_LMENU, VK_RMENU };
bool key_vk(int vk) {
    switch (vk) {
    case VK_RETURN: return sdl_appuyee(SDL_SCANCODE_RETURN) || sdl_appuyee(SDL_SCANCODE_KP_ENTER);
    case VK_BACK: return sdl_appuyee(SDL_SCANCODE_BACKSPACE);
    case VK_ESCAPE: return sdl_appuyee(SDL_SCANCODE_ESCAPE);
    case VK_TAB: return sdl_appuyee(SDL_SCANCODE_TAB);
    // modificateurs des combinaisons de touches (host_modifiers_held)
    case VK_SHIFT: return sdl_appuyee(SDL_SCANCODE_LSHIFT) || sdl_appuyee(SDL_SCANCODE_RSHIFT);
    case VK_LCONTROL: return sdl_appuyee(SDL_SCANCODE_LCTRL);
    case VK_RCONTROL: return sdl_appuyee(SDL_SCANCODE_RCTRL);
    case VK_LMENU: return sdl_appuyee(SDL_SCANCODE_LALT);
    case VK_RMENU: return sdl_appuyee(SDL_SCANCODE_RALT);
    }
    return false;
}
#else
bool key_sc(UINT sc) {   // sc : scancode, 0xE0xx pour une touche étendue (flèches…) ; 0 : aucune touche
    if (!sc) return false;
    // pavé numérique (scancodes non étendus 0x47 à 0x53) : selon le verrouillage numérique, Windows rapporte la touche en
    // chiffre (VK_NUMPAD8) ou en déplacement (VK_UP) ; les deux comptent
    static const int pave[13] = {VK_NUMPAD7, VK_NUMPAD8, VK_NUMPAD9, 0, VK_NUMPAD4, VK_NUMPAD5, VK_NUMPAD6, 0,
                                 VK_NUMPAD1, VK_NUMPAD2, VK_NUMPAD3, VK_NUMPAD0, VK_DECIMAL};
    if (sc >= 0x47 && sc <= 0x53 && pave[sc - 0x47] && (GetAsyncKeyState(pave[sc - 0x47]) & 0x8000)) return true;
    UINT vk = MapVirtualKeyW(sc, MAPVK_VSC_TO_VK_EX);
    return vk && (GetAsyncKeyState((int)vk) & 0x8000);
}
bool key_vk(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
#endif

// Modificateur que la touche `sc` est elle-même (Ctrl, Maj, Alt, gauche ou droite), 0 sinon
unsigned modificateur(unsigned sc) {
    switch (sc) {
    case 0x1D: case 0xE01D: return Settings::MODIF_CTRL;
    case 0x2A: case 0x36: return Settings::MODIF_SHIFT;
    case 0x38: case 0xE038: return Settings::MODIF_ALT;
    }
    return 0;
}

// AltGr (claviers AZERTY, QWERTZ, US international…) : Windows le rapporte comme Ctrl gauche + Alt droit. Une disposition
// a AltGr si l'un de ses caractères se tape avec Ctrl+Alt. Vu une fois par disposition (le joueur peut en changer).
bool disposition_altgr() {
#ifndef _WIN32
    // SDL (Linux) : AltGr arrive comme Alt droit seul, sans le Ctrl gauche qu'ajoute Windows ; il reste un modificateur
    return false;
#else
    static std::mutex lk;
    static HKL vue = nullptr;
    static bool altgr = false;
    const HKL hkl = GetKeyboardLayout(GetWindowThreadProcessId(GetForegroundWindow(), nullptr));
    std::lock_guard<std::mutex> g(lk);
    if (hkl != vue) {
        vue = hkl;
        altgr = false;
        for (wchar_t c = 0x21; c <= 0xFF && !altgr; c++) {
            const SHORT r = VkKeyScanExW(c, hkl);
            altgr = r != -1 && (HIBYTE(r) & 6) == 6;
        }
        if (!altgr) altgr = [&] { const SHORT r = VkKeyScanExW(0x20AC, hkl); return r != -1 && (HIBYTE(r) & 6) == 6; }();
        HLOG("input", "keyboard layout %p: %s", (void*)hkl, altgr ? "AltGr (right Alt) is not Ctrl+Alt" : "no AltGr");
    }
    return altgr;
#endif
}
bool altgr_tenu() { return key_vk(VK_RMENU) && disposition_altgr(); }

}  // namespace

// Ctrl, Maj et Alt tenus (Settings::MODIF_*). AltGr tenu ne compte ni comme Ctrl ni comme Alt : une action liée à
// ctrl+X ne part pas avec AltGr+X ; Ctrl droit et Alt gauche restent des modificateurs.
unsigned host_modifiers_held() {
    const bool altgr = altgr_tenu();
    const bool ctrl = key_vk(VK_RCONTROL) || (key_vk(VK_LCONTROL) && !altgr);
    const bool alt = key_vk(VK_LMENU) || (key_vk(VK_RMENU) && !altgr);
    return (ctrl ? Settings::MODIF_CTRL : 0) | (key_vk(VK_SHIFT) ? Settings::MODIF_SHIFT : 0) | (alt ? Settings::MODIF_ALT : 0);
}

namespace {

// Actions de la manette dont la touche (avec ses modificateurs) est appuyée. Une touche liée sans modificateur compte
// aussi quand d'autres sont tenus (Maj tenu pour un boost, W pour monter) ; mais si la même touche est liée ailleurs
// avec plus de modificateurs, tous tenus, cette combinaison plus précise l'emporte seule (W : stick gauche, Maj+W :
// stick droit). Une touche modificatrice liée seule ne compte pas pendant une combinaison qui se sert d'elle.
void touches_actives(bool actif[Settings::K_NB]) {
    const unsigned* K = settings().keys;
    const unsigned tenus = host_modifiers_held();
    const bool altgr = altgr_tenu();
    bool brut[Settings::K_NB];
    for (int i = 0; i < Settings::K_NB; i++) {
        const unsigned sc = K[i] & 0xFFFF, m = K[i] & Settings::MODIF_MASK;
        // le Ctrl gauche qu'envoie AltGr n'appuie pas une touche liée à Ctrl gauche
        brut[i] = sc && (m & ~tenus) == 0 && key_sc(sc) && !(altgr && sc == 0x1D);
    }
    unsigned servis = 0;   // modificateurs d'une combinaison active
    for (int i = 0; i < Settings::K_NB; i++) {
        actif[i] = brut[i];
        const unsigned m = K[i] & Settings::MODIF_MASK;
        for (int j = 0; j < Settings::K_NB && actif[i]; j++) {
            const unsigned mj = K[j] & Settings::MODIF_MASK;
            if (j != i && brut[j] && (K[j] & 0xFFFF) == (K[i] & 0xFFFF) && mj != m && (mj & m) == m) actif[i] = false;
        }
        if (actif[i]) servis |= m;
    }
    for (int i = 0; i < Settings::K_NB; i++)
        if (actif[i] && !(K[i] & Settings::MODIF_MASK) && (modificateur(K[i] & 0xFFFF) & servis)) actif[i] = false;
}

int32_t axis(bool neg, bool pos) { return (pos ? STICK_MAX : 0) - (neg ? STICK_MAX : 0); }

int32_t dead(int32_t v, int32_t dz) {
    if (v > -dz && v < dz) return 0;
    return std::max(-STICK_MAX, std::min(STICK_MAX, v));
}

// bits de direction déduits d'un stick (seuil à mi-course)
uint64_t stick_dirs(int32_t x, int32_t y, uint64_t base) {
    constexpr int32_t T = STICK_MAX / 2;
    uint64_t b = 0;
    if (x < -T) b |= base << 0;
    if (y > T) b |= base << 1;
    if (x > T) b |= base << 2;
    if (y < -T) b |= base << 3;
    return b;
}

// noms des boutons de RECOMP_KEY_SCRIPT et de RECOMP_INPUT_RECORD ; LSL/LSU/LSR/LSD (RS…) : stick gauche (droit)
// penché à fond à gauche, en haut, à droite, en bas
const struct { const char* n; uint64_t b; } kNomsBoutons[] = {
    {"A", BTN_A}, {"B", BTN_B}, {"X", BTN_X}, {"Y", BTN_Y}, {"L", BTN_L}, {"R", BTN_R}, {"ZL", BTN_ZL},
    {"ZR", BTN_ZR}, {"PLUS", BTN_PLUS}, {"MINUS", BTN_MINUS}, {"LEFT", BTN_LEFT}, {"UP", BTN_UP},
    {"RIGHT", BTN_RIGHT}, {"DOWN", BTN_DOWN}, {"LSTICK", BTN_LSTICK}, {"RSTICK", BTN_RSTICK},
    {"LSL", BTN_LS_LEFT}, {"LSU", BTN_LS_LEFT << 1}, {"LSR", BTN_LS_LEFT << 2}, {"LSD", BTN_LS_LEFT << 3},
    {"RSL", BTN_RS_LEFT}, {"RSU", BTN_RS_LEFT << 1}, {"RSR", BTN_RS_LEFT << 2}, {"RSD", BTN_RS_LEFT << 3}};

// RECOMP_KEY_SCRIPT="40:A,44:-A,50.5:PLUS,50.6:-PLUS" : boutons appuyés (nom) puis relâchés (-nom) aux
// instants donnés, en secondes depuis la première lecture des entrées (comme EDEN_NX2_KEY_SCRIPT de
// Lichii, avec des noms de boutons). Ex. : tenir A 4 s pendant une cinématique la passe.
// RECOMP_KEY_SCRIPT=@fichier : le script est lu dans ce fichier (celui qu'écrit RECOMP_INPUT_RECORD).
uint64_t key_script_buttons(uint64_t ms) {
    struct Ev { uint64_t ms; uint64_t bit; bool down; };
    static const std::vector<Ev> evs = [] {
        std::vector<Ev> v;
        const char* s = getenv("RECOMP_KEY_SCRIPT");
        if (!s) return v;
        std::string all(s), item;
        if (!all.empty() && all[0] == '@') {
            all.clear();
            if (FILE* f = fopen(s + 1, "rb")) {
                char buf[4096];
                for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) all.append(buf, n);
                fclose(f);
            } else {
                HLOG("input", "RECOMP_KEY_SCRIPT: cannot open %s", s + 1);
            }
        }
        size_t pos = 0;
        while (pos <= all.size()) {
            size_t c = all.find(',', pos);
            item = all.substr(pos, c == std::string::npos ? std::string::npos : c - pos);
            pos = c == std::string::npos ? all.size() + 1 : c + 1;
            item.erase(std::remove_if(item.begin(), item.end(), [](char ch) { return isspace((unsigned char)ch); }),
                       item.end());
            const size_t colon = item.find(':');
            if (colon == std::string::npos) continue;
            const double t = atof(item.substr(0, colon).c_str());
            std::string name = item.substr(colon + 1);
            const bool down = name.empty() || name[0] != '-';
            if (!down) name = name.substr(1);
            for (auto& n : kNomsBoutons)
                if (name == n.n) v.push_back({(uint64_t)(t * 1000.0), n.b, down});
        }
        std::stable_sort(v.begin(), v.end(), [](const Ev& a, const Ev& b) { return a.ms < b.ms; });
        HLOG("input", "RECOMP_KEY_SCRIPT: %zu events", v.size());
        return v;
    }();
    uint64_t held = 0;
    for (const Ev& e : evs) {
        if (e.ms > ms) break;
        held = e.down ? (held | e.bit) : (held & ~e.bit);
    }
    return held;
}

// RECOMP_INPUT_RECORD=fichier : chaque bouton (et direction de stick, seuil à mi-course) appuyé ou relâché par le
// joueur est écrit au format de RECOMP_KEY_SCRIPT, au même instant de référence ; rejoué avec
// RECOMP_KEY_SCRIPT=@fichier. Seulement les entrées données au jeu (pas celles du menu en jeu).
void input_record(uint64_t ms, uint64_t buttons) {
    static FILE* f = [] {
        const char* path = getenv("RECOMP_INPUT_RECORD");
        FILE* out = path && *path ? fopen(path, "w") : nullptr;
        if (path && *path) HLOG("input", "RECOMP_INPUT_RECORD: %s%s", path, out ? "" : " (cannot open)");
        return out;
    }();
    static uint64_t prev = 0;
    if (!f || buttons == prev) return;
    for (auto& n : kNomsBoutons)
        if ((buttons ^ prev) & n.b) fprintf(f, "%.3f:%s%s,\n", ms / 1000.0, buttons & n.b ? "" : "-", n.n);
    fflush(f);   // le jeu est souvent quitté par un signal : rien ne doit rester dans le tampon
    prev = buttons;
}

}  // namespace

// RECOMP_KEY_SCRIPT_FRAMES="540:A,564:-A,1440:A,5400:-A" : même syntaxe que RECOMP_KEY_SCRIPT, mais les
// instants sont des numéros d'image — le compteur de présentations nvn::g_frame — non des secondes.
// Mode oracle inter-vitesses : l'état du script devient une fonction pure de l'image en cours de
// production, donc la correspondance image → entrées est identique quelle que soit la cadence de rendu
// (en mode ms, un ralentissement décale systématiquement les événements de centaines d'images : deux
// vitesses ne peuvent pas produire la même simulation). La poussée des échantillons Npad est alors
// déplacée du fil d'entrée (cadence horloge 60 Hz) vers la présentation : svc_hid.cpp écrit exactement
// un échantillon par image, sur le fil du jeu, dans nvnQueuePresentTexture — avant que la production
// de l'image suivante ne lise les entrées, sans dépendre de l'ordonnancement des fils hôtes. Le mode
// ms est inchangé ; si les deux variables sont posées, le mode images prime (le script ms n'est pas
// appliqué à la manette émulée, qui ne recevrait de toute façon plus les poussées du fil d'entrée).
bool frame_script_active() {
    static const bool act = getenv("RECOMP_KEY_SCRIPT_FRAMES") != nullptr;
    return act;
}

uint64_t frame_script_buttons(double frame) {
    struct Ev { double frame; uint64_t bit; bool down; };
    static const std::vector<Ev> evs = [] {
        std::vector<Ev> v;
        const char* s = getenv("RECOMP_KEY_SCRIPT_FRAMES");
        if (!s) return v;
        std::string all(s), item;
        if (!all.empty() && all[0] == '@') {
            all.clear();
            if (FILE* f = fopen(s + 1, "rb")) {
                char buf[4096];
                for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) all.append(buf, n);
                fclose(f);
            } else {
                HLOG("input", "RECOMP_KEY_SCRIPT_FRAMES: cannot open %s", s + 1);
            }
        }
        size_t pos = 0;
        while (pos <= all.size()) {
            size_t c = all.find(',', pos);
            item = all.substr(pos, c == std::string::npos ? std::string::npos : c - pos);
            pos = c == std::string::npos ? all.size() + 1 : c + 1;
            item.erase(std::remove_if(item.begin(), item.end(), [](char ch) { return isspace((unsigned char)ch); }),
                       item.end());
            const size_t colon = item.find(':');
            if (colon == std::string::npos) continue;
            const double t = atof(item.substr(0, colon).c_str());
            std::string name = item.substr(colon + 1);
            const bool down = name.empty() || name[0] != '-';
            if (!down) name = name.substr(1);
            for (auto& n : kNomsBoutons)
                if (name == n.n) v.push_back({t, n.b, down});
        }
        std::stable_sort(v.begin(), v.end(), [](const Ev& a, const Ev& b) { return a.frame < b.frame; });
        HLOG("input", "RECOMP_KEY_SCRIPT_FRAMES: %zu events", v.size());
        return v;
    }();
    uint64_t held = 0;
    for (const Ev& e : evs) {
        if (e.frame > frame) break;
        held = e.down ? (held | e.bit) : (held & ~e.bit);
    }
    return held;
}

// fusion de l'état tenu d'un script (ms ou images) dans la manette : boutons d'abord, puis directions
// de stick penché à fond — sauf si le joueur penche déjà ce stick (comportement repris tel quel du
// mode ms : mêmes lignes que celles que host_poll_input appliquait au script avant cette factorisation)
void apply_script_buttons(HostPad& p, uint64_t script) {
    p.buttons |= script & ~((BTN_LS_LEFT | BTN_RS_LEFT) * 0xF);
    auto dir = [&](uint64_t base, int i) { return (script & base << i) != 0; };
    if (!p.lx && !p.ly) p.lx = axis(dir(BTN_LS_LEFT, 0), dir(BTN_LS_LEFT, 2)), p.ly = axis(dir(BTN_LS_LEFT, 3), dir(BTN_LS_LEFT, 1));
    if (!p.rx && !p.ry) p.rx = axis(dir(BTN_RS_LEFT, 0), dir(BTN_RS_LEFT, 2)), p.ry = axis(dir(BTN_RS_LEFT, 3), dir(BTN_RS_LEFT, 1));
    p.buttons |= stick_dirs(p.lx, p.ly, BTN_LS_LEFT) | stick_dirs(p.rx, p.ry, BTN_RS_LEFT);
}

void host_set_vibration(int side, float amp_low, float freq_low, float amp_high, float freq_high) {
    if (side < 0 || side > 1) return;
    std::lock_guard<std::mutex> lk(g_vib_lk);
    g_vib[side][0] = std::isfinite(amp_low) ? amp_low : 0.0f;
    g_vib[side][1] = freq_low;
    g_vib[side][2] = std::isfinite(amp_high) ? amp_high : 0.0f;
    g_vib[side][3] = freq_high;
    // la première valeur reçue est notée ; RECOMP_INPUT_LOG=1 : les 20 premières
    static const bool log = getenv("RECOMP_INPUT_LOG") != nullptr;
    static const bool trace = getenv("RECOMP_RUMBLE_TRACE") != nullptr;
    g_vib_n++;
    const bool actif = amp_low > 0.0005f || amp_high > 0.0005f;
    if ((trace && actif) || (g_vib_n <= 20 && (log || g_vib_n == 1)))
        HLOG("input", "rumble %s: low %.4f at %.0f Hz, high %.4f at %.0f Hz%s", side ? "right" : "left", amp_low,
             freq_low, amp_high, freq_high, g_vib_n == 1 && !log && !trace ? " (first value from the game)" : "");
}

HostPad host_poll_input() {
    std::call_once(g_once, init);
    HostPad p;
    if (gfx_window_focused()) {
        const unsigned* K = settings().keys;   // une touche par action (recomp.ini, page Contrôles du launcher)
        // actions appuyées : touches du clavier (et leurs combinaisons), puis entrées de la souris en mode souris
        // (hle_kbm.cpp), chacune donnée à une action de la manette (bouton, direction d'un stick, SL, SR)
        bool actif[Settings::K_NB];
        touches_actives(actif);
        const uint32_t souris = kbm_mouse_buttons();
        for (int i = 0; i < Settings::M_NB; i++)
            if ((souris >> i & 1) && settings().mouse_buttons[i] >= 0) actif[settings().mouse_buttons[i]] = true;
        for (int i = 0; i <= Settings::K_RIGHT; i++)
            if (actif[i]) p.buttons |= kBoutons[i];
        for (int i = Settings::K_LSL; i <= Settings::K_RSR; i++)
            if (actif[i]) p.buttons |= BTN_LEFT_SL << (i - Settings::K_LSL);
        // touches de confort des menus, sauf si le joueur a donné cette touche à une action (seule ou en combinaison)
        auto libre = [&](unsigned sc) {
            for (int i = 0; i < Settings::K_NB; i++)
                if ((K[i] & 0xFFFF) == sc) return false;
            return true;
        };
        if (libre(0x1C) && libre(0xE01C) && key_vk(VK_RETURN)) p.buttons |= BTN_A;   // Entrée, et celle du pavé
        if (libre(0x0E) && key_vk(VK_BACK)) p.buttons |= BTN_B;
        if (libre(0x01) && key_vk(VK_ESCAPE)) p.buttons |= BTN_PLUS;
        if (libre(0x0F) && key_vk(VK_TAB)) p.buttons |= BTN_MINUS;
        p.lx = axis(actif[Settings::K_LS_LEFT], actif[Settings::K_LS_RIGHT]);
        p.ly = axis(actif[Settings::K_LS_DOWN], actif[Settings::K_LS_UP]);
        p.rx = axis(actif[Settings::K_RS_LEFT], actif[Settings::K_RS_RIGHT]);
        p.ry = axis(actif[Settings::K_RS_DOWN], actif[Settings::K_RS_UP]);
    }
    // Manette XInput lue seulement quand la fenêtre du jeu est active, comme le clavier : sinon une partie
    // jouée ailleurs avec la même manette pilotait aussi le jeu (le 2026-11-09, 17 appuis sur Start =
    // « + » pendant un test en arrière-plan avaient mis la cinématique en pause).
    // RECOMP_BACKGROUND_INPUT=1 : manette lue même sans le focus (ancien comportement).
    static const bool background = getenv("RECOMP_BACKGROUND_INPUT") != nullptr;
    const bool lire = background || gfx_window_focused();
    auto mix = [](int32_t a, int32_t b) { return a ? a : b; };   // le clavier prime
    // pour le menu en jeu (menu.h) : entrées des manettes par position (un bit par Settings::P_*), sans les réglages du
    // joueur, et stick gauche de la première manette qui le penche
    uint32_t brut = 0;
    int32_t brut_lx = 0, brut_ly = 0;
    if (g_sdl) {
        static int tour = 0;
#ifdef _WIN32
        sdl::PumpEvents();
#endif   // (Linux : les événements de SDL sont traités par le fil principal, present.cpp)
        if (++tour % 30 == 0) suivre_pads();
        sdl::UpdateGamepads();
        for (Pad& pd : g_pads) {
            if (!lire) break;
            p.xinput = true;
            // chaque bouton de la Switch : l'entrée choisie (settings().pad ; par défaut, la disposition par position)
            for (int i = 0; i < Settings::PAD_NB; i++)
                if (entree_sdl(pd.g, settings().pad[i])) p.buttons |= kBoutons[i];
            for (int e = Settings::P_SUD; e < Settings::P_NB; e++)
                if (entree_sdl(pd.g, e)) brut |= 1u << e;
            // SDL : y positif vers le bas ; Switch : vers le haut
            auto ax = [&](int a, bool inv, int32_t dz) {
                int32_t v = sdl::GetGamepadAxis(pd.g, a);
                if (inv) v = -v;
                return dead(std::max(-STICK_MAX, std::min(STICK_MAX, v)), dz);
            };
            p.lx = mix(p.lx, ax(sdl::LEFTX, false, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE));
            p.ly = mix(p.ly, ax(sdl::LEFTY, true, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE));
            p.rx = mix(p.rx, ax(sdl::RIGHTX, false, XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE));
            p.ry = mix(p.ry, ax(sdl::RIGHTY, true, XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE));
            brut_lx = mix(brut_lx, ax(sdl::LEFTX, false, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE));
            brut_ly = mix(brut_ly, ax(sdl::LEFTY, true, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE));
        }
    }
    appliquer_vibrations(lire && !menu::ouvert());   // pas de vibrations pendant que le menu en jeu est ouvert
#ifdef _WIN32
    XINPUT_STATE st{};
    if (!g_sdl && g_xget && lire && g_xget(0, &st) == ERROR_SUCCESS) {
        p.xinput = true;
        const uint32_t e = entrees_xinput(st.Gamepad);   // mêmes réglages que les manettes SDL
        for (int i = 0; i < Settings::PAD_NB; i++)
            if (settings().pad[i] && (e >> settings().pad[i] & 1)) p.buttons |= kBoutons[i];
        p.lx = mix(p.lx, dead(st.Gamepad.sThumbLX, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE));
        p.ly = mix(p.ly, dead(st.Gamepad.sThumbLY, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE));
        p.rx = mix(p.rx, dead(st.Gamepad.sThumbRX, XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE));
        p.ry = mix(p.ry, dead(st.Gamepad.sThumbRY, XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE));
        brut = e;
        brut_lx = dead(st.Gamepad.sThumbLX, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE);
        brut_ly = dead(st.Gamepad.sThumbLY, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE);
    }
#endif
    // Menu en jeu : il lit la manette lui-même (le clavier lui vient de la fenêtre) ; ouvert, le jeu ne reçoit rien, et
    // rien non plus juste après sa fermeture tant qu'un bouton reste appuyé (celui qui l'a fermé ne passe pas au jeu).
    menu::manette(brut, brut_lx, brut_ly);
    if (menu::masquer((p.buttons & 0xFFFF) == 0)) {
        const bool branchee = p.xinput;
        p = HostPad{};
        p.xinput = branchee;
    }
    // diagnostic : RECOMP_AUTOPRESS=1 appuie sur A 100 ms toutes les 2 s (tests sans écran) ;
    // RECOMP_AUTOPRESS_UNTIL=s : seulement pendant les s premières secondes (écran titre), le jeu se
    // déroule ensuite sans passer les cinématiques
    static const bool autopress = getenv("RECOMP_AUTOPRESS") != nullptr;
    static const long press_until = getenv("RECOMP_AUTOPRESS_UNTIL") ? atol(getenv("RECOMP_AUTOPRESS_UNTIL")) : -1;
    static const uint64_t t_first = GetTickCount64();
    bool pressing = autopress || (press_until >= 0 && GetTickCount64() - t_first < (uint64_t)press_until * 1000);
    const uint64_t ms = GetTickCount64() - t_first;
    input_record(ms, p.buttons | stick_dirs(p.lx, p.ly, BTN_LS_LEFT) | stick_dirs(p.rx, p.ry, BTN_RS_LEFT));
    if (pressing && (GetTickCount64() % 2000) < 100) p.buttons |= BTN_A;
    // mode images : le script ms n'est pas appliqué — la manette émulée est alors alimentée image par
    // image à la présentation (svc_hid.cpp), non par les poussées horloge du fil d'entrée
    const uint64_t script = frame_script_active() ? 0 : key_script_buttons(ms);
    apply_script_buttons(p, script);
    // Chord de la fenêtre de débogage du moteur : ZL+ZR tenus, X en front montant. Le chord manette
    // interne du jeu est mort en version vendue (vérifié en jeu 2026-12-17 : ZL+ZR+X laisse X produire
    // son effet normal et rien ne s'ouvre) — c'est donc le port qui détecte la combinaison sur l'état
    // final de la manette (clavier, manette physique et script y sont déjà fusionnés) et pose
    // l'impulsion que le composant consomme au site A2b (correctifs.txt).
    if (settings().debug_menu) {
        static uint64_t avant = 0;
        const bool zlzr = (p.buttons & BTN_ZL) && (p.buttons & BTN_ZR);
        if (zlzr && (p.buttons & BTN_X) && !(avant & BTN_X)) port_debug_toggle_pulse();
        avant = p.buttons;
    }
    return p;
}

}  // namespace hos
