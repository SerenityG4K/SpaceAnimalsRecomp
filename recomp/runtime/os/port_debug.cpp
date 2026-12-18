// Réglages de la fenêtre de débogage du moteur Veclipse, lus par les correctifs
// de génération (correctifs.txt, sites A1 « octet d'activation imgui.* » et A2
// « porte d'expédition du tick de debug_ui_window »). Le réglage debug_menu
// (settings.h) est lu une fois au démarrage : il est constant pendant toute la
// partie, ce qui rend la transition needs_close impossible pour l'instant — le
// contrat est gardé pour une bascule en cours de partie future (le menu en jeu
// écrit la clé dans recomp.ini ; la fenêtre ne s'ouvre qu'au lancement suivant,
// quand l'octet d'activation A1 est écrit par ImGui_init).
//
// L'impulsion de bascule directe (port_debug_toggle_pulse) est le canal par
// lequel le port peut ouvrir/fermer la fenêtre sans le chord manette du jeu
// (consommée au site A2b, correctifs.txt) ; rien ne la pose encore — le chord
// du jeu suffit à l'usage actuel.
#include "settings.h"

#include <atomic>
#include <cstdint>

namespace {
std::atomic<int> g_pulse{0};
}

uint32_t port_debug_enabled() {
  // lu une seule fois : la porte A1 et le site A2 doivent voir la même valeur,
  // même si le réglage devenait modifiable en cours de partie un jour.
  static const uint32_t v = hos::settings().debug_menu ? 1u : 0u;
  return v;
}

uint32_t port_debug_needs_close() {
  // debug_menu est figé au démarrage : « activé puis désactivé en cours de
  // partie » ne peut pas arriver, la fenêtre ne reste donc jamais ouverte en
  // latence. Le contrat survit à un passage futur du réglage en
  // settings_vivants.
  return 0u;
}

uint32_t port_debug_consume_toggle_pulse() {
  return g_pulse.exchange(0) ? 1u : 0u;
}

void port_debug_toggle_pulse() { g_pulse.store(1); }
