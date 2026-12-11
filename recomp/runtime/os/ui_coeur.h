// Le cœur de l'extension « ui » des greffons (plugin/sar_ui.h), commun aux deux hôtes : le jeu (ui_mods.cpp, le menu
// en jeu) et le launcher (launcher/greffons.cpp et dessin.cpp, l'écran de démarrage).
//
// Il tient le registre (pages, entrées, onglets, éléments de l'accueil, étapes de bienvenue, notifications,
// questions, documents), les catalogues de textes des mods, le constructeur (un build ajoute des descripteurs, ce que
// le joueur a fait revient par id au build suivant), les rappels sous garde, et le modèle d'une page à l'écran (une
// surface : ses descripteurs, son focus, la saisie d'une ligne de texte et le clavier à l'écran). Chaque hôte la met
// en page, la dessine et lui donne ses entrées ; ce qu'il fournit au cœur est dans ui_hote.h.
//
// Fils : les inscriptions viennent de n'importe quel fil (sous g_mx) ; construction, dessin et entrées sur le fil de
// l'interface de l'hôte, sans g_mx pendant les rappels des greffons.
#pragma once
#include "garde.h"
#include "plugin/sar_ui.h"
#include "ui_hote.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <type_traits>
#include <vector>

namespace hos {
namespace uic {
using Horloge = std::chrono::steady_clock;
constexpr int kMax = 16;   // greffons (plugin.cpp kGreffons)

// champ d'une structure du greffon présent : sa taille (premier champ) atteint sa fin
#define LU(p, T, f) ((p)->size >= offsetof(T, f) + sizeof((p)->f))

struct Icone {
    uint32_t genre = SAR_UI_ICON_NONE, texture = 0;
    std::string nom;
};

struct PageR {
    std::string id, titre, titre_cle, sous, sous_cle, depart;
    uint32_t disposition = SAR_UI_LAYOUT_CONTENT, drapeaux = 0, present = SAR_UI_PRESENT_PAGE;
    SarUiBuildFn build = nullptr;
    void* user = nullptr;
    Icone icone;
};
struct NavR {
    std::string page, id, label, label_cle;
    uint32_t drapeaux = 0;
    int badge = 0, ordre = 0;
    uint64_t seq = 0;
    SarUiBuildFn build = nullptr;
    void* user = nullptr;
};
struct OngletR {
    int g = -1;
    std::string id, titre, titre_cle, page;
    int badge = 0, ordre = 0;
    uint32_t drapeaux = 0;
    uint64_t seq = 0;
    SarUiBuildFn build = nullptr;
    void* user = nullptr;
};
struct NotifR {
    int g = -1;
    std::string id, titre, texte, page;
    uint32_t ton = 0;
    float secondes = 6;
    void (*activer)(void*) = nullptr;
    void* user = nullptr;
    bool montree = false;
    Horloge::time_point debut{};
    // à répondre pendant la partie (sar_ui.h) : SAR_UI_BUTTON_* à tenir et à presser pour l'écarter
    uint32_t tenir = 0, ecarter = 0;
    float tenir_s = 1;
    void (*ecartee)(void*) = nullptr;   // dismissed
    uint64_t num = 0;   // la même carte (gardé quand le greffon la change par son id) : un appui tenu la suit
};
struct QuestionR {
    int g = -1;
    std::string id, titre, texte;
    std::vector<std::string> reponses;
    uint32_t style = 0;
    void (*repondre)(void*, const char*, int32_t) = nullptr;
    void* user = nullptr;
    bool maintenant = false;   // SAR_UI_ASK_SHOW_NOW : le menu s'ouvre pour elle seule
};
struct Catalogue {
    bool lu = false;
    std::map<std::string, std::string> textes;
};
struct Greffe {
    bool ui = false;        // la table a été donnée
    bool ferme = false;     // on_close a eu lieu (fin du jeu, greffon refusé)
    bool panne = false;     // un rappel a fauté : plus rien d'inscrit jusqu'au prochain lancement (on_close reste)
    std::set<uint32_t> textures;   // celles du greffon (menu.h, textures)
    std::map<std::string, PageR> pages;
    std::vector<NavR> navs;
    std::map<std::string, std::string> documents;
    std::map<std::string, Catalogue> catalogues;   // par langue
    size_t octets_catalogues = 0;
    void (*a_la_fermeture)(void*) = nullptr;
    void* fermeture_user = nullptr;
    void (*en_faute)(void*) = nullptr;
    void* faute_user = nullptr;
    std::string port, dossier, mod, langue, profil;
    SarUiApi api{};
};

enum Genre {
    D_SECTION, D_TITRE, D_TEXTE, D_OCCUPE, D_ESPACE, D_IMAGE, D_TOILE, D_PROGRES, D_DOCUMENT, D_LISTE_VIDE,
    // SarUiBuilder.column (part : poids, style : SAR_UI_ALIGN_*, hauteur : marge en unités, dessin : le fond,
    // drapeaux : SAR_UI_COLUMN_*) et columns_end : sans hauteur, ils découpent la page en colonnes
    D_COLONNE, D_FIN_COLONNES,
    // ceux qui prennent le focus
    D_BASCULE, D_CHOIX, D_PLAGE, D_SAISIE, D_ACTION, D_BOUTON, D_CARTE, D_ELEMENT,
};
struct Desc {
    Genre g = D_TEXTE;
    std::string id, label, valeur, aide, detail, sous;
    uint32_t ton = 0, style = 0, drapeaux = 0;
    bool inerte = false;
    int badge = 0;
    std::vector<std::string> noms;   // choix ; actions d'un élément de liste
    int courant = 0;
    double lo = 0, hi = 1, pas = 1, v = 0;
    std::string fmt;
    float part = 0, hauteur = 0;
    // image (texture, part = largeur en unités), icône d'une carte ou d'un élément, toile (dessin, son user)
    uint32_t texture = 0;
    Icone icone;
    SarUiDrawFn dessin = nullptr;
    void* dessin_user = nullptr;
    bool focalisable() const { return g >= D_BASCULE && !inerte; }
};

// ce que le joueur a fait, rendu au build suivant
struct Valeur {
    int i = 0;
    double d = 0;
    std::string s;
};
struct Etat {
    std::map<std::string, Valeur> changes;
    std::set<std::string> actives;
    std::map<std::string, int> elements;    // élément de liste : 1 lui-même, 2 + i son action i
    std::map<std::string, int> reponses;    // question d'un build : 1 + i, ou -1
    bool premier = true;                    // opened
    std::string focus;                      // id de l'élément qui a le focus
    int sous_focus = 0;                     // élément de liste : 0 lui-même, 1 + i l'action i
    float defil = 0;
    // focus que le défilement a déjà suivi : la surface ne revient sur le focus que quand il change, si bien que la
    // molette et le stick droit défilent librement sans que l'image suivante les annule
    std::string focus_vu;
    std::string nav;                       // entrée choisie d'une page à barre latérale
    bool dans_nav = false;
    std::map<std::string, Horloge::time_point> toiles_t;   // dernière image de chaque toile (SarUiCanvas.dt)
    // la question du dernier build (MkwUiBuilder.ask) : la première d'un build
    bool question = false;
    std::string q_id, q_titre, q_texte;
    std::vector<std::string> q_reponses;
    uint32_t q_style = 0;
    int q_choix = 0;
};

struct Surface {
    int g = -1;                // -1 : la liste des mods (onglet Mods)
    std::string page;          // vide : le build d'un onglet sans page
    std::string onglet;        // onglet d'un greffon (build sans page)
    Etat etat;
    std::vector<Desc> descs;
    std::vector<std::string> nav_ids, nav_labels;   // barre latérale
    std::string titre, sous;
    uint32_t disposition = SAR_UI_LAYOUT_CONTENT;
    uint32_t present = SAR_UI_PRESENT_PAGE;
};

struct Bloc {
    int genre;   // 0 paragraphe, 1 titre, 2 puce
    std::string t;
};

enum ToucheGenre { TG_CAR, TG_MAJ, TG_PAGE, TG_ESPACE, TG_EFFACER, TG_OK };
struct Touche {
    ToucheGenre genre;
    std::string t;     // TG_CAR : le caractère (UTF-8), sinon le nom
    float poids = 1;   // largeur, en touches
};

// ---- l'écran de démarrage (launcher) : éléments de l'accueil et étapes de bienvenue ; le jeu les garde sans les montrer
struct AccueilR {
    int g = -1;
    std::string id, titre, titre_cle, sous, sous_cle, page;
    Icone icone;
    uint32_t genre = 0, drapeaux = 0, ton = 0, bouton = 0;   // SAR_UI_HOME_*, SAR_UI_*, SAR_UI_TONE_*, SAR_UI_BUTTON_*
    int badge = 0, ordre = 0;
    uint64_t seq = 0;
    void (*activer)(void*) = nullptr;
    void* user = nullptr;
};
struct BienvenueR {
    int g = -1;
    std::string id, page;
    uint32_t drapeaux = 0;   // SAR_UI_WELCOME_*
    int ordre = 0;
    uint64_t seq = 0;
};

// ---- le registre (ui_coeur.cpp)
extern std::mutex g_mx;
extern std::mutex g_cat_mx;   // catalogues (texte_de) : pris sous g_mx parfois, jamais l'inverse
extern Greffe g_gr[kMax];
extern std::map<std::pair<int, std::string>, OngletR> g_onglets;      // (greffon, id)
extern std::map<std::pair<int, std::string>, AccueilR> g_accueil;     // (greffon, id)
extern std::map<std::pair<int, std::string>, BienvenueR> g_bienvenues;
extern std::deque<NotifR> g_notifs;
extern std::deque<QuestionR> g_questions;
extern std::vector<std::pair<int, std::string>> g_ouvertures;     // open() : (greffon, page ; vide : retour)
extern std::vector<std::pair<int, std::string>> g_surgissantes;   // popup() : (greffon, page ; vide : fermer)
extern std::vector<int> g_pannes;   // greffons tombés en panne depuis le dernier traiter_demandes de l'hôte
extern std::atomic<bool> g_change;  // quelque chose a changé : reconstruire, redessiner
extern float g_echelle;             // unités de sar_ui.h → pixels au dernier dessin (SarUiBuilder.scale)

// ---- outils
void journal(int g, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
std::string couper(const char* t, size_t max);   // UTF-8 coupé à max octets sur un caractère entier
std::string ch(const char* t);                   // couper(t, 1023)
bool id_valide(const char* id);
// texte du runtime dans la langue du menu : fr, en, ou la clé dans runtime/os/langues/<code>.inc (anglais à défaut)
const char* T(const char* cle, const char* en, const char* fr);
int greffon_de(void* ctx);                       // ctx d'une table → greffon actif, -1 sinon
bool texture_de(int g, uint32_t t);              // la texture t est-elle au greffon g ?
std::string titre_de(int g, const std::string& titre, const std::string& cle);   // titre dans la langue du moment
std::vector<std::string> langues();              // la langue du menu, sa base, en
std::string doc_de(const Surface& s, const std::string& id);
std::vector<Bloc> blocs_de(const std::string& doc);   // Markdown simple → titres, puces, paragraphes

// ---- rappels sous garde (garde.h) : une faute retire tout ce que le greffon a inscrit (en_panne)
void en_panne(int g, const char* quoi, const FauteGardee& f);
// f() sous garde pour le greffon g ; faux : il a fauté (en_panne a eu lieu)
template <class F>
bool sous_garde(int g, const char* quoi, F&& f) {
    using Fn = std::remove_reference_t<F>;
    FauteGardee faute;
    if (garde_executer([](void* p) { (*(Fn*)p)(); }, (void*)&f, &faute)) return true;
    if (g >= 0 && g < kMax) en_panne(g, quoi, faute);
    return false;
}

// ---- surfaces : une page d'un greffon à l'écran
void construire(int g, SarUiBuildFn fn, void* user, Etat& e, std::vector<Desc>& out);
void rafraichir_greffon(Surface& s);   // relit la page (ou l'onglet) de s.g dans le registre et la construit
Surface surface_page(int g, const std::string& page);
std::vector<int> focalisables(const Surface& s);
int index_focus(const Surface& s);
void deplacer_focus(Surface& s, int sens);
void changer(Surface& s, const Desc& d, const Valeur& v);
void valider(Surface& s, Desc& d, int sens = 0);
// entrée dans une surface ; faux : Retour sans rien à défaire (l'hôte ferme la surface)
bool agir_surface(Surface& s, Act a);
// fourni par l'hôte : ouvrir la page `page` du greffon g comme elle le demande (page, tiroir, fenêtre surgissante)
void ouvrir_page_de(int g, const std::string& page);

// ---- saisie d'une ligne de texte et clavier à l'écran
extern bool g_saisie;                 // une ligne de texte prend le clavier
extern std::string g_saisie_tampon;
extern bool g_clavier_maj;
extern int g_clavier_page, g_clavier_x, g_clavier_y;
void inserer(const Desc& d, uint32_t cp);   // un caractère tapé ; 8 : retour arrière
int caracteres(const std::string& t);
bool saisie_finir(Surface& s);              // faux tant que min_chars n'est pas atteint
std::vector<std::vector<Touche>> touches_de(uint32_t drapeaux);
void clavier_presser(Surface& s, const Touche& t);
void saisie_debut(const Desc& d);

// ---- notifications et questions de la file
bool notification_vivante(NotifR& n, Horloge::time_point t);
bool presser(size_t i);   // la notification numéro i de g_notifs : sa page (g_ouvertures), puis activate
bool presser_num(uint64_t num);   // la même, par son numéro (NotifR.num)
// notifications parties sans être pressées (dismissed) : mises de côté sous g_mx (ecarter_sous_verrou), leur rappel
// appelé hors du verrou, sous garde, sur le fil de l'hôte (ecartees_traiter, chaque image)
void ecarter_sous_verrou(const NotifR& n);
bool ecarter_num(uint64_t num);   // dismiss_button : retirée, puis son rappel
void ecartees_traiter();
extern bool g_q_actif;
extern int g_q_choix;
bool question_file(QuestionR* q);
void repondre_file(int choix);

}  // namespace uic
}  // namespace hos