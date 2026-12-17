// Ce que le cœur de l'extension « ui » (ui_coeur.cpp) demande à son hôte, et ce qu'il lui rend.
//
// Deux hôtes : le jeu (plugin.cpp charge les greffons, ui_mods.cpp dessine dans le menu en jeu) et le launcher
// (launcher/mods_ui.cpp charge les greffons qui exportent sar_ui_init et dessine l'écran de démarrage). Chacun fournit
// les fonctions ci-dessous ; le cœur n'inclut rien d'autre de l'un ou de l'autre (ni ImGui, ni Direct2D).
#pragma once
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <string>

namespace hos {

// ---- fournis par l'hôte : les greffons chargés (g : 0 .. plugin_nombre() - 1)
int plugin_nombre();                                   // greffons inscrits (refusés compris)
bool plugin_actif(int g);                              // chargé et accepté
const char* plugin_mod(int g);                         // nom du mod
const char* plugin_dossier(int g);                     // dossier du mod
void plugin_journal_v(int g, const char* fmt, va_list ap);
int plugin_reglage_lire(int g, const char* k, char* out, size_t cap);
int plugin_reglage_ecrire(int g, const char* k, const char* v);
std::string plugin_dossier_donnees(int g);             // <dossier du joueur>/mod-data/<mod>, créé ; "" sinon
const char* plugin_version_port();                     // recomp/VERSION

namespace uih {
uint32_t hote();                    // SAR_UI_HOST_GAME ou SAR_UI_HOST_LAUNCHER
std::string langue();               // langue du menu à cet instant ("en", "fr", "pt-BR"…)
std::string profil();               // le joueur (SarUiBuilder.profile_name) ; "" sans profils
const char* journal_nom();          // le fichier où les fautes sont écrites, pour les avis (« recomp_run.log »)
void avis(const std::string& texte, int secondes);   // une ligne au joueur, par-dessus tout ; n'importe quel fil
bool ouvrir_url(const char* url);   // http(s) dans le navigateur du joueur
bool presse_papiers(const std::string& utf8);
// textures des greffons : RGBA8, alpha droit, copiées ; 0 refusée (1 à 4096 de côté, octets_ligne ≥ largeur × 4)
uint32_t texture_creer(int w, int h, const uint8_t* rgba, int octets_ligne);
bool texture_maj(uint32_t t, const uint8_t* rgba, int octets_ligne);
void texture_detruire(uint32_t t);
}  // namespace uih

// ---- fournis par ui_coeur.cpp à l'hôte
// SarPluginApi.extension("ui", 1) du greffon g (jeu), ou la table que sar_ui_init reçoit (launcher) ; nullptr sinon
const void* ui_extension(int g, const char* nom, uint32_t version);
// greffon qui a refusé de se charger (ou son sar_ui_init) : ce qu'il a inscrit s'en va, sans on_close
void ui_oublier(int g);
// le joueur a désactivé le mod du greffon g (launcher) : son on_close, puis ce qu'il a inscrit et ses textures s'en vont
void ui_fermer(int g);
// la place g fermée redevient libre : ui_extension(g) y donne une table neuve (launcher : le mod réactivé, la partie finie)
void ui_liberer(int g);
// fin de l'hôte : on_close des greffons (une fois)
void ui_fermer_tout();

namespace uic {
// une entrée du joueur dans une page d'un greffon (manette, clavier ; la souris passe par les zones de chaque hôte)
enum Act { HAUT, BAS, GAUCHE, DROITE, VALIDER, RETOUR };
}  // namespace uic

}  // namespace hos
