#pragma once
#include <initializer_list>
#include <string_view>

namespace hos::dlss {

constexpr int lire_modele(std::string_view valeur) {
    if (valeur == "dlss4" || valeur == "4" || valeur == "k" || valeur == "dlss4_k") return 1;
    if (valeur == "dlss45" || valeur == "dlss4.5" || valeur == "4.5" || valeur == "45" || valeur == "m" || valeur == "dlss45_m")
        return 2;
    if (valeur == "dlss4_j" || valeur == "j") return 3;
    if (valeur == "dlss45_l" || valeur == "l") return 4;
    return valeur == "dlss5" ? 5 : 0;
}

constexpr const char* cle_modele(int valeur) {
    switch (valeur) {
    case 2: return "dlss45";
    case 3: return "dlss4_j";
    case 4: return "dlss45_l";
    case 5: return "dlss5";
    default: return "dlss4";
    }
}

// Ordre commun au launcher et au menu : J, K, L, M, puis M avec rendu neuronal sous Windows.
#ifdef _WIN32
constexpr std::initializer_list<int> modeles = {3, 1, 4, 2, 5};
#else
constexpr std::initializer_list<int> modeles = {3, 1, 4, 2};
#endif

static_assert(lire_modele("j") == 3 && lire_modele("l") == 4 && lire_modele("dlss5") == 5);
static_assert(lire_modele(cle_modele(3)) == 3 && lire_modele(cle_modele(4)) == 4 && lire_modele(cle_modele(5)) == 5);

}  // namespace hos::dlss
