// Interface des mods dans le menu en jeu : l'extension « ui » des greffons (plugin/sar_ui.h), sur le menu de menu.cpp.
//
// ui_mods.cpp tient ce que les greffons inscrivent (pages, entrées de barre latérale, onglets, notifications,
// questions, documents, catalogues de textes), leur construit les pages (build : une liste de descripteurs) et les
// dessine avec l'allure du menu (menu_ui.h). menu.cpp lui donne l'onglet Mods, les onglets des greffons, les entrées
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

namespace hos {

// ---- fournis par plugin.cpp (greffons chargés) ----
int plugin_nombre();                                   // greffons inscrits (refusés compris)
bool plugin_actif(int g);                              // chargé et accepté
const char* plugin_mod(int g);                         // nom du mod
const char* plugin_dossier(int g);                     // dossier du mod
void plugin_journal_v(int g, const char* fmt, va_list ap);
int plugin_reglage_lire(int g, const char* k, char* out, size_t cap);
int plugin_reglage_ecrire(int g, const char* k, const char* v);
std::string plugin_dossier_donnees(int g);             // <dossier des sauvegardes>/../mod-data/<mod>, créé ; "" sinon
const char* plugin_version_port();                     // recomp/VERSION

// ---- fournis par ui_mods.cpp à plugin.cpp ----
// SarPluginApi.extension du greffon g : la table SarUiApi pour ("ui", 1), sinon nullptr
const void* ui_extension(int g, const char* nom, uint32_t version);
// greffon qui a refusé de se charger : ce qu'il a inscrit s'en va
void ui_oublier(int g);
// fin du jeu : on_close des greffons (une fois)
void ui_fermer_tout();

namespace menu {
namespace mods {

enum Act { HAUT, BAS, GAUCHE, DROITE, VALIDER, RETOUR };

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

}  // namespace mods
}  // namespace menu
}  // namespace hos
