// Rappels des greffons sous garde : une faute dans le code d'un greffon arrête ce rappel, pas le programme. Réalisé
// par host_main.cpp dans le jeu (après ses propres fautes attendues : mémoire de l'invité), par launcher/greffons.cpp
// dans le launcher.
#pragma once
#include <cstdint>
#include <string>

namespace hos {

struct FauteGardee {
    uint32_t code = 0;      // code d'exception Windows (0xC0000005...) ou numéro du signal sous Linux
    uint64_t adresse = 0;   // instruction fautive
};

// fn(arg) sous garde. Une violation d'accès, une instruction illégale ou une division par zéro dans fn, sur ce fil, la
// termine (sans dérouler sa pile : ce que fn avait pris, verrous compris, le reste) au lieu d'arrêter le jeu : faux,
// avec le code de l'exception et l'adresse fautive. Hors garde : un débordement de pile, une attente sans fin, une
// exception C++, les autres fils. Les gardes s'imbriquent.
bool garde_executer(void (*fn)(void*), void* arg, FauteGardee* faute);

// « host 0x... (module+0x...) » : le fichier du module (recomp_main.exe, la DLL d'un mod…) et le décalage d'une adresse
// de l'hôte, pour le journal
std::string lieu_hote(uint64_t adresse);

// la faute en mots, pour le journal : « access violation », « illegal instruction »...
const char* nom_faute(uint32_t code);

}  // namespace hos
