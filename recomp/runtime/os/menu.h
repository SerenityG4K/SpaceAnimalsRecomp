// Menu en jeu (menu.cpp) : les réglages pendant la partie, dessinés par-dessus l'image du jeu à la dernière étape de
// la présentation. F1 (ou Inser) l'ouvre et le ferme ; à la manette, le bouton central (Guide, PS, Home), ou Back et
// Start ensemble (Share et Options, − et +). Tant qu'il est ouvert, le jeu ne reçoit ni clavier ni manette ; il
// continue de tourner (mettre le jeu en pause d'abord).
//
// D'après le menu des recompilations Switch 2 de MagicBeanDev (Longshot, GPLv3 :
// https://git.magicbean.dev/MagicBeanDev/Longshot, gpu/vk/vk_menu.cpp, vk_imgui.cpp, vk_ui.h) : même principe (Dear
// ImGui pour le dessin seulement, ses propres touches, manette et souris, lignes à valeur, lignes « au prochain
// lancement »), réécrit pour ce jeu, ses réglages (recomp.ini) et l'allure de son launcher.
//
// Trois fichiers :
//   menu.cpp       les lignes, les entrées, le dessin (listes de dessin de Dear ImGui) ; ni Windows ni Vulkan ;
//   menu_ui.h      l'allure (couleurs du launcher, textes, touches dessinées) ;
//   menu_vk.cpp    Dear ImGui sur les images de la fenêtre (Vulkan), polices, textures.
// Le reste de l'hôte lui parle par les fonctions ci-dessous, et lui rend les services de l'espace hote.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace hos {
// journal (hos.h) : redéclaré ici, menu.cpp et menu_vk.cpp n'incluent pas hos.h (qui tire cpu.h)
void logf(const char* tag, const char* fmt, ...) __attribute__((format(printf, 2, 3)));

namespace menu {

// ---- fil de la fenêtre (present.cpp) ----
// Touche enfoncée (WM_KEYDOWN, WM_SYSKEYDOWN) : touche virtuelle de Windows, scancode (0xE0xx : touche étendue),
// répétition automatique. Vrai : le menu l'a prise (fermé, seulement celles qui l'ouvrent ; ouvert, tout le clavier).
bool touche(unsigned tv, unsigned scancode, bool repetee);
void molette(int crans);   // molette de la souris, en crans (positif : vers le haut) ; sans effet menu fermé
void clic(int bouton);     // bouton de la souris enfoncé dans la fenêtre : 0 gauche, 1 droit ; sans effet menu fermé
// caractère tapé (WM_CHAR, UTF-32) : pour une ligne de texte d'un mod (ui_mods.cpp) ; ignoré sinon
void caractere(uint32_t cp);
// une ligne de texte d'un mod prend le clavier (n'importe quel fil ; mis à jour à chaque image) : sous Linux, la fenêtre
// n'active la saisie de texte de SDL que pendant ce temps (sinon une méthode de saisie ou le clavier virtuel de Steam
// pourrait prendre les touches du jeu)
bool saisie_texte();

// ---- lecture des entrées (input.cpp, fil du jeu) ----
// État brut des manettes à chaque lecture : entrées appuyées (un bit par Settings::P_*, par position, sans les
// réglages du joueur) et stick gauche (±32767, haut = +y).
void manette(uint32_t entrees, int32_t lx, int32_t ly, int32_t ry);   // ry : stick droit (défile la page d'un mod)
// Le jeu ne doit recevoir aucune entrée : menu ouvert, ou juste fermé et un bouton de la fermeture encore appuyé
// (`neutre` : aucun bouton du jeu appuyé à cette lecture, ce qui lève l'attente).
bool masquer(bool neutre);
// Menu fermé, les entrées (bits Settings::P_*) que la notification d'un mod à répondre pendant la partie prend au jeu
// (SarUiToast.hold_button, dismiss_button) : le jeu ne voit pas les boutons de la Switch qui leur sont donnés.
uint32_t entrees_prises();

// ---- présentation (menu_vk.cpp, fil qui présente) ----
// Une fois par image présentée : entrées traitées ; vrai s'il y a quelque chose à dessiner (menu ouvert, compteur
// d'images, rappel de la touche au démarrage). Rien ne coûte tant que c'est faux.
bool a_dessiner();
void dessiner(float w, float h);   // entre vk::debut et vk::enregistrer : le menu, le compteur, le rappel
bool ouvert();

// ---- avis (n'importe quel fil) ----
// Une ligne en haut au milieu de l'image pendant `secondes` (comptées dès qu'elle se montre), menu ouvert ou non ; un
// avis plus récent remplace le précédent. Pour les greffons (plugin.cpp : SarPluginApi.notice, refus d'un greffon).
void avis(const std::string& texte, int secondes);

// ---- services de l'hôte ----
namespace hote {
std::string nom_touche(unsigned scancode);   // present.cpp : nom de la touche sur le clavier du joueur (« A », « Espace »)
bool plein_ecran();                          // present.cpp : plein écran sans bordure (sinon fenêtré)
void plein_ecran(bool oui);                  // present.cpp : bascule, comme Alt+Entrée
void quitter();                              // present.cpp : ferme le jeu comme la croix de la fenêtre
bool souris(float* x, float* y);             // present.cpp : curseur dans la fenêtre du jeu, en pixels ; faux hors d'elle
double images_par_seconde();                 // present.cpp : cadence mesurée (une valeur par seconde)
std::vector<std::string> cartes();           // menu_vk.cpp : cartes graphiques vues par Vulkan
std::string carte();                         // menu_vk.cpp : celle qui sert
std::string technique();                     // vk_render.cpp : DLSS ou FSR en service (« DLSS 4, modèle K… »), vide sinon
bool ouvrir_url(const std::string& url);      // present.cpp : http(s) dans le navigateur du joueur ; faux si impossible
bool presse_papiers(const std::string& t);    // present.cpp : texte UTF-8 dans le presse-papiers ; faux si impossible
}  // namespace hote

// ---- textures des greffons (menu_vk.cpp) : RGBA8, alpha droit, copiées ; pour l'extension « ui » (ui_mods.cpp)
namespace textures {
// n'importe quel fil. creer : 0 si refusée (taille hors de 1..4096, plus de place) ; les pixels sont lus avant tout verrou
uint32_t creer(int w, int h, const uint8_t* rgba, int octets_ligne);
bool mettre_a_jour(uint32_t t, const uint8_t* rgba, int octets_ligne);
void detruire(uint32_t t);
// fil qui présente, pendant le dessin : l'identifiant de Dear ImGui (ImTextureID) de la texture, envoyée au GPU avant
// le rendu de cette image ; 0 si elle n'existe pas ou n'a pas pu être faite
uint64_t id(uint32_t t, int* w = nullptr, int* h = nullptr);
}  // namespace textures

}  // namespace menu
}  // namespace hos
