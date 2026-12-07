// Greffons natifs (mods avec du code) : chargement et API (plugin.cpp). L'en-tête public des greffons est
// plugin/sar_plugin.h ; la conception est dans docs/PLUGIN-ABI.md.
#pragma once
#include "cpu.h"

#include <cstdint>

namespace hos {

// host_main.cpp, après le chargement des modules et les remplacements du runtime (gfx_init, hle_*_init), avant
// rt_dispatch_finalize : charge les greffons des mods activés, appelle leur sar_plugin_init puis leurs on_game_loaded,
// et inscrit leurs remplacements au dispatch. Sans mod activé, ne fait rien.
void plugin_charger(int argc, char** argv);
// host_main.cpp, à l'ouverture du journal : son chemin, que cfg_get("RECOMP_LOG_PATH") rend aux greffons (rapport de bug)
void plugin_chemin_journal(const char* chemin);
// svc_hid.cpp, fil des entrées (60 Hz) : l'état de la manette du joueur `joueur` passe par les filtres des greffons
void plugin_filtrer_pad(int joueur, uint64_t* boutons, int32_t* lx, int32_t* ly, int32_t* rx, int32_t* ry);
// hle_gfx.cpp, nvnQueuePresentTexture (fil invité qui présente) : on_guest_frame des greffons ; image numéro `image`
void plugin_image(CPUState* ctx, uint64_t image);
// session_lock d'un greffon tenu (partie en ligne) : input.cpp coupe RECOMP_KEY_SCRIPT, RECOMP_INPUT_RECORD, AUTOPRESS
bool plugin_session_verrouillee();
// réseau réel ouvert au jeu par un greffon (net_enable) : bits SAR_NET_* (svc_bsd.cpp ; svc_account.cpp pour nifm)
enum : uint32_t { RESEAU_SORTANT = 1, RESEAU_NIFM = 2 };
uint32_t plugin_reseau();
// adresse IPv4 de l'hôte vers l'extérieur, octets dans l'ordre du réseau (svc_bsd.cpp ; 127.0.0.1 sans réseau)
uint32_t reseau_adresse_ipv4();
// fin normale du jeu (fenêtre fermée, Quitter, ExitProcess de l'invité) : on_exit des greffons, une seule fois, 2 s au plus
void plugin_fin();

}  // namespace hos
