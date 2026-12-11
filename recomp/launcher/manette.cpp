// Manettes dans le launcher (page Contrôles, onglet Manette, 2026-11-12) : SDL3.dll, la même que le jeu (outils\sdl3,
// launcher/outils.py), chargée à l'exécution quand l'onglet s'ouvre ; SDL est arrêté quand l'onglet se ferme ou que le
// jeu démarre, pour que les manettes soient au jeu seul. Sert à voir la manette réagir sur le dessin de l'onglet, et à
// donner un bouton à une action en l'appuyant. Les entrées sont repérées par leur position, comme dans le jeu
// (runtime/os/input.cpp : mêmes indices, EntreePad = Settings::P_*).
#include "lanceur.h"

#include <cstdlib>
#include <fstream>
#include <type_traits>
#ifndef _WIN32
#include <dlfcn.h>
#include <initializer_list>
#endif

namespace lz {
namespace {

// ---------------------------------------------------------------- SDL3 (prototypes de l'ABI stable de SDL 3)
namespace sdl {
struct Gamepad;
typedef uint32_t JoystickID;
constexpr uint32_t INIT_GAMEPAD = 0x2000;
constexpr int LEFT_TRIGGER = 4, RIGHT_TRIGGER = 5;   // SDL_GamepadAxis
constexpr int BOUTONS = 21;                         // SDL_GAMEPAD_BUTTON_SOUTH … TOUCHPAD
bool (*Init)(uint32_t);
void (*Quit)();
bool (*SetHint)(const char*, const char*);
int (*GetVersion)();
void (*PumpEvents)();
void (*UpdateGamepads)();
JoystickID* (*GetGamepads)(int*);
Gamepad* (*OpenGamepad)(JoystickID);
void (*CloseGamepad)(Gamepad*);
bool (*GetGamepadButton)(Gamepad*, int);
int16_t (*GetGamepadAxis)(Gamepad*, int);
const char* (*GetGamepadName)(Gamepad*);
int (*GetGamepadType)(Gamepad*);
void (*Free)(void*);
}  // namespace sdl

struct Pad {
    sdl::Gamepad* g = nullptr;
    sdl::JoystickID id = 0;
};
EtatManettes g_etat;
HMODULE g_lib = nullptr;
bool g_tente = false;   // chargement de SDL3.dll essayé (une fois par lancement du launcher)
bool g_init = false;    // SDL_Init fait (onglet ouvert)
bool g_refus = false;   // SDL_Init a échoué : pas de nouvel essai avant la fermeture de l'onglet
std::vector<Pad> g_pads;
unsigned g_tour = 0;
bool g_branchee = false;        // une manette est branchée (manette_branchee, une fois par seconde)
ULONGLONG g_prochaine_vue = 0;  // prochaine détection

// Une manette est-elle branchée ? Détection légère, sans SDL (revue de la PR #57 : SDL ne doit pas être chargé chez
// un joueur sans manette, ni pendant une construction si aucune n'est branchée). Windows : périphériques d'entrée
// (Raw Input) de type joystick ou manette (page HID 1, usage 4 ou 5), ce que sont les manettes Xbox (XInput), PlayStation
// et Nintendo. Linux : /proc/bus/input/devices, un périphérique qui a les boutons d'une manette (BTN_GAMEPAD, 0x130)
// ou d'un joystick (BTN_JOYSTICK, 0x120), la règle de udev (ID_INPUT_JOYSTICK).
bool manette_branchee() {
#ifdef _WIN32
    UINT n = 0;
    if (GetRawInputDeviceList(nullptr, &n, sizeof(RAWINPUTDEVICELIST)) != 0 || n == 0) return false;
    std::vector<RAWINPUTDEVICELIST> liste(n);
    const UINT lu = GetRawInputDeviceList(liste.data(), &n, sizeof(RAWINPUTDEVICELIST));
    if (lu == (UINT)-1) return false;
    for (UINT i = 0; i < lu; i++) {
        if (liste[i].dwType != RIM_TYPEHID) continue;
        RID_DEVICE_INFO info{};
        info.cbSize = sizeof info;
        UINT t = sizeof info;
        if (GetRawInputDeviceInfoW(liste[i].hDevice, RIDI_DEVICEINFO, &info, &t) == (UINT)-1) continue;
        if (info.hid.usUsagePage == 1 && (info.hid.usUsage == 4 || info.hid.usUsage == 5)) return true;
    }
    return false;
#else
    std::ifstream f("/proc/bus/input/devices");
    std::string l;
    while (std::getline(f, l)) {
        if (l.rfind("B: KEY=", 0) != 0) continue;
        // mots hexadécimaux de 64 bits, le plus fort d'abord : le bit k est dans le mot (nombre - 1 - k / 64)
        std::vector<unsigned long long> mots;
        const char* p = l.c_str() + 7;
        char* fin = nullptr;
        for (unsigned long long v = strtoull(p, &fin, 16); fin != p; v = strtoull(p, &fin, 16)) {
            mots.push_back(v);
            p = fin;
        }
        auto bit = [&](unsigned k) {
            const size_t m = k / 64;
            return m < mots.size() && (mots[mots.size() - 1 - m] >> (k % 64) & 1);
        };
        if (bit(0x130) || bit(0x120)) return true;
    }
    return false;
#endif
}

// SDL3.dll : à côté du jeu, puis dans les outils du paquet (<racine>\outils\sdl3), puis dans ceux des sources
// (recomp\outils\sdl3), comme le jeu (input.cpp, chercher_sdl)
bool charger() {
    if (g_tente) return g_lib != nullptr;
    g_tente = true;
#ifndef _WIN32
    // Linux : SDL3 est déjà dans le launcher (fenêtre) ; SDL_Quit l'arrêterait toute : seul le sous-système des
    // manettes est arrêté (sdl::Quit, plus bas)
    g_lib = dlopen(nullptr, RTLD_NOW);   // le programme et ses bibliothèques (RTLD_DEFAULT vaut 0 : « absent »)
    if (g_lib && !GetProcAddress(g_lib, "SDL_Init")) g_lib = nullptr;
    if (g_lib) jlog(L"controllers: SDL3 of the launcher");
    for (const std::wstring& c : std::initializer_list<std::wstring>{}) {
#else
    for (const std::wstring& c : {g.jeu + L"\\SDL3.dll", g.dossier_exe + L"\\outils\\sdl3\\SDL3.dll",
                                  g.recomp + L"\\outils\\sdl3\\SDL3.dll"}) {
#endif
        if (GetFileAttributesW(c.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        g_lib = LoadLibraryExW(c.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (g_lib) {
            jlog(L"controllers: SDL3 loaded from %ls", c.c_str());
            break;
        }
    }
    if (!g_lib) {
#ifdef _WIN32
        jlog(L"controllers: SDL3.dll not found (outils\\sdl3): buttons changed with the arrows only");
#else
        jlog(L"controllers: SDL3 functions not found in the launcher: buttons changed with the arrows only");
#endif
        return false;
    }
    bool ok = true;
    auto f = [&](auto& p, const char* n) {
        p = reinterpret_cast<std::remove_reference_t<decltype(p)>>((void*)GetProcAddress(g_lib, n));
        ok = ok && p;
    };
    f(sdl::Init, "SDL_Init");
    f(sdl::Quit, "SDL_Quit");
    f(sdl::SetHint, "SDL_SetHint");
    f(sdl::GetVersion, "SDL_GetVersion");
    f(sdl::PumpEvents, "SDL_PumpEvents");
    f(sdl::UpdateGamepads, "SDL_UpdateGamepads");
    f(sdl::GetGamepads, "SDL_GetGamepads");
    f(sdl::OpenGamepad, "SDL_OpenGamepad");
    f(sdl::CloseGamepad, "SDL_CloseGamepad");
    f(sdl::GetGamepadButton, "SDL_GetGamepadButton");
    f(sdl::GetGamepadAxis, "SDL_GetGamepadAxis");
    f(sdl::GetGamepadName, "SDL_GetGamepadName");
    f(sdl::GetGamepadType, "SDL_GetGamepadType");
    f(sdl::Free, "SDL_free");
#ifndef _WIN32
    static void (*quitter_sous_systeme)(uint32_t) = nullptr;
    f(quitter_sous_systeme, "SDL_QuitSubSystem");
    sdl::Quit = [] { quitter_sous_systeme(sdl::INIT_GAMEPAD); };
#endif
    if (!ok || sdl::GetVersion() / 1000000 != 3) {
#ifdef _WIN32
        jlog(L"controllers: SDL3.dll not usable (missing functions or not version 3)");
#else
        jlog(L"controllers: SDL3 not usable (missing functions or not version 3)");
#endif
        FreeLibrary(g_lib);
        g_lib = nullptr;
        return false;
    }
    return true;
}

// SDL_GamepadType → famille de la manette (noms des boutons)
int famille(int type) {
    if (type == 2 || type == 3) return 1;   // Xbox 360, Xbox One / Series
    if (type >= 4 && type <= 6) return 2;   // PS3, PS4, PS5
    if (type >= 7 && type <= 11) return 3;  // Switch Pro, Joy-Con (gauche, droit, paire), GameCube
    return 0;
}

// Manettes branchées ou débranchées : ouvertes et fermées ici ; la première donne le nom et la famille affichés
void suivre() {
    int n = 0;
    sdl::JoystickID* ids = sdl::GetGamepads(&n);
    std::vector<sdl::JoystickID> vus;
    if (ids) {
        vus.assign(ids, ids + n);
        sdl::Free(ids);
    }
    for (size_t i = 0; i < g_pads.size();) {
        bool la = false;
        for (sdl::JoystickID id : vus) la |= id == g_pads[i].id;
        if (la) {
            i++;
            continue;
        }
        sdl::CloseGamepad(g_pads[i].g);
        g_pads.erase(g_pads.begin() + (std::ptrdiff_t)i);
    }
    for (sdl::JoystickID id : vus) {
        bool deja = false;
        for (const Pad& p : g_pads) deja |= p.id == id;
        if (deja) continue;
        Pad p;
        p.g = sdl::OpenGamepad(id);
        if (!p.g) continue;
        p.id = id;
        g_pads.push_back(p);
        const char* nom = sdl::GetGamepadName(p.g);
        jlog(L"controllers: %ls connected (type %d)", wide(nom ? nom : "?").c_str(), sdl::GetGamepadType(p.g));
    }
    g_etat.nb = (int)g_pads.size();
    g_etat.nom.clear();
    g_etat.famille = 0;
    g_etat.type = -1;
    if (!g_pads.empty()) {
        const char* nom = sdl::GetGamepadName(g_pads[0].g);
        g_etat.nom = wide(nom ? nom : "?");
        g_etat.type = sdl::GetGamepadType(g_pads[0].g);
        g_etat.famille = famille(g_etat.type);
    }
}

}  // namespace

const EtatManettes& manettes() { return g_etat; }

void manettes_lire() {
    // SDL seulement quand une manette est branchée (ou sur l'onglet Manette, qui dit s'il en voit une) ; arrêté quand
    // la dernière est débranchée. LANCEUR_MANETTES_TOUJOURS=1 : lues dès l'ouverture, comme avant.
    static const bool toujours = getenv("LANCEUR_MANETTES_TOUJOURS") && *getenv("LANCEUR_MANETTES_TOUJOURS") == '1';
    const ULONGLONG t = GetTickCount64();
    if (!toujours && t >= g_prochaine_vue) {
        g_prochaine_vue = t + 1000;
        const bool b = manette_branchee();
        if (b != g_branchee) jlog(b ? L"controllers: one plugged in" : L"controllers: none plugged in");
        g_branchee = b;
    }
    if (!toujours && !g_branchee && !(g.page == Page::Controles && g.onglet_controles == 1)) {
        if (g_init) manettes_fermer();
        g_etat = EtatManettes{};
        return;
    }
    if (!g_init) {
        if (g_refus || !charger()) {
            g_etat = EtatManettes{};
            return;
        }
        // comme le jeu (input.cpp) : pas de fenêtre SDL, détection des branchements dans un fil de SDL ; Joy-Con réunis
        // par paire, un Joy-Con seul à l'horizontale
        sdl::SetHint("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1");
        sdl::SetHint("SDL_JOYSTICK_THREAD", "1");
        sdl::SetHint("SDL_JOYSTICK_HIDAPI_COMBINE_JOY_CONS", "1");
        sdl::SetHint("SDL_JOYSTICK_HIDAPI_VERTICAL_JOY_CONS", "0");
        if (!sdl::Init(sdl::INIT_GAMEPAD)) {
            jlog(L"controllers: SDL_Init failed");
            g_refus = true;
            g_etat = EtatManettes{};
            return;
        }
        g_init = true;
        g_tour = 0;
    }
    sdl::PumpEvents();
    if (g_tour++ % 15 == 0) suivre();   // branchements : quatre fois par seconde
    sdl::UpdateGamepads();
    uint32_t m = 0;
    for (const Pad& p : g_pads) {
        for (int b = 0; b < sdl::BOUTONS; b++)
            if (sdl::GetGamepadButton(p.g, b)) m |= 1u << (P_SUD + b);
        if (sdl::GetGamepadAxis(p.g, sdl::LEFT_TRIGGER) > 8000) m |= 1u << P_GACHETTE_G;   // quart de course, comme le jeu
        if (sdl::GetGamepadAxis(p.g, sdl::RIGHT_TRIGGER) > 8000) m |= 1u << P_GACHETTE_D;
    }
    g_etat.sdl = true;
    g_etat.appuyees = m;
    // sticks de la première manette (le dessin les fait bouger), petite zone morte
    for (int a = 0; a < 4; a++) {
        const float v = g_pads.empty() ? 0.f : sdl::GetGamepadAxis(g_pads[0].g, a) / 32767.f;
        g_etat.axes[a] = v > -0.08f && v < 0.08f ? 0.f : (v < -1.f ? -1.f : v > 1.f ? 1.f : v);
    }
}

void manettes_fermer() {
    g_refus = false;
    if (!g_init) return;
    for (const Pad& p : g_pads) sdl::CloseGamepad(p.g);
    g_pads.clear();
    sdl::Quit();   // SDL3.dll reste chargée : l'onglet peut se rouvrir
    g_init = false;
    g_etat = EtatManettes{};
}

std::wstring nom_entree(int e, int f) {
    // familles : 0 inconnue (Xbox / PlayStation), 1 Xbox, 2 PlayStation, 3 Nintendo
    auto choix = [f](const wchar_t* x, const wchar_t* ps, const wchar_t* n, const wchar_t* deux) {
        return std::wstring(f == 1 ? x : f == 2 ? ps : f == 3 ? n : deux);
    };
    switch (e) {
    case P_AUCUNE: return T("pad_aucun");
    case P_SUD: return choix(L"A", L"✕", L"B", L"A / ✕");
    case P_EST: return choix(L"B", L"○", L"A", L"B / ○");
    case P_OUEST: return choix(L"X", L"□", L"Y", L"X / □");
    case P_NORD: return choix(L"Y", L"△", L"X", L"Y / △");
    case P_BACK: return choix(L"Back", L"Share", L"−", L"Back / Share");
    case P_GUIDE: return choix(L"Xbox", L"PS", L"Home", L"Xbox / PS");
    case P_START: return choix(L"Start", L"Options", L"+", L"Start / Options");
    case P_STICK_G: return choix(L"LS", L"L3", T("pad_stick_g"), L"LS / L3");
    case P_STICK_D: return choix(L"RS", L"R3", T("pad_stick_d"), L"RS / R3");
    case P_EPAULE_G: return choix(L"LB", L"L1", L"L", L"LB / L1");
    case P_EPAULE_D: return choix(L"RB", L"R1", L"R", L"RB / R1");
    case P_HAUT: return std::wstring(T("pad_croix")) + L" ↑";
    case P_BAS: return std::wstring(T("pad_croix")) + L" ↓";
    case P_GAUCHE: return std::wstring(T("pad_croix")) + L" ←";
    case P_DROITE: return std::wstring(T("pad_croix")) + L" →";
    case P_MISC1: return choix(L"Share", T("pad_micro"), L"Capture", L"Share / Capture");
    case P_PALETTE_D1: return f == 1 ? L"P1" : std::wstring(T("pad_palette_d")) + L"1";
    case P_PALETTE_G1: return f == 1 ? L"P3" : std::wstring(T("pad_palette_g")) + L"1";
    case P_PALETTE_D2: return f == 1 ? L"P2" : std::wstring(T("pad_palette_d")) + L"2";
    case P_PALETTE_G2: return f == 1 ? L"P4" : std::wstring(T("pad_palette_g")) + L"2";
    case P_PAVE: return T("pad_pave");
    case P_GACHETTE_G: return choix(L"LT", L"L2", L"ZL", L"LT / L2");
    case P_GACHETTE_D: return choix(L"RT", L"R2", L"ZR", L"RT / R2");
    default: return L"?";
    }
}

}  // namespace lz
