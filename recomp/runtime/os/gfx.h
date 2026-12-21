// HLE graphique : interface entre la couche NVN (hle_gfx.cpp) et la présentation hôte (present.cpp).
#pragma once
#include "hos.h"

#include <cstring>
#include <cstdlib>

namespace hos {

void gfx_open_window(int width, int height);           // crée la fenêtre hôte (une fois)
void gfx_present(const float rgba[4], uint64_t frame);  // présente une image (cadencée à 60 Hz)
bool gfx_window_focused();                              // la fenêtre hôte a le focus clavier
void* gfx_window_handle();                             // HWND (moteur Vulkan) ; Linux : SDL_Window*
#ifndef _WIN32
// Linux (present.cpp, SDL3) : boucle d'événements du fil principal tant que fini(arg) est faux (run_main_thread) ;
// extensions d'instance Vulkan et surface de la fenêtre ; taille de la fenêtre en pixels
void gfx_boucle_principale(bool (*fini)(void*), void* arg);
#ifdef __APPLE__
// Loader selected by SDL for the live window; waits for video initialization.
void (*gfx_vk_get_proc())();
// P1-T3 driver-selection seam: RECOMP_VULKAN_DRIVER = auto|moltenvk-direct|loader-moltenvk|loader-kk
// (unset/empty = auto). Returns 0 auto, 1 moltenvk-direct, 2 loader-moltenvk, 3 loader-kk, -1 unknown.
// Explicit arms pin the dispatch dylib as an ABSOLUTE path in RECOMP_MOLTENVK_PATH (arm 1) or
// RECOMP_VULKAN_LOADER_PATH (arms 2-3); *libpath receives it. A missing/empty pin in an explicit arm
// is a hard launch failure, never a fallback to another backend — callers must fail, not substitute.
inline int gfx_vulkan_driver_arm(const char** libpath) {
    if (libpath) *libpath = nullptr;
    const char* mode = getenv("RECOMP_VULKAN_DRIVER");
    if (!mode || !*mode || !strcmp(mode, "auto")) return 0;
    if (!strcmp(mode, "moltenvk-direct")) {
        if (libpath) *libpath = getenv("RECOMP_MOLTENVK_PATH");
        return 1;
    }
    if (!strcmp(mode, "loader-moltenvk")) {
        if (libpath) *libpath = getenv("RECOMP_VULKAN_LOADER_PATH");
        return 2;
    }
    if (!strcmp(mode, "loader-kk")) {
        if (libpath) *libpath = getenv("RECOMP_VULKAN_LOADER_PATH");
        return 3;
    }
    return -1;
}
inline const char* gfx_vulkan_driver_arm_name(int arm) {
    return arm == 0 ? "auto" : arm == 1 ? "moltenvk-direct" : arm == 2 ? "loader-moltenvk"
           : arm == 3 ? "loader-kk" : "invalid";
}
#endif
bool gfx_vk_extensions(std::vector<const char*>& ext);
bool gfx_vk_surface(void* instance, void* gipa, uint64_t* surface);
void gfx_window_pixels(int* w, int* h);
#endif
void gfx_status(const char* text);                     // état affiché dans le titre de la fenêtre (avant la 1re image)
void gfx_count_frame(uint64_t frame);
// écran virtuel (hle_gfx.cpp) : période de vblank en ticks du compteur invité (31,25 MHz), image affichée à un vblank
uint64_t vi_vblank_period();
// Écran principal de l'hôte, mesuré une fois (fil principal, dès la vidéo prête ; present.cpp) :
// points (pixels ÷ mise à l'échelle, RECOMP_DPI l'outrepasse : essais, réglage auto conservateur),
// pixels réels du bureau (grille de présentation du plafond de résolution) et densité (1 : grille
// native ; > 1 : Retina/mode mis à l'échelle, « exact » ambigu, l'auto+auto reste conservateur).
void gfx_screen_size(int* w, int* h);
void gfx_screen_pixels(int* w, int* h);
float gfx_screen_density();
// Écran virtuel annoncé au jeu (hle_gfx.cpp) : taille finale du réglage resolution et du format,
// après le plafond et l'alignement. Rend vrai s'il est plus large que 16:9.
bool gfx_virtual_display(int* w, int* h);
void vi_frame_displayed(uint64_t frame, uint64_t queued_tick, uint64_t shown_tick);                  // compteur img/s quand Vulkan présente

// Entrées hôte (input.cpp) : clavier (si la fenêtre a le focus) + première manette XInput,
// dans la convention Switch (bits nn::hid::NpadButton, sticks ±32767, haut = +y).
struct HostPad {
    uint64_t buttons = 0;
    int32_t lx = 0, ly = 0, rx = 0, ry = 0;
    bool xinput = false;   // une manette XInput est branchée
};
HostPad host_poll_input();
// Mode oracle inter-vitesses (input.cpp) : RECOMP_KEY_SCRIPT_FRAMES, script d'entrées indexé sur le
// compteur de présentations nvn::g_frame — voir input.cpp. frame_script_active : le mode est posé ;
// frame_script_buttons : boutons tenus du script à l'image n ; apply_script_buttons : fusion d'un état
// tenu de script dans une manette (partagée par les modes ms et images).
bool frame_script_active();
uint64_t frame_script_buttons(double frame);
void apply_script_buttons(HostPad& p, uint64_t script);
// svc_hid.cpp : poussée frame-synchrone d'un échantillon Npad à la présentation de l'image n
// (appelée par nvnQueuePresentTexture, hle_gfx.cpp) ; sans effet hors mode RECOMP_KEY_SCRIPT_FRAMES.
void hid_frame_sample(uint64_t frame);
// Souris de l'hôte pour la souris USB émulée (svc_hid.cpp ; menus de débogage du jeu, qui se
// pilotent à la souris) : curseur dans la fenêtre en pixels, boutons (bit 0 gauche, 1 droit,
// 2 milieu), molette en crans accumulés depuis l'appel précédent (consommés par la lecture).
struct HostMouse {
    float x = 0, y = 0;
    bool inside = false;       // curseur dans la fenêtre (position significative)
    uint32_t buttons = 0;
    float wheel = 0;
};
HostMouse host_poll_mouse();
// Vibration envoyée par le jeu (svc_hid.cpp, nn::hid::SendVibrationValue) pour un côté de la manette (0 gauche,
// 1 droite) : amplitudes 0..1 et fréquences (Hz) des bandes basse et haute ; appliquée par input.cpp à 60 Hz.
void host_set_vibration(int side, float amp_low, float freq_low, float amp_high, float freq_high);
// Souris du jeu (hle_kbm.cpp, réglage mouse_keyboard) : Raw Input enregistré à la création de la fenêtre ; messages de la
// fenêtre qui la concernent (vrai : traité, *res est la réponse) ; boutons de la souris appuyés pendant la capture
// (bits Settings::M_GAUCHE…, 0 hors capture), que input.cpp change en boutons de la manette.
void kbm_window_created(void* hwnd);
bool kbm_wndproc(void* hwnd, unsigned msg, uintptr_t wp, intptr_t lp, intptr_t* res);
uint32_t kbm_mouse_buttons();
void kbm_release();   // (aussi dans hos.h) curseur de Windows rendu s'il est retenu, avant de terminer le processus
// Ctrl, Maj, Alt tenus (Settings::MODIF_*, input.cpp) ; AltGr ne compte ni comme Ctrl ni comme Alt
unsigned host_modifiers_held();

}  // namespace hos
