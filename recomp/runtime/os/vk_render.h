// Interface du moteur de rendu Vulkan (vk_render.cpp) pour l'exécuteur de
// commandes NVN.
#pragma once
#include "nvn_exec.h"

#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace hos {
extern std::atomic<const char *>
    g_gpu_phase; // diagnostic texte du fil graphique (vk_render.cpp)
namespace vkr {

// Portée de phase du fil graphique : les courtes sections nommées (compilation,
// envoi de texture, attentes de présentation) sont échantillonnées par
// RECOMP_HITCH_PROFILE pour distinguer un producteur invité en attente d'un
// vrai blocage de l'exécuteur graphique.
struct Phase {
  const char *avant;
  explicit Phase(const char *p) : avant(g_gpu_phase.exchange(p)) {}
  ~Phase() { g_gpu_phase.store(avant); }
  Phase(const Phase &) = delete;
  Phase &operator=(const Phase &) = delete;
};

struct DrawCall {
  enum Kind { Arrays, Elements, ClearColor, ClearDepth } kind = Arrays;
  const nvn::GfxState *st = nullptr;
  uint64_t prim = 4;
  uint32_t first = 0, count = 0, instances = 1, base_instance = 0;
  int32_t base_vertex = 0;
  uint32_t index_type = 1;
  uint64_t index_addr = 0;
  // effacements
  int index = 0;
  float color[4] = {0, 0, 0, 0};
  float depth = 1.0f;
  int stencil = 0;
  bool depth_mask = true;
  uint32_t stencil_mask = 0;
};

bool available();
void ensure_init();
// Carte graphique que le jeu prendra (même choix que l'initialisation de Vulkan
// : recomp.ini gpu, sinon la carte dédiée qui a le plus de mémoire vidéo),
// connue avant celle-ci : son nom et l'identifiant de son fabricant (0x10DE :
// NVIDIA). Faux si Vulkan ne répond pas. Crée une instance Vulkan temporaire :
// pour le DLSS (dlss.cpp), pas à chaque image.
bool carte_prevue(std::string *nom, uint32_t *fabricant);
// recomp_main --precompile : compile tous les shaders du cache pour ce GPU
// (pipelines.cache), sans fenêtre ni jeu ; avancement sur la sortie standard
// (@progres, @info, @saute, @erreur). Rend le code de sortie du processus.
int precompile();
void save_caches(); // écrit pipelines.cache (fermeture du jeu)
// Le jeu a libéré la mémoire [addr, addr+size) (nvnMemoryPoolFinalize) : les
// imports Vulkan qui la couvrent sont retirés, et réimportés au prochain usage
// de cette plage (la mémoire peut être remappée ailleurs)
void pools_released(uint64_t addr, uint64_t size);
// nvnMemoryPoolFlushMappedRange : le jeu a écrit [addr, addr+size). Appelable
// de n'importe quel fil. Les textures packagées dont la source touche cette
// plage sont comparées à leur dernier envoi au prochain usage, et renvoyées au
// GPU si elles ont changé.
void pool_flushed(uint64_t addr, uint64_t size);
// Diagnostic RECOMP_LEAD_PROBE : note l'image de création d'un objet texture
// (nvnTextureInitialize) pour mesurer le délai création/vidage -> premier envoi
// au GPU (viabilité du pré-désentrelacement asynchrone).
void probe_tex_init(uint64_t addr);
// Publie l'ordinal structurel de la soumission en cours de traduction
// (frame_ord de nvn_execute — le même qui pilote RECOMP_RT_SNAPSHOT) pour les
// injections de défauts fenêtrées (RECOMP_MUTATE_WINDOW, T13) : la fenêtre vise
// exactement les images capturées par l'oracle.
void note_submit_frame(uint64_t frame_ord);
// Épingle l'ordinal de frame pour le fil de traduction (thread_local) : les
// hooks de mutation le préfèrent au compteur global, qui peut être lu hors de
// toute traduction par d'autres fils.
void pin_submit_frame_tls(long frame_ord);
// Horodatage de production du flux de métadonnées §8.3 (oracle T5c) : à
// appeler une fois à l'entrée de chaque nvn_execute, avant toute exécution
// d'opération du lot. Incrémente la génération de soumission GPU et attribute
// ce numéro au frame_ord structural reçu. Rend la génération du lot.
uint64_t meta_begin_submission(uint64_t frame_ord);
// nvnTextureFinalize : l'image de cet objet texture perd une référence
// (détruite plus tard si plus personne ne l'utilise, au-delà d'un cache de
// réemploi plafonné)
void texture_released(uint64_t texkey);
void draw(const DrawCall &d);
void barrier(bool elide = false);
void flush(); // soumet le travail enregistré et attend que le GPU ait tout fini
              // (nvnQueueFinish)
// Soumet le travail enregistré sans attendre le GPU (FenceSync) ; rend la
// valeur chronologique qui couvre tout le travail soumis jusque-là (0 : rien
// n'a jamais été soumis)
uint64_t flush_async();
// fn appelée par le fil de complétion quand le GPU a atteint `serial` (tout de
// suite si c'est déjà fait)
void when_done(uint64_t serial, std::function<void()> fn);
void dispatch(const nvn::GfxState &s, uint32_t gx, uint32_t gy, uint32_t gz);
bool present(
    uint64_t texkey, uint64_t frame,
    const int32_t *crop =
        nullptr, // crop : x, y, l, h (l = 0 : tout)   // false :
                 // Vulkan indisponible (présentation GDI)
    const nvn::StateSample *ss =
        nullptr); // état invité transporté par l'élément de file
                  // (oracle T5c — flux de métadonnées, contrat v4 §8.3)
// Diagnostic : copie la texture (couleur) dans un PNG
// rt_<image>_<n>_<étiquette>.png (moitié de taille, converti en RGBA8 par
// blit), écrit après la prochaine attente du GPU.
void capture(uint64_t texkey, uint64_t frame, const char *label);
void gpu_peek(uint64_t addr, uint64_t size,
              const char *path); // diagnostic : mémoire vue par le GPU
// nvnCommandBufferCopyBufferToTexture : données serrées à l'adresse src
// (mémoire invitée) vers la région {x, y, z, l, h, p} du niveau `level` (z / p
// = couches pour les tableaux)
void copy_buffer_to_texture(uint64_t src, uint64_t texkey, uint32_t level,
                            uint32_t layer, const int32_t *region);
// nvnCommandBufferClearTexture : région {x, y, z, l, h, p} du niveau `level` à
// la couleur donnée
void clear_texture(uint64_t texkey, uint32_t level, uint32_t layer,
                   const int32_t *region, const float *color);
// nvnCommandBufferCopyBufferToBuffer sur le GPU (pools importés) ; false : à
// faire par le processeur
bool copy_buffer(uint64_t src, uint64_t dst, uint64_t size);
// nvnCommandBufferCopyTextureToTexture : copie (même taille) ou blit (mise à
// l'échelle, drapeau 1 = filtre linéaire)
void copy_texture_to_texture(uint64_t srckey, uint32_t slevel, uint32_t slayer,
                             const int32_t *sregion, uint64_t dstkey,
                             uint32_t dlevel, uint32_t dlayer,
                             const int32_t *dregion, uint32_t flags);

// Copie légère de GfxState pour dériver les clés de pipeline pendant le
// pré-balayage des Cmds (revue agy).
struct PsoState {
  uint64_t rt[8] = {}, depth = 0, program = 0;
  int nrt = 0;
  uint8_t blend[8][8] = {};
  uint32_t chmask = 0xffffffffu, color = 0, poly = 0;
  uint8_t ds[8] = {}, ms[4] = {};
  uint32_t attribs[32] = {};
  int nattr = 0;
  uint32_t streams[32][2] = {};
  int nstream = 0;
};
// Précompile en parallèle les pipelines manquants des lots de commandes (fil
// GPU) ; rend le nombre de lots balayés.
size_t precompile_ops(const std::vector<const std::vector<nvn::Op> *> &batches,
                      PsoState s);
} // namespace vkr
} // namespace hos
