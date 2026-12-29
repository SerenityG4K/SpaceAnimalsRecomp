// Les greffons dans le launcher : l'extension « ui » (runtime/plugin/sar_ui.h) sur l'écran de démarrage.
//
// Le launcher charge la bibliothèque d'un mod activé quand elle exporte sar_ui_init (sar_plugin_init n'y est jamais
// appelé : pas de jeu ici), lui donne la table SarUiApi (hôte SAR_UI_HOST_LAUNCHER) et montre ce qu'elle inscrit :
// éléments de l'accueil (barre du haut, raccourcis Y / X), étapes de bienvenue, pages (à la place du panneau du
// launcher, en tiroir ou en fenêtre surgissante), questions, notifications. Le registre, le constructeur et le modèle
// d'une page sont le cœur commun au jeu (runtime/os/ui_coeur.cpp) ; ici l'hôte (greffons.cpp) et le dessin
// (dessin.cpp, avec les zones cliquables du launcher : souris, manette et toucher comme le reste).
//
// Tout se passe sur le fil de la fenêtre, sauf les appels des greffons à leur table (n'importe quel fil, sous verrou).
#pragma once
#include "../runtime/os/ui_coeur.h"

#include <cstdint>
#include <string>
#include <vector>

namespace lz {
namespace greffons {

// ---- vie des greffons
void charger();       // les mods activés dont la bibliothèque exporte sar_ui_init : au démarrage, après une partie
void suivre_mods();   // « mods = » a changé (page Mods) : on_close de ceux désactivés, sar_ui_init de ceux activés
void fermer();        // Jouer, Quitter : on_close de tous ; les bibliothèques restent chargées
// on_close, puis la bibliothèque déchargée (Windows), pour que son fichier puisse être retiré ou remplacé (page Mods) ;
// mod vide : tous. charger() les recharge.
void decharger(const std::string& mod);
int nombre();         // greffons dont l'interface est ouverte
// le greffon du mod dont l'interface est ouverte et a une page « options » (le bouton Options de la page Mods) ; -1 sinon
int options_de(const std::string& mod);

// une image, avant le dessin : demandes des greffons (open, popup), étapes de bienvenue, pages reconstruites
void image();

// ---- ce que le dessin montre
struct Element {   // un élément de l'accueil, ses textes dans la langue du moment
    int i;         // place dans la liste rendue par accueil()
    hos::uic::AccueilR r;
    std::string titre, sous;
};
std::vector<Element> accueil();          // visibles (pas HIDDEN), triés par genre puis ordre
hos::uic::Surface* page();               // la page (présentation PAGE) au-dessus, à la place du panneau du launcher
hos::uic::Surface* dessus();             // le tiroir ou la fenêtre surgissante
bool question(hos::uic::QuestionR* q);   // la question de la file à l'écran (SarUiApi.ask)
std::vector<hos::uic::NotifR> notifications();   // les plus récentes en dernier
std::wstring avis();                     // l'avis en cours (uih::avis), vide sinon

// Zones cliquables : le dessin déclare chaque cible et reçoit son numéro (Z_GREFFON0…) ; un clic, A à la manette ou
// Entrée sur ce numéro arrive à action() avec la cible de l'image où il a été dessiné.
enum Cible {
    C_DESC,       // un descripteur (a : son index) : le presser
    C_GAUCHE,     // sélecteur ‹ (a : index)
    C_DROITE,     // sélecteur › (a : index)
    C_ACTION,     // action b d'un élément de liste (a : index)
    C_NAV,        // entrée a de la barre latérale
    C_TOUCHE,     // touche (a, b) du clavier à l'écran : colonne, ligne
    C_REPONSE,    // réponse a d'une question (surface -1 : celle de la file) ; la dernière : Annuler
    C_ACCUEIL,    // élément a de accueil()
    C_NOTIF,      // notification a de g_notifs
    C_FERMER,     // fermer la surface
    C_OPTIONS,    // page Mods : la page « options » du greffon a
};
enum { S_FILE = -1, S_PAGE = 0, S_DESSUS = 1, S_AUCUNE = 2 };
int zone(int cible, int surface, int a, int b = 0);
void image_finie();   // les zones de cette image deviennent celles des clics
// la cible de la zone z dans la dernière image (le dessin montre ainsi la ligne choisie et son aide) ; faux : aucune
bool cible(int z, int* c, int* surface, int* a, int* b);

// ---- entrées (lanceur.cpp)
bool action(int z);              // une zone Z_GREFFON… ; vrai : prise
bool retour();                   // B, Échap : saisie, question, dessus, page ; vrai : pris
bool modal();                    // une question, la saisie, un tiroir ou une fenêtre tient les entrées (Jouer attend)
bool saisie();                   // une ligne de texte prend le clavier (WM_CHAR)
void caractere(uint32_t cp);
enum ActSaisie { S_GAUCHE, S_DROITE, S_EFFACER, S_FINIR };
void saisie_agir(ActSaisie a);   // manette pendant une saisie : curseur (LB, RB), effacer (X), garder le texte (Start)
void entree();                   // Entrée au clavier du PC : garde le texte saisi, sinon presse la zone choisie
bool raccourci(uint32_t bouton); // SAR_UI_BUTTON_Y / X sur l'accueil ; vrai : pris
bool presser_notification();     // bouton Vue : la plus récente qui s'ouvre
void molette(float x, float y, int crans);
// stick droit : fait défiler de px (positif : vers le bas) la surface ouverte d'un mod ; faux s'il n'y en a pas
bool defiler(float px);
bool jouer_retenu();             // une étape REQUIRED pas faite : sa page s'ouvre à la place de la partie

// ---- textures (dessin.cpp en fait des images Direct2D) : les pixels de t quand sa version a changé
bool texture(uint32_t t, uint64_t* version, int* w, int* h, std::vector<uint8_t>* rgba);
void textures_vivantes(std::vector<uint32_t>* v);   // pour libérer les images des textures détruites

}  // namespace greffons
}  // namespace lz
