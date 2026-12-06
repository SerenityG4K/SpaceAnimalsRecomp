#pragma once
#include <string_view>

namespace hos::dlss {

constexpr int lire_modele(std::string_view valeur) {
    if (valeur == "dlss4" || valeur == "4" || valeur == "k") return 1;
    if (valeur == "dlss45" || valeur == "dlss4.5" || valeur == "4.5" || valeur == "45" || valeur == "m") return 2;
    return valeur == "dlss5" ? 3 : 0;
}

constexpr const char* cle_modele(int valeur) {
    return valeur == 3 ? "dlss5" : valeur == 2 ? "dlss45" : "dlss4";
}

#ifdef _WIN32
constexpr int dernier_modele = 3;
#else
constexpr int dernier_modele = 2;
#endif

}  // namespace hos::dlss
