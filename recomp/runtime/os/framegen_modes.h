#pragma once
#include <string_view>

namespace hos::framegen {

// L'ordre est celui des sélecteurs. Les valeurs de 2 à 4 sont aussi les multiplicateurs.
inline constexpr const char* modes[] = {"off", "auto", "2x", "3x", "4x"};

inline int parse_mode(std::string_view text) {
    for (int i = 0; i < 5; ++i)
        if (text == modes[i]) return i;
    return -1;
}

}  // namespace hos::framegen
