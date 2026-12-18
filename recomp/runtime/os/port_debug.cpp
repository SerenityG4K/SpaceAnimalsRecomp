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
#include <cstdlib>

#include "hos.h"

namespace {
std::atomic<int> g_pulse{0};

// RECOMP_DEBUG_TRACE : les premières invocations de chaque primitive sont
// journalisées — preuve d'exécution des sites correctifs (A1 ne devrait être
// appelé qu'une fois, à ImGui_init ; A2a/A2b à chaque image où le tick tourne).
// Le silence est la preuve que le chemin ne court pas.
bool trace_actif() {
  static const bool t = std::getenv("RECOMP_DEBUG_TRACE") != nullptr;
  return t;
}
void trace_appel(const char *nom, uint32_t v) {
  if (!trace_actif())
    return;
  static std::atomic<int> n_enabled{0}, n_close{0}, n_pulse{0};
  // nom = « port_debug_enabled » / « port_debug_needs_close » / «
  // port_debug_consume_toggle_pulse »
  std::atomic<int> &n = nom[11] == 'e'   ? n_enabled
                        : nom[11] == 'n' ? n_close
                                         : n_pulse;
  const int k = n.fetch_add(1) + 1;
  if (k <= 3 || k == 1000)
    HLOG("dbgmenu", "%s -> %u (appel %d)", nom, v, k);
}
} // namespace

uint32_t port_debug_enabled() {
  // lu une seule fois : la porte A1 et le site A2 doivent voir la même valeur,
  // même si le réglage devenait modifiable en cours de partie un jour.
  static const uint32_t v = hos::settings().debug_menu ? 1u : 0u;
  trace_appel("port_debug_enabled", v);
  return v;
}

uint32_t port_debug_needs_close() {
  // debug_menu est figé au démarrage : « activé puis désactivé en cours de
  // partie » ne peut pas arriver, la fenêtre ne reste donc jamais ouverte en
  // latence. Le contrat survit à un passage futur du réglage en
  // settings_vivants.
  trace_appel("port_debug_needs_close", 0);
  return 0u;
}

uint32_t port_debug_consume_toggle_pulse() {
  const uint32_t v = g_pulse.exchange(0) ? 1u : 0u;
  trace_appel("port_debug_consume_toggle_pulse", v);
  return v;
}

// ------------------------------------------------------------------------------------------
// Sonde de distribution indirecte (diagnostic, RECOMP_DEBUG_TRACE)
//
// Le tick de debug_ui_window n'atteint jamais les sites A2a/A2b (silence
// complet aux sondes ci-dessus, option active et cvars forcés). Deux
// explications possibles : le composant n'est jamais matérialisé (spawn absent
// en version vendue), ou les sites A2 sont dans une fonction orpheline que la
// distribution vscript n'atteint pas — 0x710ef0ac50 n'a AUCUNE référence
// directe ni tabulaire dans main.bin (vérifié machine 2026-12-17, scan bl +
// adrp + pointeur brut + offset32). La distribution vscript passe par des
// tables d'offsets module en mémoire (p. ex. 0x71111b48c0 : enregistrements de
// 0x20 octets hash32 + 3 pointeurs), donc par blr — observable ici sans toucher
// au code généré.
//
// La sonde journalise chaque pc cible unique de la région vscript
// 0x710ef00000..0x710ef30000 atteint par un appel indirect, une seule fois
// chacun, avec l'adresse de retour (l'appelant). Lecture de l'expérience :
//   - des cibles dans 0x710ef06000..0x710ef0e200 (framework debug) => les
//   composants debug
//     SONT distribués => le problème est ailleurs (sites correctifs, cvars).
//   - silence total sur cette bande alors que d'autres cibles vscript voisines
//   arrivent =>
//     les composants debug ne sont jamais matérialisés => il faut forcer le
//     spawn.
void sonde_appel_indirect(CPUState *ctx, uint64_t target) {
  static constexpr uint64_t SONDE_LO = 0x710ef00000ull,
                            SONDE_HI = 0x710ef30000ull;
  if (target - SONDE_LO >= (SONDE_HI - SONDE_LO))
    return;
  // compteur par pc possible (alignement 4) : la fréquence distingue
  // l'enregistrement initial (1 appel) d'un tick par image (centaines en 40 s)
  // — la déduplication pure masquait cette différence décisive.
  static std::atomic<uint32_t> coups[(SONDE_HI - SONDE_LO) / 4];
  const uint32_t slot = (uint32_t)(target - SONDE_LO) >> 2;
  const uint32_t n = coups[slot].fetch_add(1, std::memory_order_relaxed) + 1;
  if (n <= 2 || n == 60 || n == 300 || n == 1200)
    HLOG("dbgmenu", "appel indirect -> 0x%llx (lr=0x%llx, coup %u)",
         (unsigned long long)target, (unsigned long long)ctx->x[30], n);
}

void port_debug_toggle_pulse() { g_pulse.store(1); }

// Sonde de validation dynamique de la chaîne souris USB (correctifs.txt, sondes
// P1..P4 — analyse agy dbgcensus 2026-12-18). Chaque site a son étranglement :
// les sites à 60 Hz (1, 2, 4) journalisent leurs 3 premiers coups puis un coup
// sur 60 ; le site bouton (3), rare par nature, journalise tout. Le silence sur
// un site est la preuve que le chemin ne court pas ; les valeurs parlent
// ensuite.
void port_probe(uint32_t site, uint64_t a, uint64_t b, uint64_t c) {
  static std::atomic<uint32_t> coups[8] = {};
  const uint32_t s = site < 8 ? site : 7;
  const uint32_t n = coups[s].fetch_add(1, std::memory_order_relaxed) + 1;
  const bool rare = (site == 3);
  if (!rare && !(n <= 3 || n % 60 == 0))
    return;
  HLOG("probe", "P%u a=0x%llx b=0x%llx c=0x%llx (coup %u)", (unsigned)site,
       (unsigned long long)a, (unsigned long long)b, (unsigned long long)c, n);
}
