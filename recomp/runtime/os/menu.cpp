// Menu en jeu : voir menu.h. Ce fichier tient les lignes du menu, ses entrées (clavier, manette, souris) et son dessin
// sur les listes de Dear ImGui ; il ne dépend ni de Windows ni de Vulkan (services de l'hôte : menu.h, espace hote).
//
// Haut et Bas choisissent une ligne, Gauche et Droite changent sa valeur, Q et E (L et R à la manette) changent
// d'onglet, Entrée (le bouton donné à A) valide ou ouvre une page, Échap (le bouton donné à B) revient ou ferme.
// Souris : la ligne sous le curseur est choisie ; un clic sur un onglet le montre, sur la moitié gauche ou droite d'une
// valeur la change, sur la piste d'un curseur le règle ; la molette fait défiler ; un clic droit revient. Le dessin
// note la place de chaque élément (g_zones) et la souris est essayée contre ces places.
//
// Les réglages qui valent tout de suite sont écrits dans les réglages en service (settings_vivants) ; ceux que le jeu
// ne lit qu'au démarrage sont marqués « au prochain lancement » tant que leur valeur n'est pas celle du départ. Tout
// ce que le joueur a changé est écrit dans recomp.ini à la fermeture du menu (settings_enregistrer).
#include "menu.h"

#include "audio_out.h"
#include "menu_ui.h"
#include "settings.h"
#include "ui_mods.h"
#ifdef _WIN32
#include "renhdrum_recomp_bridge.h"
#endif

#include <algorithm>
#include <atomic>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>
#include <string>
#include <iterator>
#include <unordered_map>
#include <vector>

namespace hos {
namespace menu {
namespace {

// touches virtuelles de Windows que le menu lit (winuser.h, VK_*)
enum : unsigned {
    TV_RETOUR = 0x08, TV_TAB = 0x09, TV_ENTREE = 0x0D, TV_ECHAP = 0x1B, TV_ESPACE = 0x20, TV_PAGE_HAUT = 0x21,
    TV_PAGE_BAS = 0x22, TV_GAUCHE = 0x25, TV_HAUT = 0x26, TV_DROITE = 0x27, TV_BAS = 0x28, TV_INSER = 0x2D,
    TV_SUPPR = 0x2E, TV_E = 0x45, TV_Q = 0x51, TV_F1 = 0x70, TV_F2 = 0x71,
};
constexpr unsigned SC_INSER = 0xE052;   // scancode de la touche Inser

// ---------------------------------------------------------------- textes (français, anglais)
struct Texte {
    const char* cle;
    const char* fr;
    const char* en;
};
const Texte TEXTES[] = {
    {"titre", "RÉGLAGES", "SETTINGS"},
    {"jeu_nom", "STARFOX REMAKE  [RECOMPILED]", "STARFOX REMAKE  [RECOMPILED]"},
    {"o_graphismes", "GRAPHISMES", "GRAPHICS"},
    {"o_controles", "CONTRÔLES", "CONTROLS"},
    {"o_jeu", "JEU", "GAME"},
    {"p_manette", "BOUTONS DE LA MANETTE", "CONTROLLER BUTTONS"},
    {"p_clavier", "TOUCHES DU CLAVIER", "KEYBOARD KEYS"},
#ifdef _WIN32
    {"p_hdr", "RÉGLAGES HD RUMBLE", "HD RUMBLE SETTINGS"},
#endif
    // graphismes
    {"aff", "Affichage", "Display"},
    {"aff_plein", "Plein écran", "Full screen"},
    {"aff_fenetre", "Fenêtré", "Windowed"},
    {"aff_aide", "Plein écran sans bordure, image pixel pour pixel, ou fenêtre. Alt+Entrée et F11 basculent aussi.",
     "Borderless full screen, pixel for pixel, or a window. Alt+Enter and F11 toggle it too."},
    {"res", "Résolution", "Resolution"},
    {"res_auto", "Auto (écran)", "Auto (screen)"},
    {"res_aide", "Taille de l'image que le jeu dessine. Auto : celle de votre écran.",
     "Size of the picture the game draws. Auto: your screen's."},
    {"hz", "Images par seconde", "Frames per second"},
    {"hz_aide", "Cadence du jeu. 90 à 165 ne sont pas encore stables.", "The game's frame rate. 90 to 165 are not stable yet."},
    {"cadence", "Cadence régulière", "Frame pacing"},
    {"cadence_aide", "Chaque image est montrée à un instant fixe, pour un défilement régulier. À désactiver si l'image saccade.",
     "Each frame is shown at a fixed instant, for smooth scrolling. Turn it off if the picture stutters."},
    {"brouillard", "Brouillard", "Fog"},
    {"brouillard_aide", "Brouillard volumétrique du jeu. Désactivé : bien plus rapide sur une petite carte graphique (Steam Deck).",
     "The game's volumetric fog. Off: much faster on a small graphics card (Steam Deck)."},
    {"souris_vitesse", "Vitesse de la souris", "Mouse speed"},
    {"souris_vitesse_aide", "Mode souris : déplacements de la souris envoyés au jeu.", "Mouse mode: mouse movement sent to the game."},
    {"echelle", "Rendu 3D", "3D rendering"},
    {"echelle_natif", "100 % (natif)", "100% (native)"},
    {"echelle_aide",
     "Échelle du rendu 3D. Sous 100 % (expérimental), la 3D est rendue plus petite puis agrandie : plus rapide, moins net. "
     "Sans effet quand le DLSS ou le FSR agrandit l'image.",
     "Scale of the 3D rendering. Below 100% (experimental), 3D is rendered smaller then enlarged: faster, less sharp. "
     "No effect when DLSS or FSR enlarges the picture."},
    {"dlss", "DLSS (NVIDIA)", "DLSS (NVIDIA)"},
#ifdef _WIN32
    {"dlss_aide",
     "Remplace l'anticrénelage du jeu. Cartes NVIDIA RTX seulement, avec nvngx_dlss.dll à côté du jeu. De Qualité à "
     "Ultra perf. : mise à l'échelle expérimentale, la 3D est rendue plus petite puis agrandie.",
     "Replaces the game's anti-aliasing. NVIDIA RTX cards only, with nvngx_dlss.dll next to the game. Quality to "
     "Ultra Perf.: experimental upscaling, 3D is rendered smaller then enlarged."},
#else   // (bibliothèque du paquet, outils/dlss : dlss.cpp, a_le_dlss)
    {"dlss_aide",
     "Remplace l'anticrénelage du jeu. Cartes NVIDIA RTX seulement, avec le pilote NVIDIA. De Qualité à "
     "Ultra perf. : mise à l'échelle expérimentale, la 3D est rendue plus petite puis agrandie.",
     "Replaces the game's anti-aliasing. NVIDIA RTX cards only, with the NVIDIA driver. Quality to "
     "Ultra Perf.: experimental upscaling, 3D is rendered smaller then enlarged."},
#endif
    {"non", "Désactivé", "Off"},
    {"oui", "Activé", "On"},
    {"dlss_dlaa", "DLAA (natif)", "DLAA (native)"},
    {"q_qualite", "Qualité (67 %)", "Quality (67%)"},
    {"dlss_equilibre", "Équilibré (58 %)", "Balanced (58%)"},
    {"q_perf", "Performances (50 %)", "Performance (50%)"},
    {"q_ultra", "Ultra perf. (33 %)", "Ultra Perf. (33%)"},
    {"dlss_modele", "Modèle DLSS", "DLSS model"},
    {"dlss_j", "DLSS 4 (modèle J)", "DLSS 4 (model J)"},
    {"dlss_4", "DLSS 4 (modèle K)", "DLSS 4 (model K)"},
    {"dlss_l", "DLSS 4.5 (modèle L)", "DLSS 4.5 (model L)"},
    {"dlss_45", "DLSS 4.5 (modèle M)", "DLSS 4.5 (model M)"},
    {"dlss_modele_aide", "Réseau du DLSS. 4.5 : plus fin, plus coûteux.", "The DLSS network. 4.5: sharper, costlier."},
    // une aide par modèle (ordre de la ligne : J, K, L, M ; descriptions de NVIDIA, guide du SDK 310)
    {"dlss_modele_aide0",
     "DLSS 4, variante du modèle K : un peu moins de traînées derrière ce qui bouge, un peu plus de scintillement.",
     "DLSS 4, a variant of model K: slightly less ghosting behind moving things, slightly more flickering."},
    {"dlss_modele_aide1", "DLSS 4, le modèle conseillé : image stable, le moins coûteux. Par défaut.",
     "DLSS 4, the recommended model: stable picture, the cheapest. The default."},
    {"dlss_modele_aide2", "DLSS 4.5 : le plus net et le plus stable, le plus coûteux ; pensé pour Ultra perf. Lourd "
                          "sur les RTX 20 et 30.",
     "DLSS 4.5: the sharpest and most stable, the costliest; meant for Ultra Perf. Heavy on RTX 20 and 30 cards."},
    {"dlss_modele_aide3", "DLSS 4.5 : presque aussi net que L, moins coûteux ; pensé pour Performances. Lourd sur "
                          "les RTX 20 et 30.",
     "DLSS 4.5: nearly as sharp as L, cheaper; meant for Performance. Heavy on RTX 20 and 30 cards."},
    {"fsr", "FSR (AMD)", "FSR (AMD)"},
    {"fsr_natif", "Natif (100 %)", "Native (100%)"},
    {"fsr_equilibre", "Équilibré (59 %)", "Balanced (59%)"},
    {"fsr_aide",
     "Remplace l'anticrénelage du jeu, sur toute carte graphique. Sans effet quand le DLSS sert (carte NVIDIA RTX). De "
     "Qualité à Ultra perf. : mise à l'échelle expérimentale.",
     "Replaces the game's anti-aliasing, on any graphics card. No effect when DLSS is used (NVIDIA RTX card). Quality to "
     "Ultra Perf.: experimental upscaling."},
    {"fsr_version", "Version FSR", "FSR version"},
    {"auto", "Auto", "Auto"},
    {"fsr_version_aide", "Auto : FSR 4 sur les cartes AMD qui le proposent, sinon FSR 3.1.",
     "Auto: FSR 4 on the AMD cards that offer it, FSR 3.1 otherwise."},
    {"nettete", "Netteté du FSR", "FSR sharpening"},
    {"nettete_aide", "Netteté ajoutée par le FSR. Vaut tout de suite ; sans effet quand le FSR ne sert pas.",
     "Sharpening added by FSR. Applies at once; no effect when FSR is not in use."},
    {"aucune", "Aucune", "Off"},
    {"carte", "Carte graphique", "Graphics card"},
    {"carte_auto", "Automatique", "Automatic"},
    {"carte_aide",
     "Automatique : la carte dédiée qui a le plus de mémoire vidéo. Changer de carte refait la préparation des shaders "
     "au lancement suivant.",
     "Automatic: the dedicated card with the most video memory. Changing the card redoes the shader preparation at the "
     "next launch."},
    {"en_service", "En service : ", "In use: "},
    {"carte_service", "Carte : ", "Card: "},
    // contrôles
#ifdef _WIN32
    {"hd_rumble", "Vibrations HD", "HD Rumble"},
    {"hd_rumble_aide",
     "Vibrations précises par RenHDrum (DualSense, Switch Pro, Xbox, Steam Controller). Désactivé : vibrations normales.",
     "Plays the game's HD Rumble in full detail (DualSense, Switch Pro, Xbox, Steam Controller). Off: the standard rumble."},
    {"vib_hdr_aide", "Vibrations HD actives : utilisez Réglages HD Rumble pour la force.",
     "HD Rumble is active: use HD Rumble settings for its strength."},
    {"hdr_page", "Réglages HD Rumble", "HD Rumble settings"},
    {"hdr_page_aide", "Réglages par manette (renhdrum.ini). Vaut tout de suite.",
     "Per-controller HD Rumble settings (renhdrum.ini). Applies at once."},
    {"hdr_autres", "Autres manettes", "Other controllers"},
    {"hdr_autres_aide", "Afficher ou masquer les réglages des autres familles de manettes.",
     "Show or hide settings for other controller families."},
    {"hdr_avance", "Avancé", "Advanced"},
    {"hdr_avance_aide", "Afficher ou masquer les réglages avancés de RenHDrum.",
     "Show or hide advanced RenHDrum settings."},
    {"hdr_afficher", "Afficher", "Show"},
    {"hdr_masquer", "Masquer", "Hide"},
    {"hdr_recommande", "Valeurs recommandées", "Recommended"},
    {"hdr_recommande_aide", "Remet tous les réglages HD Rumble aux valeurs recommandées.",
     "Resets all HD Rumble settings to the recommended defaults."},
    {"hdr_indispo", "RenHDrum indisponible", "RenHDrum unavailable"},
#endif
    {"vib", "Vibrations", "Rumble"},
    {"vib_aide", "Intensité des vibrations de la manette (Xbox, PlayStation 4 et 5, Pro de la Switch).",
     "Strength of the controller's rumble (Xbox, PlayStation 4 and 5, Switch Pro)."},
    {"manette", "Boutons de la manette", "Controller buttons"},
    {"manette_aide", "Quel bouton de la manette fait chaque bouton de la Switch. Vaut tout de suite.",
     "Which controller button presses each Switch button. Applies at once."},
    {"clavier", "Touches du clavier", "Keyboard keys"},
    {"clavier_aide", "Quelle touche fait chaque bouton de la Switch et chaque direction des sticks. Vaut tout de suite.",
     "Which key presses each Switch button and each stick direction. Applies at once."},
    {"defaut", "Par défaut", "Default"},
    {"perso_m", "Personnalisés", "Custom"},
    {"perso_f", "Personnalisées", "Custom"},
    {"remettre", "Remettre par défaut", "Reset to defaults"},
    {"remettre_aide", "Remet la disposition d'origine.", "Puts the original layout back."},
    {"ligne_manette_aide",
     "Entrée : appuyez ensuite sur le bouton de la manette voulu ; s'il était pris, les deux échangent. Gauche et "
     "Droite : les autres entrées.",
     "Enter: then press the controller button you want; if it was in use, the two swap. Left and Right: the other inputs."},
    {"ligne_clavier_aide", "Entrée : appuyez ensuite sur la touche voulue ; si elle était prise, les deux échangent.",
     "Enter: then press the key you want; if it was in use, the two swap."},
    {"attente_bouton", "Appuyez sur un bouton…", "Press a button…"},
    {"attente_touche", "Appuyez sur une touche…", "Press a key…"},
    {"attente_bouton_aide", "Appuyez sur le bouton de la manette voulu. Échap : annuler.",
     "Press the controller button you want. Esc: cancel."},
    {"attente_touche_aide", "Appuyez sur la touche voulue. Échap : annuler. Suppr : aucune touche.",
     "Press the key you want. Esc: cancel. Delete: no key."},
    {"aucune_touche", "Aucune", "None"},
    // jeu
    {"volume", "Volume", "Volume"},
    {"volume_aide", "Volume du jeu.", "The game's volume."},
    {"volume_partie", "Gardé pour cette partie seulement : le jeu n'a pas été lancé par le launcher.",
     "Kept for this session only: the game was not started by the launcher."},
    {"muet", "Muet", "Mute"},
    // sortie audio (audio_channels) : même nom que la page Réglages du launcher
    {"son", "Sortie audio", "Audio output"},
    {"son_aide",
     "Auto : 5.1 quand le périphérique de sortie de Windows a 6 canaux ou plus. Le jeu mixe lui-même en 5.1.",
     "Auto: 5.1 when Windows' output device has 6 channels or more. The game mixes in 5.1 itself."},
    {"son_stereo", "Stéréo", "Stereo"},
    {"langue", "Langue du jeu", "Game language"},
    {"langue_auto", "Auto (Windows)", "Auto (Windows)"},
    {"langue_aide", "Textes et voix du jeu. Auto : la langue de Windows.", "The game's text and voices. Auto: the Windows language."},
    {"fps", "Compteur d'images", "FPS counter"},
    {"fps_aide", "Images par seconde, dans le coin de l'image.", "Frames per second, in the corner of the picture."},
    {"taille", "Taille du menu", "Menu size"},
    {"taille_1", "Petit", "Small"},
    {"taille_2", "Moyen", "Medium"},
    {"taille_3", "Grand", "Large"},
    {"taille_aide", "Taille de ce menu et du compteur d'images. Grand : pour un téléviseur, de loin.",
     "Size of this menu and of the FPS counter. Large: for a TV, from a distance."},
    {"quitter", "Quitter le jeu", "Quit the game"},
    {"quitter_aide", "Ferme le jeu. Ce que le jeu n'a pas sauvegardé est perdu.", "Closes the game. What the game has not saved is lost."},
    {"confirmer", "Confirmer ?", "Confirm?"},
    {"ouvrir", "Changer", "Change"},
    // communs
    {"relance", "au prochain lancement", "at the next launch"},
    {"relance_note", "S'applique au prochain lancement du jeu.", "Applies the next time the game starts."},
    {"tourne", "Le jeu continue pendant que ce menu est ouvert.", "The game keeps running while this menu is open."},
    {"i_choisir", "Choisir", "Select"},
    {"i_changer", "Changer", "Change"},
    {"i_onglet", "Onglet", "Tab"},
    {"i_valider", "Valider", "Confirm"},
    {"i_retour", "Retour", "Back"},
    {"i_fermer", "Fermer", "Close"},
    {"t_entree", "Entrée", "Enter"},
    {"t_echap", "Échap", "Esc"},
    {"rappel", "Réglages (pavé tactile / bouton central)", "Settings (touchpad / centre button)"},
    // boutons de la Switch (ordre de Settings::keys)
    {"b_10", "Clic du stick gauche", "Left stick click"},
    {"b_11", "Clic du stick droit", "Right stick click"},
    {"b_12", "Croix : haut", "D-pad up"},
    {"b_13", "Croix : bas", "D-pad down"},
    {"b_14", "Croix : gauche", "D-pad left"},
    {"b_15", "Croix : droite", "D-pad right"},
    {"b_16", "Stick gauche : haut", "Left stick up"},
    {"b_17", "Stick gauche : bas", "Left stick down"},
    {"b_18", "Stick gauche : gauche", "Left stick left"},
    {"b_19", "Stick gauche : droite", "Left stick right"},
    {"b_20", "Stick droit : haut", "Right stick up"},
    {"b_21", "Stick droit : bas", "Right stick down"},
    {"b_22", "Stick droit : gauche", "Right stick left"},
    {"b_23", "Stick droit : droite", "Right stick right"},
    // SL et SR de chaque Joy-Con : seulement en mode souris (nb_touches)
    {"b_24", "Joy-Con gauche : SL", "Left Joy-Con: SL"},
    {"b_25", "Joy-Con gauche : SR", "Left Joy-Con: SR"},
    {"b_26", "Joy-Con droit : SL", "Right Joy-Con: SL"},
    {"b_27", "Joy-Con droit : SR", "Right Joy-Con: SR"},
    // entrées d'une manette, par position (ordre de Settings::P_*)
    {"e_0", "Aucune", "None"},
    {"e_1", "Bouton du bas", "Bottom button"},
    {"e_2", "Bouton de droite", "Right button"},
    {"e_3", "Bouton de gauche", "Left button"},
    {"e_4", "Bouton du haut", "Top button"},
    {"e_5", "Back / Share / −", "Back / Share / −"},
    {"e_6", "Bouton central", "Centre button"},
    {"e_7", "Start / Options / +", "Start / Options / +"},
    {"e_8", "Clic du stick gauche", "Left stick click"},
    {"e_9", "Clic du stick droit", "Right stick click"},
    {"e_10", "LB / L1 / L", "LB / L1 / L"},
    {"e_11", "RB / R1 / R", "RB / R1 / R"},
    {"e_12", "Croix : haut", "D-pad up"},
    {"e_13", "Croix : bas", "D-pad down"},
    {"e_14", "Croix : gauche", "D-pad left"},
    {"e_15", "Croix : droite", "D-pad right"},
    {"e_16", "Capture / Micro", "Capture / Mic"},
    {"e_17", "Palette droite 1", "Right paddle 1"},
    {"e_18", "Palette gauche 1", "Left paddle 1"},
    {"e_19", "Palette droite 2", "Right paddle 2"},
    {"e_20", "Palette gauche 2", "Left paddle 2"},
    {"e_21", "Pavé tactile", "Touchpad"},
    {"e_22", "LT / L2 / ZL", "LT / L2 / ZL"},
    {"e_23", "RT / R2 / ZR", "RT / R2 / ZR"},
    // langues du jeu qui ne s'écrivent pas en lettres latines (les autres : leur propre nom)
    {"l_ja", "Japonais", "Japanese"},
    {"l_ru", "Russe", "Russian"},
    {"l_ko", "Coréen", "Korean"},
    {"l_zh-Hans", "Chinois simplifié", "Simplified Chinese"},
    {"l_zh-Hant", "Chinois traditionnel", "Traditional Chinese"},
};
bool g_fr = false;
const char* T(const char* cle) {
    static const std::unordered_map<std::string, const Texte*> table = [] {
        std::unordered_map<std::string, const Texte*> m;
        for (const Texte& t : TEXTES) m[t.cle] = &t;
        return m;
    }();
    const auto it = table.find(cle);
    if (it == table.end()) return cle;
    return g_fr ? it->second->fr : it->second->en;
}
std::string pourcent(int v) {
    char b[24];
    snprintf(b, sizeof b, g_fr ? "%d %%" : "%d%%", v);
    return b;
}

// ---------------------------------------------------------------- valeurs du menu
// Une valeur entière par ligne, telle que le menu la montre ; `vers` les rend aux réglages (Settings).
struct Choix {
    int plein_ecran = 1;   // 0 fenêtré, 1 plein écran sans bordure
    int resolution = 0;    // 0 auto, puis kResolutions
    int hz = 0;            // kCadences
    int echelle = 0;       // kEchelles
    int dlss = 0;          // Settings::dlss
    int dlss_modele = 1;   // 0 modèle J, 1 K, 2 L, 3 M (kModelesDlss)
    int fsr = 0;           // Settings::fsr
    int fsr_version = 0;   // 0 auto, 1 FSR 3.1, 2 FSR 4
    int nettete = 0;       // 0 à 100
    int carte = 0;         // 0 automatique, puis les cartes de g_cartes
    int vibration = 100;   // 0 à 100
#ifdef _WIN32
    int hd_rumble = 1;     // 0 vibrations classiques, 1 RenHDrum
#endif
    int volume = 100;      // 0 à 100
    int langue = 0;        // 0 auto, puis kLanguages
    int fps = 0;           // compteur d'images
    int taille = 1;        // 0 petit, 1 moyen, 2 grand
    int cadence = 1;       // cadence régulière (frame_pacing)
    int brouillard = 1;    // brouillard volumétrique (volumetric_fog ; ligne montrée sous Linux, comme dans le launcher)
    int souris_vitesse = 100;   // mode souris : vitesse en % (mouse_speed)
    int son = 0;                // sortie audio : 0 auto, 1 stéréo, 2 5.1 (audio_channels)
};
constexpr int kResolutions[] = {0, 720, 1080, 1440, 2160};
constexpr int kCadences[] = {60, 90, 120, 144, 165};
constexpr int kModelesDlss[] = {3, 1, 4, 2};   // settings().dlss_modele dans l'ordre de la ligne : J, K, L, M
constexpr int kEchelles[] = {100, 85, 75, 67};
Choix g_c, g_depart;
std::vector<std::string> g_cartes;

template <size_t N>
int plus_proche(const int (&t)[N], int v) {
    int m = 0;
    for (int i = 1; i < (int)N; i++)
        if (std::abs(t[i] - v) < std::abs(t[m] - v)) m = i;
    return m;
}
std::string minuscules(std::string s) {
    for (char& ch : s)
        if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
    return s;
}
Choix choix_de(const Settings& s) {
    Choix c;
    c.plein_ecran = s.borderless;
    c.resolution = plus_proche(kResolutions, s.resolution);
    c.hz = plus_proche(kCadences, s.refresh_rate);
    c.echelle = plus_proche(kEchelles, s.render_scale);
    c.dlss = std::clamp(s.dlss, 0, 5);
    c.dlss_modele = (int)(std::find(std::begin(kModelesDlss), std::end(kModelesDlss), s.dlss_modele) -
                          std::begin(kModelesDlss));
    if (c.dlss_modele > 3) c.dlss_modele = 1;
    c.fsr = std::clamp(s.fsr, 0, 5);
    c.fsr_version = s.fsr_version == 3 ? 1 : s.fsr_version == 4 ? 2 : 0;
    c.nettete = std::clamp(s.fsr_sharpness, 0, 100);
    if (s.gpu != "auto")   // comme le jeu (vk_render.cpp, choisir_carte) : la première carte dont le nom le contient
        for (size_t i = 0; i < g_cartes.size() && !c.carte; i++)
            if (minuscules(g_cartes[i]).find(minuscules(s.gpu)) != std::string::npos) c.carte = (int)i + 1;
    c.vibration = std::clamp(s.vibration, 0, 100);
#ifdef _WIN32
    c.hd_rumble = s.hd_rumble ? 1 : 0;
#endif
    for (int i = 0; i < kNbLanguages; i++)
        if (s.language == kLanguages[i]) c.langue = i + 1;
    c.fps = s.show_fps;
    c.taille = std::clamp(s.menu_size, 1, 3) - 1;
    c.cadence = s.frame_pacing;
    c.brouillard = s.volumetric_fog;
    c.souris_vitesse = std::clamp(s.mouse_speed, 10, 1000);
    c.son = s.audio_channels == 2 ? 1 : s.audio_channels == 6 ? 2 : 0;
    return c;
}
void vers(const Choix& c, Settings& s) {
    s.borderless = c.plein_ecran != 0;
    s.resolution = kResolutions[c.resolution];
    s.refresh_rate = kCadences[c.hz];
    s.render_scale = kEchelles[c.echelle];
    s.dlss = c.dlss;
    s.dlss_modele = kModelesDlss[std::clamp(c.dlss_modele, 0, 3)];
    s.fsr = c.fsr;
    s.fsr_version = c.fsr_version == 1 ? 3 : c.fsr_version == 2 ? 4 : 0;
    s.fsr_sharpness = c.nettete;
    s.gpu = c.carte >= 1 && c.carte <= (int)g_cartes.size() ? g_cartes[c.carte - 1] : "auto";
    s.vibration = c.vibration;
#ifdef _WIN32
    s.hd_rumble = c.hd_rumble != 0;
#endif
    s.language = c.langue >= 1 && c.langue <= kNbLanguages ? kLanguages[c.langue - 1] : "auto";
    s.show_fps = c.fps != 0;
    s.menu_size = c.taille + 1;
    s.frame_pacing = c.cadence != 0;
    s.volumetric_fog = c.brouillard != 0;
    s.mouse_speed = c.souris_vitesse;
    s.audio_channels = c.son == 1 ? 2 : c.son == 2 ? 6 : 0;
}

// ---- textes des valeurs ----
std::string tx_aff(int v) { return T(v ? "aff_plein" : "aff_fenetre"); }
std::string tx_res(int v) {
    if (!v) return T("res_auto");
    return std::to_string(kResolutions[v]) + (kResolutions[v] == 2160 ? "p (4K)" : "p");
}
std::string tx_hz(int v) { return std::to_string(kCadences[v]); }
std::string tx_echelle(int v) { return v ? pourcent(kEchelles[v]) : T("echelle_natif"); }
std::string tx_dlss(int v) {
    static const char* const t[] = {"non", "dlss_dlaa", "q_qualite", "dlss_equilibre", "q_perf", "q_ultra"};
    return T(t[std::clamp(v, 0, 5)]);
}
std::string tx_dlss_modele(int v) {
    static const char* const t[] = {"dlss_j", "dlss_4", "dlss_l", "dlss_45"};
    return T(t[std::clamp(v, 0, 3)]);
}
std::string tx_fsr(int v) {
    static const char* const t[] = {"non", "fsr_natif", "q_qualite", "fsr_equilibre", "q_perf", "q_ultra"};
    return T(t[std::clamp(v, 0, 5)]);
}
std::string tx_fsr_version(int v) { return v == 1 ? "FSR 3.1" : v == 2 ? "FSR 4" : T("auto"); }
std::string tx_nettete(int v) { return v ? pourcent(v) : T("aucune"); }
std::string tx_carte(int v) { return v >= 1 && v <= (int)g_cartes.size() ? g_cartes[v - 1] : T("carte_auto"); }
std::string tx_vib(int v) { return v ? pourcent(v) : T("aucune"); }
std::string tx_volume(int v) { return v ? pourcent(v) : T("muet"); }
std::string tx_langue(int v) {
    static const char* const noms[] = {nullptr, "English (US)", "English (UK)", "Français", "Français (Canada)", "Deutsch",
                                       "Italiano", "Español", "Español (Latinoamérica)", "Nederlands", "Português",
                                       "Português (Brasil)", nullptr, nullptr, nullptr, nullptr};
    if (v < 1 || v > kNbLanguages) return T("langue_auto");
    if (noms[v - 1]) return noms[v - 1];
    return T((std::string("l_") + kLanguages[v - 1]).c_str());
}
std::string tx_oui_non(int v) { return T(v ? "oui" : "non"); }
std::string tx_son(int v) { return v == 1 ? T("son_stereo") : v == 2 ? "5.1" : T("auto"); }
std::string tx_taille(int v) { return T(v == 0 ? "taille_1" : v == 2 ? "taille_3" : "taille_2"); }

// ---- réglages qui valent tout de suite ----
void ap_aff(int v) { hote::plein_ecran(v != 0); }
void ap_nettete(int v) { settings_vivants().fsr_sharpness = v; }
void ap_vib(int v) { settings_vivants().vibration = v; }
#ifdef _WIN32
void ap_hd_rumble(int v) {
    settings_vivants().hd_rumble = v != 0;
    rh_set_enabled(v ? 1 : 0);
}
#endif
void ap_volume(int v) { audio_out::set_volume(v); }
void ap_fps(int v) { settings_vivants().show_fps = v != 0; }
void ap_taille(int v) { settings_vivants().menu_size = v + 1; }
void ap_cadence(int v) { settings_vivants().frame_pacing = v != 0; }   // lu à chaque image (nvn_gpu.cpp)
void ap_souris(int v) { settings_vivants().mouse_speed = v; }           // lu à chaque état de la souris (hle_kbm.cpp)

// ---------------------------------------------------------------- lignes
// V_MOD : l'onglet Mods ou un onglet d'un greffon (ui_mods.cpp, g_onglet_mod), après les trois du runtime
enum Vue { V_GRAPHISMES, V_CONTROLES, V_JEU, V_NB_ONGLETS, V_MANETTE = V_NB_ONGLETS, V_CLAVIER, V_HDRUMBLE, V_MOD, V_NB };
enum Genre { G_CHOIX, G_CURSEUR, G_PAGE, G_ACTION };
enum Action { AC_AUCUNE, AC_QUITTER };
struct Ligne {
    int vue;
    Genre genre;
    const char* nom;                   // clé de texte (son aide : la même, suivie de _aide)
    int Choix::* v = nullptr;
    int lo = 0, hi = 0, pas = 1;
    std::string (*texte)(int) = nullptr;
    bool relance = false;              // lu une fois au démarrage du jeu : vaut au prochain lancement
    const char* cle = nullptr;         // clé de recomp.ini écrite quand la ligne change
    void (*applique)(int) = nullptr;   // réglage qui vaut tout de suite
    int ouvre = -1;                    // G_PAGE : la page ouverte
    Action action = AC_AUCUNE;         // G_ACTION
};
std::vector<Ligne> g_lignes;

void lignes_init() {
    auto choix = [](int vue, const char* nom, int Choix::* v, int hi, std::string (*tx)(int), bool relance, const char* cle,
                    void (*ap)(int) = nullptr) {
        Ligne l{vue, G_CHOIX, nom, v, 0, hi, 1, tx, relance, cle, ap};
        g_lignes.push_back(l);
    };
    auto curseur = [](int vue, const char* nom, int Choix::* v, int pas, std::string (*tx)(int), const char* cle, void (*ap)(int)) {
        Ligne l{vue, G_CURSEUR, nom, v, 0, 100, pas, tx, false, cle, ap};
        g_lignes.push_back(l);
    };
    choix(V_GRAPHISMES, "aff", &Choix::plein_ecran, 1, tx_aff, false, "window_mode", ap_aff);
    choix(V_GRAPHISMES, "res", &Choix::resolution, 4, tx_res, true, "resolution");
    choix(V_GRAPHISMES, "hz", &Choix::hz, 4, tx_hz, true, "refresh_rate");
    choix(V_GRAPHISMES, "cadence", &Choix::cadence, 1, tx_oui_non, false, "frame_pacing", ap_cadence);
    choix(V_GRAPHISMES, "echelle", &Choix::echelle, 3, tx_echelle, true, "render_scale");
    choix(V_GRAPHISMES, "dlss", &Choix::dlss, 5, tx_dlss, true, "dlss");
    choix(V_GRAPHISMES, "dlss_modele", &Choix::dlss_modele, 3, tx_dlss_modele, true, "dlss_model");
#ifndef _WIN32   // brouillard volumétrique : réglage de la page Graphismes du launcher sous Linux (Steam Deck)
    choix(V_GRAPHISMES, "brouillard", &Choix::brouillard, 1, tx_oui_non, true, "volumetric_fog");
#endif
    choix(V_GRAPHISMES, "fsr", &Choix::fsr, 5, tx_fsr, true, "fsr");
    choix(V_GRAPHISMES, "fsr_version", &Choix::fsr_version, 2, tx_fsr_version, true, "fsr_version");
    curseur(V_GRAPHISMES, "nettete", &Choix::nettete, 10, tx_nettete, "fsr_sharpness", ap_nettete);
    choix(V_GRAPHISMES, "carte", &Choix::carte, (int)g_cartes.size(), tx_carte, true, "gpu");
#ifdef _WIN32
    choix(V_CONTROLES, "hd_rumble", &Choix::hd_rumble, 1, tx_oui_non, false, "hd_rumble", ap_hd_rumble);
#endif
    curseur(V_CONTROLES, "vib", &Choix::vibration, 10, tx_vib, "vibration", ap_vib);
#ifdef _WIN32
    Ligne hdr_page{V_CONTROLES, G_PAGE, "hdr_page"};
    hdr_page.ouvre = V_HDRUMBLE;
    g_lignes.push_back(hdr_page);
#endif
    if (settings().mouse_keyboard) {   // mode souris (lu au démarrage) : sa vitesse, qui vaut tout de suite
        Ligne l{V_CONTROLES, G_CURSEUR, "souris_vitesse", &Choix::souris_vitesse, 10, std::max(500, g_c.souris_vitesse), 10,
                pourcent, false, "mouse_speed", ap_souris};
        g_lignes.push_back(l);
    }
    Ligne manette{V_CONTROLES, G_PAGE, "manette"};
    manette.ouvre = V_MANETTE;
    g_lignes.push_back(manette);
    Ligne clavier{V_CONTROLES, G_PAGE, "clavier"};
    clavier.ouvre = V_CLAVIER;
    g_lignes.push_back(clavier);
    curseur(V_JEU, "volume", &Choix::volume, 5, tx_volume, nullptr, ap_volume);
    choix(V_JEU, "son", &Choix::son, 2, tx_son, true, "audio_channels");
    choix(V_JEU, "langue", &Choix::langue, kNbLanguages, tx_langue, true, "language");
    choix(V_JEU, "fps", &Choix::fps, 1, tx_oui_non, false, "show_fps", ap_fps);
    choix(V_JEU, "taille", &Choix::taille, 2, tx_taille, false, "menu_size", ap_taille);
    Ligne quitter{V_JEU, G_ACTION, "quitter"};
    quitter.action = AC_QUITTER;
    g_lignes.push_back(quitter);
}
std::vector<int> lignes_de(int vue) {
    std::vector<int> v;
    for (int i = 0; i < (int)g_lignes.size(); i++)
        if (g_lignes[i].vue == vue) v.push_back(i);
    return v;
}
// Touches du clavier montrées : SL et SR de chaque Joy-Con (les dernières actions) seulement en mode souris, comme la
// page Contrôles du launcher (la manette Pro, sinon, n'en a pas)
int nb_touches() { return settings().mouse_keyboard ? Settings::K_NB : Settings::K_LSL; }
#ifdef _WIN32
// ---- page Réglages HD Rumble (options dynamiques du cœur RenHDrum) ----
bool g_hdr_autres = false;
bool g_hdr_avance = false;

bool hdr_pad_pris() {
    for (int i = 0; i < 8; i++)
        if (rh_pad_claimed(i)) return true;
    return false;
}
bool hdr_bloque_vib() { return g_c.hd_rumble != 0 && hdr_pad_pris(); }

// Famille et lien de la manette en cours, lus une seule fois d'après rh_status_line()
void hdr_detecter_actif(uint32_t* out_dev, int* out_link) {
    *out_dev = 0;
    *out_link = 0;
    const char* s = rh_status_line();
    if (!s || !*s) return;
    if (strstr(s, "Pro Controller")) {
        *out_dev = 1u;
        *out_link = strstr(s, "Bluetooth") ? 2 : strstr(s, "USB") ? 1 : 0;
    } else if (strstr(s, "DualSense")) {
        *out_dev = 2u;
        *out_link = strstr(s, "Bluetooth") ? 2 : strstr(s, "USB") ? 1 : 0;
    } else if (strstr(s, "Xbox")) {
        *out_dev = 4u;
    } else if (strstr(s, "Steam Controller")) {
        *out_dev = 8u;
    } else if (strstr(s, "DualShock 4")) {
        *out_dev = 16u;
    }
}

bool hdr_option_cachee(const RenHdcOption* opt) {
    if (!opt || !opt->key || !*opt->key) return true;
    // L'interrupteur général est déjà sur l'onglet Contrôles ; dualsense_hd_haptics est réuni avec dualsense_haptics
    if (strcmp(opt->key, "enable_hd_rumble") == 0) return true;
    if (strcmp(opt->key, "dualsense_hd_haptics") == 0) return true;
    if (opt->flags & RENHDRUM_OPT_NEEDS_GAME_LAYER) return true;
    if ((opt->flags & RENHDRUM_OPT_NEEDS_GAME_AUDIO) && !hos::hle_wwise_son_actif()) return true;
    return false;
}

bool hdr_req_ok(int idx, int prof = 0) {
    if (prof > 8) return true;
    const RenHdcOption* opt = rh_option_at(idx);
    if (!opt) return false;
    if (opt->requires_row < 0) return true;
    const RenHdcOption* req = rh_option_at(opt->requires_row);
    if (!req || !req->key) return true;
    if (req->flags & RENHDRUM_OPT_NEEDS_GAME_LAYER) return false;
    if ((req->flags & RENHDRUM_OPT_NEEDS_GAME_AUDIO) && !hos::hle_wwise_son_actif()) return false;
    int rv = 0;
    if (rh_option_get(req->key, &rv) != RENHDRUM_OK || rv == 0) return false;
    return hdr_req_ok(opt->requires_row, prof + 1);
}

struct HdrEntree {
    enum Type { OPT, RUMBLE_TYPE, TOGGLE_AUTRES, TOGGLE_AVANCE, RESET, INDISPO } type = OPT;
    int opt_idx = -1;
};

std::vector<HdrEntree> hdr_lignes() {
    std::vector<HdrEntree> r;
    const int n = rh_option_count();
    if (n <= 0) {
        r.push_back({HdrEntree::INDISPO, -1});
        return r;
    }
    uint32_t cur_dev = 0;
    int cur_link = 0;
    hdr_detecter_actif(&cur_dev, &cur_link);
    std::vector<HdrEntree> autres, avances;
    for (int i = 0; i < n; i++) {
        const RenHdcOption* opt = rh_option_at(i);
        if (hdr_option_cachee(opt) || !hdr_req_ok(i)) continue;
        const HdrEntree::Type tp = strcmp(opt->key, "dualsense_haptics") == 0 ? HdrEntree::RUMBLE_TYPE : HdrEntree::OPT;
        if (opt->tier == 0) {
            const bool dev_ok = cur_dev != 0 && (opt->devices == 0 || (opt->devices & cur_dev) != 0);
            const bool lien_ok = opt->link == 0 || cur_link == 0 || opt->link == cur_link;
            if (dev_ok && lien_ok) r.push_back({tp, i});
            else autres.push_back({tp, i});
        } else {
            avances.push_back({tp, i});
        }
    }
    if (!autres.empty()) {
        r.push_back({HdrEntree::TOGGLE_AUTRES, -1});
        if (g_hdr_autres) r.insert(r.end(), autres.begin(), autres.end());
    }
    if (!avances.empty()) {
        r.push_back({HdrEntree::TOGGLE_AVANCE, -1});
        if (g_hdr_avance) r.insert(r.end(), avances.begin(), avances.end());
    }
    r.push_back({HdrEntree::RESET, -1});
    return r;
}

std::vector<std::string> hdr_choix(const char* s) {
    std::vector<std::string> v;
    if (!s || !*s) return v;
    const char* p = s;
    while (*p) {
        const char* bar = strchr(p, '|');
        if (!bar) {
            v.emplace_back(p);
            break;
        }
        v.emplace_back(p, (size_t)(bar - p));
        p = bar + 1;
    }
    return v;
}

int hdr_lire_rumble_type() {
    int h = 1, hdp = 1;
    rh_option_get("dualsense_haptics", &h);
    rh_option_get("dualsense_hd_haptics", &hdp);
    if (!h) return 0;
    return hdp ? 2 : 1;
}

void hdr_ecrire_rumble_type(int v) {
    v = std::clamp(v, 0, 2);
    rh_option_set("dualsense_haptics", v > 0 ? 1 : 0);
    rh_option_set("dualsense_hd_haptics", v == 2 ? 1 : 0);
}
#endif

int nb_lignes(int vue) {
    if (vue == V_MANETTE) return Settings::PAD_NB + 1;   // les boutons, puis « Remettre par défaut »
    if (vue == V_CLAVIER) return nb_touches() + 1;
#ifdef _WIN32
    if (vue == V_HDRUMBLE) return (int)hdr_lignes().size();
#endif
    return (int)lignes_de(vue).size();
}

// ---------------------------------------------------------------- état
struct Ev {
    enum { TOUCHE, BASCULE, MOLETTE, CLIC, CARACTERE } type;
    unsigned tv = 0, sc = 0;
    bool repetee = false;
    int n = 0;
};
std::mutex g_ev_mx;
std::vector<Ev> g_evs;   // évènements de la fenêtre, en attente du fil qui présente
std::atomic<bool> g_ouvert{false};
std::atomic<bool> g_relache{false};   // menu juste fermé : le jeu ne reçoit rien tant qu'un bouton reste appuyé
std::atomic<uint32_t> g_pad{0};
std::atomic<int32_t> g_pad_lx{0}, g_pad_ly{0}, g_pad_ry{0};

bool g_pret = false;
int g_vue = V_GRAPHISMES;
int g_sel[V_NB] = {}, g_defil[V_NB] = {};
std::atomic<int> g_attente{0};   // 0 non, 1 le prochain bouton de la manette, 2 la prochaine touche : pour la ligne choisie
bool g_confirme = false;   // « Quitter le jeu » attend son deuxième appui
bool g_pad_dernier = false;   // la dernière entrée venait d'une manette
int g_onglet_mod = -1;        // V_MOD : -1 l'onglet Mods, k l'onglet k des greffons
bool g_seule = false;         // ouvert pour la fenêtre surgissante d'un mod seule (le panneau n'est pas montré)
uint32_t g_pad_avant = 0, g_pad_ignore = 0;
int g_dir = -1;            // direction tenue à la manette (0 haut, 1 bas, 2 gauche, 3 droite), -1 aucune
std::chrono::steady_clock::time_point g_dir_t, g_t0;
std::set<std::string> g_cles;   // clés de recomp.ini à écrire à la fermeture
bool g_volume_change = false;
bool g_volume_garde = true;     // le volume a pu être écrit pour le launcher
float g_souris_x = -1, g_souris_y = -1;
float g_h = 720;   // hauteur de la fenêtre au dernier dessin

// places des éléments au dernier dessin, pour la souris
enum GenreZone { Z_LIGNE, Z_ONGLET, Z_GAUCHE, Z_DROITE, Z_CURSEUR };
struct Zone {
    ImVec2 a, b;
    int genre, i;
};
std::vector<Zone> g_zones;

uint32_t bit(int entree) { return 1u << entree; }
int entree_de(int action, int defaut) {   // entrée de la manette donnée à un bouton de la Switch
    const int e = settings().pad[action];
    return e > Settings::P_AUCUNE && e < Settings::P_NB ? e : defaut;
}
int entree_valider() { return entree_de(Settings::K_A, Settings::P_EST); }
int entree_retour() {
    const int e = entree_de(Settings::K_B, Settings::P_SUD);
    return e != entree_valider() ? e : e == Settings::P_SUD ? Settings::P_EST : Settings::P_SUD;
}

bool defaut_manette() {
    const Settings d;
    return !memcmp(d.pad, settings().pad, sizeof d.pad);
}
bool defaut_clavier() {
    const Settings d;
    return !memcmp(d.keys, settings().keys, sizeof d.keys);
}

void enregistrer() {
    if (g_volume_change) {
        g_volume_change = false;
        g_volume_garde = settings_volume_enregistrer(g_c.volume);
    }
    if (g_cles.empty()) return;
    Settings s = settings();
    vers(g_c, s);
    std::vector<std::pair<std::string, std::string>> lignes;
    for (const auto& l : settings_lignes(s)) {
        const std::string groupe = l.first.compare(0, 4, "key_") == 0 ? "key_" : l.first.compare(0, 4, "pad_") == 0 ? "pad_" : l.first;
        if (g_cles.count(groupe)) lignes.push_back(l);
    }
    const bool ok = settings_enregistrer(lignes);
    logf("menu", "%zu setting(s) %s %s", lignes.size(), ok ? "written to" : "could NOT be written to", settings().file.c_str());
    if (ok) g_cles.clear();
}

void ouvrir() {
    g_c.plein_ecran = hote::plein_ecran();   // Alt+Entrée et F11 l'ont peut-être changé
    g_c.volume = audio_out::volume();
    g_confirme = false;
    g_attente = 0;
    g_pad_ignore = g_pad.load();   // les boutons qui l'ont ouvert ne comptent pas tant qu'ils restent appuyés
    g_pad_avant = 0;
    g_dir = -1;
    g_ouvert = true;
}
void fermer() {
    g_seule = false;
    g_attente = 0;
    g_confirme = false;
    enregistrer();
    g_relache = true;
    g_ouvert = false;
}

void changer(const Ligne& l, int v) {
    if (!l.v || g_c.*l.v == v) return;
    g_c.*l.v = v;
    if (l.applique) l.applique(v);
    if (l.cle) g_cles.insert(l.cle);
    if (l.v == &Choix::volume) g_volume_change = true;
}

// ---- pages des contrôles : boutons de la manette, touches du clavier ----
void donner_bouton(int action, int entree) {   // une entrée déjà prise ailleurs : les deux échangent
    Settings& s = settings_vivants();
    const uint8_t avant = s.pad[action];
    if (entree != Settings::P_AUCUNE)
        for (int j = 0; j < Settings::PAD_NB; j++)
            if (j != action && s.pad[j] == entree) s.pad[j] = avant;
    s.pad[action] = (uint8_t)entree;
    g_cles.insert("pad_");
}
void donner_touche(int action, unsigned sc) {
    Settings& s = settings_vivants();
    const unsigned avant = s.keys[action];
    if (sc)
        for (int j = 0; j < Settings::K_NB; j++)
            if (j != action && s.keys[j] == sc) s.keys[j] = avant;
    s.keys[action] = sc;
    g_cles.insert("key_");
}
void remettre(int vue) {
    const Settings d;
    Settings& s = settings_vivants();
    if (vue == V_MANETTE) memcpy(s.pad, d.pad, sizeof d.pad), g_cles.insert("pad_");
    else memcpy(s.keys, d.keys, sizeof d.keys), g_cles.insert("key_");
}
std::string nom_bouton(int action) {
    static const char* const lettres[] = {"A", "B", "X", "Y", "L", "R", "ZL", "ZR", "+", "−"};
    if (action < 10) return lettres[action];
    return T(("b_" + std::to_string(action)).c_str());
}
std::string nom_entree(int e) { return T(("e_" + std::to_string(e)).c_str()); }
// Touche d'une action avec ses modificateurs (mode souris, launcher : « Maj + W »), noms du clavier du joueur
std::string nom_combinaison(unsigned t) {
    std::string r;
    if (t & Settings::MODIF_CTRL) r += "Ctrl + ";
    if (t & Settings::MODIF_SHIFT) r += g_fr ? "Maj + " : "Shift + ";
    if (t & Settings::MODIF_ALT) r += "Alt + ";
    return r + hote::nom_touche(t & 0xFFFF);
}

// ---------------------------------------------------------------- actions
enum Act { A_HAUT, A_BAS, A_GAUCHE, A_DROITE, A_VALIDER, A_RETOUR, A_ONGLET_G, A_ONGLET_D };

// onglets : les trois du runtime, puis Mods et ceux des greffons quand un mod est activé
int nb_onglets_mods() { return plugin_nombre() > 0 ? 1 + mods::nb_onglets() : 0; }
int nb_onglets() { return V_NB_ONGLETS + nb_onglets_mods(); }
int onglet_courant() {
    if (g_vue == V_MOD) return V_NB_ONGLETS + 1 + g_onglet_mod;
    return g_vue < V_NB_ONGLETS ? g_vue : V_CONTROLES;
}
void aller_onglet(int o) {
    const int n = nb_onglets();
    o = (o % n + n) % n;
    g_confirme = false;
    g_attente = 0;
    if (o < V_NB_ONGLETS) {
        g_vue = o;
        return;
    }
    g_vue = V_MOD;
    g_onglet_mod = o - V_NB_ONGLETS - 1;
    mods::ouvrir_onglet(g_onglet_mod);
}
mods::Act act_mods(int a);
void pas_de_valeur(const Ligne& l, int sens) {
    if (!l.v) return;
#ifdef _WIN32
    if (l.v == &Choix::vibration && hdr_bloque_vib()) return;
#endif
    int v = g_c.*l.v + sens * l.pas;
    if (l.genre == G_CURSEUR) v = std::clamp(v, l.lo, l.hi);   // un curseur s'arrête à ses bouts
    else if (v > l.hi) v = l.lo;                              // un choix fait le tour
    else if (v < l.lo) v = l.hi;
    changer(l, v);
}
void agir(Act a) {
    if (mods::modal()) {   // une question ou la fenêtre surgissante d'un mod tient les entrées
        if (a <= A_RETOUR) mods::agir_modal(act_mods(a));
        if (g_seule && !mods::modal()) fermer();
        return;
    }
    if (g_seule) {   // la fenêtre surgissante s'est fermée d'elle-même
        fermer();
        return;
    }
    if (g_vue == V_MOD && a <= A_RETOUR) {
        if (!mods::agir(act_mods(a))) fermer();   // Retour à la racine de l'onglet : le menu se ferme
        return;
    }
    const int n = nb_lignes(g_vue);
    int& sel = g_sel[g_vue];
    if (a != A_VALIDER) g_confirme = false;
    switch (a) {
    case A_HAUT: sel = (sel + n - 1) % n; return;
    case A_BAS: sel = (sel + 1) % n; return;
    case A_ONGLET_G:
    case A_ONGLET_D: {
        aller_onglet(onglet_courant() + (a == A_ONGLET_D ? 1 : -1));
        return;
    }
    case A_RETOUR:
        if (g_vue >= V_NB_ONGLETS) g_vue = V_CONTROLES;   // d'une page à son onglet
        else fermer();
        return;
    default: break;
    }
    if (g_vue == V_MANETTE || g_vue == V_CLAVIER) {
        const bool manette = g_vue == V_MANETTE;
        const int actions = manette ? Settings::PAD_NB : nb_touches();
        if (sel >= actions) {   // « Remettre par défaut »
            if (a == A_VALIDER) remettre(g_vue);
        } else if (a == A_VALIDER) {
            g_attente = manette ? 1 : 2;
            g_pad_ignore |= g_pad.load();   // le bouton qui valide n'est pas la réponse
        } else if (manette) {   // Gauche et Droite : l'entrée d'avant, la suivante
            const int e = (settings().pad[sel] + (a == A_DROITE ? 1 : Settings::P_NB - 1)) % Settings::P_NB;
            settings_vivants().pad[sel] = (uint8_t)e;
            g_cles.insert("pad_");
        }
        return;
    }
#ifdef _WIN32
    if (g_vue == V_HDRUMBLE) {
        const std::vector<HdrEntree> ent = hdr_lignes();
        if (ent.empty()) return;
        sel = std::clamp(sel, 0, (int)ent.size() - 1);
        const HdrEntree& e = ent[sel];
        const int sens = a == A_GAUCHE ? -1 : 1;
        if (e.type == HdrEntree::TOGGLE_AUTRES) {
            if (a == A_VALIDER || a == A_GAUCHE || a == A_DROITE) g_hdr_autres = !g_hdr_autres;
            return;
        }
        if (e.type == HdrEntree::TOGGLE_AVANCE) {
            if (a == A_VALIDER || a == A_GAUCHE || a == A_DROITE) g_hdr_avance = !g_hdr_avance;
            return;
        }
        if (e.type == HdrEntree::RESET) {
            if (a == A_VALIDER) {
                rh_option_reset();
                g_c.hd_rumble = 1;
                settings_vivants().hd_rumble = true;
                g_cles.insert("hd_rumble");
            }
            return;
        }
        if (e.type == HdrEntree::INDISPO || !g_c.hd_rumble) return;
        if (e.type == HdrEntree::RUMBLE_TYPE) {
            const int cur = hdr_lire_rumble_type();
            hdr_ecrire_rumble_type((cur + sens + 3) % 3);
            return;
        }
        const RenHdcOption* opt = rh_option_at(e.opt_idx);
        if (!opt || !opt->key) return;
        int val = opt->def;
        rh_option_get(opt->key, &val);
        if (opt->kind == 0) {
            rh_option_set(opt->key, val ? 0 : 1);
        } else if (opt->kind == 1) {
            if (a == A_GAUCHE || a == A_DROITE) {
                const int pas = opt->step > 0 ? opt->step : 1;
                rh_option_set(opt->key, std::clamp(val + sens * pas, opt->min, opt->max));
            }
        } else if (opt->kind == 2) {
            const std::vector<std::string> ch = hdr_choix(opt->choices);
            const int nc = (int)ch.size();
            if (nc > 0) rh_option_set(opt->key, (val + sens + nc) % nc);
        }
        return;
    }
#endif
    const std::vector<int> lv = lignes_de(g_vue);
    const Ligne& l = g_lignes[lv[sel]];
    if (l.genre == G_PAGE) {
        if (a == A_VALIDER || a == A_DROITE) g_vue = l.ouvre;
    } else if (l.genre == G_ACTION) {
        if (a != A_VALIDER) return;
        if (!g_confirme) {
            g_confirme = true;
        } else if (l.action == AC_QUITTER) {
            enregistrer();
            logf("menu", "quit asked from the in-game menu");
            hote::quitter();
        }
    } else {
        pas_de_valeur(l, a == A_GAUCHE ? -1 : 1);
    }
}
mods::Act act_mods(int a) {
    switch (a) {
    case A_HAUT: return mods::HAUT;
    case A_BAS: return mods::BAS;
    case A_GAUCHE: return mods::GAUCHE;
    case A_DROITE: return mods::DROITE;
    case A_VALIDER: return mods::VALIDER;
    default: return mods::RETOUR;
    }
}

// ---------------------------------------------------------------- entrées
void touche_menu(const Ev& e) {
    g_pad_dernier = false;
    if (g_attente) {   // la touche attendue (page du clavier), ou Échap pour annuler
        if (e.repetee) return;
        if (e.tv == TV_ECHAP || e.tv == TV_F1) {
            g_attente = 0;
        } else if (g_attente == 2) {
            const int action = g_sel[V_CLAVIER];
            if (e.tv == TV_SUPPR) donner_touche(action, 0);
            else if (e.sc && (e.sc <= 0xFF || (e.sc >= 0xE000 && e.sc <= 0xE0FF))) donner_touche(action, e.sc);
            else return;
            g_attente = 0;
        }
        return;
    }
    if (mods::saisie()) {   // une ligne de texte d'un mod : les caractères viennent de WM_CHAR (retour arrière compris)
        if (e.tv == TV_ENTREE && !e.repetee) mods::saisie_valider();   // (pas la touche choisie du clavier à l'écran)
        else if (e.tv == TV_ECHAP && !e.repetee) agir(A_RETOUR);
        return;
    }
    if (e.tv == TV_F2 && !e.repetee) {   // la notification d'un mod la plus récente
        mods::presser_notification();
        return;
    }
    switch (e.tv) {
    case TV_HAUT: agir(A_HAUT); break;
    case TV_BAS: agir(A_BAS); break;
    case TV_GAUCHE: agir(A_GAUCHE); break;
    case TV_DROITE: agir(A_DROITE); break;
    case TV_ENTREE:
    case TV_ESPACE:
        if (!e.repetee) agir(A_VALIDER);
        break;
    case TV_ECHAP:
    case TV_RETOUR:
        if (!e.repetee) agir(A_RETOUR);
        break;
    case TV_Q:
    case TV_PAGE_HAUT:
        if (!e.repetee) agir(A_ONGLET_G);
        break;
    case TV_E:
    case TV_PAGE_BAS:
    case TV_TAB:
        if (!e.repetee) agir(A_ONGLET_D);
        break;
    default: break;
    }
}

const Zone* zone_sous(float x, float y, int genre_min) {
    for (auto it = g_zones.rbegin(); it != g_zones.rend(); ++it)   // les dernières dessinées sont au-dessus
        if (it->genre >= genre_min && x >= it->a.x && x < it->b.x && y >= it->a.y && y < it->b.y) return &*it;
    return nullptr;
}
void clic_menu(int bouton) {
    g_pad_dernier = false;
    if (g_attente) {   // un clic annule l'attente
        g_attente = 0;
        return;
    }
    if (bouton == 1) {
        agir(A_RETOUR);
        return;
    }
    float x, y;
    if (!hote::souris(&x, &y)) return;
    if (mods::clic_notification(x, y)) return;
    if (mods::modal()) {
        mods::clic_modal(x, y);
        if (g_seule && !mods::modal()) fermer();
        return;
    }
    if (g_vue == V_MOD && mods::clic(x, y)) return;
    const Zone* z = zone_sous(x, y, Z_LIGNE);
    if (!z) return;
    if (z->genre == Z_ONGLET) {
        aller_onglet(z->i);
        return;
    }
    if (g_sel[g_vue] != z->i) g_confirme = false;
    g_sel[g_vue] = z->i;
    switch (z->genre) {
    case Z_GAUCHE: agir(A_GAUCHE); break;
    case Z_DROITE: agir(A_DROITE); break;
    case Z_CURSEUR: {
        const float jeu = 8 * ui::unite(g_h, settings().menu_size);   // la zone déborde la piste de 8 points de chaque côté
        const float k = std::clamp((x - z->a.x - jeu) / std::max(1.0f, z->b.x - z->a.x - 2 * jeu), 0.0f, 1.0f);
#ifdef _WIN32
        if (g_vue == V_HDRUMBLE) {
            if (!g_c.hd_rumble) break;
            const std::vector<HdrEntree> ent = hdr_lignes();
            if (z->i < 0 || z->i >= (int)ent.size() || ent[z->i].type != HdrEntree::OPT) break;
            const RenHdcOption* opt = rh_option_at(ent[z->i].opt_idx);
            if (!opt || !opt->key || opt->kind != 1) break;
            const int pas = opt->step > 0 ? opt->step : 1;
            const int nv = std::clamp((int)std::lround(k * (opt->max - opt->min) / pas) * pas + opt->min, opt->min, opt->max);
            rh_option_set(opt->key, nv);
            break;
        }
#endif
        const std::vector<int> lv = lignes_de(g_vue);
        if (z->i >= (int)lv.size()) break;
        const Ligne& l = g_lignes[lv[z->i]];
#ifdef _WIN32
        if (l.v == &Choix::vibration && hdr_bloque_vib()) break;
#endif
        changer(l, std::clamp((int)std::lround(k * (l.hi - l.lo) / l.pas) * l.pas + l.lo, l.lo, l.hi));
        break;
    }
    default: {   // la ligne elle-même : une page s'ouvre, une action se fait, une touche ou un bouton attend sa réponse
        bool valide = g_vue == V_MANETTE || g_vue == V_CLAVIER;
#ifdef _WIN32
        if (g_vue == V_HDRUMBLE) {
            const std::vector<HdrEntree> ent = hdr_lignes();
            if (z->i >= 0 && z->i < (int)ent.size()) {
                const HdrEntree::Type tp = ent[z->i].type;
                valide = tp == HdrEntree::TOGGLE_AUTRES || tp == HdrEntree::TOGGLE_AVANCE || tp == HdrEntree::RESET;
            }
        }
#endif
        if (!valide && g_vue != V_HDRUMBLE) {
            const std::vector<int> lv = lignes_de(g_vue);
            valide = z->i < (int)lv.size() && g_lignes[lv[z->i]].genre >= G_PAGE;
        }
        if (valide) agir(A_VALIDER);
        break;
    }
    }
}

void manette_menu() {
    using namespace std::chrono;
    const uint32_t brut = g_pad.load();
    g_pad_ignore &= brut;   // un bouton ignoré compte de nouveau une fois relâché
    const uint32_t e = brut & ~g_pad_ignore;
    const uint32_t nouveaux = e & ~g_pad_avant;
    g_pad_avant = e;
    if (nouveaux) g_pad_dernier = true;
    if (g_attente == 1) {   // le bouton attendu (page de la manette)
        for (int i = Settings::P_SUD; i < Settings::P_NB; i++)
            if (nouveaux & bit(i)) {
                donner_bouton(g_sel[V_MANETTE], i);
                g_attente = 0;
                g_pad_ignore |= brut;   // ce bouton n'agit pas sur le menu tant qu'il reste appuyé
                break;
            }
        return;
    }
    if (g_attente) return;
    // directions : la croix, ou le stick gauche au-delà de la mi-course ; tenues, elles se répètent
    constexpr int32_t T = 16384;
    const int32_t lx = g_pad_lx.load(), ly = g_pad_ly.load();
    int dir = -1;
    if (e & bit(Settings::P_HAUT) || ly > T) dir = 0;
    else if (e & bit(Settings::P_BAS) || ly < -T) dir = 1;
    else if (e & bit(Settings::P_GAUCHE) || lx < -T) dir = 2;
    else if (e & bit(Settings::P_DROITE) || lx > T) dir = 3;
    const auto t = steady_clock::now();
    if (dir != g_dir) {
        g_dir = dir;
        g_dir_t = t + milliseconds(380);
        if (dir >= 0) g_pad_dernier = true, agir((Act)dir);
    } else if (dir >= 0 && t >= g_dir_t) {
        g_dir_t = t + milliseconds(dir < 2 ? 90 : 70);
        agir((Act)dir);
    }
    // stick droit : fait défiler la page d'un mod (onglet Mods, ou une fenêtre d'un mod par-dessus), plus vite à fond
    // (jusqu'à 1400 px/s) ; le focus ne bouge pas
    {
        static steady_clock::time_point t_prec = t;
        const float dt = std::min(0.05f, duration<float>(t - t_prec).count());
        t_prec = t;
        const float ry = g_pad_ry.load() / 32767.0f;
        if (std::fabs(ry) > 0.2f && (g_vue == V_MOD || mods::modal())) {
            const float k = (std::fabs(ry) - 0.2f) / 0.8f;
            mods::defiler((ry > 0 ? -1.0f : 1.0f) * k * k * 1400.0f * dt);   // vers le haut : y positif (Switch)
        }
    }
    if ((nouveaux & bit(Settings::P_BACK)) && !(e & bit(Settings::P_START))) mods::presser_notification();
    if (nouveaux & bit(entree_valider())) agir(A_VALIDER);
    else if (nouveaux & bit(entree_retour())) agir(A_RETOUR);
    else if (nouveaux & bit(Settings::P_EPAULE_G)) agir(A_ONGLET_G);
    else if (nouveaux & bit(Settings::P_EPAULE_D)) agir(A_ONGLET_D);
}

// la manette ouvre et ferme le menu : bouton central, clic du pavé tactile, ou Back et Start ensemble
bool bascule_manette() {
    static uint32_t avant = 0;
    const uint32_t e = g_pad.load(), nouveaux = e & ~avant;
    avant = e;
    const uint32_t accord = bit(Settings::P_BACK) | bit(Settings::P_START);
    return (nouveaux & (bit(Settings::P_GUIDE) | bit(Settings::P_PAVE))) ||
           ((e & accord) == accord && (nouveaux & accord));
}

void init() {
    g_pret = true;
    g_fr = language_code().compare(0, 2, "fr") == 0;
    g_cartes = hote::cartes();
    g_c = choix_de(settings());
    g_c.volume = audio_out::volume();
    g_depart = g_c;
    lignes_init();
    g_t0 = std::chrono::steady_clock::now();
    logf("menu", "in-game menu ready (F1, Insert, or the controller's centre button / touchpad / Back + Start), %zu graphics card(s) listed",
         g_cartes.size());
}

// rappel de la touche du menu, les premières secondes de la partie (pas pendant le relevé des shaders, sans fenêtre)
constexpr double kRappelDuree = 9.0;
double rappel_age() { return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_t0).count(); }
bool rappel_visible() {
    static const bool jamais = getenv("RECOMP_WINDOW_HIDDEN") != nullptr || getenv("RECOMP_NO_MENU_HINT") != nullptr;
    return !jamais && rappel_age() < kRappelDuree;
}

// ---------------------------------------------------------------- dessin
struct Vu {   // une ligne telle qu'elle se montre
    std::string nom, valeur, aide;
    Genre genre = G_CHOIX;
    float part = 0;         // curseur : part remplie
    bool relance = false;   // changée, vaut au prochain lancement
    bool attend = false;    // attend une touche ou un bouton
    bool alerte = false;    // valeur en ambre (« Confirmer ? »)
    bool fige = false;      // ligne grisée, non modifiable (ex. vibrations classiques quand HD Rumble gère la manette)
};
Vu voir(int vue, int i) {
    Vu v;
    if (vue == V_MANETTE || vue == V_CLAVIER) {
        const bool manette = vue == V_MANETTE;
        const int actions = manette ? Settings::PAD_NB : nb_touches();
        v.genre = G_ACTION;
        if (i >= actions) {
            v.nom = T("remettre");
            v.aide = T("remettre_aide");
            return v;
        }
        v.nom = nom_bouton(i);
        v.attend = g_attente && g_sel[vue] == i;
        if (v.attend) v.valeur = T(manette ? "attente_bouton" : "attente_touche");
        else if (manette) v.valeur = nom_entree(settings().pad[i]);
        else v.valeur = settings().keys[i] ? nom_combinaison(settings().keys[i]) : std::string(T("aucune_touche"));
        v.aide = T(v.attend ? (manette ? "attente_bouton_aide" : "attente_touche_aide") : manette ? "ligne_manette_aide" : "ligne_clavier_aide");
        if (manette && !v.attend) v.genre = G_CHOIX;   // Gauche et Droite la changent aussi
        return v;
    }
#ifdef _WIN32
    if (vue == V_HDRUMBLE) {
        const std::vector<HdrEntree> ent = hdr_lignes();
        if (i < 0 || i >= (int)ent.size()) return v;
        const HdrEntree& e = ent[i];
        if (e.type == HdrEntree::INDISPO) {
            v.genre = G_ACTION;
            v.nom = T("hdr_indispo");
            v.valeur = "-";
            v.aide = rh_status_line();
            v.fige = true;
            return v;
        }
        if (e.type == HdrEntree::TOGGLE_AUTRES) {
            v.genre = G_ACTION;
            v.nom = T("hdr_autres");
            v.valeur = T(g_hdr_autres ? "hdr_masquer" : "hdr_afficher");
            v.aide = T("hdr_autres_aide");
            return v;
        }
        if (e.type == HdrEntree::TOGGLE_AVANCE) {
            v.genre = G_ACTION;
            v.nom = T("hdr_avance");
            v.valeur = T(g_hdr_avance ? "hdr_masquer" : "hdr_afficher");
            v.aide = T("hdr_avance_aide");
            return v;
        }
        if (e.type == HdrEntree::RESET) {
            v.genre = G_ACTION;
            v.nom = T("hdr_recommande");
            v.aide = T("hdr_recommande_aide");
            return v;
        }
        const bool griser = !g_c.hd_rumble;
        if (e.type == HdrEntree::RUMBLE_TYPE) {
            static const char* const types[3] = {"Standard", "HD Haptics", "HD Haptics+"};
            v.genre = G_CHOIX;
            v.nom = "Rumble type";
            v.valeur = types[hdr_lire_rumble_type()];
            v.aide = "Standard: regular rumble. HD Haptics: detailed haptic rumble through the voice coils. "
                     "HD Haptics+: adds the controller speaker and reactive L2/R2 triggers over USB and Bluetooth.";
            v.fige = griser;
            return v;
        }
        const RenHdcOption* opt = rh_option_at(e.opt_idx);
        if (!opt || !opt->key) return v;
        int val = opt->def;
        rh_option_get(opt->key, &val);
        v.nom = (opt->label && *opt->label) ? opt->label : opt->key;
        v.aide = (opt->help && *opt->help) ? opt->help : "";
        v.fige = griser;
        if (opt->kind == 0) {
            v.genre = G_CHOIX;
            v.valeur = tx_oui_non(val != 0);
        } else if (opt->kind == 1) {
            v.genre = G_CURSEUR;
            v.part = opt->max > opt->min ? std::clamp((float)(val - opt->min) / (float)(opt->max - opt->min), 0.0f, 1.0f) : 0.0f;
            const size_t kl = strlen(opt->key);
            if (kl >= 3 && strcmp(opt->key + kl - 3, "_ms") == 0) v.valeur = std::to_string(val) + " ms";
            else v.valeur = pourcent(val);
        } else {
            v.genre = G_CHOIX;
            const std::vector<std::string> ch = hdr_choix(opt->choices);
            v.valeur = !ch.empty() ? ch[std::clamp(val, 0, (int)ch.size() - 1)] : std::to_string(val);
        }
        return v;
    }
#endif
    const std::vector<int> lv = lignes_de(vue);
    const Ligne& l = g_lignes[lv[i]];
    v.genre = l.genre;
    v.nom = T(l.nom);
    v.aide = T((std::string(l.nom) + "_aide").c_str());
    if (l.v) {
        const int val = g_c.*l.v;
        v.valeur = l.texte(val);
        v.part = l.hi > l.lo ? (float)(val - l.lo) / (float)(l.hi - l.lo) : 0;
        v.relance = l.relance && val != g_depart.*l.v;
    }
    if (l.genre == G_PAGE) {
        if (l.ouvre == V_MANETTE) v.valeur = T(defaut_manette() ? "defaut" : "perso_m");
        else if (l.ouvre == V_CLAVIER) v.valeur = T(defaut_clavier() ? "defaut" : "perso_f");
        else v.valeur = T("ouvrir");
    }
    if (l.genre == G_ACTION && g_confirme && g_sel[vue] == i) v.valeur = T("confirmer"), v.alerte = true;
    if (l.v == &Choix::volume && !g_volume_garde) v.aide += std::string(" ") + T("volume_partie");
    if (l.v == &Choix::dlss_modele)   // une description par modèle
        v.aide = T(("dlss_modele_aide" + std::to_string(std::clamp(g_c.dlss_modele, 0, 3))).c_str());
#ifdef _WIN32
    if (l.v == &Choix::hd_rumble)
        v.aide += std::string("\n") + rh_status_line();
    if (l.v == &Choix::vibration && hdr_bloque_vib()) {
        v.valeur = "-";
        v.aide = T("vib_hdr_aide");
        v.fige = true;
    }
#endif
    return v;
}

void dessiner_menu(ui::Ctx& c) {
    using namespace ui;
    const float s = c.s, w = c.w, h = c.h;
    g_zones.clear();
    c.d->AddRectFilled(ImVec2(0, 0), ImVec2(w, h), kVoile);
    const float marge = std::max(12 * s, h * 0.03f), bord = 26 * s;
    const float pw = std::min(w - 2 * marge, 880 * s);
    const float h_entete = 58 * s, h_onglets = 42 * s, h_ligne = 38 * s, h_aide = 100 * s, h_invites = 46 * s;
    const int n = nb_lignes(g_vue);
    // la liste garde la hauteur de la vue la plus longue des onglets (le panneau ne change pas de taille d'un onglet à
    // l'autre), moins si la fenêtre est petite ; une page plus longue défile
    int visibles = 0;
    for (int v = 0; v < V_NB_ONGLETS; v++) visibles = std::max(visibles, nb_lignes(v));
    visibles = std::clamp(std::min(visibles, (int)((h - 2 * marge - h_entete - h_onglets - h_aide - h_invites) / h_ligne)), 3, 12);
    const float ph = h_entete + h_onglets + visibles * h_ligne + h_aide + h_invites;
    const ImVec2 a(std::floor((w - pw) * 0.5f), std::floor(std::max(marge * 0.5f, (h - ph) * 0.5f))), b(a.x + pw, a.y + ph);
    const float trait = std::max(1.0f, s);
    ombre(c, a, b, 26 * s, 0.9f);
    c.d->AddRectFilled(a, b, kFond, 5 * s);
    c.d->AddRect(a, b, kTrait, 5 * s, 0, trait);

    // ---- en-tête
    float y = a.y;
    texte_milieu(c, c.f.titre, 30 * s, a.x + bord, y + h_entete * 0.5f, kVert, T("titre"));
    texte_milieu_droite(c, c.f.texte, 13 * s, b.x - bord, y + h_entete * 0.5f, kGris, T("jeu_nom"));
    y += h_entete;
    c.d->AddLine(ImVec2(a.x, y), ImVec2(b.x, y), kTrait, trait);

    // ---- onglets (et le titre de la page ouverte, à droite)
    const int onglet = onglet_courant();
    static const char* const noms_onglets[V_NB_ONGLETS] = {"o_graphismes", "o_controles", "o_jeu"};
    {
        // les trois du runtime, puis Mods et ceux des greffons ; plus petits s'ils ne tiennent pas
        const int no = nb_onglets();
        std::vector<std::string> noms;
        std::vector<int> badges;
        for (int i = 0; i < no; i++) {
            noms.push_back(i < V_NB_ONGLETS ? T(noms_onglets[i]) : mods::titre_onglet(i - V_NB_ONGLETS - 1));
            badges.push_back(i > V_NB_ONGLETS ? mods::badge_onglet(i - V_NB_ONGLETS - 1) : 0);
        }
        float opx = 18 * s, ecart = 34 * s;
        auto largeur = [&] {
            float l = 0;
            for (auto& nm : noms) l += taille_de(c.f.titre, opx, nm.c_str()).x + ecart;
            return l;
        };
        while (opx > 12 * s && largeur() > pw - 2 * bord - 160 * s) opx -= s, ecart = std::max(18 * s, ecart - 2 * s);
        float x = a.x + bord;
        for (int i = 0; i < no; i++) {
            const char* nom = noms[i].c_str();
            const float tw = taille_de(c.f.titre, opx, nom).x;
            texte_milieu(c, c.f.titre, opx, x, y + h_onglets * 0.5f, i == onglet ? kVert : kGris, nom);
            if (i == onglet) c.d->AddRectFilled(ImVec2(x, y + h_onglets - 3 * s), ImVec2(x + tw, y + h_onglets), kVert);
            if (badges[i]) c.d->AddCircleFilled(ImVec2(x + tw + 5 * s, y + h_onglets * 0.3f), 3.5f * s, kVert);
            g_zones.push_back({ImVec2(x - 12 * s, y), ImVec2(x + tw + 12 * s, y + h_onglets), Z_ONGLET, i});
            x += tw + ecart;
        }
    }
    const float y_onglets = y;
    if (g_vue == V_MANETTE || g_vue == V_CLAVIER)
        texte_milieu_droite(c, c.f.titre, 15 * s, b.x - bord, y + h_onglets * 0.5f, kVertPale, T(g_vue == V_MANETTE ? "p_manette" : "p_clavier"));
#ifdef _WIN32
    else if (g_vue == V_HDRUMBLE)
        texte_milieu_droite(c, c.f.titre, 15 * s, b.x - bord, y + h_onglets * 0.5f, kVertPale, T("p_hdr"));
#endif
    y += h_onglets;
    c.d->AddLine(ImVec2(a.x, y), ImVec2(b.x, y), kTrait, trait);

    // ---- lignes ; un onglet de mod : son contenu (ui_mods.cpp), la description de l'élément choisi en aide
    Vu choisie;
    if (g_vue == V_MOD) {
        std::string titre_page;
        mods::dessiner_contenu(c, ImVec2(a.x, y), ImVec2(b.x, y + visibles * h_ligne), &choisie.aide, &titre_page);
        if (!titre_page.empty())
            texte_milieu_droite(c, c.f.titre, 15 * s, b.x - bord, y_onglets + h_onglets * 0.5f, kVertPale, titre_page.c_str());
        choisie.genre = mods::a_valeur(mods::GAUCHE) ? G_CHOIX : G_PAGE;
    } else {
    int& sel = g_sel[g_vue];
    int& defil = g_defil[g_vue];
    sel = std::clamp(sel, 0, n - 1);
    if (sel < defil) defil = sel;
    if (sel >= defil + visibles) defil = sel - visibles + 1;
    defil = std::clamp(defil, 0, std::max(0, n - visibles));
    const float px = 18 * s;
    for (int k = 0; k < visibles && defil + k < n; k++) {
        const int i = defil + k;
        const Vu v = voir(g_vue, i);
        const bool choisi = i == sel;
        if (choisi) choisie = v;
        const float ya = y + k * h_ligne, yb = ya + h_ligne, ym = (ya + yb) * 0.5f;
        g_zones.push_back({ImVec2(a.x, ya), ImVec2(b.x, yb), Z_LIGNE, i});
        if (choisi) {
            c.d->AddRectFilled(ImVec2(a.x + trait, ya), ImVec2(b.x - trait, yb), kFondLigne);
            c.d->AddRectFilled(ImVec2(a.x + trait, ya), ImVec2(a.x + trait + 3 * s, yb), kVert);
        }
        texte_milieu(c, c.f.texte, px, a.x + bord, ym, v.fige ? (choisi ? kTexte : kGris) : choisi ? kBlanc : kTexte, v.nom.c_str());
        const float xr = b.x - bord;
        const ImU32 col = v.fige ? kGris : v.alerte || v.attend ? kAmbre : choisi ? kVert : kVertPale;
        if (v.genre == G_CURSEUR && !v.fige) {
            const float fl = 16 * s, nombre = 64 * s, piste = 190 * s, x1 = xr - fl - nombre, x0 = x1 - piste, ep = 3 * s;
            c.d->AddRectFilled(ImVec2(x0, ym - ep), ImVec2(x1, ym + ep), alpha(kVertFonce, 0.45f), ep);
            c.d->AddRectFilled(ImVec2(x0, ym - ep), ImVec2(x0 + piste * v.part, ym + ep), choisi ? kVert : kVertFonce, ep);
            c.d->AddCircleFilled(ImVec2(x0 + piste * v.part, ym), 7 * s, choisi ? kBlanc : kVertPale);
            texte_milieu_droite(c, c.f.gras, px, xr - fl, ym, col, v.valeur.c_str());   // aligné sur les valeurs des choix
            g_zones.push_back({ImVec2(x0 - 8 * s, ya), ImVec2(x1 + 8 * s, yb), Z_CURSEUR, i});
        } else {
            const bool fleches = choisi && v.genre == G_CHOIX && !v.fige;
            const float fl = 16 * s;   // place d'une flèche
            const float place = pw * 0.52f - 2 * fl;
            const float vpx = taille_qui_tient(c.f.gras, px, 11 * s, s, place, v.valeur.c_str());
            const float tw = taille_de(c.f.gras, vpx, v.valeur.c_str()).x;
            const float tx = xr - fl - tw;
            texte_milieu(c, c.f.gras, vpx, tx, ym, col, v.valeur.c_str());
            if (fleches) {
                triangle(c, ImVec2(xr - 5 * s, ym), 10 * s, 1, kVert);
                triangle(c, ImVec2(tx - fl + 5 * s, ym), 10 * s, 0, kVert);
            } else if (v.genre == G_PAGE && !v.fige) {
                triangle(c, ImVec2(xr - 5 * s, ym), 10 * s, 1, choisi ? kVert : kGris);
            }
            if (v.genre == G_CHOIX && !v.fige) {   // moitié gauche : la valeur d'avant ; moitié droite : la suivante
                const float xm = tx + tw * 0.5f;
                g_zones.push_back({ImVec2(tx - fl - 8 * s, ya), ImVec2(xm, yb), Z_GAUCHE, i});
                g_zones.push_back({ImVec2(xm, ya), ImVec2(b.x, yb), Z_DROITE, i});
            }
            if (v.relance) texte_milieu_droite(c, c.f.texte, 12 * s, tx - fl - 14 * s, ym, kAmbre, T("relance"));
        }
    }
    if (n > visibles) {   // ascenseur
        const float piste = visibles * h_ligne, hb = piste * visibles / n, yb0 = y + piste * defil / n;
        c.d->AddRectFilled(ImVec2(b.x - 5 * s, yb0 + 2 * s), ImVec2(b.x - 2 * s, yb0 + hb - 2 * s), alpha(kVert, 0.55f), 2 * s);
    }
    }   // (pas un onglet de mod)
    y += visibles * h_ligne;
    c.d->AddLine(ImVec2(a.x, y), ImVec2(b.x, y), kTrait, trait);

    // ---- aide de la ligne choisie, puis ce qui est en service ou ce qui attend le prochain lancement
    {
        const float largeur = pw - 2 * bord;
        float apx = 15 * s;
        std::string note;
        ImU32 note_col = kGris;
        if (choisie.relance) {
            note = T("relance_note"), note_col = kAmbre;
        } else if (g_vue == V_GRAPHISMES) {
            const std::string t = hote::technique(), carte = hote::carte();
            if (!t.empty()) note = T("en_service") + t;
            if (!carte.empty()) note += (note.empty() ? "" : "   ·   ") + std::string(T("carte_service")) + carte;
        } else if (g_vue == V_JEU) {
            note = T("tourne");
#ifdef _WIN32
        } else if (g_vue == V_HDRUMBLE) {
            note = std::string(rh_status_line()) + "   ·   Powered by RenHDrum";
#endif
        }
        const float dispo = h_aide - 20 * s;
        auto hauteur = [&](float p) {
            float t = paragraphe(c, c.f.texte, p, ImVec2(0, 0), 0, choisie.aide.c_str(), largeur, false);
            if (!note.empty()) t += p * 0.55f + paragraphe(c, c.f.texte, p * 0.9f, ImVec2(0, 0), 0, note.c_str(), largeur, false);
            return t;
        };
        while (apx > 10 * s && hauteur(apx) > dispo) apx -= s;
        float ya = y + 10 * s;
        ya += paragraphe(c, c.f.texte, apx, ImVec2(a.x + bord, ya), choisie.attend ? kAmbre : kTexte, choisie.aide.c_str(), largeur);
        if (!note.empty()) paragraphe(c, c.f.texte, apx * 0.9f, ImVec2(a.x + bord, ya + apx * 0.55f), note_col, note.c_str(), largeur);
    }
    y += h_aide;
    c.d->AddLine(ImVec2(a.x, y), ImVec2(b.x, y), kTrait, trait);

    // ---- invites
    {
        const char* entree = T("t_entree");
        const char* echap = T("t_echap");
        const bool page = g_vue == V_MANETTE || g_vue == V_CLAVIER || g_vue == V_HDRUMBLE;
        std::vector<Invite> v;
        if (g_attente) {
            v.push_back({kTouche_, T("i_retour"), echap});
        } else if (g_vue == V_MOD && mods::saisie()) {
            v.push_back({kValider, T("i_valider"), entree});
            v.push_back({kRetour, T("i_retour"), echap});
        } else if (g_vue == V_MOD) {
            v.push_back({kHautBas, T("i_choisir")});
            if (choisie.genre == G_CHOIX) v.push_back({kGaucheDroite, T("i_changer")});
            v.push_back({kValider, T("i_valider"), entree});
            v.push_back({kOnglets, T("i_onglet")});
            v.push_back({kRetour, T("i_retour"), echap});
        } else {
            v.push_back({kHautBas, T("i_choisir")});
            if ((choisie.genre == G_CHOIX || choisie.genre == G_CURSEUR) && !choisie.fige) v.push_back({kGaucheDroite, T("i_changer")});
            if ((choisie.genre >= G_PAGE && !choisie.fige) || g_vue == V_MANETTE || g_vue == V_CLAVIER)
                v.push_back({kValider, T("i_valider"), entree});
            if (!page) v.push_back({kOnglets, T("i_onglet")});
            v.push_back({kRetour, T(page ? "i_retour" : "i_fermer"), echap});
        }
        float ipx = 15 * s;
        const float place = pw - 2 * bord;
        while (ipx > 9 * s && invites(c, ImVec2(0, 0), v.data(), (int)v.size(), ipx, false) > place) ipx -= s;
        const float iw = invites(c, ImVec2(0, 0), v.data(), (int)v.size(), ipx, false), ih = ipx + 10 * s;
        invites(c, ImVec2(b.x - bord - iw, y + (h_invites - ih) * 0.5f), v.data(), (int)v.size(), ipx, true);
    }

    // ---- souris : la ligne sous le curseur est choisie quand il bouge (jamais pendant une attente)
    float mx, my;
    if (hote::souris(&mx, &my) && (std::fabs(mx - g_souris_x) > 1 || std::fabs(my - g_souris_y) > 1)) {
        const bool premier = g_souris_x < 0;
        g_souris_x = mx, g_souris_y = my;
        if (!premier && !g_attente && g_vue == V_MOD) mods::survol(mx, my);
        if (!premier && !g_attente && g_vue != V_MOD) {
            for (const Zone& z : g_zones)
                if (z.genre == Z_LIGNE && mx >= z.a.x && mx < z.b.x && my >= z.a.y && my < z.b.y && g_sel[g_vue] != z.i) {
                    g_sel[g_vue] = z.i;
                    g_confirme = false;
                    g_pad_dernier = false;
                }
        }
    }
}

void dessiner_compteur(ui::Ctx& c) {
    using namespace ui;
    const float s = c.s, px = 17 * s;
    char t[32];
    snprintf(t, sizeof t, "%.0f FPS", hote::images_par_seconde());
    const ImVec2 tt = taille_de(c.f.gras, px, t);
    const float m = 12 * s, pad_x = 9 * s, hh = px + 10 * s;
    const ImVec2 b(c.w - m, m + hh), a(b.x - tt.x - 2 * pad_x, m);
    c.d->AddRectFilled(a, b, rvb(0x030604, 190), 4 * s);
    texte_milieu(c, c.f.gras, px, a.x + pad_x, (a.y + b.y) * 0.5f, kVert, t);
}

void dessiner_rappel(ui::Ctx& c) {
    using namespace ui;
    const float s = c.s, px = 15 * s, hh = px + 10 * s, m = 14 * s, pad_x = 10 * s;
    const Invite in{kTouche_, T("rappel"), "F1"};
    Ctx c2 = c;
    c2.pad = false;
    const float iw = invites(c2, ImVec2(0, 0), &in, 1, px, false);
    const ImVec2 a(m, c.h - m - hh - 2 * 6 * s), b(m + iw + 2 * pad_x, c.h - m);
    c.d->AddRectFilled(a, b, rvb(0x030604, 200), 5 * s);
    invites(c2, ImVec2(a.x + pad_x, a.y + 6 * s), &in, 1, px, true);
}

// avis des greffons (menu.h, avis) : texte et durée sous verrou ; le décompte part de la première image qui le montre
std::mutex g_avis_mx;
std::string g_avis;
int g_avis_secondes = 0;
std::chrono::steady_clock::time_point g_avis_debut{};
bool g_avis_montre = false;

bool avis_visible() {
    std::lock_guard<std::mutex> lk(g_avis_mx);
    if (g_avis.empty()) return false;
    const auto t = std::chrono::steady_clock::now();
    if (!g_avis_montre) {
        g_avis_montre = true;
        g_avis_debut = t;
    }
    if (std::chrono::duration<double>(t - g_avis_debut).count() < g_avis_secondes) return true;
    g_avis.clear();
    return false;
}

void dessiner_avis(ui::Ctx& c) {
    using namespace ui;
    std::string t;
    {
        std::lock_guard<std::mutex> lk(g_avis_mx);
        t = g_avis;
    }
    if (t.empty()) return;
    const float s = c.s, px = 16 * s, hh = px + 14 * s, m = 14 * s, pad_x = 14 * s;
    const ImVec2 tt = taille_de(c.f.gras, px, t.c_str());
    const float w = std::min(tt.x + 2 * pad_x, c.w - 2 * m);
    const ImVec2 a((c.w - w) * 0.5f, m), b((c.w + w) * 0.5f, m + hh);
    c.d->AddRectFilled(a, b, rvb(0x030604, 215), 5 * s);
    c.d->PushClipRect(a, b, true);
    texte_milieu(c, c.f.gras, px, a.x + pad_x, (a.y + b.y) * 0.5f, kBlanc, t.c_str());
    c.d->PopClipRect();
}

}  // namespace

// ---------------------------------------------------------------- interface (menu.h)
void avis(const std::string& texte, int secondes) {
    std::lock_guard<std::mutex> lk(g_avis_mx);
    g_avis = texte;
    g_avis_secondes = std::max(1, std::min(secondes, 600));
    g_avis_montre = false;
}

bool touche(unsigned tv, unsigned scancode, bool repetee) {
    // F1 ouvre et ferme toujours ; Inser aussi, sauf si le joueur l'a donnée à une action du jeu
    bool bascule = tv == TV_F1;
    if (tv == TV_INSER) {
        bascule = true;
        // (seule ou dans une combinaison)
        for (int i = 0; i < Settings::K_NB; i++) bascule = bascule && (settings().keys[i] & 0xFFFF) != SC_INSER;
    }
    const bool ouvert = g_ouvert.load();
    if (bascule && !(ouvert && g_attente)) {
        if (!repetee) {
            std::lock_guard<std::mutex> lk(g_ev_mx);
            g_evs.push_back({Ev::BASCULE});
        }
        return true;
    }
    if (!ouvert) return false;
    std::lock_guard<std::mutex> lk(g_ev_mx);
    Ev e{Ev::TOUCHE};
    e.tv = tv, e.sc = scancode, e.repetee = repetee;
    g_evs.push_back(e);
    return true;
}
void molette(int crans) {
    if (!g_ouvert.load() || !crans) return;
    std::lock_guard<std::mutex> lk(g_ev_mx);
    Ev e{Ev::MOLETTE};
    e.n = crans;
    g_evs.push_back(e);
}
void clic(int bouton) {
    if (!g_ouvert.load()) return;
    std::lock_guard<std::mutex> lk(g_ev_mx);
    Ev e{Ev::CLIC};
    e.n = bouton;
    g_evs.push_back(e);
}

void caractere(uint32_t cp) {
    if (!g_ouvert.load()) return;
    std::lock_guard<std::mutex> lk(g_ev_mx);
    Ev e{Ev::CARACTERE};
    e.n = (int)cp;
    g_evs.push_back(e);
}

void manette(uint32_t entrees, int32_t lx, int32_t ly, int32_t ry) {
    g_pad.store(entrees, std::memory_order_relaxed);
    g_pad_ry.store(ry, std::memory_order_relaxed);
    g_pad_lx.store(lx, std::memory_order_relaxed);
    g_pad_ly.store(ly, std::memory_order_relaxed);
}
bool masquer(bool neutre) {
    if (g_ouvert.load(std::memory_order_relaxed)) return true;
    if (g_relache.load(std::memory_order_relaxed)) {
        if (!neutre) return true;
        g_relache = false;
    }
    return false;
}
bool ouvert() { return g_ouvert.load(std::memory_order_relaxed); }
namespace {
std::atomic<bool> g_saisie_texte{false};   // mods::saisie(), relu à chaque image par a_dessiner
}
bool saisie_texte() { return g_saisie_texte.load(std::memory_order_relaxed); }

bool a_dessiner() {
    if (!g_pret) init();
    g_saisie_texte.store(mods::saisie(), std::memory_order_relaxed);
    {   // Alt+Entrée et F11 pendant que le menu est ouvert : la ligne Affichage suit (elle n'était relue qu'à l'ouverture)
        static bool vu = false;
        const bool pe = hote::plein_ecran();
        if (pe != vu) {
            vu = pe;
            if (g_ouvert) g_c.plein_ecran = pe;
        }
    }
    std::vector<Ev> evs;
    {
        std::lock_guard<std::mutex> lk(g_ev_mx);
        evs.swap(g_evs);
    }
    // (pendant l'attente d'un bouton, le bouton central, le pavé tactile et Back + Start sont des réponses, pas la fermeture)
    bool bascule = bascule_manette() && !(g_ouvert && g_attente);
    if (bascule) g_pad_dernier = true;
    for (const Ev& e : evs) {
        if (e.type == Ev::BASCULE) {
            bascule = true;
            g_pad_dernier = false;
        } else if (!g_ouvert) {
            continue;
        } else if (e.type == Ev::TOUCHE) {
            touche_menu(e);
        } else if (e.type == Ev::CLIC) {
            clic_menu(e.n);
        } else if (e.type == Ev::CARACTERE) {
            mods::caractere((uint32_t)e.n);
        } else if (e.type == Ev::MOLETTE && (g_vue == V_MOD || mods::modal())) {
            mods::molette(e.n);
        } else if (e.type == Ev::MOLETTE && !g_attente) {   // la molette fait défiler les lignes
            const int n = nb_lignes(g_vue);
            g_sel[g_vue] = std::clamp(g_sel[g_vue] - e.n, 0, n - 1);
            g_confirme = false;
        }
    }
    if (bascule) {
        if (g_ouvert) fermer();
        else ouvrir();
    } else if (g_ouvert) {
        manette_menu();
    }
    // la fenêtre surgissante d'un mod, demandée menu fermé : le menu s'ouvre pour elle seule (le jeu n'a plus les entrées)
    const bool dessus = mods::a_dessiner();
    if (!g_ouvert && mods::surgissante_seule()) {
        ouvrir();
        g_seule = true;
    } else if (g_ouvert && g_seule && !mods::modal()) {
        fermer();
    }
    if (g_ouvert && g_vue == V_MOD && nb_onglets_mods() == 0) g_vue = V_JEU;   // plus de mod (refusé)
    if (g_vue == V_MOD) g_onglet_mod = mods::onglet_ouvert();   // un onglet de mod retiré (ou en panne) : sa place change
    const bool av = avis_visible();
    return g_ouvert || settings().show_fps || rappel_visible() || av || dessus;
}

void dessiner(float w, float h) {
    g_h = h;
    ui::Ctx c{ImGui::GetBackgroundDrawList(), ui::polices(), ui::unite(h, settings().menu_size), w, h, g_pad_dernier};
    // points des boutons de façade dans les invites : 0 haut, 1 droite, 2 gauche, 3 bas
    auto point = [](int e) { return e == Settings::P_NORD ? 0 : e == Settings::P_EST ? 1 : e == Settings::P_OUEST ? 2 : 3; };
    c.point_valider = point(entree_valider());
    c.point_retour = point(entree_retour());
    if (settings().show_fps) dessiner_compteur(c);
    if (g_ouvert && !g_seule) dessiner_menu(c);
    else if (!g_ouvert && rappel_visible()) dessiner_rappel(c);
    mods::dessiner_dessus(c, g_ouvert && !g_seule);   // fenêtre surgissante, question, notifications des mods
    dessiner_avis(c);
}

}  // namespace menu
}  // namespace hos
