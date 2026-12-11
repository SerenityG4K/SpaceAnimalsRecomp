// Explorateur de fichiers du launcher (2026-12-08) : un tiroir à droite de la fenêtre, par-dessus l'accueil, qui remplace
// les boîtes de choix du système (IFileOpenDialog sous Windows, le portail de SDL sous Linux). Elles ne se mènent pas à
// la manette ; celui-ci se mène pareil à la souris, au toucher, au clavier et à la manette, sur Windows et sur Linux
// (Steam Deck en mode Jeu, où il n'y a pas de gestionnaire de fichiers).
//
// À gauche, les lieux (dossier personnel, Téléchargements, Bureau, Documents, bibliothèques Steam, cartes et disques avec
// leur espace libre, « Ce PC ») ; en haut, Dossier parent, le chemin et ses étapes ; à droite, le dossier ouvert (dossiers
// d'abord, ordre naturel, date et taille) ; en bas, ce qui est demandé (ou pourquoi un choix n'est pas possible),
// « Ouvrir dans le gestionnaire de fichiers » et « Utiliser ce dossier ». Trois modes : choisir un fichier (par ses
// extensions), choisir un dossier, parcourir un dossier et ce qu'il contient (rien au-dessus, pas de lieux).
//
// Repris de l'explorateur de mkw-recomp (runtime/ui/pages/explorer, lui-même porté du sélecteur de MKWMP :
// github.com/anarqz/mkwmp, launcher/src/Mkwmp.App/Views/PickerSidebar.xaml, ViewModels/PickerViewModel.cs,
// launcher/src/Mkwmp.Core/Files/FileBrowser.cs, commit 77bbef6), publiés sous licence MIT par leur auteur. Ici : le
// modèle et la machine (ce fichier, explorateur.cpp) ; le dessin dans dessin.cpp (explorateur_dessin) ; la manette, le
// clavier et la souris dans lanceur.cpp. Les chemins sont en UTF-8 (« C:\a\b » et « /a/b » suivent les mêmes règles).
#pragma once

#include "lanceur.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace lz {
namespace ex {

// une ligne d'un dossier
struct Entree {
    std::string nom, chemin;
    bool dossier = false, cache = false;
    long long taille = -1;   // octets d'un fichier
    long long mtime = 0;     // dernière écriture, en secondes depuis 1970 (UTC) ; 0 : inconnue
    std::string detail;      // « Ce PC » : l'espace libre d'un disque
    bool grise = false;      // montré seulement avec « tout afficher » : ne peut pas être choisi ici
    bool pris = false;       // un fichier que la demande accepte
};

enum class Lieu : uint8_t { Perso, Telechargements, Bureau, Documents, Steam, Amovible, Disque, Reseau, Montage, Racine, Ordinateur };

// un lieu de la colonne de gauche ; Ordinateur (« Ce PC », chaque disque) est celui de l'explorateur, à la fin, chemin ""
struct Place {
    Lieu genre = Lieu::Perso;
    std::string chemin, nom;   // nom : celui d'un disque ou d'une carte
    long long libre = -1;      // octets libres ; < 0 : inconnu
};

struct Liste {
    enum Pb : uint8_t { Aucun, Absent, Refuse, Illisible } pb = Aucun;
    std::string chemin;
    std::vector<Entree> entrees;
    bool tronquee = false;     // le dossier contient plus que ce qui a été lu
};

enum class Mode : uint8_t { Parcourir, Fichier, Dossier };

struct Requete {
    Mode mode = Mode::Dossier;
    std::string but;                  // le dernier dossier choisi est retenu sous ce nom (même lancement du launcher)
    std::wstring titre, legende;      // en tête ; sous la liste : ce qui est demandé
    std::vector<std::string> exts;    // Fichier : extensions acceptées (« nup »), sans tenir compte de la casse ; vide : tout
    std::string racine;               // Parcourir : le dossier montré, rien au-dessus ne s'ouvre, pas de lieux
    std::string depart;               // où ouvrir (un fichier : son dossier, et la ligne choisie) ; sinon le dernier dossier
                                      // du but, sinon Téléchargements, sinon le dossier personnel
};

struct Etat {
    bool ouvert = false;
    Requete req;
    std::string chemin;               // dossier ouvert ("" : chaque disque, « Ce PC »)
    std::vector<std::string> retour;  // dossiers où B (Échap) revient
    Liste liste;
    std::vector<Entree> lignes;       // ce que la liste montre : dossiers, puis fichiers, chacun par nom
    int caches = 0;                   // entrées non montrées (cachées ; fichiers que la demande ne prend pas)
    bool liste_faite = false;
    std::vector<Place> places;        // les lieux, plus « Ce PC » à la fin
    bool tout = false;                // tout afficher (Y)
    std::wstring note;                // sous la liste : la légende, ou pourquoi un choix n'est pas possible
    int ton = 0;                      // 0 neutre, 2 erreur
    float defil = 0, defil_lieux = 0; // défilement de la liste et des lieux (dessin)
    int vu = -1;                      // zone sélectionnée que le défilement a déjà suivie (dessin)
    bool choisi = false;
    std::string resultat;
    std::vector<std::pair<std::string, std::string>> derniers;   // but → dernier dossier
};
extern Etat g_ex;

// Ouvre l'explorateur ; la première liste est faite tout de suite.
void ouvrir(const Requete& r);
void fermer();
// Actions (clic, A, touches) : zones Z_EX_* (action, lanceur.cpp)
bool action(int z);
void retour();               // B, Échap : le dossier d'avant, sinon fermer
void monter();               // dossier parent (Retour arrière)
void utiliser();             // X : le dossier ouvert (mode Dossier)
void basculer_tout();        // Y : tout afficher, ou moins
void ouvrir_systeme();       // Start : le dossier dans le gestionnaire de fichiers du système
void vers_lieux();           // LB : la sélection sur le lieu ouvert
void vers_liste();           // RB : la sélection sur la liste
// ↑ ↓ (croix, stick gauche, flèches) dans une colonne : la ligne d'à côté ; faux si la sélection n'y est pas ou au bord
bool deplacer(int dy);
void defiler(float dy, bool lieux);   // molette, stick droit

bool peut_monter();
bool peut_ouvrir_systeme();
bool parcourir();            // mode Parcourir : pas de lieux

// Ce que le dessin montre
std::wstring libelle_lieu(const Place& p);
std::wstring detail_lieu(const Place& p);
int lieu_courant();          // indice dans places du lieu qui contient le dossier ouvert ; -1 : aucun
struct Miette {
    std::wstring libelle;
    std::string chemin;
    bool plus = false;       // « … » : des étapes plus haut ne sont pas montrées
};
std::vector<Miette> miettes();   // les étapes du chemin, depuis un lieu connu ; les 4 dernières
int icone_entree(const Entree& e);   // ICONE_*
int icone_lieu(Lieu l);
enum { ICONE_DOSSIER, ICONE_FICHIER, ICONE_PAQUET, ICONE_PROGRAMME, ICONE_DISQUE, ICONE_PERSO, ICONE_TELECHARGEMENTS,
       ICONE_BUREAU, ICONE_DOCUMENTS, ICONE_STEAM, ICONE_CARTE, ICONE_RESEAU, ICONE_ORDINATEUR, ICONE_CADENAS,
       ICONE_ATTENTION };
std::wstring taille_texte(long long octets);   // « 12,3 Mo » (1000 octets au ko, comme les gestionnaires de fichiers)
std::wstring date_texte(long long mtime);      // « 2026-11-21 », dans le fuseau de la machine ; "" pour 0

// Règles des chemins (« C:\a\b » et « /a/b », quelle que soit la machine)
bool chemin_racine(const std::string& p);
std::string chemin_parent(const std::string& p);   // "" au-dessus d'une racine
std::string chemin_joindre(const std::string& dossier, const std::string& nom);
std::string chemin_nom(const std::string& p);      // « C: » pour « C:\ », « / » pour « / »
bool chemin_sous(const std::string& p, const std::string& dossier);
bool avant_naturel(const std::string& a, const std::string& b);   // « piste2 » avant « piste10 », sans la casse

}  // namespace ex

// Ouvre l'explorateur et attend le choix en faisant tourner la fenêtre (images, messages, manettes), comme demander ;
// rend le chemin choisi, "" si le joueur a fermé l'explorateur (lanceur.cpp)
std::wstring explorer(const ex::Requete& r);

}  // namespace lz
