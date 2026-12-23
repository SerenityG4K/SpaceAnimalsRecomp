// Interface des mods dans le menu en jeu : l'extension « ui » des greffons (plugin/sar_ui.h), sur le menu de menu.cpp.
//
// ui_coeur.cpp (commun au launcher) tient ce que les greffons inscrivent et leur construit les pages (build : une
// liste de descripteurs) ; ui_mods.cpp les dessine avec l'allure du menu (menu_ui.h). menu.cpp lui donne l'onglet
// Mods, les onglets des greffons, les entrées
// quand une page d'un mod a la main, et le dessus de l'image (fenêtre surgissante, question, notifications).
//
// Fils : les inscriptions viennent de n'importe quel fil (sous verrou) ; construction, dessin et entrées sur le fil qui
// présente (menu.cpp), sans le verrou pendant les rappels des greffons.
#pragma once
#include <cstdarg>
#include <cstdint>
#include <string>
#include <vector>

#include "menu_ui.h"
#include "ui_hote.h"   // plugin_* (plugin.cpp), ui_extension, ui_oublier, ui_fermer_tout (ui_coeur.cpp)

namespace hos {

namespace menu {
namespace mods {

using Act = uic::Act;   // ui_hote.h : commun au launcher
constexpr Act HAUT = uic::HAUT, BAS = uic::BAS, GAUCHE = uic::GAUCHE, DROITE = uic::DROITE, VALIDER = uic::VALIDER,
              RETOUR = uic::RETOUR;

// ---- onglets du menu : l'onglet Mods (k = -1) puis ceux des greffons (k = 0..nb_onglets()-1)
int nb_onglets();
std::string titre_onglet(int k);
int badge_onglet(int k);
void ouvrir_onglet(int k);          // l'onglet prend la main : sa page à la racine, la pile des pages vidée
// l'onglet ouvert (-1 Mods) : sa place change quand un onglet avant lui est retiré, et il revient à Mods quand c'est
// lui (retiré, greffon en panne) ; le menu le relit à chaque image
int onglet_ouvert();
// une entrée dans l'onglet ouvert ; faux : Retour à la racine (le menu passe à la suite : fermer)
bool agir(Act a);
// le contenu de l'onglet ouvert dans [a, b] ; aide : la description de l'élément qui a le focus (l'infobulle) ;
// titre_page : le titre de la page ouverte au-dessus de la racine (vide à la racine)
void dessiner_contenu(ui::Ctx& c, ImVec2 a, ImVec2 b, std::string* aide, std::string* titre_page);
bool a_valeur(Act a);               // l'élément qui a le focus prend Gauche et Droite (invites)
// saisie d'une ligne de texte : les caractères tapés (WM_CHAR), et Entrée / Échap passent par agir
bool saisie();
void caractere(uint32_t cp);
// Entrée au clavier du PC : le texte saisi est gardé (Valider à la manette presse la touche choisie du clavier à
// l'écran)
void saisie_valider();
// souris : survol (le focus suit) et clic gauche dans le contenu ; vrai : pris
void survol(float x, float y);
bool clic(float x, float y);
void molette(int crans);
void defiler(float px);   // stick droit : défile la surface ouverte de px (positif : vers le bas, fenêtre de 720 lignes)

// ---- au-dessus de tout (menu ouvert ou non)
// une question ou une fenêtre surgissante tient les entrées
bool modal();
void agir_modal(Act a);
bool clic_modal(float x, float y);
// une fenêtre surgissante demandée menu fermé : le menu s'ouvre pour elle seule (le jeu n'a plus les entrées)
bool surgissante_seule();
// fenêtre surgissante, question, notifications ; vrai s'il y a quelque chose à dessiner
bool a_dessiner();
void dessiner_dessus(ui::Ctx& c, bool menu_ouvert);
// la notification la plus récente qui s'ouvre (bouton Vue / F2, ou un clic dessus) ; vrai : prise
bool presser_notification();
bool clic_notification(float x, float y);

// ---- notifications à répondre pendant la partie (SarUiToast.hold_button, dismiss_button) : une fois par image.
// actif : menu fermé (la manette est au jeu) ; pad : les entrées appuyées (bits Settings::P_*) ; entree : l'entrée de
// chaque SAR_UI_BUTTON_* (NONE, Y, X, A, B). Rend les entrées que le jeu ne doit pas voir.
uint32_t tenir_notifications(bool actif, uint32_t pad, const int entree[5]);

// ---- raccourcis des greffons (SAR_UI_HOME_SHORTCUT) : invites de la barre du bas du menu, à gauche de celles du runtime
struct Raccourci {
    int g = -1;
    std::string id, titre;   // titre dans la langue du menu, le badge après lui (« Amis (3) »)
    uint32_t bouton = 0;     // SAR_UI_BUTTON_* : NONE quand un raccourci avant lui a déjà ce bouton
    bool actif = true;       // faux : SAR_UI_DISABLED (montré, pas activé)
};
// ceux à montrer, dans l'ordre ; vide quand ils ne prennent pas d'entrée (fenêtre, question, ligne de texte)
std::vector<Raccourci> raccourcis();
// le bouton Y (F au clavier) ou X : le premier raccourci qui l'a ; vrai : pris
bool raccourci(uint32_t bouton);
// un clic sur l'invite d'un raccourci
bool activer_raccourci(int g, const std::string& id);

}  // namespace mods
}  // namespace menu
}  // namespace hos
