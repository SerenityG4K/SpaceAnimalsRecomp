// Écritures que Dear ImGui ne sait pas dessiner seul : il pose les caractères un par un, de gauche à droite, sans
// mise en forme. Les textes (catalogues du menu et des greffons, sar_ui.h « Languages ») sont en Unicode simple, dans
// l'ordre de lecture ; ecritures.cpp les prépare pour lui, et menu_ui.h passe par ici pour mesurer et dessiner.
//   - arabe : chaque lettre prend sa forme liée (isolée, initiale, médiane, finale, et le lam-alif), puis chaque ligne
//     est rangée dans l'ordre où elle se voit : de droite à gauche, mots latins et nombres gardés de gauche à droite ;
//   - devanagari (hindi) : la voyelle ि passe devant sa consonne (ou son groupe de consonnes), où elle se dessine ;
//     les groupes de consonnes gardent leur virama visible (क्ष se lit क, virama, ष) : sans moteur de mise en forme
//     les demi-lettres n'ont pas de caractère à elles ;
//   - marques de direction et liants invisibles (U+200B-200F, 202A-202E, 2066-2069) ôtés : aucune police ne les dessine.
// Le thaï et les écritures chinoise, japonaise et coréenne n'ont besoin que de leurs polices (menu_vk.cpp).
#pragma once
#include <string>

namespace hos {
namespace ecritures {

enum : unsigned { kAFormer = 1, kDroiteGauche = 2 };
// ce que [t, fin) demande : kAFormer (lettres à lier ou à déplacer, marques à ôter), kDroiteGauche (une lettre qui
// se lit de droite à gauche) ; 0 pour presque tout texte, sans rien allouer
unsigned besoins(const char* t, const char* fin);
// [t, fin) aux formes liées, ि déplacée, marques ôtées ; même nombre de lignes
std::string former(const char* t, const char* fin);
// [t, fin) déjà formé, chaque ligne dans l'ordre où elle se voit (sans rien changer aux lignes de gauche à droite)
std::string ordre_visuel(const char* t, const char* fin);

}  // namespace ecritures
}  // namespace hos
