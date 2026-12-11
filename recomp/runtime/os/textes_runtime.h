// Textes du runtime (menu en jeu, menu.cpp ; mots que l'interface des mods ajoute, ui_coeur.cpp et ui_mods.cpp) dans
// les langues autres que le français et l'anglais, écrits à côté de leur source : une table par langue,
// langues/<code>.inc, mêmes clés. Le français et l'anglais restent dans le code, à côté de leur usage. Une clé absente
// d'une table donne l'anglais. Les 25 langues sont celles du launcher (launcher/textes_langues.cpp) et de sar_ui.h.
#pragma once
#include <string>

namespace hos {
namespace textes {

// la langue de catalogue d'un code de langue (celui du launcher, RECOMP_UI_LANG, ou celui du jeu) : "fr", "en", ou
// l'une des 23 autres ; la langue de base quand seule elle a une table, "en" pour toute autre
std::string catalogue(const std::string& code);
// le texte de cle dans la table de la langue cat (l'une des 23) ; nullptr s'il n'y est pas
const char* chercher(const std::string& cat, const char* cle);

}  // namespace textes
}  // namespace hos
