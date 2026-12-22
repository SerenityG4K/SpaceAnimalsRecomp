// Moteur de rendu Vulkan de la HLE NVN.
//
//  * vulkan-1.dll est chargé dynamiquement (aucune bibliothèque d'import) ;
//  * mémoire : les pools NVN du jeu sont importés tels quels (VK_EXT_external_memory_host) ; une
//    adresse GPU NVN (= adresse CPU invitée) devient (VkBuffer du pool, décalage) ;
//  * textures : une VkImage par objet texture (cibles de rendu et textures échantillonnées) ; le
//    contenu des textures jamais écrites par le GPU n'est pas encore désentrelacé (gris neutre) ;
//  * shaders : SPIR-V produit hors ligne par shaders/shaderc.py (build/full/shader_cache/<hash>) ;
//  * listes de commandes rejouées dans un tampon de commandes par image, en rendu dynamique, avec un
//    cache de pipelines ; présentation : copie de la texture de fenêtre vers la swapchain.
// Activé par défaut ; RECOMP_NO_VULKAN=1 revient à la présentation GDI (couleur d'effacement).
#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <direct.h>
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#else
// Non-Windows surfaces are created by SDL3 (present.cpp, gfx_vk_surface).
#include "plat_linux.h"
#include <dlfcn.h>
#include <signal.h>
#ifndef __APPLE__
#include <sys/sysinfo.h>
#endif
#ifdef __APPLE__
#include <pthread.h>   // pthread_set_qos_class_self_np : QoS des fils de désentrelacement
#endif
#include <sys/wait.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
typedef void* HWND;
#ifdef __APPLE__
// Only for windowless precompilation, which runs before the SDL event loop. Defined after the
// includes (gfx_vulkan_driver_arm lives in gfx.h) — single use is resolve_vulkan_loader below.
HMODULE load_darwin_vulkan_for_precompile();
#else
inline HMODULE LoadLibraryW(const wchar_t*) {
    void* l = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_GLOBAL);
    return l ? l : dlopen("libvulkan.so", RTLD_NOW | RTLD_GLOBAL);
}
#endif
inline void* GetProcAddress(HMODULE m, const char* nom) { return dlsym(m, nom); }
#endif

#include "gfx.h"
#include "nvn_exec.h"
#include "vk_render.h"
#include "spirv_texture_scan.h"
#ifdef __APPLE__
#include "spirv_contract.h"
#endif
#include "record.h"
#include "settings.h"
#include "dlss.h"
#include "fsr.h"
#include "dlss_spirv.h"
#include "desw_spirv.h"
#include "menu.h"
#include "menu_vk.h"

// runtime.cpp : pause du compteur du jeu pendant un long blocage du pilote. Pas déclarées dans cpu.h : cet en-tête
// entre dans l'empreinte de chaque objet du jeu recompilé (build.py, GEN_HEADERS) ; y toucher ferait recompiler tout
// le jeu chez les joueurs.
void rt_stall_begin();
void rt_stall_end();
uint64_t rt_stall_cache_ms();
// Horloge invitée/virtuelle (runtime.cpp) pour la cible de vblank du flux de
// métadonnées §8.3. Même motif que rt_stall_* : déclarations locales pour ne
// pas toucher cpu.h, dont l'empreinte recompile tout le jeu recompilé.
uint64_t rt_cntvct();
uint64_t rt_cntfrq();
double rt_vclock_hz();
uint64_t rt_vclock_frames();

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#if defined(__aarch64__)
#include <arm_neon.h>      // désentrelacement NEON (ARM64)
#else
#include <immintrin.h>     // désentrelacement (AVX2, écritures non temporelles)
#endif
#include <thread>
#include <unordered_map>
#include <unordered_set>
#ifdef __APPLE__
#include "vk_retype.h"   // retypage des entrées entières : portée fichier, pas dans l'espace hos::vkr
#else
// hors MoltenVK les pilotes de bureau tolèrent la discordance bits à bits ; la chirurgie n'y tourne pas
inline bool format_entier(VkFormat) { return false; }
inline int format_entier_signe(VkFormat) { return 0; }
#endif

namespace hos {
uint64_t mem_release_part(uint64_t addr, uint64_t size, uint64_t* id);   // memory.cpp : un morceau d'un rendu
extern std::atomic<uint64_t> g_campagne_ns;   // début de campagne (svc_fs.cpp), pour RECOMP_SNAPSHOT_CAMPAIGN
// Surveillance des blocages (2026-11-19, issues n° 38 et 33 : plus aucune image pendant 60 s puis arrêt par le chien de
// garde du jeu, sans une ligne qui dise pourquoi). g_gpu_phase : ce que fait le fil du GPU (texte statique, posé par
// Phase autour de chaque attente) ; g_gpu_images : images que le jeu a livrées. Voir surveillance_blocages.
std::atomic<const char*> g_gpu_phase{"starting"};
std::atomic<uint64_t> g_gpu_images{0};
namespace vkr {
// Signature de travail de l'image en cours (P0-T2) : compteurs remis à zéro à chaque présentation,
// l'instantané de l'image présentée est dans g_fw_last (ligne CSV). desc_writes compte les ÉLÉMENTS
// écrits (le coût), pas les appels ; submits_midframe distingue les soumissions hors présentation.
struct FrameWork {
    uint64_t passes = 0, rt_begins = 0, dispatches = 0, copies = 0;
    uint64_t submits = 0, submits_midframe = 0, submits_present = 0;
    uint64_t desc_allocs = 0, desc_writes = 0, desc_binds = 0, fence_flushes = 0;
    uint64_t bank_cache_hits = 0, bank_cache_misses = 0, bank_cache_evicts = 0, bank_cache_bypasses = 0;
    uint64_t bank_b2_hits = 0, bank_b2_misses = 0, bank_pilot_hits = 0, bank_pilot_misses = 0;
    uint64_t ideal_shader_hits = 0, ideal_shader_misses = 0, ideal_content_hits = 0, ideal_content_misses = 0;
    uint64_t ideal_dyn_hits = 0, ideal_dyn_misses = 0;
    // dangers VS texture/cible sous RECOMP_PASS_MERGE_PRECISE : événements liés, puis verdict retenu.
    // depthpass/colorpass classent la passe en cours (nrt==0 ou non), pas le format de la texture.
    uint64_t vshaz_events = 0, vshaz_real = 0, vshaz_phantom = 0;
    uint64_t vshaz_real_depthpass = 0, vshaz_real_colorpass = 0;
    uint64_t vshaz_phantom_depthpass = 0, vshaz_phantom_colorpass = 0;
    uint64_t vshaz_slotread = 0, vshaz_wideopen = 0;
    // audit FS (revue agy §2.5) : liaisons FS d'une texture ayant servi de cible, dont celles où la
    // cible est attachée dans la passe dynamique même du dessin (lecture in-pass, jamais permise).
    uint64_t fshaz_events = 0, fshaz_inpass = 0;
    // temps par image (ms, P0-T3) : submit_call = dans vkQueueSubmit même (le marqueur de régime,
    // toutes soumissions) ; gpu_wait = attentes du GPU (wait_serial) ; lock/acquire/present_call :
    // chemin de présentation. La traduction/enregistrement n'est pas isolée : elle se déduit par
    // différence avec l'intervalle (colonne dérivée à l'analyse, honnêtement non mesurée).
    double submit_call_ms = 0, acquire_ms = 0, present_call_ms = 0, gpu_wait_ms = 0, lock_ms = 0;
    uint64_t bar_total = 0, bar_elided = 0;   // barrières du jeu : élidées par continuité de passe (RECOMP_BARRIER_ELIDE)
    // Attribution directe des à-coups (RECOMP_FRAME_CSV) : le compte brut des copies ne dit ni quelles
    // textures packagées ont été matérialisées ni combien de pipelines ont compilé pendant cette image.
    uint64_t tex_uploads = 0, tex_upload_bytes = 0, tex_upload_ns = 0;
    // Décomposition par image de la matérialisation packagée : source (validité, restauration, empreinte
    // éparse), transit, désentrelacement, copie, empreinte finale et libération ; puis création/transition
    // des images elles-mêmes. Les capacités des ouvriers servent à mesurer leur utilisation réelle.
    uint64_t tex_up_valid_ns = 0, tex_up_restore_ns = 0, tex_up_eparse_ns = 0;
    uint64_t tex_up_source_ns = 0, tex_up_staging_ns = 0, tex_up_desw_ns = 0, tex_up_copy_ns = 0;
    uint64_t tex_up_hashbook_ns = 0, tex_up_release_ns = 0;
    uint64_t tex_up_serial_batches = 0, tex_up_parallel_batches = 0, tex_up_jobs = 0;
    uint64_t tex_up_serial_bytes = 0, tex_up_parallel_bytes = 0;
    uint64_t tex_up_work_ns = 0, tex_up_capacity_ns = 0, tex_up_peak_threads = 0;
    uint64_t tex_up_le1mb = 0, tex_up_1_4mb = 0, tex_up_gt4mb = 0;
    uint64_t tex_up_le1mb_bytes = 0, tex_up_1_4mb_bytes = 0, tex_up_gt4mb_bytes = 0, tex_up_max_bytes = 0;
    uint64_t tex_image_creates = 0, tex_image_create_ns = 0, tex_image_inits = 0, tex_image_init_ns = 0;
    uint64_t pso_compiles = 0, pso_compile_ns = 0;
    // Pré-balayage/compilation parallèle des pipelines avant le premier lot de dessins (hors chrono run_item),
    // puis décomposition par image des étapes de draw déjà mesurées en cumul de 120 images sous RECOMP_PERF.
    uint64_t pso_pre_ns = 0, pso_pre_jobs = 0, pso_pre_calls = 0, pso_pre_scanned = 0;
    // Décomposition de la liaison des textures (sonde de la tempête de première utilisation) : le total
    // bindtex moins les étapes mesurées laisse le reste (recherche de pool, cache des liaisons, boucles).
    uint64_t bindtex_calls = 0, bindtex_ns = 0, bindtex_pool_ns = 0, bindtex_get_ns = 0;
    uint64_t bindtex_flush_ns = 0, bindtex_init_ns = 0, bindtex_view_ns = 0, bindtex_write_ns = 0;
    uint64_t sampleview_calls = 0, sampleview_creates = 0, sampleview_create_ns = 0;
    uint64_t draw_phase_ns[6] = {};
};
FrameWork g_fw, g_fw_last;

void flush_locked(const char* where);   // soumet et attend le GPU (défini plus bas)
void dlss_emplacement(int slot);        // jeux de descripteurs des passes du DLSS de cet emplacement, remis à zéro
namespace {

inline uint64_t hz_ns(std::chrono::steady_clock::time_point t0) {   // ns écoulées depuis t0
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
}

// ================================================================ fonctions Vulkan
#ifdef _WIN32
#define VK_SURFACE_WIN32(X) X(vkCreateWin32SurfaceKHR)
#else
#define VK_SURFACE_WIN32(X)
#endif
#define VK_GLOBAL(X) X(vkCreateInstance) X(vkEnumerateInstanceExtensionProperties)
#define VK_INSTANCE(X)                                                                                       \
    X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceFeatures2) X(vkCreateDevice)                \
    X(vkGetDeviceProcAddr) X(vkEnumerateDeviceExtensionProperties) VK_SURFACE_WIN32(X)                     \
    X(vkGetPhysicalDeviceSurfaceSupportKHR) X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR)                    \
    X(vkGetPhysicalDeviceSurfaceFormatsKHR) X(vkGetPhysicalDeviceFormatProperties) X(vkGetPhysicalDeviceSurfacePresentModesKHR)                          \
    X(vkGetPhysicalDeviceProperties2) X(vkGetPhysicalDeviceMemoryProperties2)
#define VK_DEVICE(X)                                                                                        \
    X(vkGetDeviceQueue) X(vkCreateSwapchainKHR) X(vkGetSwapchainImagesKHR) X(vkAcquireNextImageKHR)            \
    X(vkQueuePresentKHR) X(vkDestroySwapchainKHR) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkResetCommandBuffer)           \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkQueueSubmit) X(vkCreateFence) X(vkWaitForFences)         \
    X(vkResetFences) X(vkCreateSemaphore) X(vkResetCommandPool) X(vkCreateImage) X(vkGetImageMemoryRequirements) \
    X(vkAllocateMemory) X(vkBindImageMemory) X(vkCreateImageView) X(vkCreateBuffer)                            \
    X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkMapMemory) X(vkGetMemoryHostPointerPropertiesEXT) \
    X(vkCreateSampler) X(vkCreateDescriptorSetLayout) X(vkCreatePipelineLayout) X(vkCreateDescriptorPool)       \
    X(vkResetDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreateShaderModule)      \
    X(vkCreateGraphicsPipelines) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdPipelineBarrier2)          \
    X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdBindVertexBuffers) X(vkCmdBindIndexBuffer)          \
    X(vkCmdDraw) X(vkCmdDrawIndexed) X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdClearAttachments)          \
    X(vkCmdBlitImage) X(vkCmdCopyBufferToImage) X(vkCmdCopyImage) X(vkCmdClearColorImage)                     \
    X(vkCmdClearDepthStencilImage) X(vkCmdSetStencilReference) X(vkCmdSetStencilCompareMask)                  \
    X(vkCmdSetStencilWriteMask) X(vkCmdSetBlendConstants) X(vkDeviceWaitIdle) X(vkCmdSetDepthBias)             \
    X(vkDestroyImageView) X(vkDestroyImage) X(vkFreeMemory) X(vkDestroySemaphore) X(vkDestroyFence) \
    X(vkDestroyBuffer) X(vkUnmapMemory) \
    X(vkCmdCopyImageToBuffer) X(vkCmdCopyBuffer) X(vkCreateComputePipelines) X(vkCmdDispatch) X(vkCmdUpdateBuffer) X(vkCmdFillBuffer) \
    X(vkCmdSetCheckpointNV) X(vkGetQueueCheckpointDataNV) X(vkGetDeviceFaultInfoEXT) X(vkInvalidateMappedMemoryRanges) \
    X(vkGetBufferDeviceAddress) X(vkCreateQueryPool) X(vkResetQueryPool) X(vkCmdWriteTimestamp2) X(vkGetQueryPoolResults) \
    X(vkCmdResetQueryPool) \
    X(vkWaitSemaphores) X(vkGetSemaphoreCounterValue)                                                       \
    X(vkCmdSetCullMode) X(vkCmdSetFrontFace) X(vkCmdSetDepthTestEnable) X(vkCmdSetDepthWriteEnable)            \
    X(vkCmdSetDepthCompareOp) X(vkCmdSetStencilTestEnable) X(vkCmdSetStencilOp) X(vkCmdSetDepthBiasEnable)     \
    X(vkCreatePipelineCache) X(vkGetPipelineCacheData) X(vkDestroyPipeline)                                     \
    X(vkCmdPushConstants) X(vkDestroyShaderModule)

#define DECL(n) PFN_##n n = nullptr;
PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
VK_GLOBAL(DECL) VK_INSTANCE(DECL) VK_DEVICE(DECL)
#undef DECL

// ================================================================ état
struct Image {
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;          // vue complète (cible de rendu, copie)
    std::map<uint64_t, VkImageView> views;      // vues d'échantillonnage par type et vue NVN du descripteur
    std::map<uint32_t, VkImageView> sviews;     // vues de stockage par dimension (niveau 0)
    bool storage = false;                       // VK_IMAGE_USAGE_STORAGE_BIT
    bool storage_failed = false;                // promotion STORAGE_BIT refusée : ne pas retenter (revue agy)
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    uint32_t w = 1, h = 1, layers = 1, levels = 1, nvnfmt = 0, target = 1, depth = 1;   // depth : volumes 3D (promotion)
    // Dimensions demandées par le jeu quand l'image Vulkan est une version réduite (RECOMP_SHADOW_SCALE).
    // Hors réduction elles valent w/h ; scale_x/scale_y convertissent les coordonnées invitées en physiques.
    uint32_t guest_w = 1, guest_h = 1;
    float scale_x = 1.0f, scale_y = 1.0f;
    bool shadow_scaled = false;
    uint64_t rt_epoch = 0;   // époque (g.vs_rt_epoch) de la dernière écriture comme cible (revue agy)
    uint64_t att_pass_serial = 0;   // numéro de la passe dynamique où l'image est cible en ce moment (audit FS)
    bool ever_rt = false;
    bool initialized = false;
    // contenu écrit par le processeur (texture « packagée » du jeu) : désentrelacé au premier usage
    uint64_t addr = 0;
    uint32_t bpu = 4;                  // octets par unité : texel, ou bloc 4×4 compressé
    uint8_t layout0 = 4;               // log2 de la hauteur de bloc maximale (GOB) de la disposition
    uint8_t swz[4] = {2, 3, 4, 5};     // nvnTextureBuilderSetSwizzle (vues d'échantillonnage)
    bool packaged = false;
    // contenu envoyé (textures packagées) : empreinte et taille de la mémoire source au dernier envoi
    uint64_t content_hash = 0, src_bytes = 0;
    // source rendue à Windows après l'envoi (tex_release) : pages [rel_d, rel_f), numéro du rendu, empreinte des
    // octets de la source hors de ces pages ; rel_n : nombre de rendus de cette image
    uint64_t rel_d = 0, rel_f = 0, rel_id = 0, edge_hash = 0;
    uint8_t rel_n = 0;
    // numéro de la demande de rendu en attente (tex_release_later), 0 : aucune ; un nouvel envoi ou contrôle l'annule
    uint64_t rel_serie = 0;
    // objets texture vivants du jeu qui l'utilisent (celui qui l'a créée + ceux qui la partagent) ; à 0, l'image
    // reste réemployable (by_addr) dans la limite du cache des images sans objet (texture_released)
    uint32_t refs = 0;
    uint64_t bytes = 0;      // mémoire vidéo de l'image
    uint64_t last_use = 0;   // dernière image (g.cur_frame) où un dessin l'a demandée
    uint64_t up_frame = 0;   // image (g.cur_frame) du dernier envoi du contenu (diagnostic RECOMP_TEX_AUDIT)
    // plages vidées par le jeu (pool_flushed) : numéro du dernier vidage connu quand le contenu a été lu pour la
    // dernière fois (envoi ou contrôle), et image affichée du dernier contrôle (un par image affichée)
    uint64_t chk_serial = 0, chk_frame = 0;
    // Empreinte éparse de la source, prise juste avant la lecture de l'envoi (empreinte_eparse) : flush_recheck la
    // refait toutes les EPARSE_PERIODE images tant que la source n'est pas rendue à Windows. 0 : pas prise.
    // eparse_due : image affichée à partir de laquelle la refaire.
    uint64_t eparse = 0, eparse_due = 0;
    // mémoire taillée dans un bloc partagé (vram_prendre) : numéro du bloc, -1 : allocation propre (mem)
    int32_t bloc = -1;
    uint64_t moff = 0, mtaille = 0;
};
struct PoolBuf {
    uint64_t base = 0, size = 0;
    uint64_t dev = 0;   // adresse GPU Vulkan de base (vkGetBufferDeviceAddress)
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    uint64_t last = 0;   // dernière image (g.cur_frame) où un dessin, une copie ou un calcul l'a demandé
    bool calc = false;   // lu par un calcul à mémoire globale : gardé tant que son pool vit, en tête de sa table
};
struct ShaderMod {
    bool ok = false;
    mutable bool servi = false;   // RECOMP_SHADER_USED : premier usage déjà noté au journal (voir shader_servi)
    mutable uint64_t lot = 0;   // lot de shaders (g_lot_gen) où ce shader est déjà noté : voir note_shader
    std::string hash;   // nom dans le cache (diagnostic des blocages GPU)
    VkShaderModule mod = VK_NULL_HANDLE;
    std::vector<int> banks, vin, fout;
    int model = -1;     // modèle d'exécution SPIR-V : 0 sommets, 4 fragments, 5 calcul
    std::vector<std::string> tex;
    int tex_mask = -1;   // types de tex en bits (tex_mask()), -1 : pas encore calculé
    struct ImgHandle { int bank; uint32_t off; std::string dim; };
    std::vector<ImgHandle> img;                 // poignées d'images lues par le shader
    std::vector<std::pair<int, uint32_t>> texh; // poignées de textures lues en banque constante (banque, déplacement)
    // RECOMP_PASS_MERGE_PRECISE : empreinte statique des logements de textures réellement lus par un VS.
    // Les masques sont indexés par logement de liaison NVN ; precise=false impose le comportement conservateur.
    bool texscan_scanned = false, texscan_precise = false, texscan_meta_match = false;
    uint32_t texscan_accesses = 0, texscan_unknown = 0;
    uint32_t texscan_tmask = 0;    // textures combinées, logements 0-31 de la banque 2
    uint64_t texscan_smask = 0;    // textures séparées, logements 0-63 de la banque 2
    const char* texscan_reason = nullptr;
    // calcul (section de contrôle) : nombres de tampons uniformes, textures, images, mots de données en
    // ligne (octet 0xa9) et tampons de stockage (octet 0xb2) ; les deux derniers absents des anciens .meta
    // + textures et échantillonneurs séparés (octets 0xb4, 0xb5), entre les textures et les images
    int c0[7] = {-1, -1, -1, 0, 0, 0, 0};
    uint32_t local[3] = {1, 1, 1};
    bool glob = false;                          // accès à la mémoire globale (ligne « glob » des métadonnées)
};

struct Vk {
    bool ok = false, failed = false;
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props{};
    VkPhysicalDeviceMemoryProperties memprops{};
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue q = VK_NULL_HANDLE;
    uint32_t qf = 0;
    VkSurfaceKHR surf = VK_NULL_HANDLE;
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    VkFormat scfmt = VK_FORMAT_B8G8R8A8_UNORM;
    VkExtent2D scext{};
    std::vector<VkImage> scimgs;
    HWND hwnd = nullptr;
    bool sc_stale = false;   // swapchain périmée (fenêtre réduite ou redimensionnée) : recréée à la présentation
    bool sc_readback = false;                      // capture opt-in, seulement si la surface permet TRANSFER_SRC
    int last_present_w = 0, last_present_h = 0;   // journal de la mise à l'échelle de présentation
    // RECOMP_GPU_PROFILE=N : horodatages GPU de chaque dessin / calcul de l'image N, sommés par programme
    VkQueryPool qpool = VK_NULL_HANDLE;
    uint32_t qn = 0;
    bool prof = false;
    float ts_period = 1.0f;
    std::vector<std::string> qlabel;
    std::vector<std::string> qpass;   // cible du dessin (« 2048x2048 depth only »…), « compute » pour un calcul
    std::vector<uint64_t> qverts;     // sommets traités (count × instances)
    std::string prof_why;   // RECOMP_GPU_PROFILE=auto : raison du déclenchement de l'image profilée
    // RECOMP_PERF ou RECOMP_GPU_PROFILE=auto : temps GPU réel de chaque image, deux horodatages par
    // enregistrement (début après la barrière complète de tête, fin avant vkEndCommandBuffer), par emplacement
    VkQueryPool ftpool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;   // tampon de commandes de l'emplacement en cours (voir Slot)
    bool recording = false;
    uint64_t host_align = 4096;
    uint64_t ubo_align = 256, ubo_max = 65536;   // minUniformBufferOffsetAlignment, maxUniformBufferRange (≤ 64 Ko)
    bool depth_clip_control = false;
    // Shaders de calcul : sous-groupes de 32 voies imposés (VkPipelineShaderStageRequiredSubgroupSizeCreateInfo) quand
    // la carte en prend d'autres par défaut. Six shaders de calcul du jeu (dont terrain.clutter_generate et
    // terrain.clutter_cull) votent, comptent et échangent entre les voies d'un « warp » de 32 de la console, avec des
    // masques de 32 bits ; NVIDIA a des sous-groupes de 32, AMD de 64 par défaut (32 à 64 permis en calcul).
    bool sg32 = false;
    // VK_KHR_shader_quad_control actif : les shaders de fragments marqués full_quads / quad_derivatives (glsl.py,
    // QUAD_CONTROL) sont chargés tels quels ; sinon ces marques sont retirées du SPIR-V (spirv_sans_quad_control).
    bool quad_control = false;
    bool mem_budget = false;
    // diagnostic des blocages GPU : shaders du lot en cours, shaders déjà menés à terme
    std::vector<std::string> batch;
    std::set<std::string> done_shaders;
    bool lost = false, hang_logged = false;
    uint64_t cur_frame = 0;
    std::string last_label;   // programme du dernier dessin / calcul enregistré
    bool checkpoints = false, device_fault = false;   // RECOMP_GPU_DIAG
    std::vector<std::string> marks;                   // marqueur k (1…) du lot en cours → description
    // ressources
    std::unordered_map<uint64_t, Image> images;     // clé objet texture → image
    // Plusieurs objets texture NVN peuvent décrire la même mémoire (cible de rendu, puis texture
    // enregistrée dans le pool) : ils partagent alors la même image Vulkan.
    std::unordered_map<uint64_t, uint64_t> alias;   // clé objet texture → clé de l'image partagée
    // adresse mémoire → clés des images créées à cette adresse (une par forme et disposition : le jeu réutilise
    // sa mémoire pour des ressources de formats différents, qui ne peuvent pas partager une image Vulkan)
    std::unordered_map<uint64_t, std::vector<uint64_t>> by_addr;
    std::vector<PoolBuf> pools;                     // imports de la mémoire du jeu (pools entiers ou fenêtres)
    uint64_t pools_gen = 1;                         // change à chaque import ajouté ou retiré (cache de find_pool)
    size_t pools_mru[4] = {SIZE_MAX, SIZE_MAX, SIZE_MAX, SIZE_MAX};
    uint64_t pools_mru_gen = 0;
    unsigned pools_mru_n = 0;
    uint64_t imported = 0;                          // octets de mémoire du jeu importés (verrouillés en RAM)
    uint64_t imports_total = 0, imports_evinces = 0, imports_refuses = 0;
    std::unordered_map<uint64_t, uint64_t> import_refus;   // base refusée → image du refus (pas de nouvel essai aussitôt)
    // retour des calculs à mémoire globale : adresses absentes de leur table (glob_retour)
    VkBuffer fb_buf = VK_NULL_HANDLE;
    VkDeviceMemory fb_mem = VK_NULL_HANDLE;
    uint32_t* fb_ptr = nullptr;
    uint64_t fb_dev = 0;
    uint64_t glob_retours = 0;
    std::unordered_map<std::string, ShaderMod> shaders;
    std::unordered_map<uint64_t, VkPipeline> pipelines;
    // Pipelines sans saccade. Avec VK_EXT_graphics_pipeline_library (liaison rapide), chaque shader est compilé seul,
    // une fois, en bibliothèque : sommets (+ fenêtre, rastérisation) et fragments (+ profondeur et stencil, dynamiques).
    // Toutes sont créées avant la première image (warm_up), depuis pipelines.cache, rempli au premier lancement
    // (recomp_main --precompile, lancé par le launcher). Au dessin, il ne reste qu'à assembler : entrées de sommets
    // et sortie (formats, mélange), sans shader, puis liaison rapide des quatre bibliothèques.
    VkPipelineCache pcache = VK_NULL_HANDLE;
    bool gpl = false;
    std::unordered_map<uint64_t, VkPipeline> lib_vs, lib_fs, lib_vi, lib_fo, linked;
    uint64_t pc_dirty = 0;                    // pipelines créés depuis la dernière sauvegarde du cache
    std::chrono::steady_clock::time_point pc_saved = std::chrono::steady_clock::now();
    uint64_t libs_on_demand = 0;              // bibliothèques de shaders créées pendant le jeu, au premier dessin
    bool libs_sur_demande = false;            // recomp.ini, shaders_on_demand : c'est le cas normal (voir ensure_init)
    // état dynamique déjà réglé dans le tampon de commandes en cours (remis à zéro à chaque enregistrement)
    struct Dyn {
        int cull = -1, front = -1, bias = -1, dt = -1, dw = -1, dop = -1, st = -1;
        uint32_t sf = ~0u, sb = ~0u;
        // remis à chaque dessin jusqu'au 2026-11-12 : gardés tant qu'ils ne changent pas (RECOMP_NO_DYN_CACHE=1 : comme avant)
        bool vp_ok = false, sc_ok = false, st_ok = false, bl_ok = false, db_ok = false;
        VkViewport vp{};
        VkRect2D sc{};
        uint32_t sref = 0, svm = 0, swm = 0;
        float blend[4] = {}, dbias[3] = {};
    } dyn;
    // Jeux déjà liés dans le tampon de commandes en cours, par point de liaison et index : la réinitialisation
    // du tampon les invalide (begin_frame), alors seules les liaisons réellement changées sont réémises.
    struct DescBindState {
        VkDescriptorSet set[3] = {};
        VkPipelineLayout layout[3] = {};
    } desc_gfx, desc_cmp;
    VkDescriptorSetLayout dsl_banks[2]{}, dsl_tex = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorPool dpool = VK_NULL_HANDLE, tpool = VK_NULL_HANDLE;
    VkDescriptorSet texset = VK_NULL_HANDLE;
    // tampon hôte pour les constantes générées (banques pilote et poignées) : anneau de l'emplacement en cours
    VkBuffer ring = VK_NULL_HANDLE;
    uint8_t* ringptr = nullptr;
    uint64_t ringsize = 16ull << 20, ringoff = 0;
    int fov = 100;
    uint64_t fov_frame = ~0ull;
    uint64_t banques_repris = 0, banques_faits = 0;   // jeux de descripteurs des banques repris / écrits (RECOMP_PERF)
    VkBuffer zerobuf = VK_NULL_HANDLE;
    std::unordered_map<uint64_t, VkSampler> samplers;   // empreinte → échantillonneur
    std::unordered_map<uint32_t, uint64_t> tex_written, samp_written;   // id → clé écrite dans le jeu de textures
    // Échantillonneurs compacts : les identifiants du jeu (12 bits) passent par la table smt lue par les
    // shaders (glsl.py, liaison 7 du jeu de textures) ; les emplacements de SMP sont attribués une fois
    // pour toutes par objet VkSampler (dédupliqué par paramètres), jamais réécrits — l'emplacement 0
    // reste l'échantillonneur par défaut du préremplissage.
    VkBuffer smtbuf = VK_NULL_HANDLE;
    VkDeviceMemory smtmem = VK_NULL_HANDLE;
    // État logique des traductions : la valeur que le flux de commandes aura au point d'enregistrement en cours.
    // C'est l'unique état de comparaison : la mémoire GPU reflète le passé de la file, pas le flux en cours
    // d'enregistrement. smt_logi est mis à jour à l'enregistrement, jamais à l'exécution.
    uint32_t smt_logi[4096] = {};   // SAMP_MAX (déclaré plus bas)
    std::unordered_map<uint64_t, uint32_t> smp_slot;   // objet VkSampler → emplacement compact
    uint32_t smp_next = 1;
    // écritures du jeu de textures en attente : faites en un seul appel à la soumission (voir tex_write)
    struct TexWrite { uint32_t binding, element; VkDescriptorType type; VkDescriptorImageInfo ii; };
    std::vector<TexWrite> tex_pending;
    uint64_t tex_writes = 0, tex_write_calls = 0;   // journal : emplacements écrits, appels à vkUpdateDescriptorSets
    std::unordered_map<uint32_t, uint64_t> img_written;                 // id*8 + dim → vue de stockage écrite
    std::unordered_map<uint64_t, VkPipeline> cpipelines;                // module de calcul → pipeline
    uint64_t frame_dispatches = 0;
    VkImage gray = VK_NULL_HANDLE;
    bool dummies = false;   // jeu de textures entièrement rempli de descripteurs factices valides
    std::vector<std::pair<VkImage, VkImageAspectFlags>> att;   // cibles de la passe de rendu en cours
    VkBuffer dbgbuf = VK_NULL_HANDLE;   // RECOMP_DBG_SSBO
    VkDeviceMemory dbgmem = VK_NULL_HANDLE;
    uint32_t* dbgptr = nullptr;
    // rendu en cours
    bool in_render = false;
    uint64_t cur_rt[18] = {};   // cibles de la passe ouverte et niveau / couche de leurs vues
    uint64_t frame_draws = 0, frame_skipped = 0;
    uint32_t cb_draws = 0;      // dessins de l'enregistrement en cours (soumissions partielles : soumettre_morceau)
    uint64_t morceaux = 0;      // soumissions partielles depuis le dernier relevé (RECOMP_PERF)
    bool dbg = false;   // RECOMP_VK_DEBUG=N : journal détaillé de l'image N
    bool dbg_dump = false;   // RECOMP_DBG_TEX_DUMP : le dessin en cours vide ses textures (dbg_tex_dump)
    std::set<std::string> missing;
    // tampons intermédiaires des envois de textures : libérés après la prochaine attente du GPU ; taille non nulle :
    // tampon de la réserve des envois de textures (transit_prendre), projeté en p, rendu à la réserve (transit_rendre)
    struct Staging {
        VkBuffer b; VkDeviceMemory m; uint64_t taille = 0; uint8_t* p = nullptr;
        uint64_t off = 0; bool arene = false;   // morceau de l'arène préchauffée (arene_prendre) : décalage dans b
    };
    std::vector<Staging> staging;
    uint64_t staging_bytes = 0;   // octets des tampons de transit de l'enregistrement en cours (voir borner_transit)
    // données des textures rendues (tex_release) : octets gardés parce qu'un import les verrouille, réemplois d'une
    // image sans relire sa source, nombre de rendus
    uint64_t tex_rel_import = 0, tex_rel_intactes = 0, tex_rel_rendus = 0;
    uint64_t tex_uploads = 0, tex_upload_bytes = 0, tex_reuploads = 0;   // envois, dont renvois (contenu changé)
    // contrôles du contenu à l'usage (flush_recheck), dont renvois ; par cause : 1 plage vidée par le jeu, 2 image sans
    // objet dont les données rendues ont été retouchées, 3 image sans objet, contrôle périodique
    // 4 objet vivant, données rendues retouchées ; 5 source restée en mémoire, empreinte éparse changée
    uint64_t flush_checks[6] = {}, flush_reuploads[6] = {};
    // Soumissions asynchrones. Chaque enregistrement (jusqu'au vidage suivant : FenceSync, présentation)
    // prend l'emplacement suivant : tampon de commandes, pools de descripteurs, anneau de constantes,
    // tampons intermédiaires. Un emplacement est réutilisé quand le GPU a fini sa soumission précédente
    // (sémaphore chronologique) : le thread GPU traduit l'image suivante pendant que la carte exécute la
    // précédente, au lieu d'attendre la fin de chaque soumission. RECOMP_SYNC_SUBMIT=1 : ancien comportement.
    struct Slot {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cb = VK_NULL_HANDLE;
        std::vector<VkDescriptorPool> dpools;   // chaîne : un pool de plus quand les précédents sont pleins
        size_t dcur = 0;
        VkBuffer ring = VK_NULL_HANDLE;
        VkDeviceMemory ringmem = VK_NULL_HANDLE;
        uint8_t* ringptr = nullptr;
        std::vector<Staging> staging;           // libérés à la réutilisation de l'emplacement
        std::vector<std::string> batch;         // shaders de la soumission (diagnostic des blocages)
        VkSemaphore sem_acq = VK_NULL_HANDLE;   // acquisition de l'image d'écran (présentation)
        uint64_t serial = 0;                    // valeur chronologique de sa dernière soumission (0 : jamais)
        bool ft_written = false;                // horodatages de temps GPU écrits (relus à la réutilisation)
        bool ft_present = false;                // dernier enregistrement d'une image (présentation)
        uint64_t ft_frame = 0;                  // numéro de cette image
    };
    static constexpr int NSLOT = 6;
    Slot slots[NSLOT];
    int slot = 0;
    VkSemaphore timeline = VK_NULL_HANDLE;
    uint64_t submitted = 0;            // dernière valeur chronologique soumise
    uint64_t vs_rt_epoch = 1;   // époque des cibles écrites avant la prochaine barrière → VERTEX_SHADER (revue agy)
    uint64_t pass_serial = 0;   // numéro de la passe dynamique ouverte (incrémenté à chaque vkCmdBeginRendering)
    // imports de pools libérés par le jeu : détruits quand le GPU a passé la soumission notée (begin_frame)
    std::vector<std::pair<uint64_t, PoolBuf>> dead_pools;
    std::vector<std::pair<uint64_t, Image>> dead_images;   // images de ces pools, détruites de même
    // phase 2 de la retraite : leurs emplacements du jeu de textures ont été remis au factice et la
    // réécriture publiée ; la destruction attend la fin de tout le travail soumis avant cette publication
    // (des dessins divergents pouvaient encore lire les vues — une poignée libérée lue par le GPU est
    // une faute sur Metal, nullDescriptor étant indisponible)
    std::vector<std::pair<uint64_t, Image>> dead_zombie;
    uint64_t images_freed = 0;                             // journal : images détruites
    // images dont aucun objet texture du jeu n'est vivant (refs = 0), dans l'ordre où elles le sont devenues :
    // gardées pour un réemploi par adresse, détruites au-delà de UNREF_CAP octets
    std::deque<uint64_t> unref_q;
    uint64_t unref_bytes = 0;
    uint64_t unref_reuses = 0, unref_reuse_bytes = 0;      // journal : images sans objet reprises par un nouvel objet
    bool async = true;
    std::vector<VkSemaphore> sem_img;  // fin de la copie vers l'image d'écran k (attendue par la présentation)
    uint64_t ring_peak = 0;            // RECOMP_PERF : plus forte occupation de l'anneau par une soumission
};
Vk g;
std::mutex g_vk_lk;

constexpr uint32_t TEX_MAX = 16384, SAMP_MAX = 4096;
// Emplacements du tableau d'échantillonneurs SMP : les identifiants du jeu (12 bits, 4096) ne tiennent
// pas dans la limite d'un étage Metal (996) ; la table smt (liaison 7) traduit vers ce tableau compact.
constexpr uint32_t SAMP_COMPACT = 512;
constexpr uint32_t BANK_UBOS = 31;
// Mots de taille poussés par dessin (bloc CBS de glsl.py) : vsz[31] à l'octet 0, fsz[31] à l'octet 128.
constexpr uint32_t BANK_SIZES_VSZ_OFFSET = 0, BANK_SIZES_FSZ_OFFSET = 128, BANK_SIZES_BYTES = 252;
constexpr VkShaderStageFlags BANK_ALL_STAGES = VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT;
#ifdef __APPLE__
// Match glsl.py STAGE_SET: fragment uses set 1; vertex, compute and other graphics stages use set 0.
// Metal can expose only one set of 31 constant banks per stage.
constexpr VkShaderStageFlags BANK_STAGES[2] = {BANK_ALL_STAGES & ~VK_SHADER_STAGE_FRAGMENT_BIT,
                                               VK_SHADER_STAGE_FRAGMENT_BIT};
// The Darwin shader contract has 64-bit addresses, but no 64-bit atomic operations.
constexpr VkBool32 DARWIN_INT64_ATOMICS = VK_FALSE;
#else
constexpr VkShaderStageFlags BANK_STAGES[2] = {BANK_ALL_STAGES, BANK_ALL_STAGES};
#endif
constexpr uint32_t SAMPLED_TEXTURE_BINDINGS = 7;
constexpr uint32_t SAMPLED_TOTAL_BINDINGS = SAMPLED_TEXTURE_BINDINGS + 1;   // +1 : miroir profondeur, liaison 9
constexpr uint32_t STORAGE_IMAGE_BINDINGS[] = {10, 12, 13, 14, 15};
constexpr uint32_t STORAGE_TEXTURE_BINDINGS = sizeof STORAGE_IMAGE_BINDINGS / sizeof STORAGE_IMAGE_BINDINGS[0];

#define VKCHK(x)                                                                    \
    do {                                                                            \
        VkResult r_ = (x);                                                          \
        if (r_ != VK_SUCCESS) {                                                     \
            HLOG("vk", "%s → %d (%s:%d)", #x, (int)r_, __FILE__, __LINE__);          \
            return false;                                                           \
        }                                                                           \
    } while (0)

// ================================================================ formats NVN → Vulkan
struct FmtInfo { VkFormat vk; uint32_t bpp; };
FmtInfo nvn_format(uint32_t f) {
    switch (f) {
    case 1: return {VK_FORMAT_R8_UNORM, 1};
    case 2: return {VK_FORMAT_R8_SNORM, 1};
    case 3: return {VK_FORMAT_R8_UINT, 1};
    case 4: return {VK_FORMAT_R8_SINT, 1};
    case 5: return {VK_FORMAT_R16_SFLOAT, 2};
    case 6: return {VK_FORMAT_R16_UNORM, 2};
    case 7: return {VK_FORMAT_R16_SNORM, 2};
    case 8: return {VK_FORMAT_R16_UINT, 2};
    case 9: return {VK_FORMAT_R16_SINT, 2};
    case 10: return {VK_FORMAT_R32_SFLOAT, 4};
    case 11: return {VK_FORMAT_R32_UINT, 4};
    case 12: return {VK_FORMAT_R32_SINT, 4};
    case 13: return {VK_FORMAT_R8G8_UNORM, 2};
    case 14: return {VK_FORMAT_R8G8_SNORM, 2};
    case 15: return {VK_FORMAT_R8G8_UINT, 2};
    case 16: return {VK_FORMAT_R8G8_SINT, 2};
    case 17: return {VK_FORMAT_R16G16_SFLOAT, 4};
    case 18: return {VK_FORMAT_R16G16_UNORM, 4};
    case 19: return {VK_FORMAT_R16G16_SNORM, 4};
    case 20: return {VK_FORMAT_R16G16_UINT, 4};
    case 21: return {VK_FORMAT_R16G16_SINT, 4};
    case 22: return {VK_FORMAT_R32G32_SFLOAT, 8};
    case 23: return {VK_FORMAT_R32G32_UINT, 8};
    case 24: return {VK_FORMAT_R32G32_SINT, 8};
    case 25: return {VK_FORMAT_R8G8B8_UNORM, 3};
    case 29: return {VK_FORMAT_R16G16B16_SFLOAT, 6};
    case 34: return {VK_FORMAT_R32G32B32_SFLOAT, 12};
    case 35: return {VK_FORMAT_R32G32B32_UINT, 12};
    case 36: return {VK_FORMAT_R32G32B32_SINT, 12};
    case 37: return {VK_FORMAT_R8G8B8A8_UNORM, 4};
    case 38: return {VK_FORMAT_R8G8B8A8_SNORM, 4};
    case 39: return {VK_FORMAT_R8G8B8A8_UINT, 4};
    case 40: return {VK_FORMAT_R8G8B8A8_SINT, 4};
    case 41: return {VK_FORMAT_R16G16B16A16_SFLOAT, 8};
    case 42: return {VK_FORMAT_R16G16B16A16_UNORM, 8};
    case 43: return {VK_FORMAT_R16G16B16A16_SNORM, 8};
    case 44: return {VK_FORMAT_R16G16B16A16_UINT, 8};
    case 45: return {VK_FORMAT_R16G16B16A16_SINT, 8};
    case 46: return {VK_FORMAT_R32G32B32A32_SFLOAT, 16};
    case 47: return {VK_FORMAT_R32G32B32A32_UINT, 16};
    case 48: return {VK_FORMAT_R32G32B32A32_SINT, 16};
    case 49: return {VK_FORMAT_S8_UINT, 1};
    case 50: return {VK_FORMAT_D16_UNORM, 2};
    case 51: return {VK_FORMAT_D24_UNORM_S8_UINT, 4};
    case 52: return {VK_FORMAT_D32_SFLOAT, 4};
    case 53: return {VK_FORMAT_D24_UNORM_S8_UINT, 4};
    case 54: return {VK_FORMAT_D32_SFLOAT_S8_UINT, 8};
    case 55: return {VK_FORMAT_R8G8B8A8_SRGB, 4};
    case 56: return {VK_FORMAT_R8G8B8A8_SRGB, 4};
    case 57: return {VK_FORMAT_R4G4B4A4_UNORM_PACK16, 2};
    case 59: return {VK_FORMAT_A1R5G5B5_UNORM_PACK16, 2};
    case 60: return {VK_FORMAT_R5G6B5_UNORM_PACK16, 2};
    case 61: return {VK_FORMAT_A2B10G10R10_UNORM_PACK32, 4};
    case 62: return {VK_FORMAT_A2B10G10R10_UINT_PACK32, 4};
    case 63: return {VK_FORMAT_B10G11R11_UFLOAT_PACK32, 4};
    case 64: return {VK_FORMAT_E5B9G9R9_UFLOAT_PACK32, 4};
    case 65: return {VK_FORMAT_BC1_RGB_UNORM_BLOCK, 8};
    case 66: return {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, 8};
    case 67: return {VK_FORMAT_BC2_UNORM_BLOCK, 16};
    case 68: return {VK_FORMAT_BC3_UNORM_BLOCK, 16};
    case 69: return {VK_FORMAT_BC1_RGB_SRGB_BLOCK, 8};
    case 70: return {VK_FORMAT_BC1_RGBA_SRGB_BLOCK, 8};
    case 71: return {VK_FORMAT_BC2_SRGB_BLOCK, 16};
    case 72: return {VK_FORMAT_BC3_SRGB_BLOCK, 16};
    case 73: return {VK_FORMAT_BC4_UNORM_BLOCK, 8};
    case 74: return {VK_FORMAT_BC4_SNORM_BLOCK, 8};
    case 75: return {VK_FORMAT_BC5_UNORM_BLOCK, 16};
    case 76: return {VK_FORMAT_BC5_SNORM_BLOCK, 16};
    case 77: return {VK_FORMAT_BC7_UNORM_BLOCK, 16};
    case 78: return {VK_FORMAT_BC7_SRGB_BLOCK, 16};
    case 79: return {VK_FORMAT_BC6H_SFLOAT_BLOCK, 16};
    case 80: return {VK_FORMAT_BC6H_UFLOAT_BLOCK, 16};
    default: return {VK_FORMAT_UNDEFINED, 4};
    }
}
bool is_compressed(VkFormat f) { return f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_BC7_SRGB_BLOCK; }
bool is_depth(VkFormat f) {
    return f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT ||
           f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_S8_UINT;
}
bool has_stencil(VkFormat f) {
    return f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_S8_UINT;
}
// Même disposition en mémoire : même format Vulkan, ou variantes linéaire / sRGB d'un même format. Deux objets
// texture du jeu sur la même mémoire peuvent alors partager une image Vulkan (lue avec le format de l'image).
bool same_layout(VkFormat a, VkFormat b) {
    auto lin = [](VkFormat f) {
        switch (f) {
        case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_BC1_RGB_SRGB_BLOCK: return VK_FORMAT_BC1_RGB_UNORM_BLOCK;
        case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        case VK_FORMAT_BC2_SRGB_BLOCK: return VK_FORMAT_BC2_UNORM_BLOCK;
        case VK_FORMAT_BC3_SRGB_BLOCK: return VK_FORMAT_BC3_UNORM_BLOCK;
        case VK_FORMAT_BC7_SRGB_BLOCK: return VK_FORMAT_BC7_UNORM_BLOCK;
        default: return f;
        }
    };
    return lin(a) == lin(b);
}
VkFormat vertex_format(uint32_t f) {
    VkFormat v = nvn_format(f).vk;
    return v;
}

// ================================================================ suivi des allocations (diagnostic)
// RECOMP_MEM_MAP=1 : vkAllocateMemory et vkFreeMemory passent par ces deux fonctions, qui tiennent le compte des octets
// vivants par genre de mémoire (0 : dédiée au GPU, 1 : visible de l'hôte, 2 : mémoire du jeu importée). La carte de
// la mémoire engagée (mem_map_log) les écrit : on voit ainsi si un saut de mémoire vient de nos allocations Vulkan
// (cibles de rendu, textures, tampons) ou du pilote lui-même.
struct VkSuivi {
    std::mutex m;
    std::map<VkDeviceMemory, std::pair<uint64_t, int>> vivants;
    uint64_t octets[3] = {}, nombre[3] = {};
};
VkSuivi g_vk_suivi;
PFN_vkAllocateMemory vrai_vkAllocateMemory = nullptr;
PFN_vkFreeMemory vrai_vkFreeMemory = nullptr;
VKAPI_ATTR VkResult VKAPI_CALL suivi_vkAllocateMemory(VkDevice d, const VkMemoryAllocateInfo* ai,
                                                      const VkAllocationCallbacks* a, VkDeviceMemory* m) {
    const VkResult r = vrai_vkAllocateMemory(d, ai, a, m);
    if (r != VK_SUCCESS) return r;
    int genre = 0;
    for (const VkBaseInStructure* q = (const VkBaseInStructure*)ai->pNext; q; q = q->pNext)
        if (q->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT) genre = 2;
    if (!genre && ai->memoryTypeIndex < g.memprops.memoryTypeCount &&
        (g.memprops.memoryTypes[ai->memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
        genre = 1;
    std::lock_guard<std::mutex> lk(g_vk_suivi.m);
    g_vk_suivi.vivants[*m] = {ai->allocationSize, genre};
    g_vk_suivi.octets[genre] += ai->allocationSize;
    g_vk_suivi.nombre[genre]++;
    return r;
}
VKAPI_ATTR void VKAPI_CALL suivi_vkFreeMemory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks* a) {
    if (m) {
        std::lock_guard<std::mutex> lk(g_vk_suivi.m);
        auto it = g_vk_suivi.vivants.find(m);
        if (it != g_vk_suivi.vivants.end()) {
            g_vk_suivi.octets[it->second.second] -= it->second.first;
            g_vk_suivi.nombre[it->second.second]--;
            g_vk_suivi.vivants.erase(it);
        }
    }
    vrai_vkFreeMemory(d, m, a);
}

// ================================================================ initialisation
bool load_instance_fns() {
#define LOADI(n) n = (PFN_##n)vkGetInstanceProcAddr(g.inst, #n);
    VK_INSTANCE(LOADI)
#undef LOADI
    return vkCreateDevice != nullptr;
}
bool load_device_fns() {
#define LOADD(n) n = (PFN_##n)vkGetDeviceProcAddr(g.dev, #n);
    VK_DEVICE(LOADD)
#undef LOADD
    if (getenv("RECOMP_MEM_MAP") && vkAllocateMemory && vkFreeMemory) {   // suivi des allocations (diagnostic)
        vrai_vkAllocateMemory = vkAllocateMemory, vrai_vkFreeMemory = vkFreeMemory;
        vkAllocateMemory = suivi_vkAllocateMemory, vkFreeMemory = suivi_vkFreeMemory;
    }
    return vkCmdDraw != nullptr;
}

void imports_init();   // tampon de retour des calculs et journal du budget des imports (défini plus bas)
// Désentrelacement des textures sur GPU : déclarations hors de tout garde de plateforme — les définitions et
// leurs appels n'en ont pas (revue P3 : les déclarations seules sous __APPLE__ cassaient la compilation
// Windows/Linux même avec la fonctionnalité éteinte). La mécanique est portable Vulkan ; l'auto-test au
// démarrage reste le juge, partout.
bool desw_pret();
bool desw_actif();
void desw_verify_sweep();
void desw_rehash_sweep();
#ifdef __APPLE__
bool init_dummy_descriptors();
#endif
uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < g.memprops.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (g.memprops.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

bool make_buffer(uint64_t size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props, VkBuffer* b,
                 VkDeviceMemory* m) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    VKCHK(vkCreateBuffer(g.dev, &bi, nullptr, b));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(g.dev, *b, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, props);
    // Adresse GPU du tampon (désentrelacement des textures par calcul, desw.comp) : exigée à l'allocation.
    VkMemoryAllocateFlagsInfo maf{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    if (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) {
        maf.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
        ai.pNext = &maf;
    }
    // tampon de relecture (GPU → processeur) : mémoire hôte mise en cache si possible ; relire une
    // mémoire non cachée coûtait ≈ 0,3 s par image capturée (captures et instantanés)
    if (usage == VK_BUFFER_USAGE_TRANSFER_DST_BIT && (props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
        uint32_t t = mem_type(mr.memoryTypeBits, props | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (t != UINT32_MAX) ai.memoryTypeIndex = t;
    }
    VkResult ar = vkAllocateMemory(g.dev, &ai, nullptr, m);
    if (ar != VK_SUCCESS) {
        HLOG("vk", "vkAllocateMemory → %d for a %llu-byte buffer", (int)ar, (unsigned long long)size);
        vkDestroyBuffer(g.dev, *b, nullptr);
        *b = VK_NULL_HANDLE;
        *m = VK_NULL_HANDLE;
        return false;
    }
    ar = vkBindBufferMemory(g.dev, *b, *m, 0);
    if (ar != VK_SUCCESS) {
        HLOG("vk", "vkBindBufferMemory → %d for a %llu-byte buffer", (int)ar, (unsigned long long)size);
        vkFreeMemory(g.dev, *m, nullptr);
        *m = VK_NULL_HANDLE;
        vkDestroyBuffer(g.dev, *b, nullptr);
        *b = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

bool create_swapchain(HWND hwnd, VkSwapchainKHR old = VK_NULL_HANDLE) {
    VkSurfaceCapabilitiesKHR caps;
    VKCHK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g.pd, g.surf, &caps));
    g.hwnd = hwnd;
    if (caps.currentExtent.width == 0 || caps.currentExtent.height == 0) {   // fenêtre réduite : rien à créer
        g.sc_stale = true;
        return false;
    }
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g.pd, g.surf, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> fmts(n);
    vkGetPhysicalDeviceSurfaceFormatsKHR(g.pd, g.surf, &n, fmts.data());
    VkSurfaceFormatKHR sf = fmts.empty() ? VkSurfaceFormatKHR{VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR} : fmts[0];
#ifdef _WIN32
    for (auto& f : fmts)
        if (f.format == VK_FORMAT_B8G8R8A8_SRGB) sf = f;
#else
    // Linux : espace de couleur sRGB exigé. Le dernier B8G8R8A8_SRGB de la liste était pris quel que soit son espace de
    // couleur, et le premier format offert à défaut : un bureau HDR ou KDE Wayland peut offrir ce format dans un autre
    // espace (image trop claire, noirs gris, signalé par un joueur, issue GitHub n° 21 ; cause non confirmée). Ordre :
    // B8G8R8A8_SRGB en sRGB, puis R8G8B8A8_SRGB en sRGB, puis le premier format en sRGB, puis le premier.
    // RECOMP_SWAPCHAIN_ANY_COLORSPACE=1 : ancien choix. Formats offerts et choix au journal (une fois par liste).
    if (getenv("RECOMP_SWAPCHAIN_ANY_COLORSPACE")) {
        for (auto& f : fmts)
            if (f.format == VK_FORMAT_B8G8R8A8_SRGB) sf = f;
    } else {
        int rang = 9;
        for (auto& f : fmts) {
            if (f.colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) continue;
            const int r = f.format == VK_FORMAT_B8G8R8A8_SRGB ? 0 : f.format == VK_FORMAT_R8G8B8A8_SRGB ? 1 : 2;
            if (r < rang) rang = r, sf = f;
        }
    }
    {
        std::string l;
        for (auto& f : fmts) l += (l.empty() ? "" : ", ") + std::to_string((int)f.format) + "/" + std::to_string((int)f.colorSpace);
        static std::string vue;
        if (l != vue) {
            vue = l;
            HLOG("vk", "swapchain formats (format/color space): %s; chosen %d/%d", l.c_str(), (int)sf.format, (int)sf.colorSpace);
        }
    }
#endif
#ifdef _WIN32
    RECT rc;
    GetClientRect(hwnd, &rc);
#else
    struct { int right, bottom; } rc{0, 0};
    gfx_window_pixels(&rc.right, &rc.bottom);   // (Wayland : la surface prend la taille de la swapchain)
#endif
    VkExtent2D ext = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent
                                                             : VkExtent2D{(uint32_t)rc.right, (uint32_t)rc.bottom};
    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = g.surf;
    {   // RECOMP_SWAPCHAIN_IMAGES : 2 (défaut) ou 3 (triple tampon : moins d'attente de présentation)
        uint32_t want = 2;
        if (const char* e = getenv("RECOMP_SWAPCHAIN_IMAGES")) { int v = atoi(e); if (v >= 2 && v <= 4) want = (uint32_t)v; }
        if (caps.maxImageCount) want = std::min(want, caps.maxImageCount);
        ci.minImageCount = std::max(caps.minImageCount, want);
    }
    ci.imageFormat = sf.format;
    ci.imageColorSpace = sf.colorSpace;
    ci.imageExtent = ext;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    const char* capture_dir = getenv("RECOMP_SWAPCHAIN_SNAPSHOT_DIR");
    g.sc_readback = capture_dir && *capture_dir && (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) &&
                    (sf.format == VK_FORMAT_B8G8R8A8_SRGB || sf.format == VK_FORMAT_B8G8R8A8_UNORM ||
                     sf.format == VK_FORMAT_R8G8B8A8_SRGB || sf.format == VK_FORMAT_R8G8B8A8_UNORM);
    if (g.sc_readback) ci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    else if (capture_dir && *capture_dir) HLOG("vk", "swapchain capture unavailable: unsupported format or transfer source");
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    {   // La cadence vient de l'écran virtuel du jeu (nvn_gpu), pas du vsync de l'hôte. MAILBOX si dispo ;
        // sinon IMMEDIATE (RECOMP_HOST_IMMEDIATE) : MoltenVK n'expose pas MAILBOX, et FIFO attend le
        // CAMetalDrawable (~1 s de blocage dans vkQueueSubmit quand le WindowServer le retient). IMMEDIATE
        // met displaySyncEnabled=NO ; macOS composite toujours, donc pas de déchirure.
        uint32_t npm = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(g.pd, g.surf, &npm, nullptr);
        std::vector<VkPresentModeKHR> pms(npm);
        vkGetPhysicalDeviceSurfacePresentModesKHR(g.pd, g.surf, &npm, pms.data());
        bool has_mailbox = false, has_immediate = false;
        for (auto pm : pms) {
            if (pm == VK_PRESENT_MODE_MAILBOX_KHR) has_mailbox = true;
            if (pm == VK_PRESENT_MODE_IMMEDIATE_KHR) has_immediate = true;
        }
        // macOS : IMMEDIATE par défaut (MoltenVK sans MAILBOX ; FIFO bloque ~1 s sur CAMetalDrawable quand le
        // WindowServer le retient, et le WindowServer composite toujours donc pas de déchirure). RECOMP_HOST_FIFO
        // force FIFO ; sur les autres plateformes RECOMP_HOST_IMMEDIATE active IMMEDIATE (comportement inchangé).
#ifdef __APPLE__
        const bool host_immediate = true;
#else
        const bool host_immediate = getenv("RECOMP_HOST_IMMEDIATE") != nullptr;
#endif
        if (!getenv("RECOMP_HOST_FIFO")) {
            if (has_mailbox) ci.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
            else if (has_immediate && host_immediate) ci.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        }
        HLOG("vk", "present mode: %s", ci.presentMode == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox"
             : ci.presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "immediate" : "fifo");
    }
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = old;
    VKCHK(vkCreateSwapchainKHR(g.dev, &ci, nullptr, &g.sc));
    vkGetSwapchainImagesKHR(g.dev, g.sc, &n, nullptr);
    g.scimgs.resize(n);
    vkGetSwapchainImagesKHR(g.dev, g.sc, &n, g.scimgs.data());
    g.scfmt = sf.format;
    g.scext = ext;
    menu::vk::images_fenetre(g.scfmt, g.scimgs);   // menu en jeu (menu_vk.cpp) : vues des nouvelles images
    {
#ifdef _WIN32
        DEVMODEW dm{};
        dm.dmSize = sizeof dm;
        EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm);
#else
        struct { unsigned dmPelsWidth, dmPelsHeight, dmDisplayFrequency; } dm{0, 0, 0};
        gfx_window_pixels((int*)&dm.dmPelsWidth, (int*)&dm.dmPelsHeight);   // (taille de la fenêtre)
#endif
        uint32_t npm = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(g.pd, g.surf, &npm, nullptr);
        std::vector<VkPresentModeKHR> pms(npm);
        vkGetPhysicalDeviceSurfacePresentModesKHR(g.pd, g.surf, &npm, pms.data());
        std::string m;
        for (auto pm : pms) m += " " + std::to_string((int)pm);
        HLOG("vk", "display %ux%u at %u Hz; present modes:%s", (unsigned)dm.dmPelsWidth, (unsigned)dm.dmPelsHeight,
             (unsigned)dm.dmDisplayFrequency, m.c_str());
    }
    HLOG("vk", "swapchain %ux%u, %u images, format %d", ext.width, ext.height, n, (int)sf.format);
    return true;
}

bool create_layouts() {
    // jeux 0 / 1 : banques de constantes 0..30 (sommets / fragments) en tampons uniformes, lus par le cache
    // de constantes (glsl.py) ; liaison 31 : tampon de stockage de débogage (RECOMP_DBG_SSBO)
    std::vector<VkDescriptorSetLayoutBinding> b(BANK_UBOS + 1);
    for (uint32_t i = 0; i < b.size(); i++)
        b[i] = {i, i == BANK_UBOS ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, 0, nullptr};
    std::vector<VkDescriptorBindingFlags> bf(b.size(), VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT);
    VkDescriptorSetLayoutBindingFlagsCreateInfo bfi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
    bfi.bindingCount = (uint32_t)b.size();
    bfi.pBindingFlags = bf.data();
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.pNext = &bfi;
    li.bindingCount = (uint32_t)b.size();
    li.pBindings = b.data();
    for (uint32_t set = 0; set < 2; ++set) {
        if (set == 1 && BANK_STAGES[1] == BANK_STAGES[0]) {
            g.dsl_banks[1] = g.dsl_banks[0];
            break;
        }
        for (auto& binding : b) binding.stageFlags = BANK_STAGES[set];
        VKCHK(vkCreateDescriptorSetLayout(g.dev, &li, nullptr, &g.dsl_banks[set]));
    }
    // jeu 2 : tableaux de textures (0..6 : 1D, 2D, 3D, Cube, 1DArray, 2DArray, CubeArray) et
    // d'échantillonneurs (8), indexés par les identifiants des pools NVN
    std::vector<VkDescriptorSetLayoutBinding> t;
    std::vector<VkDescriptorBindingFlags> tf;
    for (uint32_t i = 0; i < SAMPLED_TEXTURE_BINDINGS; i++) {
        t.push_back({i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, TEX_MAX, VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        tf.push_back(VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT);
    }
    // liaison 9 : miroir de la 2D (liaison 1) pour les lectures avec comparaison (T2DSH, shaderc.py) —
    // même contenu, mais le type depth=1 du tableau le déclare depth2d dans le MSL de MoltenVK
    t.push_back({9, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, TEX_MAX, VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
    tf.push_back(VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT);
    // liaison 7 : table de traduction des identifiants d'échantillonneurs du jeu vers les emplacements
    // compacts (un mot par identifiant, écrite côté hôte en mémoire cohérente) ; liaison 8 : tableau compact
    t.push_back({7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
    tf.push_back((VkDescriptorBindingFlags)0);
    t.push_back({8, VK_DESCRIPTOR_TYPE_SAMPLER, SAMP_COMPACT, VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
    tf.push_back(VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT);
    // images de stockage : 10 + dimension NAK (10 1D, 12 1DArray, 13 2D, 14 2DArray, 15 3D)
    for (uint32_t i : STORAGE_IMAGE_BINDINGS) {
        t.push_back({i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, TEX_MAX, VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        tf.push_back(VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT);
    }
    VkDescriptorSetLayoutBindingFlagsCreateInfo tfi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
    tfi.bindingCount = (uint32_t)tf.size();
    tfi.pBindingFlags = tf.data();
    VkDescriptorSetLayoutCreateInfo ti{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    ti.pNext = &tfi;
    ti.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
    ti.bindingCount = (uint32_t)t.size();
    ti.pBindings = t.data();
    VKCHK(vkCreateDescriptorSetLayout(g.dev, &ti, nullptr, &g.dsl_tex));
    VkDescriptorSetLayout sets[3] = {g.dsl_banks[0], g.dsl_banks[1], g.dsl_tex};
    VkPipelineLayoutCreateInfo pi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    // Tailles des banques liées (mots) lues par les shaders pour borner leurs lectures de constantes
    // (glsl.py, bloc CBS) : vsz aux octets 0..123, fsz aux octets 128..251. Pas de durée de vie mémoire :
    // les valeurs sont recopiées dans la commande à chaque dessin.
    VkPushConstantRange pcr{VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT, 0, BANK_SIZES_BYTES};
    pi.pushConstantRangeCount = 1;
    pi.pPushConstantRanges = &pcr;
    pi.setLayoutCount = 3;
    pi.pSetLayouts = sets;
    VKCHK(vkCreatePipelineLayout(g.dev, &pi, nullptr, &g.layout));
    // pools de descripteurs des banques : par emplacement de soumission (new_bank_pool), jeu de textures : unique
    VkDescriptorPoolSize tps[4] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, SAMPLED_TOTAL_BINDINGS * TEX_MAX},
                                   {VK_DESCRIPTOR_TYPE_SAMPLER, SAMP_COMPACT},
                                   {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, STORAGE_TEXTURE_BINDINGS * TEX_MAX},
                                   {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
    VkDescriptorPoolCreateInfo tci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    tci.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
    tci.maxSets = 1;
    tci.poolSizeCount = 4;
    tci.pPoolSizes = tps;
    VKCHK(vkCreateDescriptorPool(g.dev, &tci, nullptr, &g.tpool));
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = g.tpool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &g.dsl_tex;
    VKCHK(vkAllocateDescriptorSets(g.dev, &ai, &g.texset));
    // Table de traduction en mémoire GPU : mise à zéro avec les descripteurs factices avant le premier dessin,
    // puis écrite uniquement par vkCmdUpdateBuffer dans le flux de commandes (voir bind_samp_id).
    if (!make_buffer(SAMP_MAX * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &g.smtbuf, &g.smtmem)) {
        HLOG("vk", "sampler translation table unavailable");
        if (g.smtbuf != VK_NULL_HANDLE) vkDestroyBuffer(g.dev, g.smtbuf, nullptr);
        if (g.smtmem != VK_NULL_HANDLE) vkFreeMemory(g.dev, g.smtmem, nullptr);
        g.smtbuf = VK_NULL_HANDLE;
        g.smtmem = VK_NULL_HANDLE;
        return false;
    }
    VkDescriptorBufferInfo smti{g.smtbuf, 0, SAMP_MAX * 4};
    VkWriteDescriptorSet smtw{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    smtw.dstSet = g.texset;
    smtw.dstBinding = 7;
    smtw.descriptorCount = 1;
    smtw.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    smtw.pBufferInfo = &smti;
    vkUpdateDescriptorSets(g.dev, 1, &smtw, 0, nullptr);
    return true;
}

// ---- choix de la carte graphique
// recomp.ini, gpu (le launcher y écrit le nom complet de la carte choisie dans sa page Graphismes ; RECOMP_GPU pour les
// essais) : la première carte dont le nom contient ce texte, sans tenir compte des majuscules. Sinon (auto, ou aucune
// carte de ce nom, carte changée depuis par exemple) : la carte dédiée qui a le plus de mémoire vidéo, à défaut la
// carte qui en a le plus ; à égalité, la première. Le launcher fait le même choix sur la même énumération Vulkan, pour
// afficher la carte de « Automatique » et savoir si le DLSS est possible (lanceur.cpp, carte_du_jeu) : les garder pareils.
struct CarteVue {
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties pr{};
    uint64_t memoire = 0;   // plus grand tas local de la carte (sa mémoire vidéo)
};
std::string minuscules(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}
uint64_t memoire_locale(const VkPhysicalDeviceMemoryProperties& mp) {
    uint64_t m = 0;
    for (uint32_t i = 0; i < mp.memoryHeapCount; i++)
        if (mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) m = std::max<uint64_t>(m, mp.memoryHeaps[i].size);
    return m;
}
// Carte que le jeu peut prendre de lui-même : Vulkan 1.3 au moins, et pas la couche « Vulkan sur Direct3D 12 » de
// Microsoft (Dozen, apportée par le pack de compatibilité OpenCL, OpenGL et Vulkan de Windows). Cette couche double
// chaque carte sous le nom « Microsoft Direct3D12 (…) », en Vulkan 1.2 et sans bibliothèques de pipelines. Issue GitHub
// n° 18 : sur une RX 9070 XT, la 1.0.3 (dernière carte dédiée de la liste) l'a prise à la place du pilote d'AMD, et la
// précompilation plantait. RECOMP_GPU_SET_ASIDE=<partie du nom> (essais) : écarte aussi ces cartes-là.
bool carte_utilisable(const VkPhysicalDeviceProperties& pr) {
    if (pr.apiVersion < VK_API_VERSION_1_3 || !strncmp(pr.deviceName, "Microsoft Direct3D12", 20)) return false;
#ifndef _WIN32
    // Linux : rendu logiciel de Mesa (llvmpipe, type CPU), présent sur la plupart des systèmes. Il annonce la RAM
    // comme mémoire de la carte, et le choix automatique le préférait à la carte intégrée d'un PC sans carte dédiée :
    // pas d'image. Écarté du choix automatique (le réglage gpu peut encore le nommer).
    if (pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) return false;
#endif
    static const char* ecart = getenv("RECOMP_GPU_SET_ASIDE");
    return !(ecart && *ecart && minuscules(pr.deviceName).find(minuscules(ecart)) != std::string::npos);
}

// Indice de la carte choisie (-1 : aucune carte) ; *nommee : désignée par le réglage gpu. Réglage gpu : une carte
// utilisable de ce nom d'abord (le nom de la carte est aussi dans celui de sa doublure Direct3D 12), sinon la première
// de ce nom. Automatique : une carte utilisable avant tout, puis une carte dédiée, puis celle qui a le plus de
// mémoire ; à égalité, la première de la liste.
int choisir_carte(const std::vector<CarteVue>& cartes, bool* nommee) {
    *nommee = false;
    const std::string voulu = minuscules(settings().gpu);
    if (voulu != "auto" && !voulu.empty()) {
        int trouvee = -1;
        for (size_t i = 0; i < cartes.size(); i++)
            if (minuscules(cartes[i].pr.deviceName).find(voulu) != std::string::npos) {
                if (carte_utilisable(cartes[i].pr)) {
                    *nommee = true;
                    return (int)i;
                }
                if (trouvee < 0) trouvee = (int)i;
            }
        if (trouvee >= 0) {
            *nommee = true;
            return trouvee;
        }
    }
    int choix = -1;
    for (size_t i = 0; i < cartes.size(); i++) {
        if (choix < 0) {
            choix = (int)i;
            continue;
        }
        const bool u = carte_utilisable(cartes[i].pr), uc = carte_utilisable(cartes[choix].pr);
        const bool d = cartes[i].pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU,
                   dc = cartes[choix].pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
        if (u != uc ? u : d != dc ? d : cartes[i].memoire > cartes[choix].memoire) choix = (int)i;
    }
    return choix;
}

#ifdef __APPLE__
// P1-T3 design v3 A.4: the headless/precompile path opens only the mode's resolved library. An explicit
// arm whose pin is missing or unloadable is a hard failure (nullptr) — never the fallback search.
HMODULE load_darwin_vulkan_for_precompile() {
    const char* sel = nullptr;
    const int arm = gfx_vulkan_driver_arm(&sel);
    if (arm < 0) return nullptr;   // unknown mode: no silent fallback
    if (arm) {
        if (!sel || !*sel) return nullptr;
        return dlopen(sel, RTLD_NOW | RTLD_LOCAL);
    }
    for (const char* path : {"vulkan.framework/vulkan", "libvulkan.1.dylib",
                             "MoltenVK.framework/MoltenVK", "libMoltenVK.dylib"}) {
        if (void* lib = dlopen(path, RTLD_NOW | RTLD_LOCAL)) return lib;
    }
    return nullptr;
}

// P1-T3 design v3 C: fail-closed driver identity. The expected driverIDs are Khronos-assigned pins
// recorded in the design — never learned from the launch being verified. Every query emits one vkcap
// driver_identity record (run-log attestation); in explicit arms any mismatch or unqueryable identity
// aborts the boot. driverID cannot separate direct-vs-loader for one driver — that separation is the
// dispatch-owner readback (present.cpp) plus harness-side manifest/dylib pins.
uint32_t g_driver_id_reported = 0;

bool driver_identity_gate(VkPhysicalDevice pd, PFN_vkGetPhysicalDeviceProperties2 props2,
                          PFN_vkGetInstanceProcAddr gipa, const char* context, uint32_t device_count = 1) {
    VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drv};
    const bool queried = props2 != nullptr;
    if (queried) {
        props2(pd, &p2);
        g_driver_id_reported = (uint32_t)drv.driverID;
    }
    const int arm = gfx_vulkan_driver_arm(nullptr);
    auto esc = [](const char* s) {
        std::string out;
        if (!s) return out;
        for (unsigned char c : std::string(s)) {
            if (c == '"' || c == '\\') out += '\\';
            out += c < 0x20 ? ' ' : char(c);
        }
        return out;
    };
    Dl_info info{};
    const char* owner = (gipa && dladdr((void*)gipa, &info)) ? info.dli_fname : nullptr;
    const char* icd = getenv("VK_DRIVER_FILES");
    HLOG("vkcap", "{\"kind\":\"driver_identity\",\"context\":\"%s\",\"arm\":\"%s\",\"driverID\":%u,"
                  "\"driverName\":\"%s\",\"driverInfo\":\"%s\",\"dispatchOwner\":\"%s\",\"vkDriverFiles\":\"%s\","
                  "\"deviceCount\":%u}",
         context, gfx_vulkan_driver_arm_name(arm), queried ? (unsigned)drv.driverID : 0,
         esc(queried ? drv.driverName : "").c_str(), esc(queried ? drv.driverInfo : "").c_str(),
         esc(owner).c_str(), esc(icd ? icd : "").c_str(), device_count);
    if (arm == 0) return true;    // auto: attested, never gated
    if (arm < 0) {
        HLOG("vk", "DRIVER IDENTITY FAILURE (%s): unknown RECOMP_VULKAN_DRIVER mode — aborting (fail-closed)", context);
        return false;
    }
    const VkDriverId want = arm == 3 ? VK_DRIVER_ID_MESA_KOSMICKRISP : VK_DRIVER_ID_MOLTENVK;
    if (!queried || drv.driverID != want) {
        HLOG("vk", "DRIVER IDENTITY FAILURE (%s): arm %s expects driverID %u, got %s%u — aborting (fail-closed)",
             context, gfx_vulkan_driver_arm_name(arm), (unsigned)want, queried ? "" : "unqueryable, ",
             queried ? (unsigned)drv.driverID : 0);
        return false;
    }
    // design v3 C.5c: single-ICD discovery witness — an explicit arm enumerates exactly one device
    // from exactly one ICD; two visible devices means both ICDs leaked into the manifest set.
    if (device_count != 1) {
        HLOG("vk", "DRIVER IDENTITY FAILURE (%s): arm %s expects exactly 1 device (single-ICD discovery), "
                   "enumerated %u — aborting (fail-closed)", context, gfx_vulkan_driver_arm_name(arm), device_count);
        return false;
    }
    return true;
}
#endif

PFN_vkGetInstanceProcAddr resolve_vulkan_loader(bool live_window_path) {
#ifdef __APPLE__
    if (live_window_path) {
        // Use the same dispatch library SDL will use for the Metal surface.
        return reinterpret_cast<PFN_vkGetInstanceProcAddr>(gfx_vk_get_proc());
    }
    static const HMODULE lib = load_darwin_vulkan_for_precompile();
#else
    (void)live_window_path;
    static const HMODULE lib = LoadLibraryW(L"vulkan-1.dll");  // Keep dispatch functions valid for process lifetime.
#endif
    return lib ? (PFN_vkGetInstanceProcAddr)(void*)GetProcAddress(lib, "vkGetInstanceProcAddr") : nullptr;
}

#ifdef __APPLE__
VkInstanceCreateFlags portability_flags(PFN_vkEnumerateInstanceExtensionProperties enumerate,
                                        std::vector<const char*>& enabled) {
    const char* name = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
    if (!enumerate) return 0;
    uint32_t count = 0;
    if (enumerate(nullptr, &count, nullptr) != VK_SUCCESS || !count) return 0;
    std::vector<VkExtensionProperties> available(count);
    const VkResult result = enumerate(nullptr, &count, available.data());
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) return 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (strcmp(available[i].extensionName, name) != 0) continue;
        if (std::none_of(enabled.begin(), enabled.end(), [name](const char* ext) { return strcmp(ext, name) == 0; }))
            enabled.push_back(name);
        return VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
    return 0;  // Direct MoltenVK does not require the loader's enumeration opt-in.
}
#endif

}  // namespace

// Carte que init prendra, connue avant lui par une énumération à part : instance Vulkan temporaire et pointeurs de
// fonction locaux (rien de partagé avec init, qui peut tourner sur un autre fil). Pour le DLSS (dlss.cpp, carte_dlss) :
// son mode de super résolution règle l'échelle du rendu dès la lecture des variables du moteur, avant init.
bool carte_prevue(std::string* nom, uint32_t* fabricant) {
#if !defined(_WIN32) && !defined(__APPLE__)
    // Linux : attendre que le fil principal ait fini d'initialiser la vidéo de SDL et d'y charger Vulkan
    // (gfx_screen_size ne revient qu'après). Sans cela, cette énumération (demandée dès la lecture des réglages du
    // moteur quand le DLSS est choisi) tombait pendant SDL_Vulkan_LoadLibrary, et libvulkan.so.1 appelait un pointeur
    // de fonction nul : plantage au démarrage avec le DLSS, une fois sur deux (2026-11-19 et 21, Linux Mint, pilote
    // NVIDIA 595, X11).
    {
        int largeur = 0, hauteur = 0;
        gfx_screen_size(&largeur, &hauteur);
    }
#endif
    const auto gipa = resolve_vulkan_loader(true);
    const auto creer = gipa ? (PFN_vkCreateInstance)gipa(nullptr, "vkCreateInstance") : nullptr;
    if (!creer) return false;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "recomp_main";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
#ifdef __APPLE__
    std::vector<const char*> iext;
    const auto enumerate = (PFN_vkEnumerateInstanceExtensionProperties)gipa(nullptr, "vkEnumerateInstanceExtensionProperties");
    ici.flags = portability_flags(enumerate, iext);
    ici.enabledExtensionCount = (uint32_t)iext.size();
    ici.ppEnabledExtensionNames = iext.data();
#endif
    VkInstance inst = VK_NULL_HANDLE;
    if (creer(&ici, nullptr, &inst) != VK_SUCCESS) return false;
    const auto detruire = (PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance");
    const auto enumerer = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
    const auto proprietes = (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
    const auto memoire = (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(inst, "vkGetPhysicalDeviceMemoryProperties");
    bool ok = false;
    if (enumerer && proprietes && memoire) {
        uint32_t n = 0;
        enumerer(inst, &n, nullptr);
        std::vector<VkPhysicalDevice> pds(n);
        if (n) enumerer(inst, &n, pds.data());
        std::vector<CarteVue> cartes(n);
        for (uint32_t i = 0; i < n; i++) {
            cartes[i].pd = pds[i];
            proprietes(pds[i], &cartes[i].pr);
            VkPhysicalDeviceMemoryProperties mp;
            memoire(pds[i], &mp);
            cartes[i].memoire = memoire_locale(mp);
        }
        bool nommee = false;
        const int c = choisir_carte(cartes, &nommee);
        if (c >= 0) {
            *nom = cartes[c].pr.deviceName;
            *fabricant = cartes[c].pr.vendorID;
            ok = true;
#ifdef __APPLE__
            // P1-T3 design v3 C.4: the temporary preview instance is identity-checked like any other.
            const auto props2 = (PFN_vkGetPhysicalDeviceProperties2)gipa(inst, "vkGetPhysicalDeviceProperties2");
            if (!driver_identity_gate(cartes[c].pd, props2, gipa, "carte_prevue", n)) ok = false;
#endif
        }
    }
    if (detruire) detruire(inst, nullptr);
    return ok;
}

// RECOMP_VB_VRAM : sommets et index en mémoire vidéo (définis avec le dessin)
bool vbv_actif();
void vbw_copier();
void vbw_oublie(uint64_t base, uint64_t size);
extern thread_local bool t_vbw_muet;

// Ordinal structurel de la soumission en cours de traduction pour les injections fenêtrées
// (RECOMP_MUTATE_WINDOW, T13) — lien EXTERNE, publié par nvn_execute via vk_render.h : ces deux
// définitions vivent hors du namespace anonyme ci-dessous, sinon le symbole reste invisible
// à l'édition de liens (premier échec de link.py).
std::atomic<uint64_t> g_submit_frame{0};
void note_submit_frame(uint64_t f) { g_submit_frame.store(f, std::memory_order_relaxed); }
// Ordinal de frame propre au fil de traduction : le compteur global g_submit_frame est publié par
// le fil execute au début de chaque nvn_execute, mais les événements hookés (tex_write, end_render)
// peuvent être émis depuis d'autres fils ou en dehors de toute traduction — la fenêtre de mutation
// doit viser la frame dont le contenu est traduit, pas l'instant mural de l'émission. Le fil de
// traduction épingle l'ordinal courant à l'entrée de translate()/end_render de frame ; les autres
// fils voient 0 et retombent sur le global (comportement historique).
thread_local long t_submit_frame_tls = 0;
std::atomic<uint64_t> g_tls_hits{0}, g_tls_misses{0};
void pin_submit_frame_tls(long f) { t_submit_frame_tls = f; }
// P1-T3 design v2 §4 / v3 E — extern linkage like g_submit_frame (used across anonymous-namespace
// boundaries): effective post-policy fillModeNonSolid state, set right after device creation.
VkBool32 g_fill_mode_nonSolid = VK_TRUE;
std::atomic<uint64_t> g_poly_clamps{0};
namespace {

#ifdef __APPLE__
// One JSON record per log line keeps the manifest machine-readable even on failure.
struct DarwinVkPreflight {
    struct Feature {
        const char* name;
        const VkBool32* wanted;
        const VkBool32* found;
    };
    std::vector<Feature> features;
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceDepthClipControlFeaturesEXT dcc{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT};
    VkPhysicalDeviceRobustness2FeaturesEXT rb2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gplf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR fsr_cm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
    VkPhysicalDeviceShaderFloat8FeaturesEXT fsr_f8{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
    VkPhysicalDeviceFaultFeaturesEXT fault{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    VkPhysicalDeviceShaderQuadControlFeaturesKHR qcf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_QUAD_CONTROL_FEATURES_KHR};
    VkPhysicalDeviceShaderMaximalReconvergenceFeaturesKHR mrf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MAXIMAL_RECONVERGENCE_FEATURES_KHR};
    unsigned errors = 0, degradations = 0;

    void check(const char* kind, const char* name, uint64_t need, uint64_t have, bool ok, bool required = true) {
        const char* status = "REQUIRED_PASS";
        if (!ok) {
            if (required) { ++errors; status = "FAIL"; }
            else { ++degradations; status = "DEGRADED"; }
        }
        HLOG("vkcap", "{\"kind\":\"%s\",\"name\":\"%s\",\"need\":%llu,\"have\":%llu,\"status\":\"%s\"}",
             kind, name, (unsigned long long)need, (unsigned long long)have, status);
    }

    template<class Node>
    void prepend_if_requested(const VkPhysicalDeviceFeatures2& requested, Node& query) {
        for (auto p = static_cast<const VkBaseInStructure*>(requested.pNext); p; p = p->pNext) {
            if (p->sType == query.sType) {
                query.pNext = f2.pNext;
                f2.pNext = &query;
                return;
            }
        }
    }

    template<class... Nodes>
    void query_features(const VkPhysicalDeviceFeatures2& requested, Nodes&... nodes) {
        (prepend_if_requested(requested, nodes), ...);
        vkGetPhysicalDeviceFeatures2(g.pd, &f2);
        for (const Feature& f : features)
            check("feature", f.name, *f.wanted, *f.found, !*f.wanted || *f.found);
    }

    void limit(const char* name, uint32_t need, uint32_t have) {
        check("limit", name, need, have, have >= need);
    }

    void layout_limits(const VkPhysicalDeviceVulkan12Properties& p) {
        const auto& l = g.props.limits;
        const uint32_t sampled = SAMPLED_TOTAL_BINDINGS * TEX_MAX;
        const uint32_t storage = STORAGE_TEXTURE_BINDINGS * TEX_MAX;
        // The per-pipeline count includes both layouts. A stage only pays for layouts visible to it.
        const uint32_t banks_per_stage = (BANK_STAGES[0] & BANK_STAGES[1]) ? 2 : 1;
        const uint32_t bank_total = banks_per_stage * (BANK_UBOS + 1);
        limit("boundDescriptorSets", 3, l.maxBoundDescriptorSets);
        limit("pushConstantsSize", BANK_SIZES_BYTES, l.maxPushConstantsSize);
        limit("bankUniformBuffersPerStage", banks_per_stage * BANK_UBOS, l.maxPerStageDescriptorUniformBuffers);
        limit("bankUniformBuffersPerPipeline", 2 * BANK_UBOS, l.maxDescriptorSetUniformBuffers);
        limit("bankStorageBuffersPerStage", banks_per_stage, l.maxPerStageDescriptorStorageBuffers);
        limit("storageBuffersPerPipeline", 3, l.maxDescriptorSetStorageBuffers);   // banques (2) + table smt (1)
        limit("bankResourcesPerStage", bank_total, l.maxPerStageResources);
        // Apple argument-buffer limit, in addition to the Vulkan update-after-bind report. The sampler
        // array is compact: guest ids (12 bits) translate through the smt table (one storage buffer).
        constexpr uint32_t metal_sampler_limit = 996;
        limit("samplersPerStage", SAMP_COMPACT, std::min(metal_sampler_limit,
              std::max(l.maxPerStageDescriptorSamplers, p.maxPerStageDescriptorUpdateAfterBindSamplers)));
        limit("samplersPerPipeline", SAMP_COMPACT,
              std::max(l.maxDescriptorSetSamplers, p.maxDescriptorSetUpdateAfterBindSamplers));
        limit("sampledImagesPerStage", sampled,
              std::max(l.maxPerStageDescriptorSampledImages, p.maxPerStageDescriptorUpdateAfterBindSampledImages));
        limit("sampledImagesPerPipeline", sampled,
              std::max(l.maxDescriptorSetSampledImages, p.maxDescriptorSetUpdateAfterBindSampledImages));
        limit("storageImagesPerStage", storage,
              std::max(l.maxPerStageDescriptorStorageImages, p.maxPerStageDescriptorUpdateAfterBindStorageImages));
        limit("storageImagesPerPipeline", storage,
              std::max(l.maxDescriptorSetStorageImages, p.maxDescriptorSetUpdateAfterBindStorageImages));
        limit("storageBuffersPerStage", banks_per_stage + 1, l.maxPerStageDescriptorStorageBuffers);
        limit("resourcesPerStage", bank_total + sampled + storage + SAMP_COMPACT + 1,
              std::max(l.maxPerStageResources, p.maxPerStageUpdateAfterBindResources));
        limit("updateAfterBindDescriptorsInAllPools", sampled + storage + SAMP_COMPACT + 1,   // +1 : table smt (liaison 7)
              p.maxUpdateAfterBindDescriptorsInAllPools);
    }

    void format(const char* name, VkFormat fmt, VkFormatFeatureFlags required) {
        VkFormatProperties props{};
        vkGetPhysicalDeviceFormatProperties(g.pd, fmt, &props);
        const auto have = props.optimalTilingFeatures;
        check("format", name, required, have, (have & required) == required);
    }

    bool finish(const std::vector<VkExtensionProperties>& available,
                const std::vector<const char*>& enabled, bool windowed) {
        // Driver strings must not break the JSON record.
        std::string name;
        for (unsigned char c : std::string(g.props.deviceName)) {
            if (c == '\"' || c == '\\') name += '\\';
            name += c < 0x20 ? ' ' : char(c);
        }
        HLOG("vkcap", "{\"kind\":\"device\",\"name\":\"%s\",\"apiVersion\":%u,\"driverVersion\":%u,\"windowed\":%s}",
             name.c_str(), g.props.apiVersion, g.props.driverVersion, windowed ? "true" : "false");
        check("api", "deviceVulkan13", VK_API_VERSION_1_3, g.props.apiVersion, g.props.apiVersion >= VK_API_VERSION_1_3);
        for (const auto& e : available) {
            const bool on = std::any_of(enabled.begin(), enabled.end(), [&](const char* s) { return !strcmp(s, e.extensionName); });
            HLOG("vkcap", "{\"kind\":\"extension\",\"name\":\"%s\",\"version\":%u,\"enabled\":%s}",
                 e.extensionName, e.specVersion, on ? "true" : "false");
        }
        for (const char* ext : enabled) {
            const bool advertised = std::any_of(available.begin(), available.end(),
                                                 [ext](const auto& e) { return !strcmp(ext, e.extensionName); });
            if (!advertised) check("extension", ext, 1, 0, false);
        }
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT host{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
        VkPhysicalDeviceVulkan12Properties p12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES, &host};
        VkPhysicalDeviceVulkan13Properties p13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES, &p12};
        VkPhysicalDeviceVulkan11Properties p11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES, &p13};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &p11};
        vkGetPhysicalDeviceProperties2(g.pd, &p2);
        layout_limits(p12);
        HLOG("vkcap", "{\"kind\":\"property\",\"name\":\"minImportedHostPointerAlignment\",\"have\":%llu}",
             (unsigned long long)host.minImportedHostPointerAlignment);
        check("property", "computeSubgroupSize32", 32, p11.subgroupSize, p11.subgroupSize == 32 || g.sg32);
        constexpr auto sampled = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        constexpr auto depth = sampled | VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
                               VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        format("BC1_RGBA_UNORM_BLOCK", VK_FORMAT_BC1_RGBA_UNORM_BLOCK, sampled);
        format("BC3_UNORM_BLOCK", VK_FORMAT_BC3_UNORM_BLOCK, sampled);
        format("BC4_UNORM_BLOCK", VK_FORMAT_BC4_UNORM_BLOCK, sampled);
        format("BC7_UNORM_BLOCK", VK_FORMAT_BC7_UNORM_BLOCK, sampled);
        format("D16_UNORM", VK_FORMAT_D16_UNORM, depth);
        format("D32_SFLOAT", VK_FORMAT_D32_SFLOAT, depth);
        format("D32_SFLOAT_S8_UINT", VK_FORMAT_D32_SFLOAT_S8_UINT, depth);
        format("R32_UINT", VK_FORMAT_R32_UINT, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT);
        check("optional", "graphicsPipelineLibrary", 1, g.gpl, g.gpl, false);
        check("optional", "shaderQuadControl", 1, g.quad_control, g.quad_control, false);
        HLOG("vkcap", "{\"kind\":\"result\",\"stage\":\"device-preflight\",\"status\":\"%s\",\"failures\":%u,\"degradations\":%u}",
             errors ? "FAIL" : degradations ? "DEGRADED" : "REQUIRED_PASS", errors, degradations);
        return !errors;
    }
};
#endif

// Sondé à la création du périphérique : accès 8 bits aux tampons de stockage (desw.comp).
VkBool32 g_desw_8bit = VK_FALSE;

bool init(HWND hwnd) {
    vkGetInstanceProcAddr = resolve_vulkan_loader(hwnd != nullptr);
    if (!vkGetInstanceProcAddr) {
        HLOG("vk", "Vulkan loader unavailable (%s)", hwnd ? "windowed" : "precompile");
        return false;
    }
#define LOADG(n) n = (PFN_##n)vkGetInstanceProcAddr(nullptr, #n);
    VK_GLOBAL(LOADG)
#undef LOADG
    if (!vkCreateInstance) return false;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "recomp_main";
    app.apiVersion = VK_API_VERSION_1_3;
#ifdef _WIN32
    std::vector<const char*> iext = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
#else
    std::vector<const char*> iext;   // extensions de surface de la fenêtre SDL (X11 ou Wayland)
    if (hwnd && !gfx_vk_extensions(iext)) {
        HLOG("vk", "no Vulkan surface extensions from SDL");
        return false;
    }
#endif
    // DLSS (dlss.cpp) : pas pour la précompilation des pipelines (sans fenêtre)
    const bool avec_dlss = hwnd && dlss::modele_demande();
    if (avec_dlss) {   // extensions d'instance demandées par NGX, s'il y en a
        uint32_t ni = 0;
        vkEnumerateInstanceExtensionProperties(nullptr, &ni, nullptr);
        std::vector<VkExtensionProperties> dispo(ni);
        vkEnumerateInstanceExtensionProperties(nullptr, &ni, dispo.data());
        dlss::extensions_instance(iext, dispo);
    }
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
#ifdef __APPLE__
    ici.flags = portability_flags(vkEnumerateInstanceExtensionProperties, iext);
#endif
    ici.enabledExtensionCount = (uint32_t)iext.size();
    ici.ppEnabledExtensionNames = iext.data();
    VKCHK(vkCreateInstance(&ici, nullptr, &g.inst));
    if (!load_instance_fns()) return false;
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(g.inst, &n, nullptr);
    std::vector<VkPhysicalDevice> pds(n);
    vkEnumeratePhysicalDevices(g.inst, &n, pds.data());
    // carte : réglage gpu (page Graphismes du launcher, RECOMP_GPU), sinon la carte dédiée qui a le plus de mémoire
    // (choisir_carte)
    std::vector<CarteVue> cartes(n);
    for (uint32_t i = 0; i < n; i++) {
        cartes[i].pd = pds[i];
        vkGetPhysicalDeviceProperties(pds[i], &cartes[i].pr);
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(pds[i], &mp);
        cartes[i].memoire = memoire_locale(mp);
        const VkPhysicalDeviceType t = cartes[i].pr.deviceType;
        if (n > 1)
            HLOG("vk", "GPU available: %s (%s, %.1f GB)%s", cartes[i].pr.deviceName,
                 t == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? "discrete"
                 : t == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? "integrated" : "other",
                 cartes[i].memoire / 1073741824.0,
                 carte_utilisable(cartes[i].pr) ? "" : ", set aside (Vulkan below 1.3, or the Direct3D 12 layer)");
    }
    bool nommee = false;
    const int choix = choisir_carte(cartes, &nommee);
    if (choix < 0) return false;
    g.pd = cartes[choix].pd, g.props = cartes[choix].pr;
    if (settings().gpu != "auto" && !nommee)
        HLOG("vk", "gpu = %s: no graphics card with that name, automatic choice", settings().gpu.c_str());
    vkGetPhysicalDeviceMemoryProperties(g.pd, &g.memprops);
    HLOG("vk", "GPU: %s (Vulkan %u.%u, %s)", g.props.deviceName, VK_API_VERSION_MAJOR(g.props.apiVersion),
         VK_API_VERSION_MINOR(g.props.apiVersion), nommee ? "chosen in the settings" : "automatic choice");
#ifdef __APPLE__
    // P1-T3 design v3 C.4: identity gate on the main instance (windowed and headless alike).
    if (!driver_identity_gate(g.pd, vkGetPhysicalDeviceProperties2, vkGetInstanceProcAddr, "init", n)) return false;
#endif
    if (hwnd) {   // sans fenêtre : précompilation des pipelines (recomp_main --precompile)
#ifdef _WIN32
        VkWin32SurfaceCreateInfoKHR si{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
        si.hinstance = GetModuleHandleW(nullptr);
        si.hwnd = hwnd;
        VKCHK(vkCreateWin32SurfaceKHR(g.inst, &si, nullptr, &g.surf));
#else
        uint64_t surf = 0;
        if (!gfx_vk_surface((void*)g.inst, (void*)vkGetInstanceProcAddr, &surf)) {
            HLOG("vk", "SDL_Vulkan_CreateSurface failed");
            return false;
        }
        g.surf = (VkSurfaceKHR)surf;
#ifdef __APPLE__
        HLOG("vk", "SDL Vulkan surface created");
#endif
#endif
    }
    vkGetPhysicalDeviceQueueFamilyProperties(g.pd, &n, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(n);
    vkGetPhysicalDeviceQueueFamilyProperties(g.pd, &n, qfs.data());
    g.qf = UINT32_MAX;
    for (uint32_t i = 0; i < n; i++) {
        VkBool32 pres = hwnd ? VK_FALSE : VK_TRUE;
        if (hwnd) vkGetPhysicalDeviceSurfaceSupportKHR(g.pd, i, g.surf, &pres);
        if ((qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && pres) {
            g.qf = i;
            break;
        }
    }
    if (g.qf == UINT32_MAX) return false;
    // extensions
    vkEnumerateDeviceExtensionProperties(g.pd, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> exts(n);
    vkEnumerateDeviceExtensionProperties(g.pd, nullptr, &n, exts.data());
    auto has = [&](const char* e) {
        for (auto& x : exts)
            if (!strcmp(x.extensionName, e)) return true;
        return false;
    };
#ifdef __APPLE__
    std::vector<const char*> dext;
    if (hwnd) dext.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    // The extension name isn't in the non-beta Vulkan header.
    if (has("VK_KHR_portability_subset")) dext.push_back("VK_KHR_portability_subset");
#else
    std::vector<const char*> dext = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
#endif
#ifndef __APPLE__
    if (!has(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME)) {
        HLOG("vk", "VK_EXT_external_memory_host missing: Vulkan rendering disabled");
        return false;
    }
#endif
    dext.push_back(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    bool robust2 = has(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);
    if (robust2) dext.push_back(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);
    g.depth_clip_control = has(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME);
    if (g.depth_clip_control) dext.push_back(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME);
    g.mem_budget = has(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);   // budget par tas (journal de RECOMP_POOL_AUDIT)
    if (g.mem_budget) dext.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    // bibliothèques de pipelines à liaison rapide : chaque shader compilé seul, à l'avance (voir Vk::gpl)
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gplf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT gplp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT};
    if (has(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) && has(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 qf2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        qf2.pNext = &gplf;
        vkGetPhysicalDeviceFeatures2(g.pd, &qf2);
        VkPhysicalDeviceProperties2 qp2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        qp2.pNext = &gplp;
        vkGetPhysicalDeviceProperties2(g.pd, &qp2);
    }
    g.gpl = gplf.graphicsPipelineLibrary && gplp.graphicsPipelineLibraryFastLinking && !getenv("RECOMP_NO_GPL");
    if (g.gpl) {
        dext.push_back(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
        dext.push_back(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
    }
    HLOG("vk", "pipelines: %s", g.gpl ? "precompiled shader libraries, fast linking (VK_EXT_graphics_pipeline_library)"
                                       : "full pipelines, compiled at the first draw (no fast-linking libraries)");
    // fonctionnalités
#ifdef __APPLE__
    DarwinVkPreflight cap;
    // Couple each requested feature to its queried counterpart; no second feature allowlist.
#define REQUEST_FEATURE(group, field, value)                                         \
    do {                                                                            \
        (group).field = (value);                                                     \
        cap.features.push_back({#field, &(group).field, &cap.group.field});             \
    } while (0)
#else
#define REQUEST_FEATURE(group, field, value) ((group).field = (value))
#endif
    VkPhysicalDeviceDepthClipControlFeaturesEXT dcc{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT};
    REQUEST_FEATURE(dcc, depthClipControl, g.depth_clip_control);
    VkPhysicalDeviceRobustness2FeaturesEXT rb2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
#ifdef __APPLE__
    // Darwin requires real fallback resources; no descriptor is deliberately null.
    REQUEST_FEATURE(rb2, nullDescriptor, VK_FALSE);
#else
    REQUEST_FEATURE(rb2, nullDescriptor, VK_TRUE);
#endif
#ifdef __APPLE__
    // MoltenVK exposes VK_EXT_robustness2 but not robustBufferAccess2 : les lectures de constantes hors plage sont bornées par
    // le shader même (glsl.py, sélecteur sur la taille poussée de la banque), jamais au-delà du
    // descripteur — plus besoin de robustBufferAccess2. robustImageAccess2 est offert, en revanche, et
    // correspond au comportement naturel des textures Metal : activé.
    REQUEST_FEATURE(rb2, robustBufferAccess2, VK_FALSE);
    REQUEST_FEATURE(rb2, robustImageAccess2, VK_TRUE);
#else
    // Lectures hors plage bornées à la plage du descripteur et renvoyant 0, comme LDC sur une banque
    // constante du matériel. Sans cela (robustesse v1), une lecture au-delà d'un petit tampon uniforme
    // renvoyait le contenu suivant du pool importé : borne de boucle aberrante (cinématique, boucle à
    // 0x4a00 du matériau principal), GPU bloqué 2 s, réinitialisation (TDR) et périphérique perdu.
    REQUEST_FEATURE(rb2, robustBufferAccess2, VK_TRUE);
    REQUEST_FEATURE(rb2, robustImageAccess2, VK_TRUE);
#endif
    rb2.pNext = g.depth_clip_control ? &dcc : nullptr;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    REQUEST_FEATURE(f13, dynamicRendering, VK_TRUE);
    REQUEST_FEATURE(f13, synchronization2, VK_TRUE);
    REQUEST_FEATURE(f13, shaderDemoteToHelperInvocation, VK_TRUE);   // capacité émise par glslang
    REQUEST_FEATURE(f13, maintenance4, VK_TRUE);
    {
        VkPhysicalDeviceVulkan13Properties p13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
        VkPhysicalDeviceVulkan11Properties p11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES};
        p11.pNext = &p13;
        VkPhysicalDeviceProperties2 qp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        qp.pNext = &p11;
        vkGetPhysicalDeviceProperties2(g.pd, &qp);
        g.sg32 = p11.subgroupSize != 32 && p13.minSubgroupSize <= 32 && p13.maxSubgroupSize >= 32 &&
                 (p13.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) && !getenv("RECOMP_NO_SG32");
        if (g.sg32) {
            REQUEST_FEATURE(f13, subgroupSizeControl, VK_TRUE);
            HLOG("vk", "compute shaders: subgroups of 32 lanes required, like the console's warps (this GPU's default: %u)",
                 p11.subgroupSize);
        } else if (p11.subgroupSize != 32) {
            HLOG("vk", "compute shaders: subgroups of %u lanes, 32 cannot be required on this GPU", p11.subgroupSize);
        }
    }
    f13.pNext = robust2 ? (void*)&rb2 : (g.depth_clip_control ? (void*)&dcc : nullptr);
    // Désentrelacement des textures sur GPU (desw.comp) : accès aux octets des tampons de stockage, optionnel
    // (le chemin processeur reste) — sondé avant la demande pour ne pas rejeter tout le contrat du moteur.
    VkPhysicalDeviceVulkan12Features q12d{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    {
        VkPhysicalDeviceFeatures2 q2d{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        q2d.pNext = &q12d;
        vkGetPhysicalDeviceFeatures2(g.pd, &q2d);
        g_desw_8bit = q12d.storageBuffer8BitAccess;
    }
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    REQUEST_FEATURE(f12, descriptorIndexing, VK_TRUE);
    REQUEST_FEATURE(f12, shaderSampledImageArrayNonUniformIndexing, VK_TRUE);
    REQUEST_FEATURE(f12, shaderStorageBufferArrayNonUniformIndexing, VK_TRUE);
    REQUEST_FEATURE(f12, runtimeDescriptorArray, VK_TRUE);
    REQUEST_FEATURE(f12, descriptorBindingPartiallyBound, VK_TRUE);
    REQUEST_FEATURE(f12, descriptorBindingSampledImageUpdateAfterBind, VK_TRUE);
    REQUEST_FEATURE(f12, descriptorBindingStorageImageUpdateAfterBind, VK_TRUE);
    REQUEST_FEATURE(f12, shaderStorageImageArrayNonUniformIndexing, VK_TRUE);
    REQUEST_FEATURE(f12, descriptorBindingVariableDescriptorCount, VK_TRUE);
    REQUEST_FEATURE(f12, shaderInt8, VK_TRUE);
    REQUEST_FEATURE(f12, uniformAndStorageBuffer8BitAccess, VK_TRUE);
    REQUEST_FEATURE(f12, storageBuffer8BitAccess, g_desw_8bit);   // desw.comp, si le pilote l'offre
    REQUEST_FEATURE(f12, scalarBlockLayout, VK_TRUE);   // banques de constantes : tableau serré de mots
    // mémoire globale des calculs (LDG/STG/ATOMG) : pointeurs de tampon vers les pools importés
    REQUEST_FEATURE(f12, bufferDeviceAddress, VK_TRUE);
    // glslang émet VulkanMemoryModel pour les atomiques cohérentes par adresse (ATOMG), sur toutes
    // les plateformes ; elles utilisent la portée QueueFamily, pas vulkanMemoryModelDeviceScope.
    REQUEST_FEATURE(f12, vulkanMemoryModel, VK_TRUE);
#ifdef __APPLE__
    REQUEST_FEATURE(f12, shaderBufferInt64Atomics, DARWIN_INT64_ATOMICS);
#else
    REQUEST_FEATURE(f12, shaderBufferInt64Atomics, VK_TRUE);
#endif
    REQUEST_FEATURE(f12, hostQueryReset, VK_TRUE);   // profileur GPU (RECOMP_GPU_PROFILE, RECOMP_PERF)
    REQUEST_FEATURE(f12, timelineSemaphore, VK_TRUE);   // soumissions asynchrones (Vk::Slot)
    f12.pNext = &f13;
    VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    f11.pNext = &f12;
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    f2.pNext = &f11;
    REQUEST_FEATURE(f2.features, shaderInt64, VK_TRUE);
    REQUEST_FEATURE(f2.features, shaderImageGatherExtended, VK_TRUE);   // textureGatherOffset dynamique (TLD4.AOFFI)
    REQUEST_FEATURE(f2.features, robustBufferAccess, VK_TRUE);
    REQUEST_FEATURE(f2.features, independentBlend, VK_TRUE);
    REQUEST_FEATURE(f2.features, depthClamp, VK_TRUE);
    REQUEST_FEATURE(f2.features, samplerAnisotropy, VK_TRUE);
    REQUEST_FEATURE(f2.features, fillModeNonSolid, VK_TRUE);
    REQUEST_FEATURE(f2.features, fragmentStoresAndAtomics, VK_TRUE);
    REQUEST_FEATURE(f2.features, shaderClipDistance, VK_TRUE);
    REQUEST_FEATURE(f2.features, imageCubeArray, VK_TRUE);
    REQUEST_FEATURE(f2.features, multiViewport, VK_TRUE);
    REQUEST_FEATURE(f2.features, shaderStorageImageReadWithoutFormat, VK_TRUE);    // GL_EXT_shader_image_load_formatted
    REQUEST_FEATURE(f2.features, shaderStorageImageWriteWithoutFormat, VK_TRUE);
#ifndef _WIN32
    // Linux (2026-12-01) : le modèle FP8 du FSR 4 (RDNA 4) passe par les matrices coopératives et les flottants sur
    // 8 bits ; la bibliothèque Linux du FSR ne peut pas les activer elle-même : sans eux, elle prend le modèle INT8
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR fsr_cm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
    VkPhysicalDeviceShaderFloat8FeaturesEXT fsr_f8{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
#endif
    if (hwnd && fsr::prevu()) {   // FSR d'AMD (fsr.cpp) : ses shaders prennent, si la carte les offre, les demi-flottants,
        // les entiers courts et le produit scalaire entier (réseau de neurones du FSR 4)
        VkPhysicalDeviceVulkan13Features q13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceVulkan12Features q12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        VkPhysicalDeviceVulkan11Features q11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
        q12.pNext = &q13;
        q11.pNext = &q12;
        VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        q.pNext = &q11;
        vkGetPhysicalDeviceFeatures2(g.pd, &q);
        REQUEST_FEATURE(f12, shaderFloat16, q12.shaderFloat16);
        REQUEST_FEATURE(f2.features, shaderInt16, q.features.shaderInt16);
        REQUEST_FEATURE(f11, storageBuffer16BitAccess, q11.storageBuffer16BitAccess);
        REQUEST_FEATURE(f13, shaderIntegerDotProduct, q13.shaderIntegerDotProduct);
        HLOG("vk", "FSR: half floats %s, 16-bit integers %s, 16-bit storage %s, integer dot product %s",
             q12.shaderFloat16 ? "yes" : "no", q.features.shaderInt16 ? "yes" : "no",
             q11.storageBuffer16BitAccess ? "yes" : "no", q13.shaderIntegerDotProduct ? "yes" : "no");
#ifndef _WIN32
        // RECOMP_FSR_NO_FP8=1 : sans ces extensions (modèle INT8, comme avant ; comparaison)
        if (has(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME) && has(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME) &&
            !getenv("RECOMP_FSR_NO_FP8")) {
            VkPhysicalDeviceFeatures2 q8{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            q8.pNext = &fsr_cm;
            fsr_cm.pNext = &fsr_f8;
            vkGetPhysicalDeviceFeatures2(g.pd, &q8);
            fsr_cm.pNext = nullptr;
            if (fsr_cm.cooperativeMatrix && fsr_f8.shaderFloat8 && fsr_f8.shaderFloat8CooperativeMatrix) {
                dext.push_back(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
                dext.push_back(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
                fsr_cm = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
                REQUEST_FEATURE(fsr_cm, cooperativeMatrix, VK_TRUE);
                fsr_f8 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
                REQUEST_FEATURE(fsr_f8, shaderFloat8, VK_TRUE);
                REQUEST_FEATURE(fsr_f8, shaderFloat8CooperativeMatrix, VK_TRUE);
                fsr_f8.pNext = f2.pNext;
                fsr_cm.pNext = &fsr_f8;
                f2.pNext = &fsr_cm;
                fsr::fp8_actif();
                HLOG("vk", "FSR: cooperative matrices and 8-bit floats enabled (FSR 4 FP8 model)");
            } else {
                HLOG("vk", "FSR: no 8-bit float matrices on this GPU (FSR 4 INT8 model)");
            }
        }
#endif
    }
    // RECOMP_GPU_DIAG=1 : marqueurs NVIDIA (dernier dessin atteint par le GPU) et rapport de faute à la
    // perte du périphérique
    static const bool gpu_diag = getenv("RECOMP_GPU_DIAG") != nullptr;
    VkPhysicalDeviceFaultFeaturesEXT fault{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    if (gpu_diag && has(VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME)) {
        dext.push_back(VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
        g.checkpoints = true;
    }
    if (gpu_diag && has(VK_EXT_DEVICE_FAULT_EXTENSION_NAME)) {
        dext.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
        REQUEST_FEATURE(fault, deviceFault, VK_TRUE);
        fault.pNext = f2.pNext;
        f2.pNext = &fault;
        g.device_fault = true;
    }
    if (g.gpl) {
        REQUEST_FEATURE(gplf, graphicsPipelineLibrary, VK_TRUE);
        gplf.pNext = f2.pNext;
        f2.pNext = &gplf;
    }
    // Carrés de pixels complets : pixels auxiliaires actifs dans les votes et dérivées définies par carré (voir
    // glsl.py, QUAD_CONTROL). Pas sur NVIDIA, où les sous-groupes d'un shader de fragments suivent déjà les carrés et
    // où le rendu est validé sans. RECOMP_QUAD_CONTROL=0 : jamais ; =1 : dès que le pilote l'offre, NVIDIA compris.
    VkPhysicalDeviceShaderQuadControlFeaturesKHR qcf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_QUAD_CONTROL_FEATURES_KHR};
    VkPhysicalDeviceShaderMaximalReconvergenceFeaturesKHR mrf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MAXIMAL_RECONVERGENCE_FEATURES_KHR};
    if (has(VK_KHR_SHADER_QUAD_CONTROL_EXTENSION_NAME) && has(VK_KHR_SHADER_MAXIMAL_RECONVERGENCE_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        q.pNext = &qcf;
        qcf.pNext = &mrf;
        vkGetPhysicalDeviceFeatures2(g.pd, &q);
        const char* e = getenv("RECOMP_QUAD_CONTROL");
        g.quad_control = qcf.shaderQuadControl && mrf.shaderMaximalReconvergence &&
                         (e ? atoi(e) != 0 : g.props.vendorID != 0x10de);
        qcf.pNext = nullptr;
    }
    if (g.quad_control) {
        dext.push_back(VK_KHR_SHADER_QUAD_CONTROL_EXTENSION_NAME);
        dext.push_back(VK_KHR_SHADER_MAXIMAL_RECONVERGENCE_EXTENSION_NAME);
        REQUEST_FEATURE(qcf, shaderQuadControl, VK_TRUE);
        REQUEST_FEATURE(mrf, shaderMaximalReconvergence, VK_TRUE);
        mrf.pNext = f2.pNext;
        qcf.pNext = &mrf;
        f2.pNext = &qcf;
        HLOG("vk", "fragment shaders: full pixel quads (VK_KHR_shader_quad_control), helper pixels take part in votes");
    }
#undef REQUEST_FEATURE
    if (avec_dlss) dlss::extensions_peripherique(g.inst, g.pd, g.props, exts, dext);   // NGX : toutes ou aucune
#ifdef __APPLE__
    // P1-T3 design v3 B: allowlist-only feature policy. Under kosmickrisp a missing fillModeNonSolid is
    // cleared from the REQUEST before device creation — a requested-but-unsupported bit invalidates
    // vkCreateDevice, and severity-only downgrade is illegal. desired/queried/effective/policy are
    // auditable in the vkcap record; the check loop then sees wanted=0 and cannot false-PASS, because the
    // reported status reflects the EFFECTIVE state. No other feature may ever be cleared this way —
    // unlisted mismatches keep failing the preflight.
    if (g_driver_id_reported == (uint32_t)VK_DRIVER_ID_MESA_KOSMICKRISP && f2.features.fillModeNonSolid) {
        VkPhysicalDeviceFeatures2 qfm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        vkGetPhysicalDeviceFeatures2(g.pd, &qfm);
        if (!qfm.features.fillModeNonSolid) {
            f2.features.fillModeNonSolid = VK_FALSE;
            HLOG("vkcap", "{\"kind\":\"feature_policy\",\"name\":\"fillModeNonSolid\",\"desired\":1,\"queried\":0,"
                          "\"effective\":0,\"policy\":\"ALLOWLIST_CLEARED\",\"reason\":\"kosmickrisp-fill-mode-non-solid-absent\"}");
            HLOG("vk", "kosmickrisp: fillModeNonSolid absent — request bit cleared (allowlisted degradation); "
                       "non-FILL polygon modes clamp to FILL");
        } else {
            HLOG("vkcap", "{\"kind\":\"feature_policy\",\"name\":\"fillModeNonSolid\",\"desired\":1,\"queried\":1,"
                          "\"effective\":1,\"policy\":\"PASSTHROUGH\"}");
        }
    }
    cap.query_features(f2, cap.f11, cap.f12, cap.f13, cap.dcc, cap.rb2, cap.gplf,
                       cap.fsr_cm, cap.fsr_f8, cap.fault, cap.qcf, cap.mrf);
    if (!cap.finish(exts, dext, hwnd != nullptr)) {
        HLOG("vk", "Vulkan device preflight rejected this renderer contract (%u unmet requirements)", cap.errors);
        return false;
    }
#endif
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = g.qf;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &f2;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = (uint32_t)dext.size();
    dci.ppEnabledExtensionNames = dext.data();
    VKCHK(vkCreateDevice(g.pd, &dci, nullptr, &g.dev));
    // Effective post-policy state: device creation succeeded with this chain, so the requested bits
    // are the enabled ones. Drives the polygon-mode clamp (design v2 §4).
    g_fill_mode_nonSolid = f2.features.fillModeNonSolid;
    if (!load_device_fns()) return false;
    vkGetDeviceQueue(g.dev, g.qf, 0, &g.q);
    if (avec_dlss) dlss::init(g.inst, g.pd, g.dev, vkGetInstanceProcAddr, vkGetDeviceProcAddr);
    if (hwnd && !dlss::pret())   // FSR d'AMD, s'il est demandé (fsr.cpp)
        fsr::init(g.inst, g.pd, g.dev, vkGetInstanceProcAddr, vkGetDeviceProcAddr);
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    p2.pNext = &hp;
    vkGetPhysicalDeviceProperties2(g.pd, &p2);
    g.host_align = hp.minImportedHostPointerAlignment;
    g.ubo_align = std::max<uint64_t>(1, p2.properties.limits.minUniformBufferOffsetAlignment);
    g.ubo_max = std::min<uint64_t>(65536, p2.properties.limits.maxUniformBufferRange);
    HLOG("vk", "uniform buffers: alignment %llu, max size %u, %u per stage",
         (unsigned long long)g.ubo_align, p2.properties.limits.maxUniformBufferRange,
         p2.properties.limits.maxPerStageDescriptorUniformBuffers);
    if (hwnd) {   // menu en jeu (menu.h, F1) : dessiné sur les images de la fenêtre, à la présentation
        menu::vk::Acces acces;
        acces.inst = g.inst, acces.pd = g.pd, acces.dev = g.dev, acces.famille = g.qf, acces.file = g.q;
        acces.gipa = vkGetInstanceProcAddr, acces.gdpa = vkGetDeviceProcAddr, acces.en_vol = Vk::NSLOT;
        menu::vk::init(acces);
    }
    if (hwnd && !create_swapchain(hwnd) && !g.sc_stale) return false;
    if (!create_layouts()) return false;
    // emplacements de soumission (voir Vk::Slot) et sémaphore chronologique des soumissions
    VkSemaphoreTypeCreateInfo sti{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    sti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo tci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    tci.pNext = &sti;
    VKCHK(vkCreateSemaphore(g.dev, &tci, nullptr, &g.timeline));
    VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;   // réarmement individuel (banc désentrelacement)
    cpi.queueFamilyIndex = g.qf;
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (auto& s : g.slots) {
        VKCHK(vkCreateCommandPool(g.dev, &cpi, nullptr, &s.pool));
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = s.pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        VKCHK(vkAllocateCommandBuffers(g.dev, &cai, &s.cb));
        VKCHK(vkCreateSemaphore(g.dev, &sci, nullptr, &s.sem_acq));
        if (!make_buffer(g.ringsize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                         VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &s.ring, &s.ringmem))
            return false;
        VKCHK(vkMapMemory(g.dev, s.ringmem, 0, VK_WHOLE_SIZE, 0, (void**)&s.ringptr));
    }
    g.slot = Vk::NSLOT - 1;   // le premier enregistrement prend l'emplacement 0
    imports_init();
    g.cb = g.slots[0].cb, g.ring = g.slots[0].ring, g.ringptr = g.slots[0].ringptr;
#ifdef __APPLE__
    // Require the complete texture set before any guest draw can reference it.
    if (hwnd && !init_dummy_descriptors()) return false;
#endif
    // Désentrelacement des textures packagées sur GPU (réglage deswizzle_gpu, menu Graphismes) : pipeline et
    // auto-test une fois au démarrage, que le réglage soit oui ou non — le menu peut alors le changer pendant la
    // partie sans attendre (l'auto-test reprend le tampon de commandes, impossible en plein enregistrement).
    if (hwnd) {
        if (desw_pret()) HLOG("vk", "packaged texture deswizzle: GPU compute path ready (desw.comp, self-test passed)");
        else HLOG("vk", "packaged texture deswizzle: GPU path unavailable or failed its self-test — CPU path only");
    }
    // diagnostics qui relisent l'état du GPU juste après chaque soumission : soumissions synchrones
    g.async = !getenv("RECOMP_SYNC_SUBMIT") && !getenv("RECOMP_SYNC_FROM") && !getenv("RECOMP_GPU_DIAG") &&
              !getenv("RECOMP_DRAW_WATCH");
    HLOG("vk", "submissions %s (%d slots, constants ring of %llu MB each)",
         g.async ? "asynchronous" : "synchronous (wait for the GPU at each flush)", Vk::NSLOT,
         (unsigned long long)(g.ringsize >> 20));
    HLOG("vk", "Vulkan rendering ready (host memory import aligned on 0x%llx, depth_clip_control %d)",
         (unsigned long long)g.host_align, g.depth_clip_control);
    return true;
}

// ================================================================ mémoire invitée → tampons
// ---- imports de la mémoire du jeu, par fenêtres
// Le GPU lit les tampons du jeu (sommets, index, constantes, stockage) directement dans sa mémoire, importée par
// VK_EXT_external_memory_host. Jusqu'à la 1.0.2, chaque pool NVN était importé en entier, et tous l'étaient au premier
// calcul à mémoire globale : 9,3 Go verrouillés en RAM (un pool de 3 Go, deux de 1 Go…), que le jeu s'en serve ou non,
// et autant de mémoire engagée. Sur un PC de 16 Go, le pilote refusait la suite (-2) : écran noir à la cinématique
// (issue n° 5). Un grand pool est maintenant importé par fenêtres de 32 Mo, à la demande : seule la mémoire que le GPU
// lit vraiment est verrouillée. Quand le budget est atteint, les fenêtres qui ne servent plus depuis 2 s sont rendues.
constexpr uint64_t IMPORT_CELL = 32ull << 20;        // fenêtre d'un grand pool
constexpr uint64_t IMPORT_WHOLE_MAX = 64ull << 20;   // pools importés en entier jusqu'à cette taille

// Pools importés en entier, comme jusqu'à la 1.0.2 (memory_saver = false). Sous Linux, amdgpu relit à chaque soumission
// toutes les pages de toute la mémoire hôte importée (hmm_range_fault ; RADV met chaque import dans chaque soumission
// dès que les adresses GPU des tampons sont utilisées) : le coût de chaque image suit la taille importée, pas ce que
// l'image lit. Mesuré sur RX 9070 XT, Mesa 26.3.1, noyau 7.3.6 (Corneria, issue n° 67) : 10,1 Go importés en entier
// → 45 images/s, le fil du GPU à 90 % dans le noyau ; par fenêtres, 0,6 Go → 165 images/s. Sous Linux, les fenêtres
// servent donc aussi sans memory_saver (rien n'est rendu pour autant : pas de budget) ;
// RECOMP_IMPORT_WHOLE=1 : pools en entier (essais). Windows ne change pas.
bool imports_entiers() {
    static const bool entiers = [] {
        const char* e = getenv("RECOMP_IMPORT_WHOLE");
        if (e && *e && *e != '0') return true;   // essais : mesure du coût par appel contre coût par page
        if (settings().memory_saver) return false;
#ifdef _WIN32
        return true;
#else
        return false;
#endif
    }();
    return entiers;
}

// Budget des imports : RECOMP_IMPORT_MAX_MO (essais), sinon 40 % de la RAM du PC.
uint64_t import_budget() {
    static const uint64_t budget = [] {
        if (!settings().memory_saver) return (uint64_t)UINT64_MAX;   // recomp.ini : comme en 1.0.2, rien n'est rendu
        if (const char* e = getenv("RECOMP_IMPORT_MAX_MO")) return (uint64_t)strtoull(e, nullptr, 10) << 20;
#ifdef _WIN32
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof ms;
        GlobalMemoryStatusEx(&ms);
        return (uint64_t)(ms.ullTotalPhys * 0.4);
#else
        struct sysinfo si{};
        sysinfo(&si);
        return (uint64_t)((double)si.totalram * si.mem_unit * 0.4);
#endif
    }();
    return budget;
}

// Retire un import : ses objets Vulkan sont détruits quand le GPU a fini le travail déjà enregistré (begin_frame).
void retire_import(size_t i) {
    const PoolBuf p = g.pools[i];
    g.imported -= std::min(g.imported, p.size);
    g.dead_pools.emplace_back(g.submitted + (g.recording ? 1 : 0), p);
    g.pools.erase(g.pools.begin() + i);
    g.pools_gen++;
}

// Rend la fenêtre la plus anciennement utilisée, sauf celles des calculs et celles lues depuis moins de `age` images.
bool evict_import(uint64_t age) {
    size_t best = SIZE_MAX;
    for (size_t i = 0; i < g.pools.size(); i++) {
        const PoolBuf& p = g.pools[i];
        if (p.calc || g.cur_frame - p.last < age) continue;
        if (best == SIZE_MAX || p.last < g.pools[best].last) best = i;
    }
    if (best == SIZE_MAX) return false;
    retire_import(best);
    g.imports_evinces++;
    return true;
}

// Importe [base, base + size) (aligné sur host_align, dans un seul pool NVN). nullptr : refusé (noté, pas de nouvel
// essai avant une seconde).
PoolBuf* import_range(uint64_t base, uint64_t size, const nvn::Pool& found) {
    const auto t_impstart = std::chrono::steady_clock::now();   // RECOMP_IMPORT_TIME : coût par fenêtre (diagnostic)
    auto rf = g.import_refus.find(base);
    if (rf != g.import_refus.end()) {
        if (g.cur_frame - rf->second < 60) return nullptr;
        g.import_refus.erase(rf);
    }
    while (g.imported + size > import_budget() && evict_import(120)) {}
    PoolBuf pb;
    pb.base = base;
    pb.size = size;
    pb.last = g.cur_frame;
    auto refus = [&](const char* quoi, int r) -> PoolBuf* {
        g.import_refus[base] = g.cur_frame;
        if (g.imports_refuses++ < 12 || g.imports_refuses % 1000 == 0)
            HLOG("vk", "import 0x%llx (+0x%llx) refused: %s (%d); %.0f MB imported in %zu windows, %llu refusals",
                 (unsigned long long)base, (unsigned long long)size, quoi, r, g.imported / 1048576.0, g.pools.size(),
                 (unsigned long long)g.imports_refuses);
        while (evict_import(2)) {}   // rend ce qui ne sert pas à l'image en cours : la place revient quand le GPU a fini
        return nullptr;
    };
    // pages du jeu engagées à la demande (memory.cpp) : le pilote ne verrouille que des pages engagées. Garde du noyau
    // de l'engagement à l'épinglage de la fenêtre : aucune page vide n'en est rendue à Windows entre-temps.
    auto ph_now = [] { return std::chrono::steady_clock::now(); };
    auto ph_ms = [](std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b) {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count() / 1e6;
    };
    auto t0 = ph_now();
    MemNoyau garde;
    t_vbw_muet = true;   // engagement seulement : rien n'est écrit (RECOMP_VB_VRAM)
    const bool engagee = mem_ensure(base, size);
    t_vbw_muet = false;
    const double ms_ensure = ph_ms(t0, ph_now());
    if (!engagee) return refus("not enough PC memory", 0);
    VkMemoryHostPointerPropertiesEXT hpp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    auto t1 = ph_now();
    VkResult r = vkGetMemoryHostPointerPropertiesEXT(g.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                                     GPTR(base), &hpp);   // base est invitée ; la mémoire hôte est décalée
    const double ms_hpp = ph_ms(t1, ph_now());
    if (r != VK_SUCCESS) return refus("host pointer", (int)r);
    VkExternalMemoryBufferCreateInfo ebi{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    ebi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.pNext = &ebi;
    bi.size = pb.size;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
               VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
               VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    auto t2 = ph_now();
    r = vkCreateBuffer(g.dev, &bi, nullptr, &pb.buf);
    const double ms_createbuf = ph_ms(t2, ph_now());
    if (r != VK_SUCCESS) return refus("vkCreateBuffer", (int)r);
    VkImportMemoryHostPointerInfoEXT imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
    imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    imp.pHostPointer = GPTR(base);   // adresse hôte de la fenêtre (invitée + RECOMP_MEM_OFFSET)
    VkMemoryAllocateFlagsInfo maf{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};   // adresse GPU de la fenêtre (LDG/STG)
    maf.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    imp.pNext = &maf;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.pNext = &imp;
    ai.allocationSize = pb.size;
    ai.memoryTypeIndex = mem_type(hpp.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    auto t3 = ph_now();
    r = vkAllocateMemory(g.dev, &ai, nullptr, &pb.mem);
    const double ms_alloc = ph_ms(t3, ph_now());
    if (r != VK_SUCCESS) {
        vkDestroyBuffer(g.dev, pb.buf, nullptr);
        return refus("vkAllocateMemory", (int)r);
    }
    auto t4 = ph_now();
    r = vkBindBufferMemory(g.dev, pb.buf, pb.mem, 0);
    if (r != VK_SUCCESS) {   // revue P3 : un échec de liaison publiait quand même la fenêtre (dev nul, mémoire vive)
        vkFreeMemory(g.dev, pb.mem, nullptr);
        vkDestroyBuffer(g.dev, pb.buf, nullptr);
        return refus("vkBindBufferMemory", (int)r);
    }
    {
        VkBufferDeviceAddressInfo dai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        dai.buffer = pb.buf;
        pb.dev = vkGetBufferDeviceAddress(g.dev, &dai);
    }
    if (!pb.dev) {
        vkFreeMemory(g.dev, pb.mem, nullptr);
        vkDestroyBuffer(g.dev, pb.buf, nullptr);
        return refus("no device address", 0);
    }
    const double ms_bind = ph_ms(t4, ph_now());
    g.imported += pb.size;
    if (g.imports_total++ < 40 || g.imports_total % 100 == 0)
        HLOG("vk", "import #%llu: 0x%llx +0x%llx (NVN pool 0x%llx +0x%llx, flags 0x%x; memory type %u, properties "
                   "0x%x); %.0f MB imported in %zu windows",
             (unsigned long long)g.imports_total, (unsigned long long)base, (unsigned long long)pb.size,
             (unsigned long long)found.storage, (unsigned long long)found.size, found.flags, ai.memoryTypeIndex,
             ai.memoryTypeIndex < g.memprops.memoryTypeCount ? (unsigned)g.memprops.memoryTypes[ai.memoryTypeIndex].propertyFlags : 0u,
             g.imported / 1048576.0, g.pools.size() + 1);
    auto t5 = ph_now();
    mem_epingler(base, pb.size);   // le GPU y lit et écrit : jamais rendue tant que la mémoire importée existe
    const double ms_pin = ph_ms(t5, ph_now());
    g.pools.push_back(pb);
    g.pools_gen++;
    static const bool itime = getenv("RECOMP_IMPORT_TIME") != nullptr;
    if (itime)
        HLOG("vk", "import timing: window 0x%llx +%llu MB took %.2f ms (ensure %.2f hpp %.2f createbuf %.2f alloc %.2f "
                   "bind %.2f pin %.2f total %.2f)", (unsigned long long)base, (unsigned long long)(size >> 20),
             ms_ensure + ms_hpp + ms_createbuf + ms_alloc + ms_bind + ms_pin, ms_ensure, ms_hpp, ms_createbuf, ms_alloc,
             ms_bind, ms_pin,
             std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_impstart).count() / 1e6);
    return &g.pools.back();
}

// Import qui couvre [addr, addr + size) parmi ceux qui existent (nullptr : aucun). Les derniers trouvés d'abord : les
// dessins d'une image reprennent les mêmes tampons.
PoolBuf* import_existant(uint64_t addr, uint64_t size) {
    if (g.pools_mru_gen != g.pools_gen) {
        g.pools_mru_gen = g.pools_gen;
        for (size_t& m : g.pools_mru) m = SIZE_MAX;
    }
    for (size_t m : g.pools_mru)
        if (m < g.pools.size() && addr >= g.pools[m].base && addr + size <= g.pools[m].base + g.pools[m].size)
            return &g.pools[m];
    for (size_t i = 0; i < g.pools.size(); i++)
        if (addr >= g.pools[i].base && addr + size <= g.pools[i].base + g.pools[i].size) {
            g.pools_mru[g.pools_mru_n++ % 4] = i;
            return &g.pools[i];
        }
    return nullptr;
}

// Pré-import au compte-gouttes : les fenêtres d'un grand pool sont importées quelques-unes par image pendant que le
// fil de rendu est libre, longtemps avant que les textures du niveau ne les demandent. Mesuré (RECOMP_IMPORT_TIME,
// deswphase) : vkAllocateMemory sur une fenêtre de 32 Mo coûte 0,02-1 ms machine au repos mais 8-17 ms pendant
// l'orage de textures (conflit avec la bande passante mémoire saturée et la soumission GPU) — le même travail fait
// plus tôt ne coûte presque rien et l'orage trouve ses imports déjà en place. Les fenêtres spéculatives sont les
// premières rendues sous pression mémoire (plus ancien `last`) ; le compte-gouttes ne tourne que tant que le budget
// n'est pas atteint, pour ne jamais évincer une fenêtre utile au profit d'une fenêtre devinée.
// RECOMP_IMPORT_PRE=0 : retour au comportement d'avant (import à la demande seulement).
std::deque<uint64_t> g_import_pre;                    // bases de fenêtres en attente, plus proches de la demande d'abord
std::unordered_set<uint64_t> g_import_pre_q;          // anti-double, par base de fenêtre
uint64_t g_import_pre_faits = 0, g_import_skip_existant = 0, g_import_skip_refus = 0;

bool import_pre_actif() {
    // Le compte-gouttes ne sert qu'au désentrelacement GPU (revue P3 : actif par défaut même fonctionnalité
    // éteinte, il épinglait de la mémoire pour rien). desw_pret() est tranché une fois au démarrage.
    static const bool actif = [] {
        const char* e = getenv("RECOMP_IMPORT_PRE");
        return !(e && *e == '0');
    }();
    return actif && desw_actif();
}

// Enfile les fenêtres du pool par distance croissante à la fenêtre demandée (au plus 96), les absents de la file.
void pre_import_seed(const nvn::Pool& pool, uint64_t addr_demandee) {
    if (!import_pre_actif() || imports_entiers()) return;
    const uint64_t pbase = pool.storage & ~(g.host_align - 1);
    const uint64_t pend = (pool.storage + pool.size + g.host_align - 1) & ~(g.host_align - 1);
    if (pend - pbase <= IMPORT_WHOLE_MAX) return;   // petits pools : importés en entier à la demande
    // mêmes fenêtres qu'à la demande : grille absolue IMPORT_CELL (find_import aligne addr, pas le début du pool)
    const uint64_t g0 = pbase & ~(IMPORT_CELL - 1), g1 = pend;
    const size_t nw = (size_t)((g1 - g0 + IMPORT_CELL - 1) / IMPORT_CELL);
    const size_t w0 = std::min<size_t>((addr_demandee - g0) / IMPORT_CELL, nw - 1);
    size_t mis = 0;
    for (size_t d = 0; d < nw && mis < 96; d++) {
        for (int signe = 0; signe < 2 && mis < 96; signe++) {
            const long w = (long)w0 + (signe ? -(long)d : (long)d);
            if (w < 0 || (size_t)w >= nw) continue;
            if (d == 0 && signe) break;   // distance nulle : une seule fois
            const uint64_t base = g0 + (uint64_t)w * IMPORT_CELL;
            if (base + IMPORT_CELL <= pbase || base >= pend) continue;   // fenêtre entièrement hors du pool
            if (!g_import_pre_q.insert(base).second) continue;
            g_import_pre.push_back(base);
            mis++;
        }
    }
    static int journal = 0;
    if (journal++ < 6)
        HLOG("vk", "pre-import seed: pool 0x%llx +0x%llx, demand 0x%llx → %zu windows queued (file %zu)",
             (unsigned long long)pool.storage, (unsigned long long)pool.size, (unsigned long long)addr_demandee, mis,
             g_import_pre.size());
}

// Importe quelques fenêtres en attente (au plus 2 par image ou 1,5 ms), tant que le budget n'exige pas d'éviction.
void pre_import_pump() {
    if (!import_pre_actif()) return;
    const auto t0 = std::chrono::steady_clock::now();
    int n = 0;
    while (!g_import_pre.empty() && n < 2) {
        const uint64_t base = g_import_pre.front();
        if (g.imported + IMPORT_CELL > import_budget()) break;   // ne jamais évincer pour une fenêtre devinée
        nvn::Pool found;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lk(nvn::g_pool.m);
            for (auto& [k, p] : nvn::g_pool.map)
                if (p.storage && base >= (p.storage & ~(g.host_align - 1)) &&
                    base + IMPORT_CELL <= ((p.storage + p.size + g.host_align - 1) & ~(g.host_align - 1))) {
                    found = p;
                    ok = true;
                    break;
                }
        }
        g_import_pre.pop_front();
        g_import_pre_q.erase(base);
        if (!ok) continue;   // pool libéré ou rétréci depuis l'enfilage : la fenêtre tombe
        const uint64_t pa = found.storage & ~(g.host_align - 1);
        const uint64_t pe = (found.storage + found.size + g.host_align - 1) & ~(g.host_align - 1);
        const uint64_t wbase = std::max(base, pa);
        const uint64_t end = std::min(base + IMPORT_CELL, pe);
        if (end <= wbase) continue;
        if (import_existant(wbase, end - wbase)) { g_import_skip_existant++; continue; }
        if (!import_range(wbase, end - wbase, found)) { g_import_skip_refus++; continue; }
        // Fenêtre devinée : estampille la plus ancienne — sous pression, la spéculation rend sa place AVANT les
        // fenêtres utiles (revue P3 ; l'usage réel la ressuscite — find_import remet last à l'image en cours).
        for (auto& p : g.pools)
            if (p.base == wbase) { p.last = 0; break; }
        g_import_pre_faits++;
        n++;
        if (std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count() > 1500000)
            break;
    }
    if (g.cur_frame % 300 == 0 && (!g_import_pre.empty() || g_import_pre_faits))
        HLOG("vk", "pre-import pump: frame %llu, file %zu, faits %llu, déjà-là %llu, refusés %llu",
             (unsigned long long)g.cur_frame, g_import_pre.size(), (unsigned long long)g_import_pre_faits,
             (unsigned long long)g_import_skip_existant, (unsigned long long)g_import_skip_refus);
}

PoolBuf* find_import(uint64_t addr, uint64_t size) {
    if (!size) size = 1;
    if (PoolBuf* p = import_existant(addr, size)) {
        p->last = g.cur_frame;
        return p;
    }
    // pool NVN qui contient l'adresse ; la plage est bornée à sa fin
    nvn::Pool found;
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(nvn::g_pool.m);
        for (auto& [k, p] : nvn::g_pool.map)
            if (p.storage && addr >= p.storage && addr < p.storage + p.size) {
                found = p;
                ok = true;
                break;
            }
    }
    if (!ok) return nullptr;
    if (addr + size > found.storage + found.size) {
        size = found.storage + found.size - addr;
        if (PoolBuf* p = import_existant(addr, size)) {
            p->last = g.cur_frame;
            return p;
        }
    }
    const uint64_t pbase = found.storage & ~(g.host_align - 1);
    const uint64_t pend = (found.storage + found.size + g.host_align - 1) & ~(g.host_align - 1);
    uint64_t base = pbase, end = pend;
    if (!imports_entiers() && pend - pbase > IMPORT_WHOLE_MAX) {   // grand pool : les fenêtres de 32 Mo touchées
        base = std::max(pbase, addr & ~(IMPORT_CELL - 1));
        end = std::min(pend, (addr + size + IMPORT_CELL - 1) & ~(IMPORT_CELL - 1));
        pre_import_seed(found, addr);   // les voisines arrivent au compte-gouttes avant l'orage
    }
    return import_range(base, end - base, found);
}

bool find_pool(uint64_t addr, uint64_t size, VkBuffer* buf, uint64_t* off) {
    PoolBuf* p = find_import(addr, size);
    if (!p) return false;
    *buf = p->buf;
    *off = addr - p->base;
    return true;
}

// Le jeu libère un pool (nvnMemoryPoolFinalize) : les imports Vulkan qui couvrent sa mémoire sont retirés.
// Un import montre au GPU les pages physiques présentes au moment de l'import. Au changement de niveau, le jeu
// démappe sa mémoire (UnmapPhysicalMemory) puis la remappe aux mêmes adresses pour de nouveaux pools : le GPU
// lisait les nouveaux modèles à travers l'ancien import, donc dans les anciennes pages (modèles 3D faux dans
// Météo, 2026-11-09). Les objets Vulkan sont détruits quand le GPU a fini le travail déjà enregistré.
void end_render(int why = 0);
void lie_raz();
extern uint64_t g_lie_evt;   // cache des liaisons : événements qui font tomber une entrée (défini avec le cache)
// Détruit des images (après la soumission qui peut encore les lire) et les retire de toutes les tables.
// Rend la mémoire vidéo libérée.
uint64_t drop_images(const std::vector<uint64_t>& dk) {
    if (dk.empty()) return 0;
    end_render(9);   // la passe ouverte peut viser une de ces images
    const uint64_t serial = g.submitted + (g.recording ? 1 : 0);
    std::set<uint64_t> dead(dk.begin(), dk.end());
    uint64_t bytes = 0;
    for (uint64_t k : dk) {
        auto it = g.images.find(k);
        if (it == g.images.end()) continue;
        bytes += it->second.bytes;
        if (it->second.refs == 0) g.unref_bytes -= std::min(g.unref_bytes, it->second.bytes);
        g.dead_images.emplace_back(serial, std::move(it->second));
        g.images.erase(it);
        g.images_freed++;
    }
    for (auto it = g.alias.begin(); it != g.alias.end();)
        it = dead.count(it->second) ? g.alias.erase(it) : std::next(it);
    for (auto it = g.by_addr.begin(); it != g.by_addr.end();) {
        auto& v = it->second;
        v.erase(std::remove_if(v.begin(), v.end(), [&](uint64_t k) { return dead.count(k) != 0; }), v.end());
        it = v.empty() ? g.by_addr.erase(it) : std::next(it);
    }
    // descripteurs du jeu de textures : réécrits au prochain usage (une vue détruite peut voir sa poignée
    // réattribuée à une nouvelle vue)
    g.tex_written.clear();
    g.img_written.clear();
    lie_raz();   // cache des liaisons : toutes les entrées tombent (elles peuvent viser ces images)
    return bytes;
}

// Images sans objet texture vivant au-delà du plafond : les plus anciennes sont détruites. Le plafond garde le
// réemploi par adresse (textures recréées sur le même contenu : envoyées une fois) sans laisser grossir la
// mémoire vidéo.
// Une image lue par un dessin depuis moins de 5 s n'est pas détruite : le jeu copie parfois ses objets texture,
// et une copie peut rester en usage après la destruction de l'original.
// RECOMP_UNREF_CAP_MO : plafond en Mo (essais : mesurer ce que ce cache évite vraiment de renvoyer au GPU).
const uint64_t UNREF_CAP = [] {
    const char* e = getenv("RECOMP_UNREF_CAP_MO");
    return (e ? strtoull(e, nullptr, 10) : 1536ull) << 20;
}();
void evict_unreferenced(uint64_t cap = UNREF_CAP) {
    if (g.unref_bytes <= cap) return;
    std::vector<uint64_t> dk;
    uint64_t over = g.unref_bytes - cap;
    size_t turns = g.unref_q.size();   // un tour de file au plus
    while (over && turns-- && !g.unref_q.empty()) {
        const uint64_t k = g.unref_q.front();
        g.unref_q.pop_front();
        auto it = g.images.find(k);
        if (it == g.images.end() || it->second.refs != 0) continue;   // déjà détruite, ou réemployée entre-temps
        if (g.cur_frame - it->second.last_use < 300) {   // encore lue récemment : plus tard
            g.unref_q.push_back(k);
            continue;
        }
        dk.push_back(k);
        over -= std::min(over, it->second.bytes);
    }
    drop_images(dk);
}
void ref_image(Image& o) {
    if (o.refs++ == 0) {
        // de nouveau un objet texture : une écriture du jeu dans ses données rendues les restaure (memory.cpp)
        if (o.rel_id) mem_release_vivant(o.rel_d, o.rel_f - o.rel_d, o.rel_id, true);
        g.unref_bytes -= std::min(g.unref_bytes, o.bytes);
        g.unref_reuses++;
        g.unref_reuse_bytes += o.bytes;
    }
}

void pools_released_locked(uint64_t addr, uint64_t size) {
    if (!size) return;
    vbw_oublie(addr, size);   // RECOMP_VB_VRAM : la mémoire sera remappée, ses copies ne valent plus rien
    // Images dont la mémoire est dans le pool : la ressource n'existe plus. Elles n'étaient jamais détruites :
    // au fil des niveaux, 6 170 images et 15 Go de textures sur une carte de 16 Go (2026-11-09) ; les créations
    // finissaient par échouer sans bruit et des textures manquaient (icônes en carrés pleins, vignettes
    // brouillées, « shaders qui buguent petit à petit »).
    std::vector<uint64_t> dk;
    for (auto& [k, im] : g.images)
        if (im.addr && im.addr >= addr && im.addr < addr + size) dk.push_back(k);
    if (!dk.empty()) {
        const uint64_t bytes = drop_images(dk);
        static int nl = 0;
        if (nl++ < 24)
            HLOG("vk", "pool freed 0x%llx +0x%llx: %zu image(s) freed (%.0f MB)", (unsigned long long)addr,
                 (unsigned long long)size, dk.size(), bytes / 1048576.0);
    }
    size_t n = 0;
    for (size_t i = 0; i < g.pools.size();) {
        const PoolBuf& p = g.pools[i];
        if (p.base < addr + size && addr < p.base + p.size) {
            retire_import(i);
            n++;
        } else {
            i++;
        }
    }
    g.import_refus.clear();
    static int nlog = 0;
    if (n && nlog++ < 24)
        HLOG("vk", "pool freed 0x%llx +0x%llx: %zu import(s) removed", (unsigned long long)addr,
             (unsigned long long)size, n);
}

// Génération des caches liés à l'enregistrement en cours (draw : jeux de descripteurs des banques, blocs écrits dans
// l'anneau) : changée à chaque nouvel enregistrement (begin_frame : autre anneau, pools de descripteurs remis à zéro)
// et quand l'anneau reboucle.
uint64_t g_banques_gen = 1;

// Place de n octets dans l'anneau des constantes (alignée sur 256, assez pour les tampons uniformes)
uint64_t ring_take(uint64_t n) {
    uint64_t off = (g.ringoff + 255) & ~255ull;
    if (off + n > g.ringsize) {   // débordement : les constantes du début de la soumission seraient écrasées
        static int nlog = 0;
        if (nlog++ < 4) HLOG("vk", "constants ring full (%llu MB): wrapping around to the start", (unsigned long long)(g.ringsize >> 20));
        off = 0;
        g_banques_gen++;
    }
    g.ringoff = off + n;
    return off;
}

// Banque de constantes liée au tampon uniforme du jeu (adresse invitée, taille) : tampon uniforme Vulkan
// de 64 Ko au plus, décalage multiple de minUniformBufferOffsetAlignment. Adresse mal alignée (NVN aligne
// ses tampons uniformes sur 256 octets, cas non observé) : instantané dans l'anneau.
bool bank_from_guest(uint64_t addr, uint64_t size, VkDescriptorBufferInfo* bi) {
    if (size & 3) {   // taille non multiple de 4 : les octets de queue sont inaccessibles (borne en mots) — journaliser pour mesurer si le cas existe
        static int nq = 0;
        if (nq++ < 6) HLOG("vk", "uniform buffer size not a multiple of 4 (%llu): tail bytes read as zero", (unsigned long long)size);
    }
    size = std::min<uint64_t>(std::max<uint64_t>(size, 16), g.ubo_max);
    VkBuffer b;
    uint64_t o;
    if (!find_pool(addr, size, &b, &o)) return false;
    if (o % g.ubo_align == 0) {
        *bi = {b, o, size};
        return true;
    }
    static int nmis = 0;
    if (nmis++ < 5) HLOG("vk", "misaligned uniform buffer (0x%llx): copied into the ring", (unsigned long long)addr);
    uint64_t off = ring_take(size);
    memcpy(g.ringptr + off, (const void*)GPTR(addr), size);
    *bi = {g.ring, off, size};
    return true;
}

// Adresse GPU Vulkan d'une plage invitée (0 : hors des pools importables) : mémoire globale des calculs.
uint64_t guest_devaddr(uint64_t addr, uint64_t size) {
    VkBuffer b;
    uint64_t o;
    if (!find_pool(addr, size ? size : 4, &b, &o)) return 0;
    for (auto& p : g.pools)
        if (p.buf == b) return p.dev ? p.dev + o : 0;
    return 0;
}

// Adresse GPU d'une plage invitée ENTIÈREMENT couverte par un seul import (0 sinon). Le désentrelacement sur GPU
// lit toute la source d'une texture : une fenêtre tronquée en fin de pool enverrait le calcul hors de l'import.
uint64_t guest_devaddr_full(uint64_t addr, uint64_t size) {
    if (!find_import(addr, size)) return 0;
    for (auto& p : g.pools)
        if (p.dev && addr >= p.base && addr + size <= p.base + p.size) {
            p.last = g.cur_frame;
            return p.dev + (addr - p.base);
        }
    return 0;
}

// ================================================================ mémoire globale des calculs (LDG/STG/ATOMG)
// Un calcul lit et écrit la mémoire du jeu par adresse : celles de ses tampons, données dans la banque 0, et des
// pointeurs rangés dans les données du jeu (lumière du brouillard). Sa table (GTAB, glsl.py) liste des fenêtres
// importées ; une adresse hors de la table se lit à zéro. Jusqu'à la 1.0.2, tous les pools étaient importés en entier
// pour que tout pointeur tombe juste (9,3 Go). Maintenant :
//   * les plages des tampons du calcul sont importées avant lui (glob_fenetre) ;
//   * ses tampons uniformes et le début de ses tampons de stockage sont balayés : tout mot de 64 bits qui est une
//     adresse d'un pool NVN fait importer sa fenêtre (glob_balayer ; cas connu : pointeurs dans un tampon uniforme) ;
//   * une adresse que le shader ne trouve pas dans sa table est notée dans un tampon de retour (gxl_miss, glsl.py) :
//     sa fenêtre est importée pour les calculs suivants (glob_retour).
// Ces fenêtres sont gardées tant que leur pool vit et passent en tête de la table (78 entrées).

// Plages [début, fin) des pools NVN qui ont une mémoire, triées.
std::vector<std::pair<uint64_t, uint64_t>> nvn_pool_plages() {
    std::vector<std::pair<uint64_t, uint64_t>> v;
    {
        std::lock_guard<std::mutex> lk(nvn::g_pool.m);
        for (auto& [k, p] : nvn::g_pool.map)
            if (p.storage && p.size) v.push_back({p.storage, p.storage + p.size});
    }
    std::sort(v.begin(), v.end());
    return v;
}

// Fenêtre importée qui couvre la plage, marquée « calcul » (nullptr : hors des pools, ou import refusé).
PoolBuf* glob_fenetre(uint64_t addr, uint64_t size) {
    if (!addr) return nullptr;
    PoolBuf* p = find_import(addr, size ? size : 4);
    if (p) p->calc = true;
    return p;
}

// Balaye les `max` premiers octets d'un tampon du calcul : chaque mot de 64 bits qui tombe dans un pool NVN est pris
// pour un pointeur, et sa fenêtre est importée.
void glob_balayer(const nvn::Range& r, uint64_t max, const std::vector<std::pair<uint64_t, uint64_t>>& plages) {
    if (!r.addr || r.size < 8 || plages.empty()) return;
    // un même tampon n'est balayé qu'une fois par seconde : le balayage sert surtout au premier calcul qui le lit (une
    // adresse apparue depuis est rattrapée par le tampon de retour). Balayé à chaque calcul, il coûtait des images.
    static std::unordered_map<uint64_t, uint64_t> vus;   // tampon → image du dernier balayage
    if (vus.size() > 8192) vus.clear();
    uint64_t& vu = vus[r.addr ^ (r.size << 40)];
    if (vu && g.cur_frame - vu < 60) return;
    vu = g.cur_frame + 1;
    const uint64_t debut = (r.addr + 7) & ~7ull;
    uint64_t n = std::min(r.size - (debut - r.addr), max) & ~7ull;
    if (!n || !mem_valid(debut, n)) return;
    const uint64_t lo = plages.front().first, hi = plages.back().second;
    for (uint64_t o = 0; o < n; o += 8) {
        uint64_t v;
        memcpy(&v, (const void*)GPTR(debut + o), 8);
        if (v < lo || v >= hi) continue;
        auto it = std::upper_bound(plages.begin(), plages.end(), std::make_pair(v, UINT64_MAX));
        if (it == plages.begin()) continue;
        --it;
        if (v < it->second) glob_fenetre(v & ~3ull, 8);
    }
}

// Adresses que les calculs n'ont pas trouvées dans leur table (tampon de retour écrit par gxl_miss) : leur fenêtre
// est importée, ou marquée « calcul » si elle existait sans tenir dans la table.
void glob_retour() {
    if (!g.fb_ptr) return;
    const uint32_t n = std::min<uint32_t>(g.fb_ptr[0], 255);
    if (!n) return;
    uint64_t a[255];
    memcpy(a, g.fb_ptr + 2, 8ull * n);
    g.fb_ptr[0] = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (a[i] < 0x10000) continue;
        const bool connu = import_existant(a[i] & ~3ull, 4) != nullptr;
        PoolBuf* p = glob_fenetre(a[i] & ~3ull, 4);
        if (g.glob_retours++ < 24)
            HLOG("vk", "compute: address 0x%llx missing from its table → %s", (unsigned long long)a[i],
                 !p ? "outside the game pools (reads as zero)" : connu ? "window already imported, moved to the head of the table"
                                                                      : "window imported for the following computes");
    }
}

// Tampon de retour : { u32 nombre, u32 -, u64 adresses[255] }, lu par le processeur, écrit par les shaders de calcul
// à travers son adresse GPU (donnée dans la table GTAB).
void glob_creer_retour() {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = 4096;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    if (vkCreateBuffer(g.dev, &bi, nullptr, &g.fb_buf) != VK_SUCCESS) return;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(g.dev, g.fb_buf, &mr);
    VkMemoryAllocateFlagsInfo maf{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    maf.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.pNext = &maf;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    void* ptr = nullptr;
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(g.dev, &ai, nullptr, &g.fb_mem) != VK_SUCCESS ||
        vkBindBufferMemory(g.dev, g.fb_buf, g.fb_mem, 0) != VK_SUCCESS ||
        vkMapMemory(g.dev, g.fb_mem, 0, VK_WHOLE_SIZE, 0, &ptr) != VK_SUCCESS) {
        HLOG("vk", "compute readback buffer unavailable: addresses missing from the tables will not be recovered");
        return;
    }
    memset(ptr, 0, 4096);
    g.fb_ptr = (uint32_t*)ptr;
    VkBufferDeviceAddressInfo dai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    dai.buffer = g.fb_buf;
    g.fb_dev = vkGetBufferDeviceAddress(g.dev, &dai);
}

// Pools en entier (imports_entiers : memory_saver = false sous Windows) : comme jusqu'à la 1.0.2, tous les pools NVN
// sont importés en entier au premier calcul à mémoire globale, puis à chaque nouveau pool.
void import_all_pools() {
    const auto v = nvn_pool_plages();
    static size_t last = 0;
    if (v.size() == last) return;
    last = v.size();
    for (auto& [a, e] : v) find_import(a, 4);
}

void imports_init() {
    glob_creer_retour();
    if (imports_entiers()) {
        HLOG("vk", "game memory imports: memory saver off (recomp.ini), whole pools as in 1.0.2, no budget");
        return;
    }
    if (!settings().memory_saver) {
        HLOG("vk", "game memory imports: memory saver off (recomp.ini), windows of %llu MB on demand (whole pools up "
                   "to %llu MB), no budget; RECOMP_IMPORT_WHOLE=1 for whole pools as in 1.0.2",
             (unsigned long long)(IMPORT_CELL >> 20), (unsigned long long)(IMPORT_WHOLE_MAX >> 20));
        return;
    }
    HLOG("vk", "game memory imports: windows of %llu MB on demand (whole pools up to %llu MB), "
               "budget %.1f GB", (unsigned long long)(IMPORT_CELL >> 20), (unsigned long long)(IMPORT_WHOLE_MAX >> 20),
         import_budget() / 1073741824.0);
}

// Mémoire du processus et de la mémoire du jeu, pour le journal périodique.
// Diagnostic d'un pic du tas par défaut (RECOMP_MEM_MAP=1) : blocs occupés par classe de taille, et le début du contenu
// de quelques blocs des classes les plus lourdes (texte, code SPIR-V, flottants… : de quoi reconnaître leur
// propriétaire, notre code ou le pilote). Le tas est verrouillé pendant le parcours : le jeu se fige une à deux
// secondes, d'où le déclenchement seulement quand le tas a grossi de 512 Mo depuis la carte précédente.
#ifndef _WIN32
// Linux : pas de tas parcourable ni de carte VirtualQuery ; la mémoire du processus est dans ram_text
void tas_histogramme() {}
uint64_t tas_defaut_engage() { return 0; }
void mem_map_log(uint64_t frame) {
    HLOG("mem", "frame %llu, committed memory map: not available on Linux", (unsigned long long)frame);
}
#else
void tas_histogramme() {
    const HANDLE h = GetProcessHeap();
    if (!HeapLock(h)) return;
    Sleep(150);                      // les fils qui allouent viennent buter sur le verrou du tas
    dump_thread_stacks("heap spike");   // leurs piles disent qui demande la mémoire
    uint64_t n[40] = {}, o[40] = {};
    const uint8_t* ex[40][3] = {};
    size_t ext[40][3] = {};
    PROCESS_HEAP_ENTRY e{};
    while (HeapWalk(h, &e)) {
        if (!(e.wFlags & PROCESS_HEAP_ENTRY_BUSY)) continue;
        const size_t t = e.cbData;
        const int c = std::min(39, t ? 63 - __builtin_clzll(t) : 0);
        ex[c][n[c] % 3] = (const uint8_t*)e.lpData;   // les trois derniers vus de chaque classe
        ext[c][n[c] % 3] = t;
        n[c]++;
        o[c] += t;
    }
    std::vector<std::pair<uint64_t, int>> cl;
    for (int c = 0; c < 40; c++)
        if (o[c]) cl.push_back({o[c], c});
    std::sort(cl.rbegin(), cl.rend());
    for (size_t i = 0; i < cl.size() && i < 6; i++) {
        const int c = cl[i].second;
        HLOG("mem", "  default heap, blocks of 2^%d bytes and more: %llu blocks, %.0f MB", c, (unsigned long long)n[c],
             o[c] / 1048576.0);
        for (int k = 0; k < 3 && i < 3; k++) {
            if (!ex[c][k]) continue;
            char hex[3 * 40 + 1] = "", asc[41] = "";
            const size_t m = std::min<size_t>(40, ext[c][k]);
            for (size_t j = 0; j < m; j++) {
                snprintf(hex + 3 * j, 4, "%02x ", ex[c][k][j]);
                asc[j] = ex[c][k][j] >= 32 && ex[c][k][j] < 127 ? (char)ex[c][k][j] : '.';
            }
            asc[m] = 0;
            HLOG("mem", "    %p +%zu: %s|%s|", (const void*)ex[c][k], ext[c][k], hex, asc);
        }
    }
    HeapUnlock(h);
}

// Mémoire engagée du tas par défaut du processus (HeapSummary), en octets ; 0 si indisponible.
uint64_t tas_defaut_engage() {
    struct Resume { DWORD cb; SIZE_T alloue, engage, reserve, max; };
    static const auto resume = (BOOL(WINAPI*)(HANDLE, DWORD, Resume*))(void*)GetProcAddress(
        GetModuleHandleA("kernel32.dll"), "HeapSummary");
    Resume r{};
    r.cb = sizeof r;
    return resume && resume(GetProcessHeap(), 0, &r) ? r.engage : 0;
}

// RECOMP_MEM_MAP=1 : carte de la mémoire engagée du processus, écrite toutes les 600 images. Sert à savoir ce qui
// compte dans la mémoire validable de Windows en dehors de la mémoire du jeu : tas du runtime, pilote graphique, copies
// des ressources. Le parcours de l'espace d'adressage prend quelques dizaines de millisecondes : diagnostic seulement.
void mem_map_log(uint64_t frame) {
    struct Bloc { uint64_t base = 0, octets = 0; DWORD type = 0; };
    std::map<uint64_t, Bloc> blocs;   // par réservation (AllocationBase)
    uint64_t prive = 0, image = 0, mappe = 0, regions = 0;
    MEMORY_BASIC_INFORMATION mbi;
    for (uint64_t a = 0x10000; a < 0x7ffffffe0000ull && VirtualQuery((void*)a, &mbi, sizeof mbi);
         a = (uint64_t)mbi.BaseAddress + mbi.RegionSize) {
        if (mbi.State != MEM_COMMIT) continue;
        regions++;
        (mbi.Type == MEM_PRIVATE ? prive : mbi.Type == MEM_IMAGE ? image : mappe) += mbi.RegionSize;
        if (mbi.Type == MEM_IMAGE) continue;
        Bloc& bl = blocs[(uint64_t)mbi.AllocationBase];
        bl.base = (uint64_t)mbi.AllocationBase;
        bl.octets += mbi.RegionSize;
        bl.type = mbi.Type;
    }
    std::vector<Bloc> v;
    uint64_t petits = 0, moyens = 0, gros = 0;   // réservations de moins de 1 Mo, de 1 à 64 Mo, de plus de 64 Mo
    for (auto& [k, bl] : blocs) {
        v.push_back(bl);
        if (bl.type != MEM_PRIVATE) continue;
        (bl.octets < (1u << 20) ? petits : bl.octets < (64u << 20) ? moyens : gros) += bl.octets;
    }
    std::sort(v.begin(), v.end(), [](const Bloc& x, const Bloc& y) { return x.octets > y.octets; });
    HLOG("mem", "frame %llu, committed memory map: private %.2f GB (reservations under 1 MB: %.2f GB, 1 to 64 MB: %.2f GB, "
                "over 64 MB: %.2f GB), mapped %.2f GB, images %.2f GB; %llu regions, %zu reservations",
         (unsigned long long)frame, prive / 1073741824.0, petits / 1073741824.0, moyens / 1073741824.0,
         gros / 1073741824.0, mappe / 1073741824.0, image / 1073741824.0, (unsigned long long)regions, blocs.size());
    for (size_t i = 0; i < v.size() && i < 8; i++)
        HLOG("mem", "  0x%012llx: %8.1f MB %s", (unsigned long long)v[i].base, v[i].octets / 1048576.0,
             v[i].type == MEM_PRIVATE ? "private" : "mapped");
    // réservations privées de 1 à 64 Mo, par taille arrondie au Mo : les 8 tailles qui pèsent le plus
    std::map<uint64_t, std::pair<uint64_t, uint64_t>> tailles;   // Mo → (nombre, octets)
    for (auto& bl : v)
        if (bl.type == MEM_PRIVATE && bl.octets >= (1u << 20) && bl.octets < (64u << 20)) {
            auto& t = tailles[(bl.octets + (1u << 19)) >> 20];
            t.first++, t.second += bl.octets;
        }
    std::vector<std::pair<uint64_t, std::pair<uint64_t, uint64_t>>> tv(tailles.begin(), tailles.end());
    std::sort(tv.begin(), tv.end(), [](auto& x, auto& y) { return x.second.second > y.second.second; });
    std::string txt;
    for (size_t i = 0; i < tv.size() && i < 8; i++) {
        char b[64];
        snprintf(b, sizeof b, "%s%llu MB x %llu", i ? ", " : "", (unsigned long long)tv[i].first, (unsigned long long)tv[i].second.first);
        txt += b;
    }
    HLOG("mem", "  private reservations of 1 to 64 MB by size: %s", txt.c_str());
    {   // tas du processus : le tas par défaut sert à malloc et à new (runtime) ; les autres sont créés par des DLL
        // (pilote graphique, Windows). HeapSummary lit les segments sans parcourir les blocs.
        struct Resume { DWORD cb; SIZE_T alloue, engage, reserve, max; };
        static const auto resume = (BOOL(WINAPI*)(HANDLE, DWORD, Resume*))(void*)GetProcAddress(
            GetModuleHandleA("kernel32.dll"), "HeapSummary");
        HANDLE tas[256];
        const DWORD nt = GetProcessHeaps(256, tas);
        std::vector<std::pair<SIZE_T, std::string>> lignes;
        SIZE_T total = 0, defaut = 0;
        for (DWORD i = 0; resume && i < nt && i < 256; i++) {
            Resume r{};
            r.cb = sizeof r;
            if (!resume(tas[i], 0, &r)) continue;
            total += r.engage;
            if (tas[i] == GetProcessHeap()) defaut = r.engage;
            char t2[112];
            snprintf(t2, sizeof t2, "%s%.0f MB committed (%.0f allocated)", tas[i] == GetProcessHeap() ? "default heap " : "",
                     r.engage / 1048576.0, r.alloue / 1048576.0);
            lignes.push_back({r.engage, t2});
        }
        std::sort(lignes.begin(), lignes.end(), [](auto& x, auto& y) { return x.first > y.first; });
        std::string ht;
        for (size_t i = 0; i < lignes.size() && i < 5; i++) ht += (i ? "; " : "") + lignes[i].second;
        HLOG("mem", "  heaps: %lu, %.0f MB committed in all; largest: %s", nt, total / 1048576.0,
             resume ? ht.c_str() : "HeapSummary unavailable");
        static SIZE_T defaut_vu = 0;
        if (defaut_vu && defaut > defaut_vu + (512ull << 20)) tas_histogramme();
        defaut_vu = defaut;
    }
    {   // part du runtime dans ce tas (operator new, host_main.cpp) et tailles allouées depuis la carte précédente
        static uint64_t n0[40], o0[40];
        uint64_t n1[40], o1[40];
        int64_t vivants = 0;
        cpp_heap_stats(&vivants, n1, o1);
        std::vector<std::pair<uint64_t, int>> cl;
        for (int c = 0; c < 40; c++)
            if (o1[c] > o0[c]) cl.push_back({o1[c] - o0[c], c});
        std::sort(cl.rbegin(), cl.rend());
        std::string ct;
        for (size_t i = 0; i < cl.size() && i < 6; i++) {
            char t3[96];
            const int c = cl[i].second;
            snprintf(t3, sizeof t3, "%s%llu x %s%llu %s = %.0f MB", i ? ", " : "", (unsigned long long)(n1[c] - n0[c]),
                     c >= 20 ? ">=" : ">=", (unsigned long long)(c >= 20 ? 1ull << (c - 20) : c >= 10 ? 1ull << (c - 10) : 1ull << c),
                     c >= 20 ? "MB" : c >= 10 ? "KB" : "B", cl[i].first / 1048576.0);
            ct += t3;
        }
        HLOG("mem", "  runtime C++ heap: %.0f MB live; allocated since the previous map: %s", vivants / 1048576.0, ct.c_str());
        memcpy(n0, n1, sizeof n0);
        memcpy(o0, o1, sizeof o0);
    }
    if (vrai_vkAllocateMemory) {
        std::lock_guard<std::mutex> lk(g_vk_suivi.m);
        std::map<uint64_t, std::pair<uint64_t, uint64_t>> gpu;   // tailles des allocations dédiées au GPU
        for (auto& [h, e] : g_vk_suivi.vivants)
            if (e.second == 0) {
                auto& t = gpu[(e.first + (1u << 19)) >> 20];
                t.first++, t.second += e.first;
            }
        std::vector<std::pair<uint64_t, std::pair<uint64_t, uint64_t>>> gv(gpu.begin(), gpu.end());
        std::sort(gv.begin(), gv.end(), [](auto& x, auto& y) { return x.second.second > y.second.second; });
        std::string gt;
        for (size_t i = 0; i < gv.size() && i < 8; i++) {
            char b[64];
            snprintf(b, sizeof b, "%s%llu MB x %llu", i ? ", " : "", (unsigned long long)gv[i].first, (unsigned long long)gv[i].second.first);
            gt += b;
        }
        HLOG("mem", "  Vulkan allocations: GPU %.0f MB in %llu, host-visible %.0f MB in %llu, imported %.0f MB in %llu; GPU by "
                    "size: %s", g_vk_suivi.octets[0] / 1048576.0, (unsigned long long)g_vk_suivi.nombre[0],
             g_vk_suivi.octets[1] / 1048576.0, (unsigned long long)g_vk_suivi.nombre[1], g_vk_suivi.octets[2] / 1048576.0,
             (unsigned long long)g_vk_suivi.nombre[2], gt.c_str());
        HLOG("mem", "  images: %zu alive (%.0f MB orphaned), %zu awaiting destruction, %zu staging buffers pending; "
                    "texture-set writes: %llu in %llu calls",
             g.images.size(), g.unref_bytes / 1048576.0, g.dead_images.size() + g.dead_zombie.size(), g.staging.size(),
             (unsigned long long)g.tex_writes, (unsigned long long)g.tex_write_calls);
        // Textures envoyées au GPU dont les données restent aussi dans la mémoire du jeu (sur la console, c'est la même
        // mémoire) : ce que rendre ces pages à Windows ferait gagner au plus. « pages entières » : les pages de 4 Ko
        // entièrement couvertes par une texture (une page partagée avec d'autres données ne peut pas être rendue).
        uint64_t src = 0, pages = 0, nsrc = 0;
        std::vector<std::pair<uint64_t, uint64_t>> plages;
        for (auto& [k, im] : g.images)
            if (im.initialized && im.packaged && im.src_bytes && im.addr) {
                src += im.src_bytes;
                nsrc++;
                plages.push_back({im.addr, im.addr + im.src_bytes});
            }
        std::sort(plages.begin(), plages.end());
        uint64_t fin_vue = 0;   // (les images qui partagent une adresse ne sont comptées qu'une fois)
        for (auto& [a0, a1] : plages) {
            const uint64_t d = std::max((a0 + 0xfff) & ~0xfffull, fin_vue), f = a1 & ~0xfffull;
            if (f > d) pages += f - d, fin_vue = f;
        }
        RelStats rs{};
        mem_release_stats(&rs);
        HLOG("mem", "  texture data kept in game memory after upload: %.0f MB for %llu textures (%.0f MB in whole pages); "
                    "%.0f MB of game memory released to Windows after upload",
             src / 1048576.0, (unsigned long long)nsrc, pages / 1048576.0, rs.rendus / 1048576.0);
    }
}

#endif  // _WIN32

std::string ram_text() {
    PROCESS_MEMORY_COUNTERS pmc{};
    pmc.cb = sizeof pmc;
    K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc);
    uint64_t blocs = 0, octets = 0, reserves = 0;
    mem_lazy_stats(&blocs, &octets, &reserves);
    size_t calc = 0;
    for (auto& p : g.pools) calc += p.calc;
    char b[400];
    snprintf(b, sizeof b,
             "%.2f GB in RAM, %.2f GB committed; game memory: %.2f GB reserved on demand, %.2f GB committed at first "
             "access; imports: %.0f MB in %zu windows (%zu for computes), %llu released, %llu refusals",
             pmc.WorkingSetSize / 1073741824.0, pmc.PagefileUsage / 1073741824.0, reserves / 1073741824.0,
             octets / 1073741824.0, g.imported / 1048576.0, g.pools.size(), calc, (unsigned long long)g.imports_evinces,
             (unsigned long long)g.imports_refuses);
    return b;
}

// ================================================================ blocages GPU
// Un shader traduit qui boucle sans fin bloque le GPU : Windows le réinitialise au bout de ≈ 2 s (TDR)
// et le périphérique Vulkan est perdu (toutes les images suivantes sont noires, les relectures nulles).
// On le signale avec les shaders du lot fautif (* = jamais menés à terme auparavant : suspects).
// Chaque shader porte le numéro du lot où il est déjà noté (ShaderMod::lot) : la recherche de son nom dans le lot, faite
// deux fois par dessin jusqu'au 2026-11-12, ne se fait plus qu'à son premier dessin du lot. g_lot_gen change quand le lot
// repart à vide (submit_cb).
uint64_t g_lot_gen = 1;
void note_shader(const ShaderMod* m) {
    if (!m || m->lot == g_lot_gen) return;
    m->lot = g_lot_gen;
    if (std::find(g.batch.begin(), g.batch.end(), m->hash) == g.batch.end()) g.batch.push_back(m->hash);
}
uint64_t gpu_done_serial();
std::string batch_desc() {   // shaders des soumissions pas encore terminées et de l'enregistrement en cours
    std::vector<std::string> all;
    const uint64_t done = gpu_done_serial();
    for (auto& sl : g.slots)
        if (sl.serial > done) all.insert(all.end(), sl.batch.begin(), sl.batch.end());
    all.insert(all.end(), g.batch.begin(), g.batch.end());
    std::sort(all.begin(), all.end());
    all.erase(std::unique(all.begin(), all.end()), all.end());
    std::string s;
    int n = 0;
    for (auto& h : all)
        if (!g.done_shaders.count(h) && n++ < 32) s += " " + h + "*";
    for (auto& h : all)
        if (g.done_shaders.count(h) && n++ < 48) s += " " + h;
    if (n > 48) s += " …";
    return s;
}
// RECOMP_GPU_DIAG : marqueur NVIDIA k (1…) dans le lot en cours
void mark(const std::string& desc) {
    if (!g.checkpoints || !vkCmdSetCheckpointNV) return;
    g.marks.push_back(desc);
    vkCmdSetCheckpointNV(g.cb, (const void*)(uintptr_t)g.marks.size());
}
void report_lost() {
    if (g.checkpoints && vkGetQueueCheckpointDataNV) {
        uint32_t n = 0;
        vkGetQueueCheckpointDataNV(g.q, &n, nullptr);
        std::vector<VkCheckpointDataNV> cd(n, VkCheckpointDataNV{VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV});
        vkGetQueueCheckpointDataNV(g.q, &n, cd.data());
        HLOG("vk", "markers: %u read out of %zu placed in the batch", n, g.marks.size());
        for (auto& c : cd) {
            size_t k = (size_t)(uintptr_t)c.pCheckpointMarker;
            HLOG("vk", "  last marker at stage 0x%x: #%zu '%s'", (unsigned)c.stage, k,
                 k && k <= g.marks.size() ? g.marks[k - 1].c_str() : "?");
        }
    }
    if (g.device_fault && vkGetDeviceFaultInfoEXT) {
        VkDeviceFaultCountsEXT fc{VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
        VkResult r = vkGetDeviceFaultInfoEXT(g.dev, &fc, nullptr);
        HLOG("vk", "fault report: %d (%u addresses, %u vendor)", (int)r, fc.addressInfoCount, fc.vendorInfoCount);
        std::vector<VkDeviceFaultAddressInfoEXT> ai(fc.addressInfoCount);
        std::vector<VkDeviceFaultVendorInfoEXT> vi(fc.vendorInfoCount);
        fc.vendorBinarySize = 0;
        VkDeviceFaultInfoEXT fi{VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
        fi.pAddressInfos = ai.empty() ? nullptr : ai.data();
        fi.pVendorInfos = vi.empty() ? nullptr : vi.data();
        r = vkGetDeviceFaultInfoEXT(g.dev, &fc, &fi);
        HLOG("vk", "GPU fault (%d): %s", (int)r, fi.description);
        for (auto& a : ai)
            HLOG("vk", "  address (type %d): 0x%llx, precision 0x%llx", (int)a.addressType, (unsigned long long)a.reportedAddress,
                 (unsigned long long)a.addressPrecision);
        for (auto& v : vi)
            HLOG("vk", "  vendor: %s (code 0x%llx, data 0x%llx)", v.description, (unsigned long long)v.vendorFaultCode,
                 (unsigned long long)v.vendorFaultData);
    }
}
void check_vk(VkResult r, const char* where) {
    if (r == VK_ERROR_DEVICE_LOST && !g.lost) {
        g.lost = true;
        HLOG("vk", "DEVICE LOST (%s, frame %llu); shaders in the batch (* = never completed before):%s", where,
             (unsigned long long)g.cur_frame, batch_desc().c_str());
        report_lost();
    }
}
// valeur du sémaphore chronologique atteinte par le GPU (toutes les soumissions jusqu'à elle sont finies)
uint64_t gpu_done_serial() {
    uint64_t v = 0;
    if (g.timeline && vkGetSemaphoreCounterValue(g.dev, g.timeline, &v) != VK_SUCCESS) return ~0ull;   // périphérique perdu
    return v;
}
std::atomic<uint64_t> g_wait_us{0};   // RECOMP_PERF : attentes du GPU par le thread de traduction
// Attend que le GPU ait fini la soumission `val` (et toutes les précédentes : un signal de sémaphore couvre
// tout le travail soumis avant lui sur la file).
void wait_serial(uint64_t val, const char* where) {
    if (!val || g.lost) return;
    Phase ph("waiting for the graphics card to finish a submission");
    auto t0 = std::chrono::steady_clock::now();
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &g.timeline;
    wi.pValues = &val;
    VkResult r;
    bool hung = false;
    while ((r = vkWaitSemaphores(g.dev, &wi, 1000000000ull)) == VK_TIMEOUT)
        if (!g.hang_logged) {
            g.hang_logged = hung = true;
            HLOG("vk", "GPU not responding for 1 s (%s, frame %llu, last program '%s'); shaders in the batch (* = never completed before):%s",
                 where, (unsigned long long)g.cur_frame, g.last_label.c_str(), batch_desc().c_str());
            report_lost();   // marqueurs atteints pendant le blocage
        }
    if (hung) {
        HLOG("vk", "stuck wait ended: result %d", (int)r);
        report_lost();
    }
    check_vk(r, where);
    if (r == VK_SUCCESS && !hung) {
        for (auto& sl : g.slots)
            if (sl.serial && sl.serial <= val) {
                for (auto& h : sl.batch) g.done_shaders.insert(h);
                sl.batch.clear();
            }
        if (val >= g.submitted) g.marks.clear();   // plus rien en vol : numéros de marqueurs libres
    }
    g_wait_us += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    g_fw.gpu_wait_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

// ================================================================ descripteurs factices
// Les tableaux du jeu 2 sont « partiellement liés » : un emplacement jamais écrit puis lu par un
// shader (identifiant hors pool, texture 2D lue en 3D par une traduction fautive…) fait lire au GPU
// l'adresse 0 : faute de page, réinitialisation du GPU (TDR) et périphérique perdu, constaté à la
// cinématique. Tous les emplacements reçoivent donc d'abord une image 1×1 noire du bon type et un
// échantillonneur par défaut ; les vraies liaisons les remplacent ensuite.
void barrier_all();
VkSampler get_sampler(const nvn::SamplerInfo& s);
VkImage dummy_image(VkImageType type, uint32_t layers, bool cube, VkDeviceMemory* mem,
                    VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    ci.imageType = type;
    ci.format = fmt;
    ci.extent = {1, 1, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = layers;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    const bool is_depth = (fmt == VK_FORMAT_D16_UNORM);
    // depth : pas de STORAGE (optimalTilingFeatures de D16_UNORM ne l'a pas sur Metal — VUID-VkImageCreateInfo-usage-00964)
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | (is_depth ? 0 : VK_IMAGE_USAGE_STORAGE_BIT);
    VkImage img = VK_NULL_HANDLE;
    if (vkCreateImage(g.dev, &ci, nullptr, &img) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(g.dev, img, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(g.dev, &ai, nullptr, mem) != VK_SUCCESS) {
        vkDestroyImage(g.dev, img, nullptr);
        return VK_NULL_HANDLE;
    }
    if (vkBindImageMemory(g.dev, img, *mem, 0) != VK_SUCCESS) {
        vkDestroyImage(g.dev, img, nullptr);
        vkFreeMemory(g.dev, *mem, nullptr);
        return VK_NULL_HANDLE;
    }
    // UNDEFINED → GENERAL puis noir transparent
    VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    ib.srcStageMask = ib.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    ib.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = img;
    ib.subresourceRange = {fmt == VK_FORMAT_D16_UNORM ? (VkImageAspectFlags)VK_IMAGE_ASPECT_DEPTH_BIT
                                                      : (VkImageAspectFlags)VK_IMAGE_ASPECT_COLOR_BIT,
                           0, 1, 0, layers};
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &ib;
    vkCmdPipelineBarrier2(g.cb, &di);
    if (is_depth) {
        VkClearDepthStencilValue ds{0.0f, 0};   // depth-only : ClearColorImage est invalide (VUID-00007/02498, Metal rejette)
        vkCmdClearDepthStencilImage(g.cb, img, VK_IMAGE_LAYOUT_GENERAL, &ds, 1, &ib.subresourceRange);
    } else {
        VkClearColorValue c{};
        vkCmdClearColorImage(g.cb, img, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &ib.subresourceRange);
    }
    barrier_all();   // effacement ordonné avant tout usage (voir image_to_general)
    return img;
}
VkImageView dummy_view(VkImage img, VkImageViewType vt, uint32_t layers, VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM) {
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img;
    vi.viewType = vt;
    vi.format = fmt;
    vi.subresourceRange = {fmt == VK_FORMAT_D16_UNORM ? (VkImageAspectFlags)VK_IMAGE_ASPECT_DEPTH_BIT
                                                     : (VkImageAspectFlags)VK_IMAGE_ASPECT_COLOR_BIT,
                           0, 1, 0, layers};
    VkImageView v = VK_NULL_HANDLE;
    vkCreateImageView(g.dev, &vi, nullptr, &v);
    return v;
}
// Vues factices conservées : les emplacements du jeu de textures y sont remis quand leur image est
// détruite (drop_images) — sinon ils garderaient une poignée libérée, lue par tout accès divergent.
VkImageView g_sv[7] = {};
VkImageView g_sv_depth = VK_NULL_HANDLE;   // miroir profondeur (liaison 9) : format depth, pas couleur
// correspondance descripteur ↔ vue : (liaison << 20 | élément) ↔ vue écrite, pour la remise au factice
std::unordered_map<uint64_t, VkImageView> g_slot_vue;
std::unordered_map<VkImageView, std::set<uint64_t>> g_vue_slots;
// vue factice d'une liaison : échantillonnées 0..6 par dimension, miroir 9 en depth, stockage comme le préremplissage
VkImageView vue_factice(uint32_t binding) {
    if (binding < 7) return g_sv[binding];
    if (binding == 9) return g_sv_depth ? g_sv_depth : g_sv[1];
    if (binding == 10) return g_sv[0];
    if (binding == 12) return g_sv[4];
    if (binding == 13) return g_sv[1];
    if (binding == 14) return g_sv[5];
    if (binding == 15) return g_sv[2];
    return g_sv[1];
}

bool fill_dummy_descriptors() {   // dans un tampon de commandes en cours d'enregistrement
    // Les identifiants non publiés doivent tous sélectionner le sampler factice (slot 0).
    vkCmdFillBuffer(g.cb, g.smtbuf, 0, VK_WHOLE_SIZE, 0);
    VkDeviceMemory m1{}, m2{}, m3{}, mc{};
    VkImage i1 = dummy_image(VK_IMAGE_TYPE_1D, 1, false, &m1), i2 = dummy_image(VK_IMAGE_TYPE_2D, 1, false, &m2),
            i3 = dummy_image(VK_IMAGE_TYPE_3D, 1, false, &m3), ic = dummy_image(VK_IMAGE_TYPE_2D, 6, true, &mc);
    if (!i1 || !i2 || !i3 || !ic) {
        HLOG("vk", "dummy images impossible: texture set not prefilled");
        return false;
    }
    barrier_all();
    // échantillonnées (0 1D, 1 2D, 2 3D, 3 Cube, 4 1DArray, 5 2DArray, 6 CubeArray)
    VkImageView sv[7] = {dummy_view(i1, VK_IMAGE_VIEW_TYPE_1D, 1),       dummy_view(i2, VK_IMAGE_VIEW_TYPE_2D, 1),
                         dummy_view(i3, VK_IMAGE_VIEW_TYPE_3D, 1),       dummy_view(ic, VK_IMAGE_VIEW_TYPE_CUBE, 6),
                         dummy_view(i1, VK_IMAGE_VIEW_TYPE_1D_ARRAY, 1), dummy_view(i2, VK_IMAGE_VIEW_TYPE_2D_ARRAY, 1),
                         dummy_view(ic, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, 6)};
    // miroir profondeur : une vraie image depth — sample_compare y est conforme, contrairement à une vue couleur
    VkDeviceMemory md{};
    VkImage idepth = dummy_image(VK_IMAGE_TYPE_2D, 1, false, &md, VK_FORMAT_D16_UNORM);
    VkImageView svd = idepth ? dummy_view(idepth, VK_IMAGE_VIEW_TYPE_2D, 1, VK_FORMAT_D16_UNORM) : VK_NULL_HANDLE;
    const VkSampler smp = get_sampler(nvn::SamplerInfo{});
    if (!smp || std::any_of(std::begin(sv), std::end(sv), [](auto v) { return !v; })) {
        HLOG("vk", "dummy sampler or image view unavailable: texture set not prefilled");
        return false;
    }
    if (!svd) {
        HLOG("vk", "depth dummy image unavailable: binding 9 prefill falls back to the color dummy");
        svd = sv[1];
    }
    for (int k = 0; k < 7; k++) g_sv[k] = sv[k];
    g_sv_depth = svd;
    std::vector<VkDescriptorImageInfo> ii(TEX_MAX);
    for (uint32_t k = 0; k < 7; k++) {
        for (auto& x : ii) x = {VK_NULL_HANDLE, sv[k], VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet ws{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        ws.dstSet = g.texset;
        ws.dstBinding = k;
        ws.descriptorCount = TEX_MAX;
        ws.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        ws.pImageInfo = ii.data();
        vkUpdateDescriptorSets(g.dev, 1, &ws, 0, nullptr);
    }
    // miroir profondeur (liaison 9) : contenu factice au format depth — conforme pour sample_compare
    for (auto& x : ii) x = {VK_NULL_HANDLE, svd, VK_IMAGE_LAYOUT_GENERAL};
    {
        VkWriteDescriptorSet ws{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        ws.dstSet = g.texset;
        ws.dstBinding = 9;
        ws.descriptorCount = TEX_MAX;
        ws.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        ws.pImageInfo = ii.data();
        vkUpdateDescriptorSets(g.dev, 1, &ws, 0, nullptr);
    }
    // stockage (10 1D, 12 1DArray, 13 2D, 14 2DArray, 15 3D)
    struct { uint32_t b; VkImageView v; } st[] = {{10, sv[0]}, {12, sv[4]}, {13, sv[1]}, {14, sv[5]}, {15, sv[2]}};
    for (auto& s : st) {
        for (auto& x : ii) x = {VK_NULL_HANDLE, s.v, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet ws{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        ws.dstSet = g.texset;
        ws.dstBinding = s.b;
        ws.descriptorCount = TEX_MAX;
        ws.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        ws.pImageInfo = ii.data();
        vkUpdateDescriptorSets(g.dev, 1, &ws, 0, nullptr);
    }
    // échantillonneurs (8) : tableau compact prérempli de l'échantillonneur par défaut ; l'emplacement 0
    // le reste pour toujours (les attributions commencent à 1), les identifiants non traduits y aboutissent
    std::vector<VkDescriptorImageInfo> si(SAMP_COMPACT, VkDescriptorImageInfo{smp, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED});
    VkWriteDescriptorSet ws{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    ws.dstSet = g.texset;
    ws.dstBinding = 8;
    ws.descriptorCount = SAMP_COMPACT;
    ws.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    ws.pImageInfo = si.data();
    vkUpdateDescriptorSets(g.dev, 1, &ws, 0, nullptr);
    HLOG("vk", "texture set prefilled: %u slots × 13 arrays + %u dummy samplers", TEX_MAX, SAMP_COMPACT);
    g.smp_slot[(uint64_t)smp] = 0;   // les échantillonneurs de paramètres par défaut aboutissent à l'emplacement 0
    return true;
}

#ifdef __APPLE__
bool init_dummy_descriptors() {
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKCHK(vkBeginCommandBuffer(g.cb, &bi));
    if (!fill_dummy_descriptors()) return false;
    VKCHK(vkEndCommandBuffer(g.cb));
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g.cb;
    VKCHK(vkQueueSubmit(g.q, 1, &si, VK_NULL_HANDLE));
    VKCHK(vkDeviceWaitIdle(g.dev));
    g.dummies = true;
    return true;
}
#endif

// ================================================================ commandes
// Nouvel enregistrement : emplacement suivant, réutilisé quand le GPU a fini sa soumission précédente.
// Tampons de transit des textures : un par texture envoyée, de la taille de la texture, en mémoire du PC. Ils
// n'étaient rendus qu'à la réutilisation de leur emplacement (6 soumissions plus tard), et rien ne bornait ceux d'un
// même enregistrement : un changement de scène envoie 1 à 2 Go de textures en quelques images, et la mémoire engagée
// du jeu faisait un saut d'autant (mesuré le 2026-11-11 : 11,8 → 13,4 Go en 20 s, 1,6 Go de blocs de 1 à 64 Mo ; sur
// un PC à court de mémoire, c'est là que le jeu s'arrêtait). Ils sont maintenant rendus dès que le GPU a fini la
// soumission qui les lit, et borner_transit soumet et attend dès que l'enregistrement en cours en porte plus de
// 256 Mo.
std::atomic<uint64_t> g_transit_libre_ns{0};   // RECOMP_PERF : temps passé à rendre les tampons de transit

// Réserve de tampons de transit des envois de textures (2026-11-12). Créer puis détruire un tampon par texture
// envoyée coûtait ≈ 1 s sur 7 min de partie en 1440p (vkAllocateMemory, vkFreeMemory, en pics aux changements de
// scène). Les tampons ont maintenant une taille en puissance de 2 (de 64 Ko à 64 Mo ; au-delà, un tampon à part,
// détruit après usage), sont projetés une fois, et reviennent à la réserve quand le GPU a fini de les lire. La
// réserve garde 128 Mo au plus (64 Mo sous 5 Go validables libres) ; un tampon qui n'a pas resservi depuis 600 images
// est détruit, et toute la réserve quand Windows refuse de la mémoire au jeu ou que le PC a moins de 3 Go validables
// libres (g_memoire_niveau). Essai du 2026-11-12 (1440p) : 1 574 tampons repris pour 1 602 créés.
// RECOMP_NO_STAGING_POOL=1 : un tampon par envoi, comme avant.
struct TransitLibre { Vk::Staging s; uint64_t vu; };
std::vector<TransitLibre> g_transit_libres;
uint64_t g_transit_reserve = 0, g_transit_crees = 0, g_transit_repris = 0;
constexpr uint64_t TRANSIT_RESERVE_MAX = 128ull << 20, TRANSIT_CLASSE_MAX = 64ull << 20;
// Réserve agrandie (2026-11-18, run 22) : un changement de scène envoie 200 à 300 Mo d'un coup ; avec 128 Mo de réserve
// et les tampons de plus de 64 Mo créés puis détruits à chaque envoi, l'essentiel des envois écrivait dans de la
// mémoire neuve (désentrelacement 34 à 57 ms quel que soit le nombre de fils) et vkFreeMemory coûtait jusqu'à 31 ms.
// Au niveau de mémoire 0 (plus de 5 Go validables libres) : réserve de 512 Mo, classes jusqu'à 256 Mo, tampons gardés
// 10 min sans resservir (600 images avant : la réserve était vide au chargement suivant). Niveaux 1 et 2 : inchangés.
// RECOMP_STAGING_POOL_MB=n : réserve de n Mo au niveau 0 (128 : comportement d'avant pour la taille).
constexpr uint64_t TRANSIT_CLASSE_ABS = 256ull << 20;
uint64_t transit_reserve_n0() {
    static const uint64_t v = [] {
        return (uint64_t)std::max(0, settings().staging_pool_mb) << 20;   // recomp.ini ou RECOMP_STAGING_POOL_MB
    }();
    return v;
}
// Mémoire validable libre du PC, relevée toutes les 60 images (memory_saver) : 0 au-delà de 5 Go, 1 sous 5 Go, 2 sous
// 3 Go — les mêmes seuils que le cache des images sans objet. Les parties de l'utilisateur tournent souvent au niveau
// 1 (≈ 2 à 3 Go libres en jeu) : à ce niveau, la réserve et la file des rendus différés sont réduites, pas vidées.
int g_memoire_niveau = 0;
uint64_t arene_octets();
// Hystérésis (2026-11-20, revue de la PR) : le niveau descend dès que la mémoire libre passe sous un seuil, mais ne
// remonte qu'avec une marge au-dessus : 3,5 Go pour quitter le niveau 2 ; pour revenir au niveau 0, 5 Go plus la taille
// de l'arène de transit plus 0,25 Go. Sans marge, près de 5 Go, l'arène se recréait (512 Mo pris), faisait repasser le
// PC sous 5 Go, était détruite, et ainsi de suite toutes les ~10 s ; la réserve de tampons changeait de taille avec.
// Avec la marge, l'arène recréée laisse encore au moins 5,25 Go libres. RECOMP_MEM_NO_HYSTERESIS=1 : sans marge.
void memoire_niveau_suivre(double libre) {
    static const bool sans_marge = getenv("RECOMP_MEM_NO_HYSTERESIS") != nullptr;
    const int brut = libre < 3.0 ? 2 : libre < 5.0 ? 1 : 0;
    if (sans_marge || brut >= g_memoire_niveau) {
        g_memoire_niveau = brut;
        return;
    }
    int n = g_memoire_niveau;
    if (n == 2 && libre >= 3.5) n = 1;
    if (n == 1 && libre >= 5.25 + arene_octets() / 1073741824.0) n = 0;
    g_memoire_niveau = n;
}
uint64_t transit_reserve_max() { return g_memoire_niveau >= 2 ? 0 : g_memoire_niveau == 1 ? 64ull << 20 : transit_reserve_n0(); }
uint64_t transit_classe_max() { return g_memoire_niveau == 0 && transit_reserve_n0() > TRANSIT_RESERVE_MAX ? TRANSIT_CLASSE_ABS : TRANSIT_CLASSE_MAX; }
uint64_t transit_garde() { return g_memoire_niveau == 0 && transit_reserve_n0() > TRANSIT_RESERVE_MAX ? 36000 : 600; }

// Arène de transit préchauffée (E, 2026-11-18, run 26). Les envois vers un tampon de transit neuf payaient une faute de
// page par page de 4 Ko au premier contact (92 448 fautes pour 302 Mo au chargement de 31 s ; 97 % du temps des fils
// du désentrelacement sur le processeur) : 0,22 ms/Mo contre 0,13 en tampon repris. Au niveau de mémoire 0, un tampon
// unique de 512 Mo est créé dès la première image, et un fil de fond en touche chaque page avant qu'il serve ; les
// envois y prennent un morceau (grain de 64 Ko, meilleur ajustement, trous voisins fusionnés au retour), et la réserve
// d'avant ne sert plus que quand l'arène est pleine. L'arène est détruite (si vide) sous 5 Go validables libres ou quand
// Windows refuse de la mémoire, et recréée 600 images au plus tôt après le retour au niveau 0.
// RECOMP_NO_STAGING_ARENA=1 : pas d'arène ; RECOMP_STAGING_ARENA_MB=n : taille.
struct AreneTransit {
    VkBuffer b = VK_NULL_HANDLE;
    VkDeviceMemory m = VK_NULL_HANDLE;
    uint8_t* p = nullptr;
    uint64_t taille = 0, pris = 0, detruite = 0;
    std::map<uint64_t, uint64_t> trous;   // décalage → longueur
    std::atomic<bool> pret{false};
    bool echec = false;
};
AreneTransit g_arene;
constexpr uint64_t ARENE_GRAIN = 64ull << 10;
uint64_t arene_octets() {
    static const uint64_t v = [] {
        // recomp.ini (staging_arena_mb) ou RECOMP_STAGING_ARENA_MB / RECOMP_NO_STAGING_ARENA : -1 auto (512 Mo), 0 aucune
        const int mo = settings().staging_arena_mb;
        return (uint64_t)(mo < 0 ? 512ull : (uint64_t)mo) << 20;
    }();
    return v;
}
void arene_creer() {
    const uint64_t t = arene_octets();
    if (g_arene.b || g_arene.echec || !t || g_memoire_niveau != 0) return;
    if (g_arene.detruite && g.cur_frame < g_arene.detruite + 600) return;
    VkBuffer b;
    VkDeviceMemory m;
    if (!make_buffer(t, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                         VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &b, &m)) {
        g_arene.echec = true;
        HLOG("vk", "texture staging arena: %llu MB refused by the driver, pool only", (unsigned long long)(t >> 20));
        return;
    }
    uint8_t* p = nullptr;
    if (vkMapMemory(g.dev, m, 0, VK_WHOLE_SIZE, 0, (void**)&p) != VK_SUCCESS || !p) {
        vkDestroyBuffer(g.dev, b, nullptr);
        vkFreeMemory(g.dev, m, nullptr);
        g_arene.echec = true;
        return;
    }
    g_arene.b = b, g_arene.m = m, g_arene.p = p, g_arene.taille = t, g_arene.pris = 0;
    g_arene.trous.clear();
    g_arene.trous[0] = t;
    g_arene.pret = false;
    std::thread([p, t] {   // préchauffage : une écriture par page, hors du fil du GPU
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        const auto t0 = std::chrono::steady_clock::now();
        volatile uint8_t* q = p;
        for (uint64_t o = 0; o < t; o += 4096) q[o] = 0;
        g_arene.pret.store(true, std::memory_order_release);
        HLOG("vk", "texture staging arena: %llu MB ready (pages touched in %.0f ms, off the GPU thread)",
             (unsigned long long)(t >> 20), hz_ns(t0) / 1e6);
    }).detach();
}
void arene_detruire() {
    if (!g_arene.b || !g_arene.pret.load(std::memory_order_acquire) || g_arene.pris) return;
    vkDestroyBuffer(g.dev, g_arene.b, nullptr);
    vkFreeMemory(g.dev, g_arene.m, nullptr);
    g_arene.b = VK_NULL_HANDLE, g_arene.m = VK_NULL_HANDLE, g_arene.p = nullptr;
    g_arene.trous.clear();
    g_arene.detruite = g.cur_frame;
    HLOG("vk", "texture staging arena released (less than 5 GB of commit free or memory refused)");
}
bool arene_prendre(uint64_t octets, Vk::Staging* st) {
    if (!g_arene.b || !g_arene.pret.load(std::memory_order_acquire)) return false;
    const uint64_t n = (octets + ARENE_GRAIN - 1) & ~(ARENE_GRAIN - 1);
    auto best = g_arene.trous.end();
    for (auto it = g_arene.trous.begin(); it != g_arene.trous.end(); ++it)
        if (it->second >= n && (best == g_arene.trous.end() || it->second < best->second)) best = it;
    if (best == g_arene.trous.end()) return false;
    const uint64_t off = best->first, len = best->second;
    g_arene.trous.erase(best);
    if (len > n) g_arene.trous[off + n] = len - n;
    g_arene.pris += n;
    st->b = g_arene.b, st->m = VK_NULL_HANDLE, st->p = g_arene.p + off, st->taille = n, st->off = off;
    st->arene = true;
    return true;
}
void arene_rendre(const Vk::Staging& x) {
    g_arene.pris -= x.taille;
    uint64_t off = x.off, len = x.taille;
    auto nx = g_arene.trous.lower_bound(off);
    if (nx != g_arene.trous.end() && off + len == nx->first) len += nx->second, nx = g_arene.trous.erase(nx);
    if (nx != g_arene.trous.begin()) {
        auto pv = std::prev(nx);
        if (pv->first + pv->second == off) {
            pv->second += len;
            return;
        }
    }
    g_arene.trous[off] = len;
}

bool transit_prendre(uint64_t octets, Vk::Staging* st) {
    static const bool sans = getenv("RECOMP_NO_STAGING_POOL") != nullptr;
    if (arene_prendre(octets, st)) return true;
    uint64_t taille = 64ull << 10;
    while (taille < octets) taille <<= 1;
    if (sans || taille > transit_classe_max()) taille = octets;   // tampon à part
    else
        for (size_t i = g_transit_libres.size(); i-- > 0;)
            if (g_transit_libres[i].s.taille == taille) {
                *st = g_transit_libres[i].s;
                g_transit_reserve -= taille;
                g_transit_libres[i] = g_transit_libres.back();
                g_transit_libres.pop_back();
                g_transit_repris++;
                return true;
            }
    if (!make_buffer(taille, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                 VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &st->b, &st->m))
        return false;
    st->taille = taille;
    st->p = nullptr;
    static bool dit = false;   // type de mémoire des tampons de transit, une fois (mise en cache ou combinée en écriture)
    if (!dit) {
        dit = true;
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(g.dev, st->b, &mr);
        const uint32_t t = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        HLOG("vk", "texture staging: memory type %u (properties 0x%x), pool up to %llu MB, classes up to %llu MB", t,
             t < g.memprops.memoryTypeCount ? (unsigned)g.memprops.memoryTypes[t].propertyFlags : 0u,
             (unsigned long long)(transit_reserve_max() >> 20), (unsigned long long)(transit_classe_max() >> 20));
    }
    if (vkMapMemory(g.dev, st->m, 0, VK_WHOLE_SIZE, 0, (void**)&st->p) != VK_SUCCESS || !st->p) {
        vkDestroyBuffer(g.dev, st->b, nullptr);
        vkFreeMemory(g.dev, st->m, nullptr);
        return false;
    }
    g_transit_crees++;
    return true;
}

// Tampon de transit que le GPU a fini de lire : à la réserve si c'en est un et qu'il y a la place, sinon détruit
void transit_rendre(const Vk::Staging& x) {
    static const bool sans = getenv("RECOMP_NO_STAGING_POOL") != nullptr;
    if (x.arene) {
        arene_rendre(x);
        return;
    }
    if (!sans && x.taille && x.taille <= TRANSIT_CLASSE_ABS && (x.taille & (x.taille - 1)) == 0 &&
        g_transit_reserve + x.taille <= transit_reserve_max()) {
        g_transit_libres.push_back({x, g.cur_frame});
        g_transit_reserve += x.taille;
        return;
    }
    vkDestroyBuffer(g.dev, x.b, nullptr);
    vkFreeMemory(g.dev, x.m, nullptr);
}

// Fin d'image affichée : tampons de la réserve inutilisés depuis 600 images détruits, et ceux qui dépassent la borne
// du niveau de mémoire ; toute la réserve si Windows vient de refuser de la mémoire au jeu ou si le PC en manque.
void transit_tailler() {
    static int pression_vue = 0;
    const int pression = mem_pression();
    const bool tout = pression != pression_vue || g_memoire_niveau >= 2;
    pression_vue = pression;
    if (tout || g_memoire_niveau >= 1) arene_detruire();
    else arene_creer();
    if (g_transit_libres.empty() || (!tout && g.cur_frame % 60)) return;
    for (size_t i = g_transit_libres.size(); i-- > 0;) {
        const TransitLibre& t = g_transit_libres[i];
        if (!tout && g.cur_frame < t.vu + transit_garde() && g_transit_reserve <= transit_reserve_max()) continue;
        vkDestroyBuffer(g.dev, t.s.b, nullptr);
        vkFreeMemory(g.dev, t.s.m, nullptr);
        g_transit_reserve -= t.s.taille;
        g_transit_libres[i] = g_transit_libres.back();
        g_transit_libres.pop_back();
    }
}

void free_done_staging() {
    desw_verify_sweep();   // comparaisons du désentrelacement GPU mûres (avant tout recyclage de transit)
    desw_rehash_sweep();   // contrôle copie nulle : la source n'a pas bougé pendant que le GPU la lisait
    const uint64_t done = gpu_done_serial();
    const auto t0 = std::chrono::steady_clock::now();
    for (auto& s : g.slots) {
        if (s.staging.empty() || !s.serial || s.serial > done) continue;
        for (auto& x : s.staging) transit_rendre(x);
        s.staging.clear();
    }
    g_transit_libre_ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
}

// Écriture d'un emplacement du jeu de textures (jeu 2 : 16 384 images par type, 4 096 échantillonneurs, mis à jour
// après liaison) : un appel à vkUpdateDescriptorSets par emplacement, dès qu'une vue change, comme depuis la 1.0.0.
// RECOMP_TEX_WRITE_BATCH=1 (essai) : les écritures sont mises de côté et faites en un seul appel juste avant la
// soumission. Essayé le 2026-11-11 en cherchant la cause des pics de mémoire : 7 109 écritures en 148 appels sur
// 2 minutes, sans effet sur le pic (qui vient du compilateur du pilote), donc pas activé.
// RECOMP instrumentation probe (measurement-only, owner perf program): per-frame composition of the
// texture write path. Counts per call-site class + split of flush wall time into array construction
// vs the vkUpdateDescriptorSets driver call itself. Emitted to <RECOMP_FRAME_CSV>.tw per frame.
static uint64_t tw_site_deadreset = 0, tw_site_type = 0, tw_site_mirror = 0, tw_site_sampler = 0, tw_site_storage = 0;
static uint64_t tw_calls_frame = 0, tw_flushes_frame = 0, tw_flushwrites_frame = 0;
static double tw_build_ms_frame = 0, tw_api_ms_frame = 0;
void flush_tex_writes() {
    if (g.tex_pending.empty()) return;
    const auto tw_t0 = std::chrono::steady_clock::now();
    std::vector<VkWriteDescriptorSet> ws(g.tex_pending.size());
    for (size_t i = 0; i < ws.size(); i++) {
        const Vk::TexWrite& t = g.tex_pending[i];
        ws[i] = VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        ws[i].dstSet = g.texset;
        ws[i].dstBinding = t.binding;
        ws[i].dstArrayElement = t.element;
        ws[i].descriptorCount = 1;
        ws[i].descriptorType = t.type;
        ws[i].pImageInfo = &t.ii;
    }
    const auto tw_t1 = std::chrono::steady_clock::now();
    vkUpdateDescriptorSets(g.dev, (uint32_t)ws.size(), ws.data(), 0, nullptr);
    const auto tw_t2 = std::chrono::steady_clock::now();
    tw_build_ms_frame += std::chrono::duration<double, std::milli>(tw_t1 - tw_t0).count();
    tw_api_ms_frame += std::chrono::duration<double, std::milli>(tw_t2 - tw_t1).count();
    tw_flushes_frame++;
    tw_flushwrites_frame += ws.size();
    g_fw.desc_writes += (uint32_t)ws.size();
    g.tex_write_calls++;
    g.tex_pending.clear();
}
void lie_tombe(uint32_t binding, uint32_t element);
// ---- injections de défauts volontaires (P0-T13, validation de l'oracle — JAMAIS en mesure ni en production)
// Chaque variable règle une cadence : la N-ième occurrence est frappée. Un défaut qui ne peut pas faire
// échouer une voie de l'oracle n'y est pas détectable ; la matrice de détection est publiée dans
// docs/plans/p0-oracle-lanes.md.
uint32_t mutate_rate(const char* env) {
    // keyed on string CONTENT, not pointer (pointer-keying only works while every call site passes
    // the same merged literal — silently wrong if that ever stops being true). "0" means DISABLED,
    // not rate-1: the old max(1, atoi()) footgun turned an explicit disable into mutate-every-occurrence.
    static std::map<std::string, uint32_t> cache;
    auto it = cache.find(env);
    if (it != cache.end()) return it->second;
    const char* e = getenv(env);
    uint32_t r = 0;
    if (e && *e) {
        int v = atoi(e);
        r = v > 0 ? (uint32_t)v : 0;
    }
    cache[env] = r;
    return r;
}

// ---- fenêtre de frames pour les injections ciblées (T13, matrice de détection v4) :
// RECOMP_MUTATE_WINDOW=N+K (même syntaxe que RECOMP_RT_SNAPSHOT) restreint les injections aux
// événements de la traduction des images N..N+K-1, comptés à part : le PREMIER événement en fenêtre
// tire toujours, puis la cadence s'applique aux suivants ((n_en_fenetre - 1) % cadence == 0). La
// portée devient prouvée par construction — fini les injections à cadence pure qui frappent surtout
// la tempête d'envois du démarrage, hors des images comparées. La frame de référence est l'ordinal
// structurel de soumission (frame_ord — celui-là même qui pilote RECOMP_RT_SNAPSHOT), publié par
// nvn_execute ; PAS g.cur_frame, compteur de présentations décalé de la profondeur du pipeline.
// Sans la variable : comportement historique (cadence pure sur tous les événements).
// (g_submit_frame et note_submit_frame sont définis plus haut, hors du namespace anonyme — lien externe.)
struct MutWindow { bool actif; long debut, count; };
MutWindow mutate_window() {
    const char* e = getenv("RECOMP_MUTATE_WINDOW");
    if (!e || !*e) return {false, 0, 0};
    const char* p = strchr(e, '+');
    return {true, atol(e), p ? std::max(1L, atol(p + 1)) : 1L};
}
long current_frame_ordinal() {
    if (t_submit_frame_tls > 0) {
        g_tls_hits.fetch_add(1, std::memory_order_relaxed);
        return t_submit_frame_tls;
    }
    g_tls_misses.fetch_add(1, std::memory_order_relaxed);
    return (long)g_submit_frame.load(std::memory_order_relaxed);
}

bool mutate_in_window(const MutWindow& w) {
    if (!w.actif) return true;
    const long f = current_frame_ordinal();
    return f >= w.debut && f < w.debut + w.count;
}

void tex_write(uint32_t binding, uint32_t element, VkDescriptorType type, const VkDescriptorImageInfo& ii) {
    lie_tombe(binding, element);   // cache des liaisons : ce descripteur change
    static const bool groupe = getenv("RECOMP_TEX_WRITE_BATCH") != nullptr;
    g.tex_writes++;
    tw_calls_frame++;
    // correspondance vue ↔ emplacements : à la destruction d'une image, les emplacements qui la montrent
    // sont remis au factice au lieu de garder une poignée libérée (begin_frame, dead_images)
    if (binding < 16) {
        const uint64_t sk = ((uint64_t)binding << 20) | element;
        auto pit = g_slot_vue.find(sk);
        if (pit != g_slot_vue.end() && pit->second != ii.imageView) {
            auto vit = g_vue_slots.find(pit->second);
            if (vit != g_vue_slots.end()) {
                vit->second.erase(sk);
                if (vit->second.empty()) g_vue_slots.erase(vit);
            }
        }
        if (ii.imageView) {
            if (pit == g_slot_vue.end() || pit->second != ii.imageView) g_vue_slots[ii.imageView].insert(sk);
            g_slot_vue[sk] = ii.imageView;
        } else {
            g_slot_vue.erase(sk);
        }
    }
    // (injection « descripteur périmé » déplacée dans end_render : la population d'écritures
    // du jeu de textures est une tempête de démarrage — trace.csv.tw mesure 2 204 appels tex_write
    // en tout et zéro en jeu stabilisé — un drop ici ne peut plus jamais viser la fenêtre de capture.)
    g.tex_pending.push_back({binding, element, type, ii});
    if (!groupe) flush_tex_writes();
}

// ---- temps GPU réel de chaque image (RECOMP_PERF, RECOMP_GPU_PROFILE=auto)
// Somme des durées GPU des enregistrements de l'image (début : après la barrière complète de tête, donc après
// le travail précédent ; fin : dernière commande). Les trous entre enregistrements (GPU sans travail) ne
// comptent pas : c'est le temps où la carte est occupée par l'image, copies et effacements compris.
// Relu sans attente à la réutilisation de l'emplacement (le GPU l'a fini) : bilan en retard de quelques images.
struct FtAcc {
    double sum = 0, mx = 0;
    int n = 0, slow = 0;
};
struct FtFrame {
    double sum = 0;
    uint32_t expected = 0, collected = 0;
    bool present = false;
};
FtAcc g_ft;                    // fenêtre de la ligne [perf]
double g_ft_last = 0;          // dernière image complète (ms GPU)
uint64_t g_ft_last_frame = 0;  // son numéro
std::map<uint64_t, FtFrame> g_ft_frames;   // bilans en cours, rangés par image
uint64_t g_ft_incomplete = 0;  // images évincées sans bilan complet
bool gpu_profile_auto() {
    static const bool on = getenv("RECOMP_GPU_PROFILE") && !strcmp(getenv("RECOMP_GPU_PROFILE"), "auto");
    return on;
}
bool ft_enabled() {
    static const char* csv = getenv("RECOMP_FRAME_CSV");
    static const bool on = getenv("RECOMP_PERF") || gpu_profile_auto() || (csv && *csv);
    return on;
}
double frame_budget_ms() { return 1000.0 / std::max(1, settings().refresh_rate); }
void ft_collect(Vk::Slot& s) {
    if (!s.ft_written) return;
    s.ft_written = false;
    uint64_t ts[2] = {};
    const uint32_t q = 2 * (uint32_t)(&s - g.slots);
    if (vkGetQueryPoolResults(g.dev, g.ftpool, q, 2, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS &&
        ts[1] > ts[0]) {
        FtFrame& F = g_ft_frames[s.ft_frame];
        F.sum += (ts[1] - ts[0]) * g.ts_period * 1e-6;
        F.collected++;
        if (s.ft_present) F.present = true;
    }
    // Attribution par image (P0-T1) : chaque enregistrement est rangé dans l'image à laquelle il
    // appartenait à son début (g.cur_frame + 1), quel que soit l'ordre de relecture des emplacements.
    // Le bilan est complet quand tous les enregistrements de l'image sont relus et que celui de la
    // présentation l'est ; les images dont un enregistrement n'est jamais relu sont évincées après
    // 8 images et comptées dans g_ft_incomplete.
    for (auto it = g_ft_frames.begin(); it != g_ft_frames.end();) {
        FtFrame& F = it->second;
        if (F.present && F.expected && F.collected >= F.expected) {
            g_ft_last = F.sum, g_ft_last_frame = it->first;
            g_ft.sum += F.sum, g_ft.mx = std::max(g_ft.mx, F.sum), g_ft.n++;
            if (F.sum > frame_budget_ms()) g_ft.slow++;
            it = g_ft_frames.erase(it);
        } else if (g.cur_frame > it->first + 8) {
            g_ft_incomplete++;
            it = g_ft_frames.erase(it);
        } else ++it;
    }
}
// en tête d'enregistrement, l'emplacement étant fini sur le GPU (begin_frame)
void ft_start() {
    if (!ft_enabled()) return;
    if (!g.ftpool) {
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = 2 * Vk::NSLOT;
        if (vkCreateQueryPool(g.dev, &qi, nullptr, &g.ftpool) != VK_SUCCESS) {
            g.ftpool = VK_NULL_HANDLE;
            return;
        }
        VkPhysicalDeviceProperties pp;
        vkGetPhysicalDeviceProperties(g.pd, &pp);
        g.ts_period = pp.limits.timestampPeriod;
        vkResetQueryPool(g.dev, g.ftpool, 0, 2 * Vk::NSLOT);
    }
    Vk::Slot& s = g.slots[g.slot];
    ft_collect(s);
    // Remise à zéro dans le tampon de commandes, pas sur l'hôte : l'ordre d'exécution la sérialise
    // après tout usage antérieur de ces deux indices, alors que vkResetQueryPool hôte courait une
    // course avec les soumissions encore en vol (VUID-vkResetQueryPool-firstQuery-02741 ×2 au
    // démarrage de la présentation, oracle-valheavy2 — E-43).
    vkCmdResetQueryPool(g.cb, g.ftpool, 2 * (uint32_t)g.slot, 2);
    vkCmdWriteTimestamp2(g.cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g.ftpool, 2 * (uint32_t)g.slot);
    s.ft_written = true;
    s.ft_present = false;
    s.ft_frame = g.cur_frame + 1;   // image en cours de construction (le compteur n'avance qu'à la présentation)
    g_ft_frames[s.ft_frame].expected++;
}
// avant vkEndCommandBuffer ; present : dernier enregistrement de l'image `frame`
void ft_end(bool present, uint64_t frame) {
    Vk::Slot& s = g.slots[g.slot];
    if (!g.ftpool || !s.ft_written) return;
    vkCmdWriteTimestamp2(g.cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g.ftpool, 2 * (uint32_t)g.slot + 1);
    s.ft_present = present;
    (void)frame;   // l'image est estampillée au début de l'enregistrement (ft_start)
}

// ---- RECOMP_PASS_TS=N (diagnostic, inactif par défaut) : horodatages GPU par passe de l'image N.
// Même mécanisme que ft (vkCmdWriteTimestamp2, éprouvé sur MoltenVK ici) mais un horodatage au début de
// chaque enregistrement et un après les barrières de chaque fin de passe : la différence de deux
// horodatages consécutifs donne le coût GPU de la passe + ses barrières + le travail hors passe
// intercalé. Les requêtes ne sont écrites que pour l'image N ; relecture sans attente quelques
// images plus tard, lignes [passts].
static VkQueryPool g_ptspool = VK_NULL_HANDLE;
constexpr uint32_t PTS_MAX = 192;
struct PtsRec {
    uint8_t kind = 0;          // 0 début d'enregistrement, 1 fin de passe
    uint64_t seg = 0, draws = 0, depth_key = 0, rt0 = 0;
    int dw = 0, dh = 0, dfmt = -1, nrt = 0, why = 0;
};
static std::vector<PtsRec> g_pts_recs;
static uint32_t g_pts_n = 0;
static uint64_t g_pts_frame = 0;
static bool g_pts_done = false;
static PtsRec g_pts_pending;
static long passts_frame() {
    static const long v = getenv("RECOMP_PASS_TS") ? atol(getenv("RECOMP_PASS_TS")) : -1;
    return v;
}
static bool passts_active() {
    const long f = passts_frame();
    return f >= 0 && (long)g.cur_frame + 1 == f;
}
static void passts_write(uint8_t kind) {
    if (!passts_active()) return;
    if (!g_ptspool) {
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = PTS_MAX;
        if (vkCreateQueryPool(g.dev, &qi, nullptr, &g_ptspool) != VK_SUCCESS) {
            g_ptspool = VK_NULL_HANDLE;
            HLOG("passts", "query pool creation failed");
            return;
        }
        vkResetQueryPool(g.dev, g_ptspool, 0, PTS_MAX);
    }
    if ((long)g_pts_frame != (long)g.cur_frame + 1) {
        g_pts_frame = g.cur_frame + 1;
        g_pts_n = 0;
        g_pts_recs.clear();
        g_pts_done = false;
    }
    if (g_pts_n >= PTS_MAX) return;
    vkCmdWriteTimestamp2(g.cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g_ptspool, g_pts_n);
    PtsRec r = g_pts_pending;
    r.kind = kind;
    g_pts_recs.push_back(r);
    g_pts_n++;
    g_pts_pending = PtsRec{};
}
// relecture différée (sans attente) une fois l'image instrumentée finie sur le GPU ; appelée à chaque begin_frame
static void passts_collect() {
    if (!g_ptspool || !g_pts_n || g_pts_done) return;
    const long f = passts_frame();
    if (f < 0 || (long)g.cur_frame < f + 2) return;
    if ((long)g.cur_frame > f + 10) { g_pts_done = true; HLOG("passts", "f%ld results never ready, giving up", f); return; }
    std::vector<uint64_t> ts(g_pts_n);
    if (vkGetQueryPoolResults(g.dev, g_ptspool, 0, g_pts_n, ts.size() * 8, ts.data(), 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        return;
    g_pts_done = true;
    double total = 0;
    for (uint32_t i = 1; i < g_pts_n; i++) {
        const double us = (double)(ts[i] - ts[i - 1]) * g.ts_period * 1e-3;
        total += us;
        const PtsRec& r = g_pts_recs[i];
        if (r.kind == 1)
            HLOG("passts", "f%llu q%u pass %+.0fus draws %llu why %d depth %llx %dx%d fmt %d nrt %d rt0 %llx seg %llu",
                 (unsigned long long)g_pts_frame, i, us, (unsigned long long)r.draws, r.why,
                 (unsigned long long)r.depth_key, r.dw, r.dh, r.dfmt, r.nrt, (unsigned long long)r.rt0,
                 (unsigned long long)r.seg);
        else
            HLOG("passts", "f%llu q%u recstart %+.0fus", (unsigned long long)g_pts_frame, i, us);
    }
    HLOG("passts", "f%llu total pass-chain %.0f us over %u timestamps", (unsigned long long)g_pts_frame, total, g_pts_n);
}

// ---- blocs de mémoire vidéo des textures (2026-11-18, runs 22-24)
// Un vkAllocateMemory par image coûtait ≈ 0,1 à 2 ms (5 à 28 ms par changement de scène, 82 images à ≈ 48 s). Les
// textures du jeu (packagées ou compressées, 16 Mo au plus) sont taillées dans des blocs de 64 Mo : premier trou
// assez grand, trous voisins fusionnés au retour ; un seul bloc vide est gardé. RECOMP_NO_IMAGE_BLOCKS=1 : une
// allocation par image, comme avant.
constexpr uint64_t VRAM_BLOC = 64ull << 20, VRAM_BLOC_IMAGE_MAX = 16ull << 20;
struct BlocVram {
    VkDeviceMemory mem = VK_NULL_HANDLE;
    uint32_t type = 0;
    uint64_t utilise = 0;
    std::map<uint64_t, uint64_t> trous;   // décalage → taille
};
std::vector<BlocVram> g_blocs_vram;
uint64_t g_blocs_vram_n = 0;
bool vram_prendre(uint32_t type, uint64_t taille, uint64_t align, VkDeviceMemory* mem, int32_t* bloc, uint64_t* off) {
    align = std::max<uint64_t>(1, align);
    auto essayer = [&](size_t i) {
        BlocVram& b = g_blocs_vram[i];
        if (!b.mem || b.type != type) return false;
        for (auto it = b.trous.begin(); it != b.trous.end(); ++it) {
            const uint64_t d = (it->first + align - 1) / align * align;
            if (d + taille > it->first + it->second) continue;
            const uint64_t t0 = it->first, fin = it->first + it->second;
            b.trous.erase(it);
            if (d > t0) b.trous[t0] = d - t0;
            if (d + taille < fin) b.trous[d + taille] = fin - (d + taille);
            b.utilise += taille;
            *mem = b.mem, *bloc = (int32_t)i, *off = d;
            return true;
        }
        return false;
    };
    for (size_t i = 0; i < g_blocs_vram.size(); i++)
        if (essayer(i)) return true;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = VRAM_BLOC;
    ai.memoryTypeIndex = type;
    BlocVram nb;
    nb.type = type;
    if (vkAllocateMemory(g.dev, &ai, nullptr, &nb.mem) != VK_SUCCESS) return false;
    nb.trous[0] = VRAM_BLOC;
    size_t i = 0;
    while (i < g_blocs_vram.size() && g_blocs_vram[i].mem) i++;
    if (i == g_blocs_vram.size()) g_blocs_vram.push_back(nb);
    else g_blocs_vram[i] = nb;
    if (g_blocs_vram_n++ == 0) HLOG("vk", "texture video memory: blocks of %llu MB (images up to %llu MB)",
                                    (unsigned long long)(VRAM_BLOC >> 20), (unsigned long long)(VRAM_BLOC_IMAGE_MAX >> 20));
    return essayer(i);
}
void vram_rendre(int32_t bloc, uint64_t off, uint64_t taille) {
    if (bloc < 0 || (size_t)bloc >= g_blocs_vram.size() || !g_blocs_vram[bloc].mem) return;
    BlocVram& b = g_blocs_vram[bloc];
    b.utilise -= std::min(b.utilise, taille);
    auto it = b.trous.emplace(off, taille).first;
    auto suiv = std::next(it);
    if (suiv != b.trous.end() && it->first + it->second == suiv->first) it->second += suiv->second, b.trous.erase(suiv);
    if (it != b.trous.begin()) {
        auto prec = std::prev(it);
        if (prec->first + prec->second == it->first) prec->second += it->second, b.trous.erase(it);
    }
    if (b.utilise == 0) {   // bloc vide : rendu s'il en reste un autre vide du même type
        for (size_t i = 0; i < g_blocs_vram.size(); i++)
            if ((int32_t)i != bloc && g_blocs_vram[i].mem && g_blocs_vram[i].type == b.type && g_blocs_vram[i].utilise == 0) {
                vkFreeMemory(g.dev, b.mem, nullptr);
                b = BlocVram{};
                return;
            }
    }
}
// Blocs vides gardés (un par type) rendus quand la mémoire manque (2026-11-20, revue de la PR) : moins de 3 Go
// validables libres, mémoire vidéo au-delà de 85 % de son budget, ou mémoire refusée au jeu (fin_image). Ils étaient
// gardés en toutes circonstances. Un bloc entamé reste : le rendre demanderait de déplacer ses images.
// RECOMP_IMAGE_BLOCKS_KEEP=1 : les blocs vides restent gardés, comme avant.
void vram_blocs_vides_rendre(const char* raison) {
    static const bool garder = getenv("RECOMP_IMAGE_BLOCKS_KEEP") != nullptr;
    if (garder) return;
    unsigned n = 0;
    for (BlocVram& b : g_blocs_vram)
        if (b.mem && b.utilise == 0) {
            vkFreeMemory(g.dev, b.mem, nullptr);
            b = BlocVram{};
            n++;
        }
    static unsigned journal = 0;
    if (n && journal < 20) {
        journal++;
        HLOG("vk", "texture video memory: %u empty block(s) of %llu MB released (%s)", n,
             (unsigned long long)(VRAM_BLOC >> 20), raison);
    }
}

void begin_frame() {
    if (g.recording) return;
    // Le menu applique ses changements à la présentation, sous g_vk_lk ; les soumissions partielles
    // de la même image gardent le même multiplicateur.
    if (g.fov_frame != g.cur_frame) {
        g.fov = std::clamp(settings().fov, 50, 200);
        g.fov_frame = g.cur_frame;
    }
    free_done_staging();
    pre_import_pump();   // imports spéculatifs à froid : à l'orage, les fenêtres des textures sont déjà là
    g.slot = (g.slot + 1) % Vk::NSLOT;
    Vk::Slot& s = g.slots[g.slot];
    if (s.serial) wait_serial(s.serial, "reuse of a slot");
    if (!g.dead_zombie.empty()) {   // phase 2 : vues remises au factice et publiées — destruction sans danger
        const uint64_t done = gpu_done_serial();
        for (size_t i = 0; i < g.dead_zombie.size();) {
            if (g.dead_zombie[i].first > done) { i++; continue; }
            Image& im = g.dead_zombie[i].second;
            for (auto& [k, v] : im.views)
                if (v && v != im.view) vkDestroyImageView(g.dev, v, nullptr);
            for (auto& [k, v] : im.sviews)
                if (v) vkDestroyImageView(g.dev, v, nullptr);
            if (im.view) vkDestroyImageView(g.dev, im.view, nullptr);
            if (im.img) vkDestroyImage(g.dev, im.img, nullptr);
            if (im.bloc >= 0) vram_rendre(im.bloc, im.moff, im.mtaille);
            else if (im.mem) vkFreeMemory(g.dev, im.mem, nullptr);
            g.dead_zombie.erase(g.dead_zombie.begin() + i);
        }
    }
    if (!g.dead_images.empty()) {   // phase 1 : les emplacements montrant ces vues sont remis au factice
        const uint64_t done = gpu_done_serial();
        const size_t zombies_avant = g.dead_zombie.size();
        for (size_t i = 0; i < g.dead_images.size();) {
            if (g.dead_images[i].first > done) { i++; continue; }
            Image& im = g.dead_images[i].second;
            // les emplacements du jeu de textures qui montrent encore ces vues sont d'abord remis au
            // factice : une poignée libérée dans le tableau de descripteurs serait une lecture d'un
            // MTLTexture détruit pour tout accès divergent (nullDescriptor est indisponible ici)
            {
                std::set<VkImageView> mortes;
                for (auto& [k, v] : im.views) if (v) mortes.insert(v);
                for (auto& [k, v] : im.sviews) if (v) mortes.insert(v);
                if (im.view) mortes.insert(im.view);
                for (VkImageView v : mortes) {
                    auto vit = g_vue_slots.find(v);
                    if (vit == g_vue_slots.end()) continue;
                    const std::set<uint64_t> trous = vit->second;   // copie : tex_write remodifie les tables
                    g_vue_slots.erase(vit);
                    for (uint64_t sk : trous) {
                        const uint32_t b = (uint32_t)(sk >> 20), e = (uint32_t)(sk & 0xfffff);
                        g_slot_vue.erase(sk);
                        tw_site_deadreset++;
                        tex_write(b, e, b >= 10 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                  {VK_NULL_HANDLE, vue_factice(b), VK_IMAGE_LAYOUT_GENERAL});
                    }
                }
            }
            // La destruction n'est pas sûre ici : en lot (RECOMP_TEX_WRITE_BATCH) la réécriture n'est
            // que mise en file, et des soumissions faites depuis la mise à mort (ou l'enregistrement en
            // cours) peuvent encore lire ces vues par un accès divergent. L'image passe en phase 2 ;
            // sa destruction attendra la fin de tout le travail soumis avant la publication effective.
            g.dead_zombie.emplace_back(0, std::move(im));
            g.dead_images.erase(g.dead_images.begin() + i);
        }
        if (g.dead_zombie.size() > zombies_avant) {
            flush_tex_writes();   // publie les réécritures sur l'hôte avant de noter la soumission
            // Tout travail soumis après ce point lit les vues factices ; celui soumis avant (et
            // l'enregistrement en cours, soumis plus tard avec des dessins déjà traduits) peut encore
            // viser les anciennes. La destruction attend donc la fin de la dernière soumission faite.
            const uint64_t retire = g.submitted + (g.recording ? 1 : 0);
            for (size_t z = zombies_avant; z < g.dead_zombie.size(); z++) g.dead_zombie[z].first = retire;
        }
    }
    if (!g.dead_pools.empty()) {   // imports de pools libérés (pools_released) que le GPU n'utilise plus
        const uint64_t done = gpu_done_serial();
        for (size_t i = 0; i < g.dead_pools.size();) {
            if (g.dead_pools[i].first <= done) {
                vkDestroyBuffer(g.dev, g.dead_pools[i].second.buf, nullptr);
                vkFreeMemory(g.dev, g.dead_pools[i].second.mem, nullptr);
                mem_desepingler(g.dead_pools[i].second.base, g.dead_pools[i].second.size);
                g.dead_pools.erase(g.dead_pools.begin() + i);
            } else {
                i++;
            }
        }
    }
    for (auto& x : s.staging) transit_rendre(x);
    s.staging.clear();
    vkResetCommandPool(g.dev, s.pool, 0);
    for (VkDescriptorPool p : s.dpools) vkResetDescriptorPool(g.dev, p, 0);
    s.dcur = 0;
    dlss_emplacement(g.slot);
    g.cb = s.cb, g.ring = s.ring, g.ringptr = s.ringptr, g.ringoff = 0;
    g_banques_gen++;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(g.cb, &bi);
    g.dyn = Vk::Dyn{};    // état dynamique indéfini au début d'un tampon de commandes
    g.desc_gfx = Vk::DescBindState{};
    g.desc_cmp = Vk::DescBindState{};
    g.recording = true;   // compteurs de dessins : remis à zéro à la présentation (plusieurs vidages par image)
    g.cb_draws = 0;
    // Les soumissions s'exécutaient une à une (attente du GPU entre elles) : une barrière complète en tête
    // garde cet ordre sur le GPU (sa première portée couvre tout le travail soumis avant sur la file).
    barrier_all();
    if (vbv_actif()) vbw_copier();   // RECOMP_VB_VRAM : morceaux demandés, avant tout dessin
    ft_start();   // RECOMP_PERF : temps GPU de l'image (après la barrière : le travail précédent est fini)
    passts_collect();
    passts_write(0);   // RECOMP_PASS_TS : borne de début d'enregistrement
#ifndef __APPLE__
    if (!g.dummies) {
        g.dummies = true;
        fill_dummy_descriptors();
    }
#endif
}

// Pools de descripteurs des banques (jeux 0 / 1) : chaîne par emplacement, allongée à l'épuisement.
VkDescriptorPool new_bank_pool() {
    constexpr uint32_t SETS = 4096;
    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, BANK_UBOS * SETS}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, SETS}};
    VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pci.maxSets = SETS;
    pci.poolSizeCount = 2;
    pci.pPoolSizes = ps;
    VkDescriptorPool p = VK_NULL_HANDLE;
    if (vkCreateDescriptorPool(g.dev, &pci, nullptr, &p) != VK_SUCCESS) return VK_NULL_HANDLE;
    return p;
}
bool alloc_bank_sets(uint32_t set_mask, VkDescriptorSet* out) {
    Vk::Slot& s = g.slots[g.slot];
    VkDescriptorSetLayout lays[2];
    uint32_t n = 0;
    for (uint32_t set = 0; set < 2; ++set)
        if (set_mask & (1u << set)) lays[n++] = g.dsl_banks[set];
    if (!n) return true;
    for (;;) {
        if (s.dcur >= s.dpools.size()) {
            VkDescriptorPool p = new_bank_pool();
            if (!p) return false;
            s.dpools.push_back(p);
            static int nlog = 0;
            if (s.dpools.size() > 1 && nlog++ < 8)
                HLOG("vk", "slot %d: descriptor pool #%zu (heavy submission)", g.slot, s.dpools.size());
        }
        VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dai.descriptorPool = s.dpools[s.dcur];
        dai.descriptorSetCount = n;
        dai.pSetLayouts = lays;
        VkResult r = vkAllocateDescriptorSets(g.dev, &dai, out);
        if (r == VK_SUCCESS) { g_fw.desc_allocs += n; return true; }
        if (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL) return false;
        s.dcur++;
    }
}

// Lie les seuls jeux qui ont changé dans ce tampon de commandes. Les indices sont suivis même quand
// la disposition diffère (passes DLSS) : une même poignée sous une autre disposition est réémise.
void bind_desc_tracked(VkPipelineBindPoint point, VkPipelineLayout layout, uint32_t first, uint32_t count,
                       const VkDescriptorSet* sets) {
    if (!count) return;
    Vk::DescBindState& st = point == VK_PIPELINE_BIND_POINT_GRAPHICS ? g.desc_gfx : g.desc_cmp;
    uint32_t k = 0;
    while (k < count) {
        uint32_t idx = first + k;
        const bool deja = idx < 3 && st.set[idx] == sets[k] && st.layout[idx] == layout;
        if (deja) {
            k++;
            continue;
        }
        const uint32_t start = k;
        do {
            idx = first + k;
            if (idx < 3) st.set[idx] = sets[k], st.layout[idx] = layout;
            k++;
        } while (k < count && !(first + k < 3 && st.set[first + k] == sets[k] && st.layout[first + k] == layout));
        vkCmdBindDescriptorSets(g.cb, point, layout, first + start, k - start, sets + start, 0, nullptr);
        g_fw.desc_binds++;
    }
}

void barrier_all() {
    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    mb.srcStageMask = mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    mb.srcAccessMask = mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(g.cb, &di);
    g.vs_rt_epoch++;
}

// Barrière ciblée après un envoi de texture (Classe C) : la copie (TRANSFER) doit être visible des lectures
// shader suivantes, sans synchroniser TOUTES les commandes comme barrier_all(). Moins de ruptures d'encodeur
// Metal lors des envois groupés (changements de scène). RECOMP_FAST_UPLOAD_BARRIER=1 l'active.
void barrier_upload() {
    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    mb.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    mb.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(g.cb, &di);
}

// Dispositions optimales pour les cibles PENDANT la passe (laisse AGX compresser), GENERAL au repos
// (échantillonnage/copies). La fusion précise des passes — active par défaut — exige GENERAL pendant la
// passe ; optimal_layouts n'est donc honoré que si cette fusion est refusée avec RECOMP_PASS_MERGE_PRECISE=0.
static bool pass_merge_precise_enabled() {
    const char* e = getenv("RECOMP_PASS_MERGE_PRECISE");
    return !e || !(e[0] == '0' && e[1] == '\0');
}
bool optimal_layouts() {
    static const bool v = [] {
        if (!settings().optimal_layouts) return false;   // recomp.ini / menu ; RECOMP_OPTIMAL_LAYOUTS passe devant
        if (pass_merge_precise_enabled()) {
            // Interaction interdite (revue agy §2.6, E-41) : la fusion précise exige des cibles en
            // GENERAL pendant la passe — sa preuve de relecture ne vaut pas sous dispositions
            // optimales. Le scanner refusait alors toute fusion EN SILENCE : un recomp.ini avec
            // optimal_layouts=true désactivait le gain (−92 % de passes) sans que l'utilisateur le
            // sache. La fonction étant cosmétique sur MoltenVK (zéro delta mesuré, verdict
            // cutscene-fixedcost), c'est elle qui cède : forcée à faux, bruyamment.
            HLOG("vk", "optimal_layouts forced OFF: precise pass merging is enabled by default and requires GENERAL in-pass target layouts "
                       "(set RECOMP_PASS_MERGE_PRECISE=0 to opt out; optimal layouts are cosmetic-cost on MoltenVK) — the ini/menu value is ignored");
            return false;
        }
        return true;
    }();
    return v;
}
VkImageLayout att_optimal(VkImageAspectFlags a) {
    return (a & VK_IMAGE_ASPECT_COLOR_BIT) ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                                           : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
}
// RECOMP_PASSLOG=N (diagnostic, inactif par défaut) : un segment par passe dynamique ouverte dans le
// chemin de dessin, refermée avec la cause — mesure la fragmentation des passes (ombres) sans capture externe.
// why : 1 cibles changées (rtkey), 2 danger VS (RAW), 3 barrière du jeu, 4 calcul, 5 copie/effacement de texture,
// 6 soumission/vidage, 7 initialisation d'image, 8 publication d'échantillonneur, 9 destruction d'images, 0 autre.
struct PassSeg {
    bool open = false;
    uint64_t depth_key = 0;
    int dw = 0, dh = 0, dfmt = -1, dlevel = 0, dlayer = 0;
    int nrt = 0;
    uint64_t rt0 = 0;
    uint64_t draws0 = 0;
    uint64_t idx = 0;
};
static PassSeg g_seg;
static long passlog_frame() {
    static const long v = getenv("RECOMP_PASSLOG") ? atol(getenv("RECOMP_PASSLOG")) : -1;
    return v;
}
static bool passlog_on() {
    const long pf = passlog_frame();
    return pf >= 0 && (long)g.cur_frame + 1 >= pf && (long)g.cur_frame + 1 < pf + 30;
}
void end_render(int why) {
    if (!g.in_render) return;
    g_pts_pending.seg = g_seg.idx;
    g_pts_pending.draws = g.frame_draws - g_seg.draws0;
    g_pts_pending.depth_key = g_seg.depth_key;
    g_pts_pending.rt0 = g_seg.rt0;
    g_pts_pending.dw = g_seg.dw;
    g_pts_pending.dh = g_seg.dh;
    g_pts_pending.dfmt = g_seg.dfmt;
    g_pts_pending.nrt = g_seg.nrt;
    g_pts_pending.why = why;
    vkCmdEndRendering(g.cb);
    g.in_render = false;
    g_fw.passes++;
    if (g_seg.open) {
        if (passlog_on())
            HLOG("passlog", "f%llu seg%llu draws %llu why %d depth %llx %dx%d fmt %d L%d/%d nrt %d rt0 %llx",
                 (unsigned long long)g.cur_frame + 1, (unsigned long long)g_seg.idx,
                 (unsigned long long)(g.frame_draws - g_seg.draws0), why,
                 (unsigned long long)g_seg.depth_key, g_seg.dw, g_seg.dh, g_seg.dfmt, g_seg.dlevel, g_seg.dlayer,
                 g_seg.nrt, (unsigned long long)g_seg.rt0);
        g_seg.open = false;
    }

    static const bool old_end = getenv("RECOMP_OLD_END_BARRIER") != nullptr;
    static const bool no_att = getenv("RECOMP_NO_ATT_BARRIER") != nullptr;
    static const bool vs_rt_all = getenv("RECOMP_VS_RT_BARRIER") != nullptr;
    if (old_end) {
        if (!no_att && !g.att.empty()) {
            std::vector<VkImageMemoryBarrier2> ibs;
            for (auto& [img, aspect] : g.att) {
                VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                ib.srcStageMask = ib.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                ib.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                                   VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
                ib.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
                ib.oldLayout = ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                ib.image = img;
                ib.subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
                ibs.push_back(ib);
            }
            VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            di.imageMemoryBarrierCount = (uint32_t)ibs.size();
            di.pImageMemoryBarriers = ibs.data();
            vkCmdPipelineBarrier2(g.cb, &di);
        }
        g.att.clear();
        barrier_all();
        return;
    }

    const VkPipelineStageFlags2 dst_common =
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
        VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
        VK_PIPELINE_STAGE_2_TRANSFER_BIT |
        (vs_rt_all ? VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT : 0);

    // Exécution seule : WAR pour les textures lues par VS/FS (absentes de g.att) avant réécriture dans la passe
    // suivante ou copy_buffer_to_texture, sans bloquer VERTEX_SHADER en sortie (revue agy).
    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    mb.srcStageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    mb.srcAccessMask = 0;
    mb.dstStageMask = dst_common | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    mb.dstAccessMask = 0;

    VkImageMemoryBarrier2 ibs[9];
    uint32_t nib = 0;
    if (!no_att) {
        for (size_t i = 0; i < g.att.size() && nib < 9; i++) {
            const VkImage img = g.att[i].first;
            const VkImageAspectFlags aspect = g.att[i].second;
            VkPipelineStageFlags2 ss = 0;
            VkAccessFlags2 sa = 0;
            if (aspect & VK_IMAGE_ASPECT_COLOR_BIT) {
                ss |= VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
                sa |= VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
            }
            if (aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
                ss |= VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                sa |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            }
            if (!ss) ss = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT, sa = VK_ACCESS_2_MEMORY_WRITE_BIT;

            VkImageMemoryBarrier2& ib = ibs[nib++];
            ib = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            ib.srcStageMask = ss;
            ib.srcAccessMask = sa;
            ib.dstStageMask = dst_common | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            ib.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                               VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                               VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
                               VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT |
                               VK_ACCESS_2_TRANSFER_WRITE_BIT;
            ib.oldLayout = optimal_layouts() ? att_optimal(aspect) : VK_IMAGE_LAYOUT_GENERAL;
            ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            ib.image = img;
            ib.subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        }
    } else if (!g.att.empty()) {
        mb.srcStageMask |= VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                           VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        mb.srcAccessMask |= VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        mb.dstAccessMask |= VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
                            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT |
                            VK_ACCESS_2_TRANSFER_WRITE_BIT;
    }

    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &mb;
    di.imageMemoryBarrierCount = nib;
    di.pImageMemoryBarriers = nib ? ibs : nullptr;
    const uint32_t mr_nb = mutate_rate("RECOMP_MUTATE_NO_BARRIER");
    static const MutWindow mw_nb = mutate_window();
    static uint64_t nb_inwin = 0;
    static uint64_t nb_seen = 0, nb_fired = 0;
    nb_seen++;
    bool fire_nb = false;
    if (mr_nb) {
        if (!mw_nb.actif) {
            fire_nb = (nb_seen % mr_nb == 0);
        } else if (mutate_in_window(mw_nb)) {
            nb_inwin++;
            fire_nb = ((nb_inwin - 1) % mr_nb == 0);
        }
    }
    if (fire_nb) {
        // Barrière manquante injectée : la passe se referme sans ordonnancement vers la suite — la classe
        // de défaut qu'une fusion de passes ou un allègement de barrières trop agressif produirait.
        if (++nb_fired == 1 || nb_fired % 50 == 0)
            HLOG("vk", "MUTATION no-barrier: %llu end_render barriers dropped so far (rate %u, frame %llu)",
                 (unsigned long long)nb_fired, mr_nb, (unsigned long long)g_submit_frame.load(std::memory_order_relaxed));
    } else {
        vkCmdPipelineBarrier2(g.cb, &di);
    }
    if (vs_rt_all) g.vs_rt_epoch++;
    // ---- injection « descripteur périmé » v2 (RECOMP_MUTATE_STALE_DESC, fenêtrée par RECOMP_MUTATE_WINDOW)
    // Première version (drop d'écritures dans tex_write) déplacée ici : la population d'écritures du jeu de
    // textures est une tempête de démarrage — trace.csv.tw mesure 2 204 appels tex_write sur toute la session
    // et zéro en jeu stabilisé — un drop là-bas ne pouvait plus jamais viser la fenêtre de capture (matrice
    // v40mat, bras staledesc). end_render est en revanche une source d'événements dense et correctement
    // ordonnancée (même fil que note_submit_frame). Le tir réécrit une rafale de 64 emplacements du jeu de
    // textures (liaison 0, échantillonnées 2D — région vivante 0..2047) avec la vue factice, SANS toucher la
    // comptabilité hôte (g_slot_vue/g_vue_slots) : la comptabilité croit la liaison faite, l'emplacement
    // montre un contenu périmé — exactement la classe « invalidation de cache de descripteurs ». Écriture
    // Vulkan-valide (même type, vue réelle) : pas de perte de device, corruption purement visuelle, persistante
    // faute de réécriture en jeu stabilisé — ce qui est précisément le défaut simulé.
    const uint32_t mr_sd = mutate_rate("RECOMP_MUTATE_STALE_DESC");
    if (mr_sd) {
        static const MutWindow mw_sd = mutate_window();
        static uint64_t sd_inwin = 0;
        bool fire_sd = false;
        if (!mw_sd.actif) {
            static uint64_t sd_seen = 0;
            fire_sd = (++sd_seen % mr_sd == 0);
        } else if (mutate_in_window(mw_sd)) {
            sd_inwin++;
            fire_sd = ((sd_inwin - 1) % mr_sd == 0);   // le premier événement en fenêtre tire toujours
        }
        if (fire_sd) {
            static uint64_t sd_fired = 0;
            // Rafale ciblée sur les emplacements VIVANTS (comptabilité hôte g_slot_vue, liaisons
            // échantillonnées 0..6) : la première version aveugle (64 emplacements consécutifs de la
            // liaison 0 en 0..2047) ne produisait aucune corruption détectée — la scène comparée ne
            // échantillonne pas ces emplacements (matrice v41mat, bras staledesc, gate PASS malgré un
            // tir en fenêtre prouvé à l'image 6500). Les emplacements vivants sont précisément ceux
            // que le jeu a liés et que la géométrie visible échantillonne.
            std::vector<VkWriteDescriptorSet> ws;
            std::vector<VkDescriptorImageInfo> iis;
            ws.reserve(g_slot_vue.size());
            iis.reserve(g_slot_vue.size());
            for (const auto& kv : g_slot_vue) {
                const uint32_t b = (uint32_t)(kv.first >> 20);
                if (b > 6) continue;   // échantillonnées seulement — samplers/miroir/stockage hors classe
                iis.push_back({VK_NULL_HANDLE, vue_factice(b), VK_IMAGE_LAYOUT_GENERAL});
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w.dstSet = g.texset;
                w.dstBinding = b;
                w.dstArrayElement = (uint32_t)(kv.first & 0xfffff);
                w.descriptorCount = 1;
                w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                w.pImageInfo = &iis.back();
                ws.push_back(w);
            }
            if (!ws.empty()) vkUpdateDescriptorSets(g.dev, (uint32_t)ws.size(), ws.data(), 0, nullptr);
            if (++sd_fired == 1 || sd_fired % 50 == 0)
                HLOG("vk", "MUTATION stale-desc: %llu live-slot sweeps so far (%zu slots last, rate %u, frame %llu)",
                     (unsigned long long)sd_fired, ws.size(), mr_sd, (unsigned long long)current_frame_ordinal());
        }
    }
    g.att.clear();
    passts_write(1);   // RECOMP_PASS_TS : borne de fin de passe (après l'émission des barrières)
}

// ---------------------------------------------------------------- textures du jeu (block-linear)
// Disposition établie sur les données du jeu (textures « packagées » vidées par RECOMP_TEX_DUMP) :
//  * GOB de 64 o × 8 lignes ; l'unité de 16 o (octets x[0..3] d'une ligne) est rangée dans le GOB
//    selon y0 (bit 4), y1 (bit 5), x4 (bit 6), y2 (bit 7), x5 (bit 8) — pas l'ordre Maxwell
//    (y0, x4, y1, y2, x5) ;
//  * blocs de bh GOB de haut, en colonnes d'un GOB de large, de gauche à droite puis de haut en bas ;
//  * hauteur de bloc d'un niveau = min(2^L, plus petite puissance de 2 de GOB couvrant le niveau,
//    16 au plus), L = premier octet de NVNpackagedTextureLayout (0 à 4) ;
//  * niveaux de mip à la suite (largeur alignée sur 64 o, hauteur sur 8·bh lignes).
// Pour un format compressé, une « ligne » est une rangée de blocs 4×4.
uint32_t std_block_height(uint32_t rows) {
    uint32_t bh = 16;
    while (bh > 1 && rows <= (bh / 2) * 8) bh >>= 1;
    return bh;
}
uint64_t bl_level_size(uint32_t wbytes, uint32_t rows, uint32_t bh) {
    uint64_t wg = (wbytes + 63) / 64;
    uint64_t ra = (rows + 8ull * bh - 1) / (8ull * bh) * (8ull * bh);
    return wg * 64 * ra;
}
// Désentrelacement d'un niveau block-linear (GOB de 64 octets × 8 lignes, 512 octets ; blocs de bh GOB en hauteur)
// vers des lignes contiguës. Une ligne y, octets [x, x + 16) : voir l'adresse o ci-dessous.
// Lignes [y0, y1) une par une, par morceaux de 16 octets (bords d'une bande et fin de ligne de moins de 64 octets)
void deswizzle_lignes(const uint8_t* src, uint8_t* dst, uint32_t wbytes, uint32_t bh, uint32_t y0, uint32_t y1) {
    const uint64_t wg = (wbytes + 63) / 64, col = 512ull * bh;
    const uint32_t x64 = wbytes & ~63u;
    for (uint32_t y = y0; y < y1; y++) {
        const uint64_t rb = (uint64_t)(y / (8 * bh)) * wg * col + (uint64_t)((y % (8 * bh)) / 8) * 512;
        const uint32_t yo = ((y & 1) << 4) | (((y >> 1) & 1) << 5) | (((y >> 2) & 1) << 7);
        uint8_t* d = dst + (uint64_t)y * wbytes;
        const uint8_t* s = src + rb + yo;
        uint32_t x = 0;
        for (; x < x64; x += 64, s += col) {   // 64 octets d'un GOB : 4 morceaux de taille fixe
            memcpy(d + x, s, 16);
            memcpy(d + x + 16, s + 64, 16);
            memcpy(d + x + 32, s + 256, 16);
            memcpy(d + x + 48, s + 320, 16);
        }
        for (; x < wbytes; x += 16) {
            const uint64_t o = rb + (uint64_t)(x >> 6) * col + yo + (((x >> 4) & 1) << 6) + (((x >> 5) & 1) << 8);
            memcpy(d + x, src + o, std::min<uint32_t>(16, wbytes - x));
        }
    }
}
// Lignes [y0, y1) d'un niveau (y1 = 0 : jusqu'à la fin) ; les bandes de lignes sont indépendantes. Par groupes de 8
// lignes alignés, GOB par GOB dans l'ordre de la source (2026-11-12) : ≈ 3 fois plus rapide que l'ancienne version
// ligne par ligne, dont chaque morceau de 16 octets passait par un memcpy de taille variable (essai : 0,93 → 2,9 Go/s
// sur un cœur, mêmes octets sur 1 254 formes de niveaux et de bandes).
void deswizzle_level(const uint8_t* src, uint8_t* dst, uint32_t wbytes, uint32_t rows, uint32_t bh, uint32_t y0 = 0,
                     uint32_t y1 = 0) {
    const uint64_t wg = (wbytes + 63) / 64, col = 512ull * bh;
    if (!y1 || y1 > rows) y1 = rows;
    const uint32_t x64 = wbytes & ~63u;
    uint32_t y = y0;
    const uint32_t ya = std::min(y1, (y0 + 7) & ~7u);
    deswizzle_lignes(src, dst, wbytes, bh, y, ya);   // début d'une bande pas aligné sur 8 lignes
    for (y = ya; y + 8 <= y1; y += 8) {
        const uint8_t* s = src + (uint64_t)(y / (8 * bh)) * wg * col + (uint64_t)((y % (8 * bh)) / 8) * 512;
        uint8_t* d = dst + (uint64_t)y * wbytes;
        for (uint32_t x = 0; x < x64; x += 64, s += col) {
            uint8_t* dd = d + x;
            for (uint32_t r = 0; r < 8; r++, dd += wbytes) {
                const uint32_t yo = ((r & 1) << 4) | (((r >> 1) & 1) << 5) | (((r >> 2) & 1) << 7);
                memcpy(dd, s + yo, 16);
                memcpy(dd + 16, s + yo + 64, 16);
                memcpy(dd + 32, s + yo + 256, 16);
                memcpy(dd + 48, s + yo + 320, 16);
            }
        }
        if (x64 < wbytes)   // fin de ligne de moins de 64 octets
            for (uint32_t r = 0; r < 8; r++) {
                const uint32_t yy = y + r;
                const uint64_t rb = (uint64_t)(yy / (8 * bh)) * wg * col + (uint64_t)((yy % (8 * bh)) / 8) * 512;
                const uint32_t yo = ((yy & 1) << 4) | (((yy >> 1) & 1) << 5) | (((yy >> 2) & 1) << 7);
                uint8_t* dl = dst + (uint64_t)yy * wbytes;
                for (uint32_t x = x64; x < wbytes; x += 16) {
                    const uint64_t o = rb + (uint64_t)(x >> 6) * col + yo + (((x >> 4) & 1) << 6) + (((x >> 5) & 1) << 8);
                    memcpy(dl + x, src + o, std::min<uint32_t>(16, wbytes - x));
                }
            }
    }
    deswizzle_lignes(src, dst, wbytes, bh, std::max(y, ya), y1);   // fin d'une bande
}

// Envoi « dans l'ordre de la source » (2026-11-18, runs 23-24) : un travail = un morceau de 1 Mo de la source (celui de
// l'empreinte) ; chaque GOB est lu une seule fois, recopié vers ses 8 lignes (écritures non temporelles de 64 o quand
// la destination est alignée) puis ajouté à l'empreinte du morceau tant qu'il est dans le cache L1. Avant : bandes de
// lignes désentrelacées, puis une seconde lecture complète de la source pour l'empreinte ; la mémoire était le
// facteur limitant (runs 23-24 : ≈ 0,15 à 0,23 ms/Mo sur 4 fils, quel que soit le type mémoire du tampon). Banc
// d'essai, 320 Mo sur 4 fils : 56 → 31 ms, mêmes octets et mêmes empreintes. RECOMP_DESWIZZLE_OLD=1 : ancien chemin.
struct Hacheur {   // 4 accumulateurs indépendants (revue agy) : brise la chaîne scalaire série (~17 -> ~5 cycles/32 o).
    uint64_t h0, h1, h2, h3;   // suite() par multiples de 32 o : la phase de lane revient à 0 à chaque frontière 32 o
    explicit Hacheur(uint64_t n)               // (donc pas de décalage entre les appels par GOB de 512 o et hash_bloc).
        : h0(0x9E3779B97F4A7C15ull ^ n), h1(0x87C37B91114253D5ull ^ n),
          h2(0x4CF5AD432745937Full ^ n), h3(0x52DCE729DA3ED6A5ull ^ n) {}
    inline void suite(const uint8_t* p, uint64_t n) {   // précondition : (n & 31) == 0
        uint64_t r0 = h0, r1 = h1, r2 = h2, r3 = h3;
        for (uint64_t i = 0; i < n; i += 32) {
            uint64_t a, b, c, d;
            memcpy(&a, p + i, 8); memcpy(&b, p + i + 8, 8); memcpy(&c, p + i + 16, 8); memcpy(&d, p + i + 24, 8);
            r0 = (r0 ^ (a * 0x87C37B91114253D5ull)) * 0x4CF5AD432745937Full;
            r1 = (r1 ^ (b * 0x52DCE729DA3ED6A5ull)) * 0x87C37B91114253D5ull;
            r2 = (r2 ^ (c * 0x4CF5AD432745937Full)) * 0x52DCE729DA3ED6A5ull;
            r3 = (r3 ^ (d * 0x9E3779B97F4A7C15ull)) * 0x4CF5AD432745937Full;
            r0 ^= r0 >> 29; r1 ^= r1 >> 29; r2 ^= r2 >> 29; r3 ^= r3 >> 29;   // diffusion vers le bas (anti-annulation bit 63)
        }
        h0 = r0, h1 = r1, h2 = r2, h3 = r3;
    }
    uint64_t fin(const uint8_t* p, uint64_t n) const {
        uint64_t h = (h0 ^ (h1 * 0x87C37B91114253D5ull)) * 0x4CF5AD432745937Full;
        h = (h ^ (h2 * 0x52DCE729DA3ED6A5ull)) * 0x87C37B91114253D5ull;
        h = (h ^ (h3 * 0x9E3779B97F4A7C15ull)) * 0x4CF5AD432745937Full;
        h ^= h >> 29;
        for (uint64_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
        return h ^ (h >> 31);
    }
};
struct RegionBL { uint64_t soff, taille; uint8_t* dst; uint32_t wbytes, rows, bh; };   // un niveau d'une couche
inline void gob_vers_lignes(const RegionBL& R, const uint8_t* q, uint32_t x, uint32_t y, bool nt) {
    if (y >= R.rows) return;   // lignes de remplissage du dernier bloc
    const uint32_t nr = std::min<uint32_t>(8, R.rows - y);
    static const uint32_t YO[8] = {0, 16, 32, 48, 128, 144, 160, 176};   // ligne r du GOB (bits y0 → 4, y1 → 5, y2 → 7)
    uint8_t* d = R.dst + (uint64_t)y * R.wbytes + x;
    if (x + 64 <= R.wbytes) {
        for (uint32_t r = 0; r < nr; r++, d += R.wbytes) {
            const uint8_t* s = q + YO[r];   // octets x[0..15] / [16..31] / [32..47] / [48..63] : +0, +64, +256, +320
#if defined(__aarch64__)
            // ARM64 n'a pas de « streaming stores » NEON portables : quatre accès de 16 octets non alignés produisent
            // exactement les mêmes octets que les deux accès AVX2 de 32 octets du chemin x86.
            const uint8x16_t a0 = vld1q_u8(s);
            const uint8x16_t a1 = vld1q_u8(s + 64);
            const uint8x16_t b0 = vld1q_u8(s + 256);
            const uint8x16_t b1 = vld1q_u8(s + 320);
            // Écritures non temporelles : mesuré sur les textures réelles du changement de scène (148 Mo, M2 Pro),
            // 2,0 à 2,7 fois plus rapide que vst1q à 6 fils, et davantage en lot agrégé — la destination part au GPU,
            // la lecture pour possession de chaque ligne de cache n'a aucun intérêt. macOS : activé par défaut ;
            // RECOMP_DESWIZZLE_STNP=0 revient à vst1q. Autres plateformes : ancien comportement (la variable active).
            static const bool stnp_on = [] {
                const char* e = getenv("RECOMP_DESWIZZLE_STNP");
#ifdef __APPLE__
                return !e || *e != '0';
#else
                return e != nullptr;
#endif
            }();
            if (nt && stnp_on) {
                asm volatile("stnp %q0, %q1, [%4]\n\t" "stnp %q2, %q3, [%4, #32]"
                             :: "w"(a0), "w"(a1), "w"(b0), "w"(b1), "r"(d) : "memory");
            } else {
                vst1q_u8(d, a0); vst1q_u8(d + 16, a1); vst1q_u8(d + 32, b0); vst1q_u8(d + 48, b1);
            }
#else
            const __m256i a = _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_loadu_si128((const __m128i*)s)),
                                                      _mm_loadu_si128((const __m128i*)(s + 64)), 1);
            const __m256i b = _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_loadu_si128((const __m128i*)(s + 256))),
                                                      _mm_loadu_si128((const __m128i*)(s + 320)), 1);
            if (nt) {
                _mm256_stream_si256((__m256i*)d, a);
                _mm256_stream_si256((__m256i*)(d + 32), b);
            } else {
                _mm256_storeu_si256((__m256i*)d, a);
                _mm256_storeu_si256((__m256i*)(d + 32), b);
            }
#endif
        }
    } else {   // fin de ligne de moins de 64 octets
        static const uint32_t PO[4] = {0, 64, 256, 320};
        for (uint32_t r = 0; r < nr; r++, d += R.wbytes)
            for (uint32_t i = 0; i < 4 && x + 16 * i < R.wbytes; i++)
                memcpy(d + 16 * i, q + YO[r] + PO[i], std::min<uint32_t>(16, R.wbytes - x - 16 * i));
    }
}
// Prélève la part des 64 échantillons de l'empreinte éparse qui tombe dans [m0, m1). Chaque octet de
// destination n'est écrit que par le morceau source qui le contient : les fils ne se partagent jamais une case.
inline void eparse_collecte(const uint8_t* src, uint64_t total, uint64_t m0, uint64_t m1, uint8_t* t) {
    for (uint64_t k = 0; k < 64; k++) {
        const uint64_t pos = (total - 64) * k / 63;
        const uint64_t a = std::max(pos, m0), b = std::min(pos + 64, m1);
        if (a < b) memcpy(t + k * 64 + (a - pos), src + a, b - a);
    }
}
// Morceau [m0, m1) de la source (offsets depuis src) : désentrelacé vers les régions qu'il recouvre (triées, disjointes,
// commençant sur un GOB), empreinte hash_bloc(src + m0, m1 − m0) rendue. ep/ep_total non nuls : les échantillons de
// l'empreinte éparse recouverts par ce morceau sont copiés pendant que ses octets sont déjà en train d'être lus.
uint64_t envoi_morceau_source(const uint8_t* src, const RegionBL* rg, size_t nrg, uint64_t m0, uint64_t m1,
                              uint8_t* ep = nullptr, uint64_t ep_total = 0) {
    if (ep) eparse_collecte(src, ep_total, m0, m1, ep);
    Hacheur H(m1 - m0);
    uint64_t o = m0;
    bool nt_fait = false;
    for (size_t i = 0; i < nrg && o < m1; i++) {
        const RegionBL& R = rg[i];
        const uint64_t a = std::max(o, R.soff), b = std::min(m1, R.soff + R.taille);
        if (a >= b) continue;
        if (a > o) H.suite(src + o, a - o);   // entre deux couches : empreinte seulement
        const uint64_t wg = (R.wbytes + 63) / 64, col = 512ull * R.bh, lb = wg * col;
        const bool nt = (R.wbytes % 64) == 0 && ((uintptr_t)R.dst % 64) == 0;
        nt_fait |= nt;
        const uint64_t rel = a - R.soff;
        uint32_t br = (uint32_t)(rel / lb), c = (uint32_t)(rel % lb / col), gg = (uint32_t)(rel % col / 512);
        for (uint64_t off = a; off < b; off += 512) {   // GOB par GOB, dans l'ordre de la source
            // Lecture unique de la RAM invitée : le jeu peut réécrire ce GOB pendant l'envoi. Sans copie,
            // gob_vers_lignes et H.suite relisaient q deux fois ; une écriture entre les deux donnait un
            // tampon désentrelacé périmé mais une empreinte du nouveau contenu -> corruption permanente
            // indétectable (le contrôle à l'usage compare hash(neuf) == hash(neuf)). On copie une fois.
            alignas(64) uint8_t gob[512];
            memcpy(gob, src + off, 512);
            gob_vers_lignes(R, gob, c * 64, br * 8 * R.bh + gg * 8, nt);
            H.suite(gob, 512);
            if (++gg == R.bh) {
                gg = 0;
                if (++c == wg) c = 0, br++;
            }
        }
        o = b;
    }
    const uint64_t r = (m1 - o) & ~31ull;
    H.suite(src + o, r);
    o += r;
    if (nt_fait) {
#if defined(__aarch64__)
        asm volatile("dmb ish" ::: "memory");   // ordonne les écritures NEON avant la copie par le GPU
#else
        _mm_sfence();   // écritures non temporelles visibles avant la copie par le GPU
#endif
    }
    return H.fin(src + o, m1 - o);
}

// ================================ désentrelacement bloc-linéaire sur GPU (desw.comp) ================================
// La permutation bloc-linéaire → linéaire des grosses textures packagées part au processeur graphique : la source
// est lue sans copie dans la mémoire invitée importée (adresses périphériques, pages épinglées — mem_epingler), la
// destination est le tampon de transit habituel, et les copies image suivent dans le même enregistrement après une
// barrière. Le processeur ne garde que l'empreinte de la source (lecture seule, séquentielle). Sécurité mémoire :
// le chemin n'est pris que si la source est ENTIÈREMENT couverte par un import ; or les pages importées sont
// épinglées et jamais rendues tant que l'import vit (mem_epingler, plage_importee revérifiée par morceau), et la
// destruction d'un import est déjà bornée par la série chronologique — aucune garde supplémentaire n'est requise.
// Spec : docs/plans/specs/gpu-deswizzle-spec.md.
struct DeswPush {   // bloc poussoir de desw.comp — que des uint64 (glslang : blocs mixtes refusés)
    uint64_t src, dst, w, h, layers, levels, bpu, unit, layout0, total;
};
static_assert(sizeof(DeswPush) == 80, "bloc poussoir de desw.comp");

struct DeswGpu {
    bool tente = false, pret = false;   // pret : pipeline créé ET auto-test réussi
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    uint32_t max_wg = 65535;
};
DeswGpu g_desw;
uint64_t g_tex_desw_gpu = 0, g_tex_desw_gpu_bytes = 0;   // envois dont le désentrelacement est parti au GPU

// Réglage vivant (recomp.ini, menu Graphismes ; RECOMP_DESWIZZLE_GPU au lancement) — relu à chaque texture, le
// menu le change pendant la partie. Le pipeline et l'auto-test existent au démarrage quelle que soit la valeur :
// la bascule n'attend rien. Actif par défaut sur macOS, ailleurs en essai (settings.h).
bool desw_actif() {
    return settings().deswizzle_gpu && desw_pret();
}

uint64_t desw_gpu_seuil() {
    static const uint64_t v = [] {
        const char* e = getenv("RECOMP_DESWIZZLE_GPU_MIN");
        return e && *e ? (uint64_t)atoll(e) : 256ull << 10;
    }();
    return v;
}

bool desw_creer() {
    if (g_desw.tente) return g_desw.pl != VK_NULL_HANDLE;
    g_desw.tente = true;
    VkPushConstantRange pc{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(DeswPush)};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pc;
    if (vkCreatePipelineLayout(g.dev, &pli, nullptr, &g_desw.pl) != VK_SUCCESS) return false;
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = sizeof DESW_SPV;
    mi.pCode = DESW_SPV;
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(g.dev, &mi, nullptr, &m) != VK_SUCCESS) return false;
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main",
                nullptr};
    ci.layout = g_desw.pl;
    const VkResult r = vkCreateComputePipelines(g.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &g_desw.pipe);
    vkDestroyShaderModule(g.dev, m, nullptr);
    if (r != VK_SUCCESS) return false;
    g_desw.max_wg = g.props.limits.maxComputeWorkGroupCount[0];
    return true;
}

// Enregistre le calcul d'une texture : une invocation par octet linéaire de sortie (trous d'alignement compris),
// grille bornée par le pilote — le pas couvrant du shader reprend l'excédent.
void desw_cmd(VkCommandBuffer cb, const DeswPush& pc) {
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_desw.pipe);
    vkCmdPushConstants(cb, g_desw.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(DeswPush), &pc);
    const uint32_t groupes = (uint32_t)std::min<uint64_t>((pc.total / 16 + 255) / 256, g_desw.max_wg ? g_desw.max_wg : 65535);
    vkCmdDispatch(cb, groupes ? groupes : 1, 1, 1);
}

// Les copies qui suivent lisent ce que le calcul vient d'écrire dans le tampon de transit.
void barrier_desw_copie(VkCommandBuffer cb, VkBuffer b, uint64_t off, uint64_t size) {
    VkBufferMemoryBarrier2 bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
    bb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    bb.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    bb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    bb.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
    bb.srcQueueFamilyIndex = bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bb.buffer = b;
    bb.offset = off;
    bb.size = size;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.bufferMemoryBarrierCount = 1;
    di.pBufferMemoryBarriers = &bb;
    vkCmdPipelineBarrier2(cb, &di);
}

// Arithmétique des niveaux d'une texture packagée, partagée par l'auto-test : strictement celle de upload_packaged.
struct DeswLv { uint32_t wbytes, rows, bh; uint64_t soff, doff, bl, lin; };
void desw_niveaux(uint32_t w, uint32_t h, uint32_t levels, uint32_t bpu, uint32_t unit, uint32_t layout0,
                  std::vector<DeswLv>& lv, uint32_t* bh0_out, uint64_t* stride_out, uint64_t* doff_out) {
    const uint32_t bhmax = 1u << std::min<uint32_t>(layout0, 4);
    uint64_t soff = 0, doff = 0;
    uint32_t bh0 = 1;
    for (uint32_t l = 0; l < levels; l++) {
        const uint32_t pw = std::max(1u, w >> l), ph = std::max(1u, h >> l);
        const uint32_t wbytes = (pw + unit - 1) / unit * bpu, rows = (ph + unit - 1) / unit;
        const uint32_t bh = std::min(bhmax, std_block_height(rows));
        if (!l) bh0 = bh;
        const uint64_t bl = bl_level_size(wbytes, rows, bh);
        lv.push_back({wbytes, rows, bh, soff, doff, bl, (uint64_t)wbytes * rows});
        soff += bl;
        doff = (doff + (uint64_t)wbytes * rows + 15) & ~15ull;
    }
    const uint64_t blk = 512ull * bh0;
    *bh0_out = bh0;
    *stride_out = (soff + blk - 1) / blk * blk;
    *doff_out = doff;
}

// Auto-test à l'initialisation (RECOMP_DESWIZZLE_GPU) : formes synthétiques — fins de mip avec trous, unités
// compressées, tailles non puissances de deux, couches multiples, GOBs partiels — désentrelacées par le GPU puis
// comparées octet par octet à deswizzle_level sur tout le linéaire, y compris les trous (préremplis d'une
// sentinelle dans les deux tampons : un calcul qui y écrit est détecté). Décalage de destination non nul dans un
// même tampon, comme les morceaux d'arène. Un échec quelconque éteint le chemin GPU pour toujours.
bool desw_autotest() {
    struct Forme { uint32_t w, h, levels, layers, bpu, unit, layout0; };
    const Forme formes[] = {
        {256, 256, 1, 1, 4, 1, 4},       // cas simple RGBA8
        {67, 69, 2, 3, 1, 1, 4},         // R8 non puissance de deux, trous, couches (revue : GOBs partiels)
        {128, 64, 4, 1, 8, 4, 4},        // compressé 4×4 (BC2/BC3), queue de mips
        {1024, 512, 3, 1, 4, 1, 2},      // bhmax réduit par layout0
        {33, 1, 1, 6, 4, 1, 4},          // une ligne, six couches (cube), fin de ligne < 64 octets
        {5, 7, 3, 1, 4, 1, 4},           // minuscule : mips d'un octet, trous systématiques
        {300, 200, 2, 1, 16, 4, 4},      // BC7 largeur non multiple de 64 octets
    };
    // Passage unique : géométrie et placement dans les deux tampons de test, puis tailles exactes.
    struct Attente {
        const Forme* f;
        uint64_t soff = 0, doff = 0, dofftotal = 0, stride = 0, lin = 0;
        std::vector<DeswLv> lv;
    };
    std::vector<Attente> att;
    uint64_t so = 0, dfo = 0;
    for (const Forme& f : formes) {
        Attente a;
        a.f = &f;
        uint32_t bh0;
        desw_niveaux(f.w, f.h, f.levels, f.bpu, f.unit, f.layout0, a.lv, &bh0, &a.stride, &a.lin);
        a.dofftotal = a.lin * f.layers;
        a.soff = so;
        a.doff = dfo + 4096;   // morceau non nul dans le tampon, comme dans l'arène
        so = (so + a.stride * f.layers + 4095) & ~4095ull;
        dfo = (a.doff + a.dofftotal + 4095) & ~4095ull;
        att.push_back(std::move(a));
    }
    const uint64_t src_cap = so + 4096, dst_cap = dfo + 4096;
    VkBuffer sb = VK_NULL_HANDLE, db = VK_NULL_HANDLE;
    VkDeviceMemory sm = VK_NULL_HANDLE, dm = VK_NULL_HANDLE;
    const VkBufferUsageFlags uso = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                                   VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bool okbuf = make_buffer(src_cap, uso, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &sb, &sm) &&
                 make_buffer(dst_cap, uso, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &db, &dm);
    if (!okbuf) {
        HLOG("vk", "deswizzle self-test: scratch buffers refused — GPU path stays off");
        if (sb) vkDestroyBuffer(g.dev, sb, nullptr), vkFreeMemory(g.dev, sm, nullptr);
        if (db) vkDestroyBuffer(g.dev, db, nullptr), vkFreeMemory(g.dev, dm, nullptr);
        return false;
    }
    uint8_t *sp = nullptr, *dp = nullptr;
    vkMapMemory(g.dev, sm, 0, VK_WHOLE_SIZE, 0, (void**)&sp);
    vkMapMemory(g.dev, dm, 0, VK_WHOLE_SIZE, 0, (void**)&dp);
    VkBufferDeviceAddressInfo dai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    dai.buffer = sb;
    const uint64_t sda = vkGetBufferDeviceAddress(g.dev, &dai);
    dai.buffer = db;
    const uint64_t dda = vkGetBufferDeviceAddress(g.dev, &dai);
    if (!sp || !dp || !sda || !dda) {
        HLOG("vk", "deswizzle self-test: no device address on scratch buffers — GPU path stays off");
        vkDestroyBuffer(g.dev, sb, nullptr), vkFreeMemory(g.dev, sm, nullptr);
        vkDestroyBuffer(g.dev, db, nullptr), vkFreeMemory(g.dev, dm, nullptr);
        return false;
    }
    // Motif déterministe : chaque octet de source distinct de ses voisins de permutation.
    for (uint64_t i = 0; i < src_cap; i++) sp[i] = (uint8_t)((i * 2654435761ull) >> 13);
    memset(dp, 0xAA, dst_cap);

    bool pret = false;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(g.cb, &bi) == VK_SUCCESS) {
        for (const Attente& a : att) {
            const Forme& f = *a.f;
            DeswPush pc{sda + a.soff, dda + a.doff, f.w, f.h, f.layers, f.levels, f.bpu, f.unit, f.layout0, a.dofftotal};
            desw_cmd(g.cb, pc);
        }
        vkEndCommandBuffer(g.cb);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &g.cb;
        pret = vkQueueSubmit(g.q, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS && vkDeviceWaitIdle(g.dev) == VK_SUCCESS;
    }

    int formes_ok = 0;
    if (pret)
        for (const Attente& a : att) {
            const Forme& f = *a.f;
            // Référence processeur : tampon entier à la sentinelle, niveaux désentrelacés dedans.
            std::vector<uint8_t> ref(a.dofftotal, 0xAA);
            for (uint32_t layer = 0; layer < f.layers; layer++)
                for (const DeswLv& v : a.lv)
                    deswizzle_level(sp + a.soff + layer * a.stride + v.soff, ref.data() + layer * a.lin + v.doff,
                                    v.wbytes, v.rows, v.bh);
            const uint8_t* got = dp + a.doff;
            bool egal = memcmp(got, ref.data(), a.dofftotal) == 0;
            // Sentinelle avant le morceau (le décalage) : jamais écrite non plus.
            for (uint64_t i = 0; i < 64 && egal; i++)
                if (dp[a.doff - 64 + i] != 0xAA) egal = false;
            if (!egal) {
                uint64_t premier = 0;
                while (premier < a.dofftotal && got[premier] == ref[premier]) premier++;
                HLOG("vk", "deswizzle self-test: MISMATCH %ux%u levels %u layers %u bpu %u unit %u (first diff at "
                           "linear byte %llu of %llu) — GPU path stays off", f.w, f.h, f.levels, f.layers, f.bpu,
                     f.unit, (unsigned long long)premier, (unsigned long long)a.dofftotal);
            } else formes_ok++;
        }
    vkDestroyBuffer(g.dev, sb, nullptr);
    vkFreeMemory(g.dev, sm, nullptr);
    vkDestroyBuffer(g.dev, db, nullptr);
    vkFreeMemory(g.dev, dm, nullptr);
    // Banc d'essai (diagnostic, RECOMP_DESW_BENCH) : débit de la permutation sur une grosse texture contre débit
    // d'une copie pure de même taille — mesure si le shader est borné par le calcul ou par la mémoire.
    if (pret && getenv("RECOMP_DESW_BENCH")) {
        const uint32_t bw = 2048, bh2 = 2048, bl2 = 8;   // RGBA8, 8 couches : 128 Mo par permutation
        const uint64_t cap = 128ull << 20;
        VkBuffer b2 = VK_NULL_HANDLE, c2 = VK_NULL_HANDLE;
        VkDeviceMemory m2 = VK_NULL_HANDLE, n2 = VK_NULL_HANDLE;
        const VkBufferUsageFlags u2 = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (make_buffer(cap, u2, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &b2, &m2) &&
            make_buffer(cap, u2, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &c2, &n2)) {
            VkBufferDeviceAddressInfo dai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
            dai.buffer = b2;
            const uint64_t s2 = vkGetBufferDeviceAddress(g.dev, &dai);
            dai.buffer = c2;
            const uint64_t d2 = vkGetBufferDeviceAddress(g.dev, &dai);
            auto chrono_ms = [](std::chrono::steady_clock::time_point a) {
                return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - a).count() / 1e6;
            };
            DeswLv lv0;
            std::vector<DeswLv> lvv;
            uint32_t bh0b;
            uint64_t strideb, linb;
            desw_niveaux(bw, bh2, 1, 4, 1, 4, lvv, &bh0b, &strideb, &linb);
            double best_p = 1e9, best_c = 1e9;
            for (int essai = 0; essai < 4; essai++) {
                VkCommandBufferBeginInfo bi2{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                bi2.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                vkBeginCommandBuffer(g.cb, &bi2);
                DeswPush pc{s2, d2, bw, bh2, bl2, 1, 4, 1, 4, cap};
                desw_cmd(g.cb, pc);
                vkEndCommandBuffer(g.cb);
                VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
                si.commandBufferCount = 1;
                si.pCommandBuffers = &g.cb;
                const auto t0 = std::chrono::steady_clock::now();
                vkQueueSubmit(g.q, 1, &si, VK_NULL_HANDLE);
                vkDeviceWaitIdle(g.dev);
                best_p = std::min(best_p, chrono_ms(t0));
                vkResetCommandBuffer(g.cb, 0);
                VkCommandBufferBeginInfo bi3{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                bi3.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                vkBeginCommandBuffer(g.cb, &bi3);
                VkBufferCopy cp{0, 0, cap};
                vkCmdCopyBuffer(g.cb, b2, c2, 1, &cp);
                vkEndCommandBuffer(g.cb);
                const auto t1 = std::chrono::steady_clock::now();
                vkQueueSubmit(g.q, 1, &si, VK_NULL_HANDLE);
                vkDeviceWaitIdle(g.dev);
                best_c = std::min(best_c, chrono_ms(t1));
            }
            HLOG("vk", "deswizzle bench: 128 MB permuted in %.2f ms (%.1f GB/s); plain copy %.2f ms (%.1f GB/s); ratio %.1f",
                 best_p, cap / best_p / 1e6, best_c, cap / best_c / 1e6, best_p / std::max(best_c, 0.01));
            vkDestroyBuffer(g.dev, b2, nullptr);
            vkFreeMemory(g.dev, m2, nullptr);
            vkDestroyBuffer(g.dev, c2, nullptr);
            vkFreeMemory(g.dev, n2, nullptr);
        }
    }
    if (pret && formes_ok == (int)(sizeof formes / sizeof formes[0])) {
        HLOG("vk", "deswizzle self-test: %d shapes exact (mip tails, holes, compressed units, layers)", formes_ok);
        return true;
    }
    if (pret)
        HLOG("vk", "deswizzle self-test FAILED (%d/%zu shapes) — packaged textures keep the CPU path", formes_ok,
             sizeof formes / sizeof formes[0]);
    else
        HLOG("vk", "deswizzle self-test: submission failed — packaged textures keep the CPU path");
    return false;
}

// Pipeline créé et auto-test réussi, une fois au démarrage ; faux pour toujours sinon.
bool desw_pret() {
    static const bool v = [] {
        if (!g_desw_8bit) return false;
        if (!desw_creer()) return false;
        g_desw.pret = desw_autotest();
        return g_desw.pret;
    }();
    return v;
}

// RECOMP_DESWIZZLE_GPU_VERIFY (diagnostic) : la sortie linéaire du calcul est comparée à une référence processeur,
// niveau par niveau (les trous d'alignement ne sont jamais écrits — ils gardent le contenu antérieur du tampon de
// transit et ne sont pas copiés). La comparaison attend la fin de la soumission, relevée à la série chronologique ;
// le tampon de transit n'est recyclé qu'après cette même série, sa projection reste donc valide jusque-là.
struct DeswVerifyLv { uint64_t doff; uint32_t wbytes, rows; };
struct DeswVerify {
    uint64_t serial = 0, addr = 0, lin_couche = 0;
    uint32_t w = 0, h = 0, layers = 0;
    const uint8_t* gpu = nullptr;
    std::vector<uint8_t> ref;
    std::vector<DeswVerifyLv> lv;
};
std::deque<DeswVerify> g_desw_verify;
uint64_t g_desw_verify_ok = 0, g_desw_verify_bad = 0;

// Contrôle post-achèvement du chemin copie nulle (risque C2 de docs/plans/specs/gpu-deswizzle-spec.md) : les ouvriers
// empreintent la source avant que le calcul ne l'ait lue sur GPU ; une réécriture transitoire ensuite effacée
// laisserait une image périmée en cache pour toujours (l'empreinte y répond toujours). Quand la soumission est
// finie — le GPU ne lit plus — l'empreinte éparse est refaite et comparée ; différente, l'image envoyée est
// suspecte : invalidée, elle repart d'un contenu certain au prochain usage. RECOMP_DESW_REHASH=0 : jamais (essais).
struct DeswRehash {
    uint64_t serial = 0, addr = 0, n = 0, eparse = 0, up_frame = 0;
    const Image* im = nullptr;
};
std::deque<DeswRehash> g_desw_rehash;
uint64_t g_desw_rehash_ok = 0, g_desw_rehash_invalide = 0, g_desw_rehash_sautes = 0;
bool desw_rehash_actif() {
    static const bool v = [] {
        const char* e = getenv("RECOMP_DESW_REHASH");
        return !(e && *e == '0');
    }();
    return v;
}

void desw_verify_sweep() {
    if (g_desw_verify.empty()) return;
    const uint64_t done = gpu_done_serial();
    while (!g_desw_verify.empty() && g_desw_verify.front().serial <= done) {
        DeswVerify v = std::move(g_desw_verify.front());
        g_desw_verify.pop_front();
        uint64_t mauvais = 0, octets = 0;
        int64_t premier_niveau = -1;
        uint64_t premier_off = 0;
        for (uint32_t layer = 0; layer < v.layers; layer++)
            for (size_t l = 0; l < v.lv.size(); l++) {
                const DeswVerifyLv& L = v.lv[l];
                const uint64_t off = layer * v.lin_couche + L.doff;
                const uint64_t n = (uint64_t)L.wbytes * L.rows;
                octets += n;
                if (!memcmp(v.gpu + off, v.ref.data() + off, n)) continue;
                if (!mauvais) {
                    premier_niveau = (int64_t)l;
                    uint64_t i = 0;
                    while (i < n && v.gpu[off + i] == v.ref[off + i]) i++;
                    premier_off = off + i;
                }
                mauvais++;
            }
        if (mauvais) {
            g_desw_verify_bad++;
            HLOG("vk", "DESWIZZLE VERIFY MISMATCH: texture %llx %ux%u, %llu level-regions differ (first: level %lld, "
                       "linear byte %llu); %llu textures verified so far", (unsigned long long)v.addr, v.w, v.h,
                 (unsigned long long)mauvais, (long long)premier_niveau, (unsigned long long)premier_off,
                 (unsigned long long)g_desw_verify_ok);
        } else {
            g_desw_verify_ok++;
            if (g_desw_verify_ok == 1 || g_desw_verify_ok % 100 == 0)
                HLOG("vk", "deswizzle verify: %llu textures exact on GPU (%llu KB linear for the last, %ux%u)",
                     (unsigned long long)g_desw_verify_ok, (unsigned long long)(octets >> 10), v.w, v.h);
        }
    }
}

// Captures de cibles de rendu (RECOMP_RT_SNAPSHOT) : relues après l'attente du GPU.
struct Readback {
    VkBuffer b;
    VkDeviceMemory m;
    VkImage tmp;
    VkDeviceMemory tmpm;
    uint32_t w, h;
    std::string path;
    int depth = 0;   // 0 : RGBA8 ; 4 : profondeur 32 bits (flottant ou 24+8), 2 : 16 bits → niveaux de gris
    bool bgra = false;
    bool dfloat = false;
    uint64_t raw_addr = 0, raw_size = 0;   // gpu_peek : octets bruts vus par le GPU
    bool raw_host = false;                  // raw_addr est un pointeur hôte (diagnostic de l'anneau)
    uint64_t dump3d = 0;                   // RECOMP_TEX3D_DUMP : octets bruts d'une texture 3D, écrits tels quels
    std::vector<std::array<uint64_t, 3>> audit;   // contrôle d'un pool importé : (adresse, taille, décalage dans b)
    uint64_t audit_frame = 0;
    int nan_fmt = 0;                       // RECOMP_NAN_SCAN : 1 B10G11R11 flottant, 2 RGBA16 flottant
    uint64_t nan_key = 0, nan_frame = 0;   // image relue et image affichée
};
std::vector<Readback> g_readbacks;
void write_png(const char* path, const uint8_t* rgba, uint32_t w, uint32_t h);

// ---- profileur GPU (RECOMP_GPU_PROFILE=N) : deux horodatages par dessin / calcul de l'image N
constexpr uint32_t QMAX = 16384;
int prof_begin() {
    if (!g.prof || !g.qpool || g.qn + 2 > QMAX) return -1;
    const int q = (int)g.qn;
    g.qn += 2;
    vkCmdWriteTimestamp2(g.cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g.qpool, (uint32_t)q);
    return q;
}
void prof_end(int q, const std::string& label, const std::string& pass = "compute", uint64_t verts = 0) {
    if (q < 0) return;
    vkCmdWriteTimestamp2(g.cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g.qpool, (uint32_t)q + 1);
    g.qlabel.push_back(label);
    g.qpass.push_back(pass);
    g.qverts.push_back(verts);
}
// à la présentation, après l'attente du GPU : bilan de l'image profilée, puis armement de la suivante.
// RECOMP_GPU_PROFILE=N : l'image N ; RECOMP_GPU_PROFILE=auto : l'image qui suit une image lente (temps GPU au-delà
// d'une période d'écran, ou acquisition de l'image d'écran au-delà d'une demi-période), 100 fois au plus, 5 s d'écart
// (un profil toutes les 5 s pendant tout un creux, au lieu des seuls premiers).
void prof_frame(uint64_t frame, double acquire_ms) {
    static const char* pe = getenv("RECOMP_GPU_PROFILE");
    static const bool autom = gpu_profile_auto();
    static const long pf = pe && !autom ? atol(pe) : -1;
    if (pf < 0 && !autom) return;
    if (g.prof) {
        g.prof = false;
        std::vector<uint64_t> ts(g.qn, 0);
        if (g.qn && vkGetQueryPoolResults(g.dev, g.qpool, 0, g.qn, ts.size() * 8, ts.data(), 8, VK_QUERY_RESULT_64_BIT) ==
                        VK_SUCCESS) {
            struct Acc {
                double ms = 0;
                int n = 0;
                uint64_t verts = 0;
            };
            std::map<std::string, Acc> acc, pass;
            double total = 0;
            uint64_t t0 = ~0ull, t1 = 0;   // premier début, dernière fin
            for (size_t k = 0; k < g.qlabel.size() && 2 * k + 1 < ts.size(); k++) {
                const double ms = ts[2 * k + 1] > ts[2 * k] ? (ts[2 * k + 1] - ts[2 * k]) * g.ts_period * 1e-6 : 0.0;
                if (ts[2 * k] && ts[2 * k + 1] > ts[2 * k]) t0 = std::min(t0, ts[2 * k]), t1 = std::max(t1, ts[2 * k + 1]);
                const uint64_t nv = k < g.qverts.size() ? g.qverts[k] : 0;
                auto& a = acc[g.qlabel[k]];
                a.ms += ms, a.n++, a.verts += nv;
                auto& p = pass[k < g.qpass.size() ? g.qpass[k] : std::string("?")];
                p.ms += ms, p.n++, p.verts += nv;
                total += ms;
            }
            auto liste = [](const std::map<std::string, Acc>& m) {
                std::vector<std::pair<double, std::string>> v;
                for (auto& [l, a] : m) {
                    char b[64];
                    snprintf(b, sizeof b, " ×%d", a.n);
                    std::string t = l + b;
                    if (a.verts) snprintf(b, sizeof b, ", %.0fk vertices", a.verts / 1000.0), t += b;
                    v.push_back({a.ms, t});
                }
                std::sort(v.rbegin(), v.rend());
                return v;
            };
            const auto v = liste(acc), vp = liste(pass);
            // span : du premier dessin au dernier ; l'écart avec le total = copies, effacements, barrières, attentes
            HLOG("gpuprof", "frame %llu%s: %zu draws / computes measured, %.2f ms GPU in total, span %.2f ms",
                 (unsigned long long)frame, g.prof_why.c_str(), g.qlabel.size(), total,
                 t1 > t0 ? (t1 - t0) * g.ts_period * 1e-6 : 0.0);
            for (size_t k = 0; k < v.size() && k < 30; k++)
                HLOG("gpuprof", "  %6.2f ms  %4.1f %%  %s", v[k].first, total > 0 ? 100.0 * v[k].first / total : 0.0,
                     v[k].second.c_str());
            for (size_t k = 0; k < vp.size() && k < 12; k++)   // par cible : passes d'ombres, prépasse, rendu principal…
                HLOG("gpuprof", "  target %6.2f ms  %4.1f %%  %s", vp[k].first, total > 0 ? 100.0 * vp[k].first / total : 0.0,
                     vp[k].second.c_str());
        }
    }
    bool arm = (long)frame + 1 == pf;
    if (autom) {
        constexpr int MAXCAP = 100;
        static int ncap = 0;
        static std::chrono::steady_clock::time_point last{};
        const auto now = std::chrono::steady_clock::now();
        const double budget = frame_budget_ms();
        const bool slow_gpu = g_ft_last > budget && g_ft_last_frame + 8 >= frame;   // bilan récent (en retard)
        const bool slow_acq = acquire_ms > budget * 0.5;
        if ((slow_gpu || slow_acq) && ncap < MAXCAP && (!ncap || now - last > std::chrono::seconds(5))) {
            ncap++, last = now, arm = true;
            char b[256];
            snprintf(b, sizeof b, " (auto %d/%d after frame %llu: GPU %.2f ms of frame %llu, acquire %.2f ms, budget %.2f ms)",
                     ncap, MAXCAP, (unsigned long long)frame, g_ft_last, (unsigned long long)g_ft_last_frame, acquire_ms,
                     budget);
            g.prof_why = b;
        }
    }
    if (arm) {
        if (!g.qpool) {
            VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qi.queryCount = QMAX;
            vkCreateQueryPool(g.dev, &qi, nullptr, &g.qpool);
            VkPhysicalDeviceProperties pp;
            vkGetPhysicalDeviceProperties(g.pd, &pp);
            g.ts_period = pp.limits.timestampPeriod;
        }
        vkResetQueryPool(g.dev, g.qpool, 0, QMAX);
        g.qn = 0;
        g.qlabel.clear();
        g.qpass.clear();
        g.qverts.clear();
        g.prof = true;
    }
}

void free_staging() {   // après une attente de la barrière du GPU
    for (auto& s : g.staging) transit_rendre(s);
    g.staging.clear();
    g.staging_bytes = 0;
    for (auto& r : g_readbacks) {
        uint8_t* p = nullptr;
        if (vkMapMemory(g.dev, r.m, 0, VK_WHOLE_SIZE, 0, (void**)&p) == VK_SUCCESS) {
            if (r.nan_fmt) {   // RECOMP_NAN_SCAN : pixels NaN ou infinis d'une image de rendu
                uint64_t nans = 0, infs = 0;
                uint32_t px = 0, py = 0;
                bool vu = false;
                const uint64_t total = (uint64_t)r.w * r.h;
                for (uint64_t i = 0; i < total; i++) {
                    bool nan = false, inf = false;
                    if (r.nan_fmt == 1) {   // R : bits 0-10 (6 + 5), V : 11-21, B : 22-31 (5 + 5) ; exposant 31 : inf ou NaN
                        const uint32_t v = ((const uint32_t*)p)[i];
                        const uint32_t e[3] = {(v >> 6) & 31, (v >> 17) & 31, (v >> 27) & 31};
                        const uint32_t m[3] = {v & 63, (v >> 11) & 63, (v >> 22) & 31};
                        for (int c = 0; c < 3; c++)
                            if (e[c] == 31) (m[c] ? nan : inf) = true;
                    } else {
                        const uint16_t* q = (const uint16_t*)p + i * 4;
                        for (int c = 0; c < 4; c++)
                            if (((q[c] >> 10) & 31) == 31) ((q[c] & 1023) ? nan : inf) = true;
                    }
                    if (nan) nans++;
                    else if (inf) infs++;
                    if ((nan || inf) && !vu) vu = true, px = (uint32_t)(i % r.w), py = (uint32_t)(i / r.w);
                }
                if (nans || infs)
                    HLOG("nan", "frame %llu: image %llx %ux%u %s: %llu NaN pixels, %llu infinite pixels (first at %u,%u)",
                         (unsigned long long)r.nan_frame, (unsigned long long)r.nan_key, r.w, r.h,
                         r.nan_fmt == 1 ? "B10G11R11 float" : "RGBA16 float", (unsigned long long)nans,
                         (unsigned long long)infs, px, py);
            } else if (r.dump3d) {   // RECOMP_TEX3D_DUMP : fichier brut
                if (FILE* f = fopen(r.path.c_str(), "wb")) {
                    fwrite(p, 1, r.dump3d, f);
                    fclose(f);
                    HLOG("vk", "3D texture dumped: %s (%llu bytes)", r.path.c_str(), (unsigned long long)r.dump3d);
                }
            } else if (!r.audit.empty()) {   // RECOMP_POOL_AUDIT : échantillons du pool vus par le GPU / le processeur
                size_t same = 0, gpu_zero = 0, other = 0, unmapped = 0;
                uint64_t first_bad = 0;
                for (auto& [a, n, o] : r.audit) {
                    if (!mem_valid(a, n)) {   // mémoire démappée par le jeu : import périmé (pools_released)
                        unmapped++;
                        if (!first_bad) first_bad = a;
                        continue;
                    }
                    const uint8_t* cpu = (const uint8_t*)GPTR(a);
                    if (!memcmp(p + o, cpu, n)) { same++; continue; }
                    bool z = true;
                    for (uint64_t i = 0; i < n && z; i++) z = p[o + i] == 0;
                    (z ? gpu_zero : other)++;
                    if (!first_bad) first_bad = a;
                }
                if (gpu_zero || other || unmapped)
                    HLOG("vk", "check frame %llu, import 0x%llx: %zu samples, %zu identical, %zu ZERO on the GPU side, %zu other mismatches, %zu unmapped (first 0x%llx)",
                         (unsigned long long)r.audit_frame, (unsigned long long)r.raw_addr, r.audit.size(), same, gpu_zero, other,
                         unmapped, (unsigned long long)first_bad);
                else
                    HLOG("vk", "check frame %llu, import 0x%llx: %zu identical samples", (unsigned long long)r.audit_frame,
                         (unsigned long long)r.raw_addr, r.audit.size());
            } else if (r.raw_size) {   // gpu_peek : vu par le GPU contre vu par le processeur au même instant
                const uint8_t* cpu = r.raw_host ? (const uint8_t*)r.raw_addr : (const uint8_t*)GPTR(r.raw_addr);
                size_t diff = SIZE_MAX, ndiff = 0;
                for (size_t i = 0; i < r.raw_size; i++)
                    if (p[i] != cpu[i]) ndiff++, diff = std::min(diff, i);
                if (FILE* f = fopen((r.path + ".gpu.bin").c_str(), "wb")) fwrite(p, 1, r.raw_size, f), fclose(f);
                if (FILE* f = fopen((r.path + ".cpu.bin").c_str(), "wb")) fwrite(cpu, 1, r.raw_size, f), fclose(f);
                if (ndiff)
                    HLOG("vk", "GPU readback %s (0x%llx +0x%llx): %zu bytes DIFFER from the CPU (first at +0x%zx)",
                         r.path.c_str(), (unsigned long long)r.raw_addr, (unsigned long long)r.raw_size, ndiff, diff);
                else
                    HLOG("vk", "GPU readback %s (0x%llx +0x%llx): identical to the CPU", r.path.c_str(),
                         (unsigned long long)r.raw_addr, (unsigned long long)r.raw_size);
            } else if (!r.depth) {
                if (r.bgra)
                    for (size_t i = 0, end = (size_t)r.w * r.h * 4; i < end; i += 4)
                        std::swap(p[i], p[i + 2]);
                write_png(r.path.c_str(), p, r.w, r.h);
            } else {   // profondeur : niveaux de gris étirés entre min et max (hors 0 et 1 exacts)
                std::vector<float> d((size_t)r.w * r.h);
                for (size_t i = 0; i < d.size(); i++) {
                    if (r.depth == 2) d[i] = ((const uint16_t*)p)[i] / 65535.0f;
                    else if (r.dfloat) d[i] = ((const float*)p)[i];
                    else d[i] = (((const uint32_t*)p)[i] & 0xffffff) / 16777215.0f;
                }
                float lo = 1e30f, hi = -1e30f;
                for (float v : d)
                    if (v > 0.0f && v < 1.0f) lo = std::min(lo, v), hi = std::max(hi, v);
                std::vector<uint8_t> rgba(d.size() * 4);
                for (size_t i = 0; i < d.size(); i++) {
                    float v = d[i];
                    uint8_t c = v <= 0.0f ? 0 : v >= 1.0f ? 255 : hi > lo ? (uint8_t)(16 + 223 * (v - lo) / (hi - lo)) : 128;
                    rgba[4 * i] = rgba[4 * i + 1] = rgba[4 * i + 2] = c;
                    rgba[4 * i + 3] = 255;
                }
                write_png(r.path.c_str(), rgba.data(), r.w, r.h);
                HLOG("vk", "depth capture %s: min %.6f max %.6f (excluding 0 and 1)", r.path.c_str(), lo, hi);
            }
            vkUnmapMemory(g.dev, r.m);
        }
        vkDestroyBuffer(g.dev, r.b, nullptr);
        vkFreeMemory(g.dev, r.m, nullptr);
        if (r.tmp) vkDestroyImage(g.dev, r.tmp, nullptr);
        if (r.tmpm) vkFreeMemory(g.dev, r.tmpm, nullptr);
    }
    if (!g_readbacks.empty()) HLOG("vk", "captures written: %zu", g_readbacks.size());
    g_readbacks.clear();
}

// Fils de travail des envois de textures (désentrelacement, empreintes), créés une fois au premier gros envoi puis
// réveillés à chaque lot (2026-11-12). Avant, chaque grosse texture créait puis attendait jusqu'à 7 fils, des
// centaines de fois par changement de scène. lancer(n, f) exécute f(0) … f(n − 1) sur les fils et sur l'appelant et
// rend la main quand tout est fait ; un lot à la fois, jamais depuis un travail d'un lot. Un fil qui se réveille en
// retard ne peut prendre aucun travail d'un autre lot que le sien (numéro du lot dans le compteur des prises).
unsigned nb_ouvriers();   // fils du désentrelacement (plus bas)
struct Ouvriers {
    std::mutex appel, mx;
    std::condition_variable cv_lot, cv_fin;
    std::atomic<uint64_t> prise{0};      // (numéro du lot << 32) | indice du prochain travail
    std::atomic<uint32_t> restants{0};   // travaux du lot pas encore finis
    const std::function<void(size_t)>* f = nullptr;
    uint32_t n = 0, lot = 0;
    bool partis = false;

    void travailler(uint32_t lt, const std::function<void(size_t)>* fn, uint32_t nn) {
        uint64_t v = prise.load();
        for (;;) {
            if ((uint32_t)(v >> 32) != lt || (uint32_t)v >= nn) return;
            if (!prise.compare_exchange_weak(v, v + 1)) continue;
            (*fn)((uint32_t)v);
            if (restants.fetch_sub(1) == 1) {
                std::lock_guard<std::mutex> lk(mx);
                cv_fin.notify_all();
            }
            v = prise.load();
        }
    }
    void boucle() {
#ifdef __APPLE__
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);   // cœurs P pendant les chargements (revue agy, classe C)
        pthread_setname_np("tex-deswizzle");   // visible dans l'échantillonneur RECOMP_HITCH_PROFILE
#endif
        uint32_t vu = 0;
        for (;;) {
            uint32_t lt, nn;
            const std::function<void(size_t)>* fn;
            {
                std::unique_lock<std::mutex> lk(mx);
                cv_lot.wait(lk, [&] { return lot != vu; });
                vu = lt = lot, fn = f, nn = n;
            }
            travailler(lt, fn, nn);
        }
    }
    void lancer(size_t nn, const std::function<void(size_t)>& fn) {
        std::lock_guard<std::mutex> a(appel);
        if (!partis) {
            partis = true;
            const unsigned nt = nb_ouvriers();
            for (unsigned t = 1; t < nt; t++) std::thread([this] { boucle(); }).detach();
        }
        uint32_t lt;
        {
            std::lock_guard<std::mutex> lk(mx);
            lt = ++lot, f = &fn, n = (uint32_t)nn;
            restants = (uint32_t)nn;
            prise = (uint64_t)lt << 32;
        }
        cv_lot.notify_all();
        travailler(lt, &fn, (uint32_t)nn);
        std::unique_lock<std::mutex> lk(mx);
        cv_fin.wait(lk, [&] { return restants.load() == 0; });
    }
};
// Fils du désentrelacement et des empreintes (le fil appelant compris). Jusqu'au 2026-11-17 : la moitié des fils du
// processeur (4 sur un i7-9700) ; pendant les chargements les fils du jeu attendent surtout le disque, et le
// désentrelacement prenait encore 22 à 65 ms par changement de scène (run 20). Essai à tous les fils moins deux (6) au
// run 22 : aucun gain (52 → 52 ms pour 303 Mo), retour à la moitié, 8 au plus. RECOMP_DESWIZZLE_THREADS=n : n fils.
unsigned nb_ouvriers() {
    static const unsigned n = [] {
        const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
        unsigned v = std::min(8u, std::max(1u, hw / 2));
        const int voulu = settings().deswizzle_threads;   // recomp.ini ou RECOMP_DESWIZZLE_THREADS ; 0 : auto
        if (voulu > 0) v = std::max(1u, std::min(16u, (unsigned)voulu));
        HLOG("vk", "texture deswizzle and hashing: %u threads%s", v, voulu > 0 ? " (deswizzle_threads)" : "");
        return v;
    }();
    return n;
}

Ouvriers& ouvriers() {
    static Ouvriers* o = new Ouvriers;   // jamais détruit : ses fils l'attendent jusqu'à la fin du processus
    return *o;
}

// Empreinte 64 bits d'une plage de mémoire invitée (contenu d'une texture packagée) : par mots de 8 octets,
// multiplication-décalage ; ≈ 10 Go/s, calculée à l'envoi et quand une nouvelle texture packagée reprend
// l'adresse d'une image existante. Au-delà de 1 Mo (2026-11-12) : empreintes des morceaux de 1 Mo, combinées dans
// l'ordre, calculées en parallèle (avec le désentrelacement à l'envoi) ; jamais gardée hors de la partie.
constexpr uint64_t HASH_MORCEAU = 1ull << 20;
uint64_t hash_bloc(const uint8_t* p, uint64_t n) {
    Hacheur H(n);   // délégué à Hacheur : aucune duplication de la boucle, donc aucune dérive possible (revue agy)
    const uint64_t r = n & ~31ull;
    if (r) H.suite(p, r);
    return H.fin(p + r, n - r);
}
size_t hash_morceaux(uint64_t n) { return n > HASH_MORCEAU ? (size_t)((n + HASH_MORCEAU - 1) / HASH_MORCEAU) : 0; }
uint64_t hash_morceau(const uint8_t* p, uint64_t n, size_t k) {
    return hash_bloc(p + k * HASH_MORCEAU, std::min(HASH_MORCEAU, n - k * HASH_MORCEAU));
}
uint64_t hash_combiner(const uint64_t* h, size_t nm, uint64_t n) {
    uint64_t r = 0x9E3779B97F4A7C15ull ^ n;
    for (size_t i = 0; i < nm; i++) {
        r = (r ^ (h[i] * 0x87C37B91114253D5ull)) * 0x4CF5AD432745937Full;
        r ^= r >> 29;
    }
    return r ^ (r >> 31);
}
uint64_t hash_mem(const uint8_t* p, uint64_t n) {
    const size_t nm = hash_morceaux(n);
    if (!nm) return hash_bloc(p, n);
    std::vector<uint64_t> h(nm);
    const std::function<void(size_t)> f = [&](size_t k) { h[k] = hash_morceau(p, n, k); };
    if (nm >= 8) ouvriers().lancer(nm, f);
    else
        for (size_t k = 0; k < nm; k++) f(k);
    return hash_combiner(h.data(), nm, n);
}

// Empreinte éparse d'une source : entière jusqu'à 64 Ko, sinon 64 échantillons de 64 octets répartis du début à la
// fin (4 Ko lus). Sert à revoir à chaque image affichée une source restée en mémoire (flush_recheck) : un atlas réécrit
// ou des niveaux de détail chargés après coup changent presque partout. Jamais 0 (0 : pas d'empreinte).
constexpr uint64_t EPARSE_ENTIER = 64ull << 10;
// Images affichées entre deux empreintes éparses d'une même source (flush_recheck, cas 5). À chaque image, le contrôle
// de toutes les textures liées coûtait trop : mem_valid interroge Windows (≈ 25 µs par texture hors de son petit cache).
constexpr uint64_t EPARSE_PERIODE = 30;
uint64_t empreinte_eparse(uint64_t addr, uint64_t n) {
    const uint8_t* p = (const uint8_t*)GPTR(addr);
    uint64_t h;
    if (n <= EPARSE_ENTIER) {
        h = hash_bloc(p, n);
    } else {
        uint8_t t[64 * 64];
        for (uint64_t k = 0; k < 64; k++) memcpy(t + k * 64, p + (n - 64) * k / 63, 64);
        h = hash_bloc(t, sizeof t);
    }
    return h ? h : 1;
}

// Balayage du contrôle copie nulle, mûri à la série chronologique comme le recyclage du transit (même garantie :
// le GPU ne lit plus la source). L'entrée de g.images est retrouvée par identité de l'objet, sans la déréférencer
// tant qu'elle n'est pas retrouvée — elle a pu être détruite depuis l'envoi.
void desw_rehash_sweep() {
    if (g_desw_rehash.empty()) return;
    const uint64_t done = gpu_done_serial();
    while (!g_desw_rehash.empty() && g_desw_rehash.front().serial <= done) {
        DeswRehash r = g_desw_rehash.front();
        g_desw_rehash.pop_front();
        Image* im = nullptr;
        for (auto& kv : g.images)
            if (&kv.second == r.im) { im = &kv.second; break; }
        // sauté : image détruite, ré-envoyée depuis (up_frame ou empreinte ont bougé — l'envoi plus récent porte
        // son propre contrôle), ou la source n'est plus lisible (rendue au système ; le contrôle à l'usage veille)
        if (!im || im->up_frame != r.up_frame || im->eparse != r.eparse || !mem_valid(r.addr, r.n)) {
            g_desw_rehash_sautes++;
            continue;
        }
        if (empreinte_eparse(r.addr, r.n) == r.eparse) {
            g_desw_rehash_ok++;
            if (g_desw_rehash_ok == 1 || g_desw_rehash_ok % 100 == 0)   // preuve de vie du contrôle, tarif du verify
                HLOG("vk", "zero-copy rehash: %llu textures unchanged in flight (%llu skipped)",
                     (unsigned long long)g_desw_rehash_ok, (unsigned long long)g_desw_rehash_sautes);
            continue;
        }
        im->initialized = false;   // renvoyée à cet usage (image_to_general), d'un contenu relu et certain
        g_lie_evt++;
        g.tex_reuploads++;
        g_desw_rehash_invalide++;
        HLOG("vk", "frame %llu: zero-copy deswizzle source of texture %llx changed in flight (%llu KB): image "
                   "discarded, re-uploaded at next use (%llu ok, %llu invalidated, %llu skipped)",
             (unsigned long long)g.cur_frame, (unsigned long long)r.addr, (unsigned long long)(r.n >> 10),
             (unsigned long long)g_desw_rehash_ok, (unsigned long long)g_desw_rehash_invalide,
             (unsigned long long)g_desw_rehash_sautes);
    }
}

// ---- données des textures rendues à Windows après l'envoi (recomp.ini : texture_release ; voir memory.cpp) ----
// empreinte des octets de la source hors des pages entières [d, f)
uint64_t edges_hash(uint64_t addr, uint64_t n, uint64_t d, uint64_t f) {
    return hash_mem((const uint8_t*)GPTR(addr), d - addr) ^ (hash_mem((const uint8_t*)GPTR(f), addr + n - f) * 0x9E3779B97F4A7C15ull);
}

// [d, f) touche un import (pool vivant ou en attente de retrait) : le GPU lit ces pages directement, on n'y touche pas
bool plage_importee(uint64_t d, uint64_t f) {
    for (auto& p : g.pools)
        if (d < p.base + p.size && p.base < f) return true;
    for (auto& dp : g.dead_pools)
        if (d < dp.second.base + dp.second.size && dp.second.base < f) return true;
    return false;
}

// Rend les pages entières de la source de l'image, qui vient d'être lue en entier (envoi, ou empreinte inchangée).
// Pages entières [*d, *f) de la source de l'image, si elles peuvent être rendues (fichier ouvert, assez grosses, hors
// des imports que le GPU lit directement)
bool tex_release_plage(Image& im, uint64_t* d_, uint64_t* f_) {
    if (!mem_release_actif() || !im.src_bytes || !im.addr || im.rel_n >= 3) return false;
    const uint64_t d = (im.addr + 0xfff) & ~0xfffull, f = (im.addr + im.src_bytes) & ~0xfffull;
    if (f < d + (64ull << 10)) return false;   // petite texture : rien à gagner
    if (plage_importee(d, f)) {
        g.tex_rel_import += f - d;
        return false;
    }
    *d_ = d, *f_ = f;
    return true;
}

void tex_release(Image& im) {
    im.rel_d = im.rel_f = im.rel_id = 0;
    uint64_t d = 0, f = 0;
    if (!tex_release_plage(im, &d, &f)) return;
    uint64_t id = 0;
    if (mem_release(d, f - d, &id) != f - d) return;
    im.rel_d = d, im.rel_f = f, im.rel_id = id, im.rel_n++;
    im.edge_hash = edges_hash(im.addr, im.src_bytes, d, f);
    g.tex_rel_rendus++;
    if (!im.refs) mem_release_vivant(d, f - d, id, false);
}

// Rendu différé (2026-11-12). Écrire la source dans le fichier temporaire juste après l'envoi coûtait jusqu'à 0,58 s
// d'un coup aux changements de scène, où des centaines de textures sont envoyées dans la même image (partie d'essai
// en 1440p : pire image 550 ms, dont l'essentiel en écritures). Les demandes attendent dans une file, traitée en fin
// d'image affichée : 1 ms par image, plus quand la file s'allonge (5 ms à 384 Mo), et tout de suite ce qui dépasse la
// borne (mémoire gardée bornée) : 384 Mo, 256 Mo sous 5 Go validables libres ; toute la file quand Windows refuse de
// la mémoire au jeu ou que le PC a moins de 3 Go validables libres (g_memoire_niveau). Avant de rendre, l'empreinte de
// la source est recomparée à celle de l'envoi : une source réécrite entre-temps n'est pas rendue (la mémoire vidéo ne
// montre plus son contenu, le contrôle des sources s'en chargera). Une demande est oubliée si l'image a été détruite,
// renvoyée ou recontrôlée depuis (rel_serie).
// Essai du 2026-11-12 (1440p, 120 Hz, même partie) : pire image 249 ms au lieu de 559, 22 fenêtres de 120 images
// avec une image de plus de 40 ms au lieu de 33 (avec la réserve de tampons et l'empreinte en parallèle). Une version
// qui vidait toute la file sous 5 Go libres en perdait l'essentiel (27 fenêtres) : ce PC d'essai, comme celui de
// l'utilisateur en jeu, passe sous 5 Go libres dès la première minute.
// RECOMP_TEX_RELEASE_NOW=1 : ancien comportement, rendue tout de suite.
// Toute la plage est engagée et lisible : la lire ne fait ni faute ni engagement (pages à la demande pas encore
// touchées, pages rendues à Windows ou rangées dans le fichier temporaire : non)
bool plage_engagee(uint64_t a, uint64_t n) {
#ifndef _WIN32
    return mem_valid(a, n);   // Linux : pas d'engagement à la demande, les plages engagées sont tenues par memory.cpp
#else
    uint64_t p = a & ~0xfffull;
    const uint64_t f = a + n;
    while (p < f) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((const void*)p, &mbi, sizeof mbi)) return false;
        if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) || !mbi.RegionSize) return false;
        p = (uint64_t)mbi.BaseAddress + mbi.RegionSize;
    }
    return true;
#endif
}

struct RenduDiffere { uint64_t addr, octets, serie; };
std::deque<RenduDiffere> g_rendus;
uint64_t g_rendus_octets = 0, g_rendus_serie = 0;
uint64_t g_rendus_faits = 0, g_rendus_changes = 0, g_rendus_perdus = 0, g_rendus_ns = 0;
constexpr uint64_t RENDUS_ATTENTE_MAX = 384ull << 20;
uint64_t rendus_attente_max() { return g_memoire_niveau >= 2 ? 0 : g_memoire_niveau == 1 ? 256ull << 20 : RENDUS_ATTENTE_MAX; }
void tex_release_pending(uint64_t budget_us = 1000);

void tex_release_later(Image& im) {
    static const bool maintenant = getenv("RECOMP_TEX_RELEASE_NOW") != nullptr;
    if (maintenant) return tex_release(im);
    im.rel_d = im.rel_f = im.rel_id = 0;   // la source vient d'être relue en entier : l'ancien rendu ne compte plus
    im.rel_serie = 0;
    if (!mem_release_actif() || !im.src_bytes || !im.addr || im.rel_n >= 3) return;
    const uint64_t d = (im.addr + 0xfff) & ~0xfffull, f = (im.addr + im.src_bytes) & ~0xfffull;
    if (f < d + (64ull << 10)) return;   // petite texture : rien à gagner
    im.rel_serie = ++g_rendus_serie;
    g_rendus.push_back({im.addr, im.src_bytes, im.rel_serie});
    g_rendus_octets += im.src_bytes;
    // deux fois la borne en attente sans image affichée pour la traiter : ramenée tout de suite sous la borne
    if (g_rendus_octets > 2 * RENDUS_ATTENTE_MAX) tex_release_pending(0);
}

// Rendu par morceaux (2026-11-17). Écrire d'un bloc la source d'une très grosse texture bloquait le fil du GPU : 204 ms
// pour l'atlas de 171 Mo des changements de scène de la cinématique d'ouverture (≈ 1,2 ms par Mo écrit), 46 à 60 ms
// pour les textures de 43 Mo (RTX 2070 SUPER, mesure [hitch] du run 20). Au-delà de REL_MORCEAU, la source est rendue
// par morceaux, sous un seul numéro de rendu (mem_release_part), un ou plusieurs par fin d'image selon le budget.
// L'empreinte de chaque morceau est relevée au départ (le tout comparé à celle de l'envoi), puis recomparée juste
// avant de rendre le morceau : une source réécrite entre-temps arrête le rendu, l'image n'est pas marquée comme rendue
// (les morceaux déjà rendus restent lisibles, relus à l'accès). L'image n'est marquée rendue qu'au dernier morceau.
// Les imports sont aussi revérifiés avant chaque morceau, comme avant chaque mem_release : un import créé pendant que
// les morceaux s'étalent sur les fins d'image a ses pages épinglées, qui ne doivent pas être désengagées.
// RECOMP_TEX_RELEASE_WHOLE=1 : ancien comportement, la source d'un bloc.
constexpr uint64_t REL_MORCEAU = 4ull << 20;
// hash_mem d'un morceau reste sur un seul fil (moins de 8 morceaux de 1 Mo) : pas d'appel imbriqué de ouvriers()
static_assert(REL_MORCEAU < 8 * HASH_MORCEAU, "hash_mem d'un morceau lancerait les ouvriers depuis un ouvrier");
struct RenduPartiel {
    bool actif = false;
    uint64_t addr = 0, serie = 0, d = 0, f = 0, pos = 0, id = 0;
    std::vector<uint64_t> h;   // empreinte de chaque morceau, relevée au départ
};
RenduPartiel g_partiel;
uint64_t g_rendus_morceaux = 0, g_rendus_arretes = 0;

// image de la demande (addr, serie) si elle existe encore et n'a pas été renvoyée depuis
Image* rendu_image(uint64_t addr, uint64_t serie) {
    auto ba = g.by_addr.find(addr);
    if (ba == g.by_addr.end()) return nullptr;
    for (uint64_t k : ba->second) {
        auto it = g.images.find(k);
        if (it != g.images.end() && it->second.rel_serie == serie) return &it->second;
    }
    return nullptr;
}

// un morceau du rendu en cours ; faux quand il est fini ou arrêté
bool rendu_partiel_pas() {
    RenduPartiel& r = g_partiel;
    Image* im = rendu_image(r.addr, r.serie);
    const uint64_t k = (r.pos - r.d) / REL_MORCEAU;
    const uint64_t n = std::min(REL_MORCEAU, r.f - r.pos);
    bool ok = im && im->addr == r.addr && im->initialized && plage_engagee(r.pos, n);
    if (ok && plage_importee(r.pos, r.f)) {   // import créé depuis le départ : le reste n'est pas rendu
        g.tex_rel_import += r.f - r.pos;
        ok = false;
    }
    if (ok) {
        ok = hash_mem((const uint8_t*)GPTR(r.pos), n) == r.h[k];
        if (!ok) g_rendus_changes++;
    }
    if (ok) {
        ok = mem_release_part(r.pos, n, &r.id) == n;
        g_rendus_morceaux++;
    }
    if (!ok) {   // arrêté : l'image ne compte pas comme rendue
        if (im) im->rel_serie = 0;
        g_rendus_arretes++;
        r.actif = false;
        return false;
    }
    r.pos += n;
    if (r.pos < r.f) return true;
    im->rel_d = r.d, im->rel_f = r.f, im->rel_id = r.id, im->rel_n++;
    im->edge_hash = edges_hash(im->addr, im->src_bytes, r.d, r.f);
    im->rel_serie = 0;
    g.tex_rel_rendus++;
    g_rendus_faits++;
    if (!im->refs) mem_release_vivant(r.d, r.f - r.d, r.id, false);
    r.actif = false;
    return false;
}

// Fin d'image affichée (fil du GPU, verrou pris) : demandes de rendu en attente, budget_us au plus (plus quand la file
// s'allonge), ou plus longtemps tant que plus de RENDUS_ATTENTE_MAX attendent.
void tex_release_pending(uint64_t budget_us) {
    if (g_rendus.empty() && !g_partiel.actif) return;
    static const bool d_un_bloc = getenv("RECOMP_TEX_RELEASE_WHOLE") != nullptr;
    // Windows vient de refuser de la mémoire au jeu (mem_pression), ou le PC en manque : toute la file d'un coup
    static int pression_vue = 0;
    const int pression = mem_pression();
    const bool tout = pression != pression_vue || g_memoire_niveau >= 2;
    pression_vue = pression;
    const uint64_t borne = rendus_attente_max();
    if (budget_us) budget_us += g_rendus_octets * 4000 / RENDUS_ATTENTE_MAX;
    const auto t0 = std::chrono::steady_clock::now();
    for (;;) {
        const auto ecoule = std::chrono::steady_clock::now() - t0;
        if (!tout && g_rendus_octets <= borne && ecoule >= std::chrono::microseconds(budget_us)) break;
        if (g_partiel.actif) {
            rendu_partiel_pas();
            continue;
        }
        if (g_rendus.empty()) break;
        const RenduDiffere r = g_rendus.front();
        g_rendus.pop_front();
        g_rendus_octets -= r.octets;
        Image* im = rendu_image(r.addr, r.serie);
        // Source entièrement engagée, sinon oubliée : quand le jeu décharge un niveau puis remappe sa mémoire, la
        // plage redevient « à la demande » ; la relire pour l'empreinte l'engageait (des dizaines de Mo de zéros) et
        // prenait jusqu'à 0,4 s dans une image (partie d'essai du 2026-11-12, à 148 s).
        if (!im || im->addr != r.addr || im->src_bytes != r.octets || !im->initialized ||
            !plage_engagee(im->addr, im->src_bytes)) {
            g_rendus_perdus++;
            continue;
        }
        uint64_t d = 0, f = 0;
        const bool morceaux = !d_un_bloc && tex_release_plage(*im, &d, &f) && f - d > REL_MORCEAU;
        if (!morceaux) {
            im->rel_serie = 0;
            const bool change = hash_mem((const uint8_t*)GPTR(im->addr), im->src_bytes) != im->content_hash;
            if (change) {
                g_rendus_changes++;
                continue;
            }
            tex_release(*im);
            g_rendus_faits++;
            continue;
        }
        // Gros rendu : empreinte de la source entière (comparée à l'envoi), et de chaque morceau pour la suite.
        // L'ancien rendu de l'image ne compte plus (la source vient d'être relue en entier).
        const bool change = hash_mem((const uint8_t*)GPTR(im->addr), im->src_bytes) != im->content_hash;
        RenduPartiel& p = g_partiel;
        p.h.clear();
        if (!change) {   // morceaux de 4 Mo : en parallèle (hash_mem de chacun reste sur un seul fil)
            p.h.assign((f - d + REL_MORCEAU - 1) / REL_MORCEAU, 0);
            const std::function<void(size_t)> fh = [&](size_t k) {
                const uint64_t a = d + k * REL_MORCEAU;
                p.h[k] = hash_mem((const uint8_t*)GPTR(a), std::min(REL_MORCEAU, f - a));
            };
            ouvriers().lancer(p.h.size(), fh);
        }
        if (change) {
            im->rel_serie = 0;
            g_rendus_changes++;
            continue;
        }
        im->rel_d = im->rel_f = im->rel_id = 0;
        p.actif = true, p.addr = r.addr, p.serie = r.serie, p.d = d, p.f = f, p.pos = d, p.id = 0;
    }
    g_rendus_ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
}

// ---- plages vidées par le jeu (nvnMemoryPoolFlushMappedRange) ----
// Sur la console, le GPU lit les données d'une texture dans la mémoire du jeu : quand le jeu les réécrit sous un objet
// texture qu'il garde (données déplacées par son gestionnaire de textures, niveaux de détail chargés après coup), le
// nouveau contenu s'affiche. Ici le contenu est copié en mémoire vidéo au premier usage, et rien ne signalait ces
// réécritures : l'ancienne copie restait (dessins de la coque de l'Arwing sur le front de Slippy dans la cinématique
// de fin de Corneria, 2026-11-11). Le jeu annonce pourtant chaque écriture par nvnMemoryPoolFlushMappedRange, que le
// runtime ignorait. Registre : plages disjointes, chacune avec le numéro du dernier vidage qui la couvre ; une image
// retient le numéro courant quand son contenu est lu. Un vidage plus récent sur sa source : son contenu est comparé
// à l'envoi (source_changed), et renvoyé s'il a changé. RECOMP_NO_FLUSH_CHECK=1 : ancien comportement.
std::mutex g_flush_mx;
std::map<uint64_t, std::pair<uint64_t, uint64_t>> g_flush;   // début → (fin, numéro)
std::atomic<uint64_t> g_flush_serial{0}, g_flush_bytes{0};
// Diagnostic RECOMP_LEAD_PROBE : image affichée de création (nvnTextureInitialize) et de vidage par adresse, pour
// mesurer le délai création/vidage -> premier envoi (viabilité du pré-désentrelacement asynchrone, classe C).
std::map<uint64_t, uint64_t> g_probe_init, g_probe_flush;   // addr -> image (sous g_flush_mx)
bool probe_lead_actif() { static const bool a = getenv("RECOMP_LEAD_PROBE") != nullptr; return a; }
void flush_note(uint64_t a, uint64_t b) {
    std::lock_guard<std::mutex> lk(g_flush_mx);
    const uint64_t s = ++g_flush_serial;
    g_flush_bytes += b - a;
    auto it = g_flush.upper_bound(a);
    if (it != g_flush.begin() && std::prev(it)->second.first > a) --it;
    while (it != g_flush.end() && it->first < b) {
        const uint64_t s0 = it->first, e0 = it->second.first, n0 = it->second.second;
        it = g_flush.erase(it);
        if (s0 < a) g_flush[s0] = {a, n0};
        if (e0 > b) it = g_flush.emplace(b, std::make_pair(e0, n0)).first, ++it;
    }
    g_flush[a] = {b, s};
}
// numéro du dernier vidage qui touche [a, b) ; 0 : aucun
uint64_t flush_last(uint64_t a, uint64_t b) {
    std::lock_guard<std::mutex> lk(g_flush_mx);
    uint64_t n = 0;
    auto it = g_flush.upper_bound(a);
    if (it != g_flush.begin() && std::prev(it)->second.first > a) --it;
    for (; it != g_flush.end() && it->first < b; ++it) n = std::max(n, it->second.second);
    return n;
}

// La mémoire source d'une image a-t-elle changé depuis son envoi ? Pages rendues jamais retouchées : inchangées par
// construction ; seuls les octets hors de ces pages sont comparés, sans rien relire du fichier.
bool source_changed(Image& o, uint64_t addr) {
    if (o.rel_id && addr == o.addr && mem_released_intact(o.rel_d, o.rel_f - o.rel_d, o.rel_id)) {
        g.tex_rel_intactes++;
        return edges_hash(addr, o.src_bytes, o.rel_d, o.rel_f) != o.edge_hash;
    }
    mem_restore(addr, o.src_bytes);   // pages rendues : restaurées d'un bloc, plutôt qu'une faute par morceau
    const bool change = hash_mem((const uint8_t*)GPTR(addr), o.src_bytes) != o.content_hash;
    if (!change && addr == o.addr) tex_release_later(o);   // relue sans avoir changé : rendue de nouveau
    return change;
}

// Contrôle fait une fois par image affichée, à la première liaison d'une texture : son contenu en mémoire vidéo
// est-il encore celui de la mémoire du jeu ? Deux cas demandent de comparer (source_changed), et de renvoyer l'image
// si elle a changé :
//  1. le jeu a vidé une plage de sa source depuis la dernière lecture (pool_flushed) ;
//  2. l'image n'a plus d'objet texture vivant (refs à 0) et un descripteur du jeu la désigne encore. Le jeu détruit et
//     recrée ses objets texture sur des données en place, et garde le même descripteur quand l'adresse et le format
//     n'ont pas changé : sur la console un descripteur ne contient que cette adresse, il montre ce que la mémoire
//     contient maintenant. Ici il menait à l'image de l'objet détruit, jamais recomparée : après le chargement d'une
//     autre scène dans la même mémoire, l'ancienne texture restait (34 masques de 1696×1696 réécrits à l'image 7 230
//     d'une partie ; dessins de la coque de l'Arwing sur le front de Slippy dans la cinématique de fin de Corneria).
//     Source rendue à Windows (tex_release) : comparée seulement si ses pages ont été retouchées, ce qui ne coûte
//     qu'une recherche. Sinon (petite texture, memory_saver coupé) : empreinte refaite toutes les 30 images, à une
//     image qui dépend de l'adresse pour étaler le coût.
// Depuis le 2026-11-13 (artéfacts noirs sur les explosions vus par l'utilisateur, « de façon aléatoire », parfois
// jusqu'à un game over). Mesuré avec RECOMP_TEX_AUDIT : le jeu réécrit en place 2 à 4 textures de 2048×2048 par
// mission sans jamais vider de plage, et l'ancien contenu restait affiché jusqu'à 30 images, ou sans fin sous un objet
// vivant. Deux cas de plus :
//  4. l'image a un objet vivant et les pages rendues de sa source ont été retouchées : comparée ;
//  5. la source n'est pas rendue à Windows (juste envoyée, petite, sous un import Vulkan) : son empreinte éparse
//     (prise avant la lecture de l'envoi) est refaite toutes les 30 images affichées (EPARSE_PERIODE), objet vivant
//     ou non ; différente, la source est comparée en entier. Refaite à chaque image, elle coûtait trop dès que
//     beaucoup de sources restent en mémoire (texture_release = false : 120 → 81 img/s puis moins de 10 en mission,
//     mesuré le 2026-11-13).
// RECOMP_NO_TEX_RECHECK=1 : sans ces deux cas.
// RECOMP_NO_FLUSH_CHECK=1 : ancien comportement (aucun contrôle). RECOMP_FLUSH_LOG=1 : chaque renvoi est noté.
void flush_recheck(Image& im) {
    if (im.chk_frame == g.cur_frame) return;
    im.chk_frame = g.cur_frame;
    if (!im.packaged || !im.initialized || !im.src_bytes || !im.addr) return;
    static const bool off = getenv("RECOMP_NO_FLUSH_CHECK") != nullptr;
    if (off) return;
    int cause = flush_last(im.addr, im.addr + im.src_bytes) > im.chk_serial ? 1 : 0;
    // Source en cours de rendu par morceaux (tex_release_pending) : ni contrôle périodique ni empreinte éparse. Leurs
    // lectures tombaient sur les morceaux déjà rendus et les restauraient ; le rendu fini n'était plus intact, la
    // source entière était relue (170 Mo, ≈ 200 ms) puis rendue de nouveau, en boucle (run 21 : gels de 100 à 240 ms
    // toutes les 0,5 s pendant les chargements, 866 Mo relus par le runtime contre 0 au run 20). Chaque morceau est
    // recomparé à son empreinte juste avant d'être rendu ; un vidage du jeu (cas 1) reste contrôlé.
    const bool en_rendu = g_partiel.actif && im.rel_serie && g_partiel.serie == im.rel_serie && g_partiel.addr == im.addr;
    if (!cause && im.refs == 0 && !en_rendu) {
        if (im.rel_id) cause = mem_released_intact(im.rel_d, im.rel_f - im.rel_d, im.rel_id) ? 0 : 2;
        else if ((g.cur_frame + (im.addr >> 16)) % 30 == 0) cause = 3;
    }
    static const bool sans_revue = getenv("RECOMP_NO_TEX_RECHECK") != nullptr;
    if (!cause && !sans_revue && !en_rendu) {
        if (im.rel_id) {
            if (im.refs && !mem_released_intact(im.rel_d, im.rel_f - im.rel_d, im.rel_id)) cause = 4;
        } else if (im.eparse && g.cur_frame >= im.eparse_due) {
            im.eparse_due = g.cur_frame + EPARSE_PERIODE;
            if (mem_valid(im.addr, im.src_bytes) && empreinte_eparse(im.addr, im.src_bytes) != im.eparse) cause = 5;
        }
    }
    if (!cause) return;
    const uint64_t now = g_flush_serial.load();   // avant la lecture : un vidage pendant la lecture redemande un contrôle
    g.flush_checks[cause]++;
    const bool lisible = mem_valid(im.addr, im.src_bytes);
    const bool change = lisible && source_changed(im, im.addr);
    // empreinte éparse prise avant une écriture que l'envoi a déjà lue : refaite, pour ne pas recomparer à chaque image
    if (cause == 5 && lisible && !change) im.eparse = empreinte_eparse(im.addr, im.src_bytes);
    if (change) {
        im.initialized = false;   // renvoyé à cet usage (image_to_general)
        g_lie_evt++;
        g.tex_reuploads++;
        g.flush_reuploads[cause]++;
        static const bool flog = getenv("RECOMP_FLUSH_LOG") != nullptr;
        if (flog)
            HLOG("vk", "frame %llu: texture %llx %ux%u fmt %u (%llu KB, %u live objects) rewritten by the game after its "
                       "upload at frame %llu: sent again (%s)", (unsigned long long)g.cur_frame, (unsigned long long)im.addr,
                 im.w, im.h, im.nvnfmt, (unsigned long long)(im.src_bytes >> 10), im.refs, (unsigned long long)im.up_frame,
                 cause == 1 ? "range flushed by the game" : cause == 2 ? "no live object, released data touched"
                 : cause == 3 ? "no live object, periodic check" : cause == 4 ? "live object, released data touched"
                                                                              : "source kept in memory, sampled check");
    }
    im.chk_serial = now;
}

// RECOMP_TEX_AUDIT=n (diagnostic) : toutes les n images, la mémoire source de chaque texture packagée demandée par un
// dessin depuis le contrôle précédent est comparée à ce qui a été envoyé au GPU. Différente : le jeu a réécrit ces
// données après l'envoi, et l'image du GPU est périmée (sur la console, le GPU lit la mémoire du jeu directement).
// RECOMP_TEX_AUDIT_FROM=f : à partir de l'image f. RECOMP_TEX_AUDIT_FIX=1 : l'image périmée est renvoyée au GPU.
void tex_audit(uint64_t frame, uint64_t every) {
    static const bool fix = getenv("RECOMP_TEX_AUDIT_FIX") != nullptr;
    static std::map<uint64_t, uint64_t> dits;   // image → empreinte déjà signalée
    static uint64_t tours = 0, total = 0;
    uint64_t vues = 0, intactes = 0, octets = 0, perimees = 0;
    for (auto& [key, im] : g.images) {
        if (!im.packaged || !im.initialized || !im.src_bytes || !im.addr || im.last_use + every <= frame) continue;
        if (!mem_valid(im.addr, im.src_bytes)) continue;
        vues++;
        if (im.rel_id && mem_released_intact(im.rel_d, im.rel_f - im.rel_d, im.rel_id)) intactes++;
        else octets += im.src_bytes;
        if (!source_changed(im, im.addr)) continue;
        perimees++;
        const uint64_t h = hash_mem((const uint8_t*)GPTR(im.addr), im.src_bytes);
        if (dits[key] != h) {
            dits[key] = h;
            total++;
            HLOG("vk", "tex audit frame %llu: STALE image %llx addr %llx %ux%u fmt %u levels %u layers %u target %u, %llu KB, "
                       "uploaded at frame %llu, refs %u, flush %llu after read %llu%s", (unsigned long long)frame,
                 (unsigned long long)key, (unsigned long long)im.addr, im.w, im.h, im.nvnfmt, im.levels, im.layers, im.target,
                 (unsigned long long)(im.src_bytes >> 10), (unsigned long long)im.up_frame, im.refs,
                 (unsigned long long)flush_last(im.addr, im.addr + im.src_bytes), (unsigned long long)im.chk_serial,
                 fix ? ", re-uploaded" : "");
        }
        if (fix) {
            im.initialized = false;   // renvoyé au prochain usage (image_to_general)
            g_lie_evt++;
            g.tex_reuploads++;
        }
    }
    if (perimees || tours++ % 20 == 0)
        HLOG("vk", "tex audit frame %llu: %llu textures in use, %llu released and untouched, %llu KB hashed, %llu stale (%llu "
                   "reported so far); flushes: %llu (%llu MB); checks/re-uploads: flushed %llu/%llu, no object touched "
                   "%llu/%llu, no object periodic %llu/%llu, live object touched %llu/%llu, kept source sampled %llu/%llu",
             (unsigned long long)frame, (unsigned long long)vues, (unsigned long long)intactes,
             (unsigned long long)(octets >> 10), (unsigned long long)perimees, (unsigned long long)total,
             (unsigned long long)g_flush_serial.load(), (unsigned long long)(g_flush_bytes.load() >> 20),
             (unsigned long long)g.flush_checks[1], (unsigned long long)g.flush_reuploads[1],
             (unsigned long long)g.flush_checks[2], (unsigned long long)g.flush_reuploads[2],
             (unsigned long long)g.flush_checks[3], (unsigned long long)g.flush_reuploads[3],
             (unsigned long long)g.flush_checks[4], (unsigned long long)g.flush_reuploads[4],
             (unsigned long long)g.flush_checks[5], (unsigned long long)g.flush_reuploads[5]);
}

void tex_release_log(uint64_t frame) {
    RelStats s{};
    mem_release_stats(&s);
    if (!s.cumul) return;
    HLOG("vk", "frame %llu, texture data released: %.0f MB now (%.0f MB in total, %llu releases, file %.0f MB, %.0f MB kept "
               "under an import); restored: %llu write faults on unused textures (%.0f MB), %llu read "
               "faults (%.1f MB), %llu write faults on textures in use (%.1f MB), %llu by the runtime (%.0f MB), %llu before "
               "a system call (%.0f MB); read back after a partial rewrite: %llu (%.1f MB); %llu reuses without reading; "
               "%.0f ms writing, %.0f ms restoring",
         (unsigned long long)frame, s.rendus / 1048576.0, s.cumul / 1048576.0, (unsigned long long)g.tex_rel_rendus,
         s.fichier / 1048576.0, g.tex_rel_import / 1048576.0, (unsigned long long)s.n[4], s.octets[4] / 1048576.0,
         (unsigned long long)s.n[0], s.octets[0] / 1048576.0, (unsigned long long)s.n[1], s.octets[1] / 1048576.0,
         (unsigned long long)s.n[2], s.octets[2] / 1048576.0, (unsigned long long)s.n[3], s.octets[3] / 1048576.0,
         (unsigned long long)s.n[5], s.octets[5] / 1048576.0, (unsigned long long)g.tex_rel_intactes, s.ns_ecrit / 1e6,
         s.ns_lu / 1e6);
    HLOG("vk", "frame %llu, deferred texture releases: %llu done, %llu skipped (source rewritten), %llu dropped (image "
               "gone or sent again), %zu waiting (%.0f MB), %.0f ms at frame ends; %llu pieces of %llu MB, %llu split "
               "releases stopped",
         (unsigned long long)frame, (unsigned long long)g_rendus_faits, (unsigned long long)g_rendus_changes,
         (unsigned long long)g_rendus_perdus, g_rendus.size(), g_rendus_octets / 1048576.0, g_rendus_ns / 1e6,
         (unsigned long long)g_rendus_morceaux, (unsigned long long)(REL_MORCEAU >> 20),
         (unsigned long long)g_rendus_arretes);
}

// RECOMP_PERF : temps des étapes d'envoi des textures packagées (ns cumulés) : source (validité, restauration),
// tampon de transit (création, projection), désentrelacement, copie, empreinte, libération de la source ; et le plus
// gros total d'une seule image (les à-coups des changements de scène). Fil du GPU seulement.
std::atomic<uint64_t> g_up_ns[6], g_up_n{0}, g_up_bytes{0}, g_up_pire{0};
std::atomic<uint64_t> g_up_gate_ns{0};   // RECOMP_PERF : temps du portail du chemin GPU (imports), ns cumulés
uint64_t g_up_image = 0, g_up_image_ns = 0;

// Copie le contenu d'une texture packagée (mémoire invitée, block-linear) dans son image Vulkan.
bool upload_packaged(Image& im) {
    Phase ph_up("materializing packaged texture data (deswizzle/upload)");
    const auto t_debut = std::chrono::steady_clock::now();
    auto t_pas = t_debut;
    uint64_t pas_ns[6] = {};
    auto pas = [&](int k) {
        const auto n = std::chrono::steady_clock::now();
        const uint64_t d = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(n - t_pas).count();
        g_up_ns[k] += d;
        pas_ns[k] = d;
        t_pas = n;
    };
    const bool bc = is_compressed(im.fmt);
    const uint32_t unit = bc ? 4 : 1;
    struct Lv { uint32_t wbytes, rows, bh, pw, ph; uint64_t soff, doff; };
    std::vector<Lv> lv;
    uint64_t soff = 0, doff = 0;
    uint32_t bh0 = 1;
    const uint32_t bhmax = 1u << std::min<uint32_t>(im.layout0, 4);
    for (uint32_t l = 0; l < im.levels; l++) {
        uint32_t pw = std::max(1u, im.w >> l), ph = std::max(1u, im.h >> l);
        uint32_t wbytes = (pw + unit - 1) / unit * im.bpu, rows = (ph + unit - 1) / unit;
        uint32_t bh = std::min(bhmax, std_block_height(rows));
        if (l == 0) bh0 = bh;
        lv.push_back({wbytes, rows, bh, pw, ph, soff, doff});
        soff += bl_level_size(wbytes, rows, bh);
        doff = (doff + (uint64_t)wbytes * rows + 15) & ~15ull;
    }
    const uint64_t blk = 512ull * bh0, layer_stride = (soff + blk - 1) / blk * blk;
    const uint64_t src_total = layer_stride * (im.layers - 1) + soff;
    const auto t_valid = std::chrono::steady_clock::now();
    const bool lisible = mem_valid(im.addr, src_total);
    const uint64_t valid_ns = hz_ns(t_valid);
    if (!lisible) {
        static int nw = 0;
        if (nw++ < 8) HLOG("vk", "texture %llx (%ux%u fmt %u): unreadable memory (0x%llx bytes)", (unsigned long long)im.addr,
                           im.w, im.h, im.nvnfmt, (unsigned long long)src_total);
        return false;
    }
    const auto t_restore = std::chrono::steady_clock::now();
    mem_restore(im.addr, src_total);   // source rendue après un envoi précédent : restaurée d'un bloc
    const uint64_t restore_ns = hz_ns(t_restore);
    static const bool desw_ancien = getenv("RECOMP_DESWIZZLE_OLD") != nullptr;
    const auto t_eparse = std::chrono::steady_clock::now();
    // Nouveau chemin : les octets de l'empreinte éparse sont ramassés par chaque morceau pendant la lecture entière
    // (eparse_collecte), au lieu d'une passe aléatoire préalable qui coûtait ≈ 21 ms dans l'image orageuse mesurée.
    // Une réécriture concurrente peut alors mélanger ancien et nouveau dans l'échantillon : le contrôle ultérieur
    // diffère et renvoie la texture, décision conservatrice. RECOMP_DESWIZZLE_OLD : passe préalable exacte d'avant.
    if (desw_ancien) im.eparse = empreinte_eparse(im.addr, src_total);
    im.eparse_due = g.cur_frame + 1 + (im.addr >> 16) % EPARSE_PERIODE;   // étalé d'une texture à l'autre
    im.chk_serial = g_flush_serial.load();   // avant la lecture : un vidage du jeu pendant l'envoi redemande un contrôle
    uint64_t eparse_ns = hz_ns(t_eparse);
    pas(0);
    Vk::Staging st{};   // tampon de transit, de la réserve (transit_prendre) et déjà projeté
    Vk::Staging st_src{};   // copie de la source pour le désentrelacement GPU quand elle n'est pas déjà importée
    if (!transit_prendre(doff * im.layers, &st)) return false;
    uint8_t* p = st.p;
    pas(1);
    // Désentrelacement sur GPU (desw.comp) : la permutation part au calcul, le processeur ne garde que l'empreinte.
    // Réservé aux grosses textures entièrement couvertes par un import (pages épinglées, lues par adresses
    // périphériques) ; indices du shader 32 bits : source et sortie bornées à 2 Go. Tout refus laisse le chemin CPU.
    const uint64_t dstbytes = doff * im.layers;
    const auto t_gate = std::chrono::steady_clock::now();
    bool gpu_desw = false, copie_src = false;
    uint64_t srcda = 0, dstda = 0;
    if (!desw_ancien && src_total >= desw_gpu_seuil() && src_total < (1ull << 31) && dstbytes < (1ull << 31) &&
        desw_actif()) {
        // Copie nulle par défaut : la source est importée à la demande et lue en place — le trafic mémoire total
        // retombe au niveau du chemin processeur, au prix de vkAllocateMemory (≈ 0,08 ms/Mo, pré-importé au
        // compte-gouttes en pratique). Mesuré sur le canon 2026-12-19 : pic de l'orage 93,9 ms contre 165,7 sans
        // GPU et 181,8 avec copie en transit (RECOMP_DESW_MEMCPY=1 : force la copie, essais) ; la copie en transit
        // reste le repli quand l'import est refusé ou que la mémoire n'est pas importable.
        static const bool zero_copy = getenv("RECOMP_DESW_MEMCPY") == nullptr;
        // RECOMP_DESW_MEMCPY=1 : copie en transit TOUJOURS — l'instantané est alors le même octet pour le calcul
        // et pour l'empreinte (revue P3 : un import déjà en place court-circuitait la copie, et la garantie avec).
        srcda = zero_copy ? guest_devaddr_full(im.addr, src_total) : 0;
        if (!srcda) {
            // Source copiée en transit par les ouvriers, fusionnée avec l'empreinte (lignes déjà chaudes) : aucun
            // import n'est créé pour une lecture unique — vkAllocateMemory coûte ≈ 0,08 ms/Mo épinglé, plus que le
            // désentrelacement processeur économisé. Le calcul lit alors la copie par son adresse périphérique.
            if (transit_prendre(src_total, &st_src)) {
                VkBufferDeviceAddressInfo dai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
                dai.buffer = st_src.b;
                const uint64_t bda = vkGetBufferDeviceAddress(g.dev, &dai);
                if (bda) {
                    srcda = bda + st_src.off;
                    copie_src = true;
                } else {
                    transit_rendre(st_src);   // revue P3 : sans adresse le morceau ne servait à rien et fuyait
                }
            }
        }
        if (srcda) {
            VkBufferDeviceAddressInfo dai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
            dai.buffer = st.b;
            const uint64_t bda = vkGetBufferDeviceAddress(g.dev, &dai);
            // Les tampons du shader sont déclarés buffer_reference_align=16 pour le chemin vectoriel uvec4 : les
            // adresses de base doivent suivre (le granule et o sont multiples de 16, la base doit l'être aussi).
            if (bda && ((srcda | (bda + st.off)) & 15) == 0) {
                dstda = bda + st.off;
                gpu_desw = true;
            }
        }
    }
    g_up_gate_ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_gate).count();
    std::vector<VkBufferImageCopy> regions;
    // Désentrelacement par bandes de lignes (≈ 1 Mo), réparties sur plusieurs cœurs pour les grosses textures :
    // les changements de scène en envoient des centaines de Mo d'un coup (pic de ≈ 200 ms sur un seul cœur).
    struct Job { const uint8_t* src; uint8_t* dst; uint32_t wbytes, rows, bh, y0, y1; };
    std::vector<Job> jobs;
    for (uint32_t layer = 0; layer < im.layers; layer++)
        for (uint32_t l = 0; l < (uint32_t)lv.size(); l++) {
            const Lv& v = lv[l];
            const uint64_t dst = layer * doff + v.doff;
            const uint8_t* s = (const uint8_t*)GPTR(im.addr + layer * layer_stride + v.soff);
            const uint32_t band = std::max<uint32_t>(8 * v.bh, (uint32_t)((1u << 20) / std::max<uint32_t>(1, v.wbytes)));
            for (uint32_t y = 0; y < v.rows; y += band) jobs.push_back({s, p + dst, v.wbytes, v.rows, v.bh, y, std::min(v.rows, y + band)});
            VkBufferImageCopy r{};
            r.bufferOffset = st.off + dst;
            r.bufferRowLength = v.wbytes / im.bpu * unit;
            r.bufferImageHeight = v.rows * unit;
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, layer, 1};
            r.imageExtent = {v.pw, v.ph, 1};
            regions.push_back(r);
        }
    // L'empreinte de la source (hash_mem, par morceaux de 1 Mo au-delà de 1 Mo) se calcule avec le désentrelacement :
    // travaux 0 … jobs − 1 : bandes ; suivants : morceaux de l'empreinte. Mêmes fils (ouvriers), créés une fois.
    const uint8_t* src0 = (const uint8_t*)GPTR(im.addr);
    const size_t nm = hash_morceaux(src_total);
    std::vector<uint64_t> hm(nm);
    std::vector<uint8_t> ep;
    uint8_t* epp = nullptr;
    if (!desw_ancien && src_total > EPARSE_ENTIER) {
        ep.resize(64 * 64);
        epp = ep.data();
    }
    static const unsigned NT = nb_ouvriers();
    uint64_t hash_source = 0;
    std::atomic<uint64_t> desw_occupe_ns{0};
    std::atomic<uint32_t> desw_actifs{0}, desw_peak{0};
    uint64_t desw_lot_ns = 0, desw_capacite_ns = 0, desw_travaux = 0;
    bool desw_parallele = false;
    auto executer_desw = [&](size_t ntrav, const std::function<void(size_t)>& run, bool par) {
        desw_travaux += ntrav;
        desw_parallele = par;
        const std::function<void(size_t)> mesure = [&](size_t k) {
            const uint32_t apres = desw_actifs.fetch_add(1) + 1;
            uint32_t pic = desw_peak.load();
            while (pic < apres && !desw_peak.compare_exchange_weak(pic, apres)) {}
            const auto tj = std::chrono::steady_clock::now();
            run(k);
            desw_occupe_ns += hz_ns(tj);
            desw_actifs.fetch_sub(1);
        };
        const auto t_lot = std::chrono::steady_clock::now();
        if (!par) {
            for (size_t k = 0; k < ntrav; k++) mesure(k);
        } else {
            ouvriers().lancer(ntrav, mesure);
        }
        const uint64_t lot_ns = hz_ns(t_lot);
        desw_lot_ns += lot_ns;
        desw_capacite_ns += lot_ns * (par ? NT : 1);
    };
    if (!desw_ancien) {   // ordre de la source, empreinte comprise (envoi_morceau_source)
        std::vector<RegionBL> rg;
        // Chemin GPU : aucune région — chaque morceau ne fait alors que l'empreinte (même valeur, octets contigus :
        // voir Hacheur) ; la permutation est enregistrée plus bas dans le même tampon de commandes.
        if (!gpu_desw)
            for (uint32_t layer = 0; layer < im.layers; layer++)
                for (const Lv& v : lv)
                    rg.push_back({layer * layer_stride + v.soff, bl_level_size(v.wbytes, v.rows, v.bh),
                                  p + layer * doff + v.doff, v.wbytes, v.rows, v.bh});
        const size_t nmc = std::max<size_t>(1, nm);
        if (!nm) hm.resize(1);
        const std::function<void(size_t)> run = [&](size_t k) {
            const uint64_t m0 = k * HASH_MORCEAU, m1 = std::min(src_total, (k + 1) * HASH_MORCEAU);
            if (copie_src)
                memcpy(st_src.p + m0, src0 + m0, m1 - m0);   // copie linéaire fusionnée : relue aussitôt, encore chaude
            hm[k] = envoi_morceau_source(copie_src ? st_src.p : src0, rg.data(), rg.size(), m0, m1, epp, src_total);
        };
        executer_desw(nmc, run, !(NT == 1 || nmc < 2));   // nmc<2 : avant <4 (revue agy, classe C)
        hash_source = nm ? hash_combiner(hm.data(), nm, src_total) : hm[0];
        const auto t_epfin = std::chrono::steady_clock::now();
        uint64_t eh = 0;
        if (src_total <= EPARSE_ENTIER) eh = hash_source;   // empreinte éparse : source entière jusqu'à 64 Ko
        else eh = hash_bloc(ep.data(), ep.size());
        im.eparse = eh ? eh : 1;
        eparse_ns += hz_ns(t_epfin);
    } else {
    const std::function<void(size_t)> run = [&](size_t k) {
        if (k < jobs.size()) {
            const Job& j = jobs[k];
            deswizzle_level(j.src, j.dst, j.wbytes, j.rows, j.bh, j.y0, j.y1);
        } else {
            hm[k - jobs.size()] = hash_morceau(src0, src_total, k - jobs.size());
        }
    };
    executer_desw(jobs.size() + nm, run,
                  !(NT == 1 || jobs.size() + nm < 4 || doff * im.layers < (4u << 20)));
    }
    pas(2);
    if (gpu_desw) {
        DeswPush pc{srcda, dstda, im.w, im.h, im.layers, im.levels, im.bpu, unit, im.layout0, dstbytes};
        desw_cmd(g.cb, pc);
        barrier_desw_copie(g.cb, st.b, st.off, dstbytes);   // les copies lisent ce que le calcul vient d'écrire
        g_tex_desw_gpu++;
        g_tex_desw_gpu_bytes += src_total;
        static bool premiere = false;
        if (!premiere) {
            premiere = true;
            HLOG("vk", "frame %llu: first packaged texture deswizzled on GPU (%llx, %ux%u fmt %u, %llu KB)",
                 (unsigned long long)g.cur_frame, (unsigned long long)im.addr, im.w, im.h, im.nvnfmt,
                 (unsigned long long)(src_total >> 10));
        }
        static const bool verify = getenv("RECOMP_DESWIZZLE_GPU_VERIFY") != nullptr;
        if (verify) {   // référence processeur complète, comparée quand la soumission est finie (desw_verify_sweep)
            DeswVerify v;
            v.serial = g.submitted + (g.recording ? 1 : 0);   // série de la soumission de cet enregistrement
            v.addr = im.addr;
            v.w = im.w;
            v.h = im.h;
            v.layers = im.layers;
            v.lin_couche = doff;
            v.gpu = p;
            v.ref.resize(dstbytes);
            for (const Lv& vv : lv) v.lv.push_back({vv.doff, vv.wbytes, vv.rows});
            for (uint32_t layer = 0; layer < im.layers; layer++)
                for (const Lv& vv : lv)
                    deswizzle_level((const uint8_t*)GPTR(im.addr + layer * layer_stride + vv.soff),
                                    v.ref.data() + layer * doff + vv.doff, vv.wbytes, vv.rows, vv.bh);
            g_desw_verify.push_back(std::move(v));
        }
        if (!copie_src && desw_rehash_actif()) {   // copie nulle seule : la copie en transit est déjà l'instantané
            DeswRehash r;
            r.serial = g.submitted + (g.recording ? 1 : 0);   // série de la soumission de cet enregistrement
            r.addr = im.addr;
            r.n = src_total;
            r.eparse = im.eparse;
            r.up_frame = g.cur_frame;
            r.im = &im;
            g_desw_rehash.push_back(r);
        }
    }
    const uint32_t mr_wc = mutate_rate("RECOMP_MUTATE_WRONG_COPY");
    static const MutWindow mw_wc = mutate_window();
    static uint64_t wc_inwin = 0;
    static uint64_t wc_seen = 0, wc_fired = 0;
    wc_seen++;
    const bool wc_eligible = !regions.empty() && regions[0].imageExtent.height > 3 * unit;
    bool fire_wc = false;
    if (mr_wc && wc_eligible) {
        if (!mw_wc.actif) {
            fire_wc = (wc_seen % mr_wc == 0);
        } else if (mutate_in_window(mw_wc)) {
            wc_inwin++;   // seuls les événements éligibles comptent : le premier en fenêtre tire toujours
            fire_wc = ((wc_inwin - 1) % mr_wc == 0);
        }
    }
    if (fire_wc) {
        // Copie fausse injectée : la première tranche perd son tiers de queue — contenu faux sans aucun
        // risque de débordement (raccourcir une copie ne lit que moins). La classe de défaut qu'un calcul
        // d'offset ou de niveau de copie erroné produirait ; l'amplitude est volontairement franche pour
        // que la voie de l'oracle ne puisse pas passer à côté (une ligne seule se cacherait sous les
        // seuils perceptuels — enseignement consigné dans la matrice de détection). La nouvelle hauteur
        // reste alignée au bloc des formats compressés : une copie invalide au sens VUID testerait la
        // classe « commande rejetée », pas la classe « copie fausse ».
        const uint32_t h0 = regions[0].imageExtent.height;
        uint32_t nh = h0 - h0 / 3;
        nh -= nh % unit;
        if (nh >= unit && nh < h0) regions[0].imageExtent.height = nh;
        if (++wc_fired == 1 || wc_fired % 50 == 0)
            HLOG("vk", "MUTATION wrong-copy: %llu uploads row-truncated so far (rate %u, frame %llu)",
                 (unsigned long long)wc_fired, mr_wc, (unsigned long long)g_submit_frame.load(std::memory_order_relaxed));
    }
    vkCmdCopyBufferToImage(g.cb, st.b, im.img, VK_IMAGE_LAYOUT_GENERAL, (uint32_t)regions.size(), regions.data());
    static const bool fast_barrier = getenv("RECOMP_FAST_UPLOAD_BARRIER") != nullptr;
    if (fast_barrier) barrier_upload(); else barrier_all();
    g.staging.push_back(st);
    g.staging_bytes += st.taille;
    if (copie_src) {   // la source copiée vit jusqu'aux copies, comme le tampon de destination
        g.staging.push_back(st_src);
        g.staging_bytes += st_src.taille;
    }
    g.tex_uploads++;
    g.tex_upload_bytes += src_total;
    im.src_bytes = src_total;
    pas(3);
    im.content_hash = !desw_ancien ? hash_source : nm ? hash_combiner(hm.data(), nm, src_total) : hash_bloc(src0, src_total);
    if (probe_lead_actif() && im.up_frame == 0) {
        std::lock_guard<std::mutex> lk(g_flush_mx);
        auto ii = g_probe_init.find(im.addr), ff = g_probe_flush.find(im.addr);
        long long li = ii == g_probe_init.end() ? -1 : (long long)g.cur_frame - (long long)ii->second;
        long long lf = ff == g_probe_flush.end() ? -1 : (long long)g.cur_frame - (long long)ff->second;
        HLOG("lead", "addr %llx frame %llu init_lead %lld flush_lead %lld bytes %llu",
             (unsigned long long)im.addr, (unsigned long long)g.cur_frame, li, lf, (unsigned long long)src_total);
    }
    im.up_frame = g.cur_frame;
    pas(4);
    tex_release_later(im);
    pas(5);
    g_fw.tex_up_valid_ns += valid_ns;
    g_fw.tex_up_restore_ns += restore_ns;
    g_fw.tex_up_eparse_ns += eparse_ns;
    g_fw.tex_up_source_ns += pas_ns[0];
    g_fw.tex_up_staging_ns += pas_ns[1];
    g_fw.tex_up_desw_ns += pas_ns[2];
    g_fw.tex_up_copy_ns += pas_ns[3];
    g_fw.tex_up_hashbook_ns += pas_ns[4];
    g_fw.tex_up_release_ns += pas_ns[5];
    g_fw.tex_up_serial_batches += desw_parallele ? 0 : 1;
    g_fw.tex_up_parallel_batches += desw_parallele ? 1 : 0;
    g_fw.tex_up_jobs += desw_travaux;
    g_fw.tex_up_serial_bytes += desw_parallele ? 0 : src_total;
    g_fw.tex_up_parallel_bytes += desw_parallele ? src_total : 0;
    g_fw.tex_up_work_ns += desw_occupe_ns.load();
    g_fw.tex_up_capacity_ns += desw_capacite_ns;
    g_fw.tex_up_peak_threads = std::max(g_fw.tex_up_peak_threads, (uint64_t)desw_peak.load());
    if (src_total <= (1ull << 20)) {
        g_fw.tex_up_le1mb++;
        g_fw.tex_up_le1mb_bytes += src_total;
    } else if (src_total <= (4ull << 20)) {
        g_fw.tex_up_1_4mb++;
        g_fw.tex_up_1_4mb_bytes += src_total;
    } else {
        g_fw.tex_up_gt4mb++;
        g_fw.tex_up_gt4mb_bytes += src_total;
    }
    g_fw.tex_up_max_bytes = std::max(g_fw.tex_up_max_bytes, src_total);
    const uint64_t tot = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(t_pas - t_debut).count();
    if (g.cur_frame != g_up_image) g_up_image = g.cur_frame, g_up_image_ns = 0;
    g_up_image_ns += tot;
    if (g_up_image_ns > g_up_pire) g_up_pire = g_up_image_ns;
    g_up_n++;
    g_up_bytes += src_total;
    g_fw.tex_uploads++;
    g_fw.tex_upload_bytes += src_total;
    g_fw.tex_upload_ns += tot;
    return true;
}

void image_to_general(Image& im) {
    if (im.initialized) return;
    const auto t_init = std::chrono::steady_clock::now();
    end_render(7);   // transitions et effacements interdits dans une passe de rendu dynamique
    VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    ib.srcStageMask = ib.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    ib.srcAccessMask = 0;
    ib.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    ib.image = im.img;
    ib.subresourceRange = {im.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &ib;
    vkCmdPipelineBarrier2(g.cb, &di);
    im.initialized = true;
    g_fw.tex_image_inits++;
    g_fw.tex_image_init_ns += hz_ns(t_init);
    static const bool no_upload = getenv("RECOMP_NO_TEX_UPLOAD") != nullptr;
    if (im.packaged && im.addr && !no_upload && (im.target == 1 || im.target == 4 || im.target == 8 || im.target == 9) &&
        upload_packaged(im))
        return;
    if (!is_depth(im.fmt) && !is_compressed(im.fmt)) {   // contenu initial neutre (cibles, textures non packagées)
        VkClearColorValue c{{0.5f, 0.5f, 0.5f, 1.0f}};
        VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        vkCmdClearColorImage(g.cb, im.img, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &r);
        // Barrière après l'effacement : sans elle, rien n'ordonne cet effacement et le premier usage de l'image dans la
        // même soumission. Le pilote AMD laissait l'effacement finir après le début d'un calcul qui écrivait l'image :
        // les premières cases écrites revenaient au gris neutre (table de couleurs 3D du jeu : 3 000 cases du coin des
        // couleurs sombres, d'où le noir rendu gris sur AMD, issues n° 6 et 7). NVIDIA exécute dans l'ordre.
        barrier_all();
    }
}

Image* get_image(uint64_t texkey);
// Mémoire vidéo utilisée et budget du pilote (VK_EXT_memory_budget), pour le journal périodique
// Mémoire vidéo dédiée utilisée et budget accordé par Windows (VK_EXT_memory_budget). Faux si le pilote ne le dit pas.
bool vram_usage(uint64_t* used, uint64_t* budget) {
    *used = *budget = 0;
    if (!g.mem_budget || !vkGetPhysicalDeviceMemoryProperties2) return false;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT bp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 mp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
    mp.pNext = &bp;
    vkGetPhysicalDeviceMemoryProperties2(g.pd, &mp);
    for (uint32_t h = 0; h < mp.memoryProperties.memoryHeapCount; h++)
        if (mp.memoryProperties.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            *used += bp.heapUsage[h], *budget += bp.heapBudget[h];
    return *budget != 0;
}

std::string vram_text() {
    uint64_t used = 0, budget = 0;
    if (!vram_usage(&used, &budget)) return "";
    char b[96];
    snprintf(b, sizeof b, ", video memory %.0f / %.0f MB", used / 1048576.0, budget / 1048576.0);
    return b;
}
// Diagnostic : objet texture → image Vulkan partagée, adresse mémoire
void dbg_tex(const char* what, int idx, uint64_t texkey) {
    if (!g.dbg) return;
    nvn::Tex t;
    bool ok = texkey && nvn::g_tex.find_key(texkey, &t);
    auto al = g.alias.find(texkey);
    uint64_t ck = al != g.alias.end() ? al->second : texkey;
    auto it = g.images.find(ck);
    HLOG("vkdbg", "  %s %d: object %llx -> image %llx%s @%llx %dx%d fmt %u", what, idx, (unsigned long long)texkey,
         (unsigned long long)ck, it == g.images.end() ? " (missing)" : "", ok ? (unsigned long long)t.addr : 0ull,
         ok ? t.b.w : 0, ok ? t.b.h : 0, ok ? t.b.format : 0);
}

// Diagnostic (RECOMP_VK_DEBUG=N avec RECOMP_DBG_TEX_DUMP=<morceau d'étiquette>) : mémoire source des textures
// « packagées » liées par les dessins dont l'étiquette contient ce morceau, une fois par image et par texture, dans
// tex_dump/ (données du jeu : dossier privé). Même nom et même contenu que tex_dump() : décodage par shaders/texview.py.
void dbg_tex_dump(uint32_t tid, uint64_t texkey, Image* im) {
    nvn::Tex t;
    if (!texkey || !nvn::g_tex.find_key(texkey, &t) || !t.addr) return;
    if (!t.b.packaged && !(im && im->layers > 1)) return;   // cibles de rendu simples : pas vidées
    static std::set<std::pair<uint64_t, uint64_t>> faits;
    if (!faits.insert({g.cur_frame, texkey}).second) return;
    FmtInfo fi = nvn_format(t.b.format);
    const bool bc = is_compressed(fi.vk);
    const uint64_t bw = bc ? (uint64_t)(t.b.w + 3) / 4 : (uint64_t)t.b.w, bh = bc ? (uint64_t)(t.b.h + 3) / 4 : (uint64_t)t.b.h;
    uint64_t sz = bw * bh * std::max<uint32_t>(fi.bpp, 1) * 2 + 0x40000;
    if (im && im->layers > 1 && im->src_bytes) sz = im->src_bytes;   // tableau : toutes les couches
    while (sz > 0x1000 && !mem_valid(t.addr, sz)) sz /= 2;
    CreateDirectoryA("tex_dump", nullptr);
    char path[200];
    snprintf(path, sizeof path, "tex_dump/i%06llu_t%04u_%016llx_%dx%d_c%u_p%d_f%u_n%u_L%02x%02x%02x%02x%02x%02x%02x%02x.bin",
             (unsigned long long)g.cur_frame + 1, tid, (unsigned long long)texkey, t.b.w, t.b.h, im ? im->layers : 1u,
             t.b.packaged ? 1 : 0, t.b.format, t.b.levels,
             t.b.layout[0], t.b.layout[1], t.b.layout[2], t.b.layout[3], t.b.layout[4], t.b.layout[5], t.b.layout[6],
             t.b.layout[7]);
    // source rendue à Windows : restaurée, puis copiée ici (fwrite lit depuis le noyau, où la faute de page d'une
    // page rendue n'est pas rattrapée : le fichier sortait vide)
    if (t.b.packaged && mem_valid(t.addr, sz)) {
        mem_restore(t.addr, sz);
        std::vector<uint8_t> copie((const uint8_t*)GPTR(t.addr), (const uint8_t*)GPTR(t.addr) + sz);
        if (FILE* f = fopen(path, "wb")) {
            fwrite(copie.data(), 1, copie.size(), f);
            fclose(f);
        }
    }
    // niveau 0 de l'image Vulkan, relu depuis le GPU après la soumission (octets linéaires : blocs compressés tels
    // quels) : <nom>.gpu.bin, à comparer hors ligne avec la source désentrelacée
    if (im && im->img && im->initialized && im->aspect == VK_IMAGE_ASPECT_COLOR_BIT && im->target != 2) {
        const uint32_t unite = bc ? 4 : 1;
        // tableau : niveau 0 de toutes les couches ; sinon tous les niveaux, à la suite
        const uint32_t nniv = im->layers > 1 ? 1 : im->levels;
        std::vector<VkBufferImageCopy> regions;
        uint64_t n = 0;
        for (uint32_t l = 0; l < nniv; l++) {
            const uint32_t lw = std::max(1u, im->w >> l), lh = std::max(1u, im->h >> l);
            VkBufferImageCopy c{};
            c.bufferOffset = n;
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, im->layers};
            c.imageExtent = {lw, lh, 1};
            regions.push_back(c);
            n += (uint64_t)((lw + unite - 1) / unite) * ((lh + unite - 1) / unite) * im->bpu * im->layers;
        }
        Readback r{};
        if (make_buffer(n, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &r.b, &r.m)) {
            end_render();
            vkCmdCopyImageToBuffer(g.cb, im->img, VK_IMAGE_LAYOUT_GENERAL, r.b, (uint32_t)regions.size(), regions.data());
            barrier_all();
            r.dump3d = n;
            r.path = std::string(path) + ".gpu.bin";
            g_readbacks.push_back(r);
        }
    }
}

// RECOMP_SHADOW_SCALE=0.5/0.25/… : réduction volontaire des grandes textures d'ombre. Les dimensions sont des
// puissances de deux ≥1024 et les copies d'atlas sont en coordonnées entières ; exiger un multiple de 1/1024
// conserve cette grille au lieu d'introduire des blits rééchantillonnés. Hors plage ou non numérique : 1.0.
static float shadow_scale() {
    static const float v = [] {
        const char* e = getenv("RECOMP_SHADOW_SCALE");
        if (!e || !*e) return 1.0f;
        char* fin = nullptr;
        const double x = strtod(e, &fin);
        const double q = x * 1024.0;
        if (fin == e || *fin || !std::isfinite(x) || x <= 0.0 || x > 1.0 || std::fabs(q - std::round(q)) > 1e-6) {
            HLOG("vk", "RECOMP_SHADOW_SCALE=%s ignored: use a positive reduction factor ≤1 aligned to 1/1024 (0.5, 0.25, …)", e);
            return 1.0f;
        }
        return (float)x;
    }();
    return v;
}

// Dimensions invitées des atlas d'ombre effectivement réduits : sert de garde sémantique à la retouche
// de la banque 6 (une paire dimension/inverse quelconque — p. ex. viewport 1920×1080 — ne suffit plus).
static std::set<std::pair<uint32_t, uint32_t>>& shadow_guest_dims() {
    static std::set<std::pair<uint32_t, uint32_t>> d;
    return d;
}

static bool power_of_two(uint32_t x) { return x && !(x & (x - 1)); }

// Cibles d'ombre pures : D16/D32 sans stencil, 2D, un niveau/une couche, grandes puissances de deux, carrées ou
// atlas 2:1. La profondeur de scène (format avec stencil, dimensions d'écran non puissances de deux) est exclue.
static bool shadow_scale_candidate(uint32_t w, uint32_t h, uint32_t levels, uint32_t layers, uint32_t depth,
                                   uint32_t target, VkFormat fmt, bool packaged) {
    if (shadow_scale() >= 1.0f || packaged) return false;
    if (fmt != VK_FORMAT_D16_UNORM && fmt != VK_FORMAT_D32_SFLOAT) return false;
    if (target != 1 || levels != 1 || layers != 1 || depth != 1) return false;
    if (w < 1024 || h < 1024 || !power_of_two(w) || !power_of_two(h)) return false;
    return w == h || w == 2 * h;
}

Image* get_image(uint64_t texkey) {
    if (!texkey) return nullptr;
    auto it = g.images.find(texkey);
    if (it != g.images.end()) {
        it->second.last_use = g.cur_frame;
        return &it->second;
    }
    auto al = g.alias.find(texkey);
    if (al != g.alias.end()) {
        auto ai = g.images.find(al->second);
        if (ai != g.images.end()) {
            ai->second.last_use = g.cur_frame;
            return &ai->second;
        }
        g.alias.erase(al);   // image détruite entre-temps
    }
    nvn::Tex t;
    if (!nvn::g_tex.find_key(texkey, &t)) return nullptr;
    auto bai = t.addr ? g.by_addr.find(t.addr) : g.by_addr.end();
    if (bai != g.by_addr.end()) {   // même mémoire qu'une image existante ?
        static const bool alias_packaged = getenv("RECOMP_ALIAS_PACKAGED") != nullptr;
        const VkFormat nf = nvn_format(t.b.format).vk;
        const auto& cands = bai->second;
        for (size_t ci = cands.size(); ci-- > 0;) {   // la plus récente d'abord
            const uint64_t okey = cands[ci];
            auto oit = g.images.find(okey);
            if (oit == g.images.end()) continue;
            Image& o = oit->second;
            const bool same_shape =
                o.guest_w == (uint32_t)std::max(1, t.b.w) && o.guest_h == (uint32_t)std::max(1, t.b.h) && o.target == t.b.target;
            if (!same_shape) continue;
            // Deux textures « packagées » (contenu écrit par le processeur) à la même adresse sont deux contenus
            // successifs : le jeu a déchargé un paquet et chargé le suivant dans la même mémoire. Les partager
            // sans contrôle montrait l'ancien contenu (fond de l'entraînement remplacé par une texture de nuages).
            // RECOMP_ALIAS_PACKAGED=1 : ancien comportement (diagnostic).
            if (o.packaged && t.b.packaged && !alias_packaged) {
                // Même format et même disposition : la même image sert, et son contenu est renvoyé seulement si
                // la mémoire a changé depuis l'envoi (empreinte). Sinon, autre image (candidate suivante ou nouvelle).
                const bool arr = t.b.target == 3 || t.b.target == 4 || t.b.target == 6 || t.b.target == 8 || t.b.target == 9;
                const uint32_t levels = std::max(1u, std::min<uint32_t>(t.b.levels, 16));
                const uint32_t layers = t.b.target == 8 ? 6u : arr ? (uint32_t)std::max(1, t.b.d) : 1u;
                if (o.nvnfmt != t.b.format || o.levels != levels || o.layers != layers || o.layout0 != t.b.layout[0]) continue;
                g.alias[texkey] = okey;
                ref_image(o);
                o.last_use = g.cur_frame;
                if (o.initialized && o.src_bytes && mem_valid(t.addr, o.src_bytes) && source_changed(o, t.addr)) {
                    memcpy(o.swz, t.b.swizzle, 4);
                    o.initialized = false;   // renvoyé au prochain usage (image_to_general)
                    g_lie_evt++;
                    g.tex_reuploads++;
                }
                return &o;
            }
            // Une texture packagée sur la mémoire d'une cible de rendu : nouveau contenu écrit par le processeur,
            // à envoyer (l'image de la cible garderait l'ancien).
            if (t.b.packaged && !o.packaged && !alias_packaged) continue;
            // Contenu écrit par le GPU (cible de rendu relue comme texture par un autre objet) : partage, si la
            // disposition en mémoire est la même. Profondeur ↔ couleur, autre taille de texel, autre compression :
            // la mémoire sert à une autre ressource. Partager servait l'ancienne image dans son ancien format (une
            // image de profondeur comme cible couleur : GPU perdu au début de l'entraînement, portrait 306×265 de
            // la fenêtre de dialogue ; une texture BC1 lue dans une image BC7 d'une scène précédente).
            if (!same_layout(o.fmt, nf)) {
                static int nw = 0;
                if (nw++ < 16)
                    HLOG("vk", "address %llx: format %u then %u (%ux%u), different layouts: separate image",
                         (unsigned long long)t.addr, o.nvnfmt, t.b.format, o.w, o.h);
                continue;
            }
            if (o.nvnfmt != t.b.format) {
                static int nw = 0;
                if (nw++ < 8) HLOG("vk", "alias %llx: format %u reinterpreted as %u (%ux%u)", (unsigned long long)t.addr,
                                   o.nvnfmt, t.b.format, o.w, o.h);
            }
            g.alias[texkey] = okey;
            ref_image(o);
            o.last_use = g.cur_frame;
            return &o;
        }
    }
    const auto t_creation = std::chrono::steady_clock::now();
    FmtInfo fi = nvn_format(t.b.format);
    if (fi.vk == VK_FORMAT_UNDEFINED) {
        static std::set<uint32_t> warned;
        if (warned.insert(t.b.format).second) HLOG("vk", "NVN format %u not supported", t.b.format);
        return nullptr;
    }
    Image im;
    im.fmt = fi.vk;
    im.nvnfmt = t.b.format;
    im.target = t.b.target;
    im.w = std::max(1, t.b.w), im.h = std::max(1, t.b.h);
    bool arr = t.b.target == 3 || t.b.target == 4 || t.b.target == 6 || t.b.target == 8 || t.b.target == 9;
    bool is3d = t.b.target == 2;
    im.layers = arr ? std::max(1, t.b.d) : 1;
    if (t.b.target == 8) im.layers = 6;
    im.depth = is3d ? (uint32_t)std::max(1, t.b.d) : 1u;
    im.levels = std::max(1u, std::min<uint32_t>(t.b.levels, 16));
    im.guest_w = im.w, im.guest_h = im.h;
    im.packaged = t.b.packaged;   // avant shadow_scale_candidate : l'exclusion packagée en dépend
    if (shadow_scale_candidate(im.guest_w, im.guest_h, im.levels, im.layers, im.depth, im.target, fi.vk, im.packaged)) {
        const float sc = shadow_scale();
        im.w = std::max(1u, (uint32_t)std::lrint((double)im.guest_w * sc));
        im.h = std::max(1u, (uint32_t)std::lrint((double)im.guest_h * sc));
        im.scale_x = (float)im.w / (float)im.guest_w;
        im.scale_y = (float)im.h / (float)im.guest_h;
        im.shadow_scaled = true;
        shadow_guest_dims().insert({im.guest_w, im.guest_h});
        static std::set<std::array<uint32_t, 3>> shapes;
        if (shapes.insert({im.guest_w, im.guest_h, im.nvnfmt}).second)
            HLOG("vk", "RECOMP_SHADOW_SCALE=%g: shadow image %ux%u fmt %u created at %ux%u", (double)sc,
                 im.guest_w, im.guest_h, im.nvnfmt, im.w, im.h);
    }
    im.addr = t.addr;
    im.layout0 = t.b.layout[0];
    memcpy(im.swz, t.b.swizzle, 4);
    im.bpu = std::max<uint32_t>(fi.bpp, 1);
    im.aspect = is_depth(fi.vk) ? (VK_IMAGE_ASPECT_DEPTH_BIT | (has_stencil(fi.vk) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0))
                                : VK_IMAGE_ASPECT_COLOR_BIT;
    if (fi.vk == VK_FORMAT_S8_UINT) im.aspect = VK_IMAGE_ASPECT_STENCIL_BIT;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = is3d ? VK_IMAGE_TYPE_3D : (t.b.target == 0 || t.b.target == 3 ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D);
    ci.format = fi.vk;
    ci.extent = {im.w, ci.imageType == VK_IMAGE_TYPE_1D ? 1u : im.h, im.depth};
    ci.mipLevels = im.levels;
    ci.arrayLayers = im.layers;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
               (is_depth(fi.vk) ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                                : is_compressed(fi.vk) ? 0 : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
#ifdef __APPLE__
    // AGX : STORAGE_BIT désactive la compression sans perte du framebuffer ; on le diffère à la première liaison
    // en image de stockage (promote_storage), sauf les volumes 3D et le secours RECOMP_EAGER_STORAGE=1 (revue agy).
    static const bool eager_storage = getenv("RECOMP_EAGER_STORAGE") != nullptr;
    if (eager_storage || is3d)
#endif
    if (!is_depth(fi.vk) && !is_compressed(fi.vk)) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(g.pd, fi.vk, &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) ci.usage |= VK_IMAGE_USAGE_STORAGE_BIT, im.storage = true;
    }
    if (t.b.target == 8 || t.b.target == 9) ci.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    ci.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    if (vkCreateImage(g.dev, &ci, nullptr, &im.img) != VK_SUCCESS) {
        HLOG("vk", "image creation %ux%u fmt %u failed", im.w, im.h, t.b.format);
        return nullptr;
    }
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(g.dev, im.img, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    static const bool sans_blocs = getenv("RECOMP_NO_IMAGE_BLOCKS") != nullptr;
    if (!sans_blocs && (im.packaged || is_compressed(fi.vk)) && !is_depth(fi.vk) && mr.size <= VRAM_BLOC_IMAGE_MAX &&
        ai.memoryTypeIndex != UINT32_MAX && vram_prendre(ai.memoryTypeIndex, mr.size, mr.alignment, &im.mem, &im.bloc, &im.moff)) {
        im.mtaille = mr.size;   // taillée dans un bloc partagé
    } else if (VkResult ar = vkAllocateMemory(g.dev, &ai, nullptr, &im.mem); ar != VK_SUCCESS) {
        // échec autrefois silencieux : la texture manquait (descripteur factice, icônes en carrés pleins)
        static int nf = 0;
        if (nf++ < 16)
            HLOG("vk", "video memory refused (%d) for an image %ux%u fmt %u (%.1f MB)%s", (int)ar, im.w, im.h,
                 t.b.format, mr.size / 1048576.0, vram_text().c_str());
        vkDestroyImage(g.dev, im.img, nullptr);
        return nullptr;
    }
    vkBindImageMemory(g.dev, im.img, im.mem, im.bloc >= 0 ? im.moff : 0);
    im.bytes = mr.size;
    im.refs = 1;   // l'objet texture qui la crée
    im.last_use = g.cur_frame;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = im.img;
    vi.viewType = is3d ? VK_IMAGE_VIEW_TYPE_3D : (ci.imageType == VK_IMAGE_TYPE_1D ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_2D_ARRAY);
    vi.format = fi.vk;
    vi.subresourceRange = {is_depth(fi.vk) ? (VkImageAspectFlags)VK_IMAGE_ASPECT_DEPTH_BIT : im.aspect, 0, 1, 0, im.layers};
    if (fi.vk == VK_FORMAT_S8_UINT) vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!is3d && im.layers == 1) vi.viewType = ci.imageType == VK_IMAGE_TYPE_1D ? VK_IMAGE_VIEW_TYPE_1D : VK_IMAGE_VIEW_TYPE_2D;
    vkCreateImageView(g.dev, &vi, nullptr, &im.view);
    auto& r = g.images[texkey] = im;
    if (t.addr) g.by_addr[t.addr].push_back(texkey);
    g_fw.tex_image_creates++;
    g_fw.tex_image_create_ns += hz_ns(t_creation);
    return &r;
}

// Vue de rendu d'un niveau de mipmap et d'une couche (vue NVN passée à SetRenderTargets). Niveau 0 et couche
// 0 : la vue complète, comme avant. Les volumes 3D (tranche) ne sont pas gérés : vue complète.
VkImageView render_view(Image& im, uint32_t level, uint32_t layer) {
    if (level >= im.levels) level = 0;
    if (layer >= im.layers) layer = 0;
    if ((level == 0 && layer == 0) || im.target == 2) return im.view;
    const uint64_t key = (1ull << 62) | ((uint64_t)level << 16) | layer;   // hors de l'espace des vues d'échantillonnage
    auto it = im.views.find(key);
    if (it != im.views.end()) return it->second;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = im.img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = im.fmt;
    vi.subresourceRange = {im.aspect, level, 1, layer, 1};
    VkImageView v = VK_NULL_HANDLE;
    if (vkCreateImageView(g.dev, &vi, nullptr, &v) != VK_SUCCESS) v = im.view;
    static int nlog = 0;
    if (nlog++ < 12)
        HLOG("vk", "render view: %ux%u fmt %u level %u layer %u (%ux%u)", im.w, im.h, im.nvnfmt, level, layer,
             std::max(1u, im.w >> level), std::max(1u, im.h >> level));
    return im.views[key] = v;
}

// vue d'échantillonnage d'un type donné (0 1D, 1 2D, 2 3D, 3 Cube, 4 1DArray, 5 2DArray, 6 CubeArray),
// selon la vue NVN enregistrée avec la texture dans le pool (nvnTexturePoolRegisterTexture) : permutation,
// plage de niveaux et de couches, mode profondeur / stencil. Elle était ignorée : la texture par défaut
// « noire » du jeu (blanche permutée en 0, 0, 0, 1) se lisait blanche, et le texte devenait des pavés.
VkImageView sample_view(Image& im, uint32_t type, const nvn::ViewInfo* nv = nullptr) {
    static const bool no_view = getenv("RECOMP_NO_TEX_VIEW") != nullptr;   // diagnostic : vues ignorées
    if (no_view) nv = nullptr;
    uint64_t vkey = type;
    if (nv && (nv->flags & (4 | 8 | 16 | 32))) {
        uint64_t h = 1469598103934665603ull;
        auto mix = [&](uint64_t x) { h = (h ^ x) * 1099511628211ull; };
        mix(nv->flags & (4 | 8 | 16 | 32));
        if (nv->flags & 4) mix(nv->base_level), mix(nv->num_levels);
        if (nv->flags & 8) mix(nv->min_layer), mix(nv->num_layers);
        if (nv->flags & 16) mix(nv->swizzle[0] | nv->swizzle[1] << 8 | nv->swizzle[2] << 16 | (uint32_t)nv->swizzle[3] << 24);
        if (nv->flags & 32) mix(nv->ds_mode);
        vkey |= h << 3;
    }
    auto it = im.views.find(vkey);
    if (it != im.views.end()) return it->second;
    static const VkImageViewType vt[] = {VK_IMAGE_VIEW_TYPE_1D, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_3D,
                                         VK_IMAGE_VIEW_TYPE_CUBE, VK_IMAGE_VIEW_TYPE_1D_ARRAY, VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                                         VK_IMAGE_VIEW_TYPE_CUBE_ARRAY};
    bool is3d = im.target == 2;
    if ((type == 2) != is3d) return im.views[vkey] = VK_NULL_HANDLE;
    if ((type == 3 || type == 6) && im.layers < 6) return im.views[vkey] = VK_NULL_HANDLE;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = im.img;
    vi.viewType = vt[type];
    vi.format = im.fmt;
    uint32_t base_level = 0, levels = im.levels, base_layer = 0;
    uint32_t layers = (type == 1 || type == 0) ? 1 : (type == 3 ? 6 : im.layers);
    if (nv && (nv->flags & 4) && nv->base_level < im.levels) {
        base_level = nv->base_level;
        levels = std::max(1u, std::min(nv->num_levels ? nv->num_levels : im.levels, im.levels - base_level));
    }
    if (nv && (nv->flags & 8) && nv->min_layer < im.layers && !is3d) {
        base_layer = nv->min_layer;
        const uint32_t avail = im.layers - base_layer;
        const uint32_t want = nv->num_layers ? nv->num_layers : avail;
        layers = (type == 1 || type == 0) ? 1 : (type == 3 ? std::min(6u, avail) : std::max(1u, std::min(want, avail)));
        if ((type == 3 && layers < 6) || (type == 6 && layers % 6)) return im.views[vkey] = VK_NULL_HANDLE;
    }
    VkImageAspectFlags aspect = is_depth(im.fmt) ? (VkImageAspectFlags)VK_IMAGE_ASPECT_DEPTH_BIT : im.aspect;
    if (im.fmt == VK_FORMAT_S8_UINT || (nv && (nv->flags & 32) && nv->ds_mode == 1 && has_stencil(im.fmt)))
        aspect = VK_IMAGE_ASPECT_STENCIL_BIT;   // NVN_TEXTURE_DEPTH_STENCIL_MODE_STENCIL
    vi.subresourceRange = {aspect, base_level, levels, base_layer, layers};
    if (!is_depth(im.fmt)) {   // permutation : 0 zéro, 1 un, 2 R, 3 G, 4 B, 5 A (celle de la vue prime)
        auto cs = [](uint8_t s) { return s <= 5 ? (VkComponentSwizzle)(s + 1) : VK_COMPONENT_SWIZZLE_IDENTITY; };
        const uint8_t* sw = nv && (nv->flags & 16) ? nv->swizzle : im.swz;
        vi.components = {cs(sw[0]), cs(sw[1]), cs(sw[2]), cs(sw[3])};
    }
    VkImageView v = VK_NULL_HANDLE;
    const auto t_creation_vue = std::chrono::steady_clock::now();
    vkCreateImageView(g.dev, &vi, nullptr, &v);
    g_fw.sampleview_creates++;
    g_fw.sampleview_create_ns += hz_ns(t_creation_vue);
    return im.views[vkey] = v;
}

// ================================================================ échantillonneurs
// Énumérations NVN (ordre GL, base 0), établies sur les 11 échantillonneurs du jeu (RECOMP_SAMP_LOG) :
// min 0 NEAREST, 1 LINEAR, 2 NEAREST_MIPMAP_NEAREST, 3 LINEAR_MIPMAP_NEAREST, 4 NEAREST_MIPMAP_LINEAR,
// 5 LINEAR_MIPMAP_LINEAR ; mag 0 NEAREST, 1 LINEAR. Le jeu n'emploie que (5,1) trilinéaire, (3,1) bilinéaire
// (LUT, post-traitement, ombres) et (2,0) au plus proche. L'ancienne table (base 1) inversait tout : les LUT
// 3D lues au plus proche donnaient les anneaux en paliers, les textures linéaires étaient pixelisées.
VkFilter filt(uint32_t f) { return (f == 1 || f == 3 || f == 5) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST; }
// NVN : 0 CLAMP, 1 REPEAT, 2 MIRROR_CLAMP, 3 MIRROR_CLAMP_TO_EDGE, 4 MIRROR_CLAMP_TO_BORDER, 5 CLAMP_TO_BORDER,
// 6 MIRRORED_REPEAT, 7 CLAMP_TO_EDGE (le jeu emploie 0, 1, 5 et surtout 7)
VkSamplerAddressMode wrap(uint32_t w) {
    switch (w) {
    case 0: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;   // CLAMP (GL ancien) : approché
    case 1: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 2: case 3: case 4: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    case 5: return getenv("RECOMP_NO_BORDER") ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case 6: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}
VkSampler get_sampler(const nvn::SamplerInfo& s) {
    uint64_t h = std::hash<std::string>()(std::string((const char*)&s, sizeof s));
    auto it = g.samplers.find(h);
    if (it != g.samplers.end()) return it->second;
    VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    static const bool old_filt = getenv("RECOMP_OLD_FILTERS") != nullptr;   // diagnostic : ancienne table inversée
    ci.magFilter = (s.mag == 1) != old_filt ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;   // NVN : 0 NEAREST, 1 LINEAR
    ci.minFilter = old_filt ? (filt(s.min) == VK_FILTER_LINEAR ? VK_FILTER_NEAREST : VK_FILTER_LINEAR) : filt(s.min);
    ci.mipmapMode = (s.min == 5 || s.min == 4) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.addressModeU = wrap(s.wrap[0]);
    ci.addressModeV = wrap(s.wrap[1]);
    ci.addressModeW = wrap(s.wrap[2]);
    ci.mipLodBias = s.lod_bias;
    ci.maxAnisotropy = std::max(1.0f, std::min(16.0f, s.max_aniso));
    ci.anisotropyEnable = s.max_aniso > 1.0f;
    ci.minLod = s.min_lod;
    ci.maxLod = s.max_lod;
    if (s.min <= 1 && !old_filt) ci.minLod = 0, ci.maxLod = 0.25f;   // filtre sans mipmap : niveau de base seul (GL)
    ci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    static const bool no_cmp = getenv("RECOMP_NO_COMPARE") != nullptr;   // diagnostic
    if (s.compare_mode && !no_cmp) {   // nvnSamplerBuilderSetCompare : lectures d'ombre (TEX.DC / sampler*Shadow)
        static const VkCompareOp ops[] = {VK_COMPARE_OP_NEVER, VK_COMPARE_OP_LESS, VK_COMPARE_OP_EQUAL,
                                          VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_GREATER, VK_COMPARE_OP_NOT_EQUAL,
                                          VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_ALWAYS};
        ci.compareEnable = VK_TRUE;
        ci.compareOp = (s.compare_func >= 1 && s.compare_func <= 8) ? ops[s.compare_func - 1] : VK_COMPARE_OP_LESS_OR_EQUAL;
    }
    static const bool slog = getenv("RECOMP_SAMP_LOG") != nullptr;   // paramètres NVN de chaque échantillonneur créé
    if (slog && g.samplers.size() < 300)
        HLOG("samp", "min %u mag %u wrap %u %u %u compare %u/%u reduction %u lod %g..%g bias %g aniso %g", s.min, s.mag,
             s.wrap[0], s.wrap[1], s.wrap[2], s.compare_mode, s.compare_func, s.reduction, s.min_lod, s.max_lod, s.lod_bias,
             s.max_aniso);
    VkSampler smp = VK_NULL_HANDLE;
    VkResult r = vkCreateSampler(g.dev, &ci, nullptr, &smp);
    if (r != VK_SUCCESS) {
        static int nf = 0;
        if (nf++ < 10) HLOG("vk", "sampler creation failed (%d) after %zu samplers", (int)r, g.samplers.size());
    }
    if (g.samplers.size() % 500 == 499) HLOG("vk", "%zu Vulkan samplers created", g.samplers.size() + 1);
    return g.samplers[h] = smp;
}

// Écrit dans le jeu de textures les descripteurs des poignées liées (texture et échantillonneur). bind_tex_id rend
// l'image de la texture (nullptr : aucune).
Image* bind_tex_id(uint32_t tid, uint64_t texpool, const std::vector<std::string>& types, uint64_t handle);
void bind_samp_id(uint32_t sid, uint64_t samppool);
void bind_handle(uint64_t handle, uint64_t texpool, uint64_t samppool, const std::vector<std::string>& types) {
    bind_tex_id(handle & 0xfffff, texpool, types, handle);
    bind_samp_id((handle >> 20) & 0xfff, samppool);
}
Image* bind_tex_id(uint32_t tid, uint64_t texpool, const std::vector<std::string>& types, uint64_t handle) {
    const auto t_bind = std::chrono::steady_clock::now();
    g_fw.bindtex_calls++;
    nvn::TexDesc td;
    bool have_t = false;
    const auto t_pool = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lk(nvn::g_desc_lk);
        nvn::g_texpool.with_key(texpool, [&](const nvn::TexPool& p) {   // sans copier le pool entier
            auto it = p.desc.find(tid);
            if (it != p.desc.end()) td = it->second, have_t = true;
        });
    }
    g_fw.bindtex_pool_ns += hz_ns(t_pool);
    if (g.dbg) HLOG("vkdbg", "  handle %llx: texture %u %s", (unsigned long long)handle, tid, have_t ? "" : "(missing from the pool)");
    if (tid >= TEX_MAX) {
        static int nw = 0;
        if (nw++ < 20)
            HLOG("vk", "texture id %u ≥ %u (handle %llx, %s from the pool)", tid, TEX_MAX, (unsigned long long)handle,
                 have_t ? "present" : "missing");
    }
    if (have_t && tid < TEX_MAX) {
        const auto t_get = std::chrono::steady_clock::now();
        Image* im = get_image(td.tex);
        g_fw.bindtex_get_ns += hz_ns(t_get);
        dbg_tex("tex", (int)tid, td.tex);
        if (g.dbg) {
            HLOG("vkdbg", "    view flags %u format %u target %u levels %u+%u layers %u+%u swizzle %u %u %u %u; image levels %u "
                          "layers %u target %u swizzle %u %u %u %u%s",
                 td.view.flags, td.view.format, td.view.target, td.view.base_level, td.view.num_levels, td.view.min_layer,
                 td.view.num_layers, td.view.swizzle[0], td.view.swizzle[1], td.view.swizzle[2], td.view.swizzle[3],
                 im ? im->levels : 0, im ? im->layers : 0, im ? im->target : 0, im ? im->swz[0] : 0, im ? im->swz[1] : 0,
                 im ? im->swz[2] : 0, im ? im->swz[3] : 0, im && im->rel_id ? ", source released" : "");
            if (g.dbg_dump) dbg_tex_dump(tid, td.tex, im);
        }
        if (im) {
            const auto t_flush = std::chrono::steady_clock::now();
            flush_recheck(*im);   // données réécrites par le jeu depuis l'envoi : renvoyées
            g_fw.bindtex_flush_ns += hz_ns(t_flush);
            const auto t_init = std::chrono::steady_clock::now();
            image_to_general(*im);
            g_fw.bindtex_init_ns += hz_ns(t_init);
            static const char* names[] = {"1d", "2d", "3d", "cube", "1darray", "2darray", "cubearray"};
            for (auto& ty : types)
                for (uint32_t k = 0; k < 7; k++)
                    if (ty == names[k]) {
                        static const bool no3d = getenv("RECOMP_NO_3D_TEX") != nullptr;   // diagnostic
                        if (no3d && k == 2) continue;
                        const auto t_vue = std::chrono::steady_clock::now();
                        VkImageView v = sample_view(*im, k, &td.view);
                        g_fw.sampleview_calls++;
                        g_fw.bindtex_view_ns += hz_ns(t_vue);
                        if (!v) continue;
                        uint64_t key = (uint64_t)v;
                        auto& w = g.tex_written[tid * 8 + k];
                        if (w == key) continue;
                        {   // RECOMP_TEX_SLOT_WATCH=id : réécritures d'un emplacement du jeu de textures
                            static const long ws_id = getenv("RECOMP_TEX_SLOT_WATCH") ? atol(getenv("RECOMP_TEX_SLOT_WATCH")) : -1;
                            static int nws = 0;
                            if ((long)tid == ws_id && nws++ < 40)
                                HLOG("watch", "slot %u type %s: image %ux%u×%u fmt %u target %u levels %u (object %llx, pool %llx, image %s, view %llx → %llx); NVN view flags %u swizzle %u %u %u %u, texture swizzle %u %u %u %u",
                                     tid, names[k], im->w, im->h, im->layers, im->nvnfmt, im->target, im->levels,
                                     (unsigned long long)td.tex, (unsigned long long)texpool, im->initialized ? "initialized" : "new",
                                     (unsigned long long)w, (unsigned long long)key, td.view.flags, td.view.swizzle[0],
                                     td.view.swizzle[1], td.view.swizzle[2], td.view.swizzle[3], im->swz[0], im->swz[1], im->swz[2],
                                     im->swz[3]);
                        }
                        w = key;
                        const auto t_ecr = std::chrono::steady_clock::now();
                        tw_site_type++;
        tex_write(k, tid, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, {VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_GENERAL});
                        if (k == 1) {   // miroir profondeur : le tableau T2DSH (liaison 9) voit les mêmes images 2D
                            tw_site_mirror++;
                            tex_write(9, tid, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, {VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_GENERAL});
                        }
                        g_fw.bindtex_write_ns += hz_ns(t_ecr);
                    }
        }
        g_fw.bindtex_ns += hz_ns(t_bind);
        return im;
    }
    g_fw.bindtex_ns += hz_ns(t_bind);
    return nullptr;
}
// Définie plus bas, avec le cache des liaisons : une traduction publiée dans smt fait tomber l'entrée de
// l'échantillonneur et invalide le saut d'étage — sans cela, une réécriture depuis un calcul (bind direct,
// pool différent) laissait les dessins graphiques lire la traduction dépassée toute l'image (revue gate-3 r4).
void lie_samp_invalide(uint32_t sid);
void bind_samp_id(uint32_t sid, uint64_t samppool) {
    nvn::SamplerInfo si;
    bool have_s = false;
    {
        std::lock_guard<std::mutex> lk(nvn::g_desc_lk);
        nvn::g_samppool.with_key(samppool, [&](const nvn::SampPool& p) {
            auto it = p.desc.find(sid);
            if (it != p.desc.end()) si = it->second, have_s = true;
        });
    }
    if (g.dbg)
        HLOG("vkdbg", "    sampler %u%s: min %u mag %u wrap %u %u %u lod %g..%g bias %g aniso %g", sid,
             have_s ? "" : " (missing from the pool)", si.min, si.mag, si.wrap[0], si.wrap[1], si.wrap[2], si.min_lod,
             si.max_lod, si.lod_bias, si.max_aniso);
    if (sid < SAMP_MAX) {
        {   // RECOMP_SAMP_WATCH=id : paramètres NVN d'un échantillonneur
            static const long sw = getenv("RECOMP_SAMP_WATCH") ? atol(getenv("RECOMP_SAMP_WATCH")) : -1;
            static int nsw = 0;
            if ((long)sid == sw && have_s && nsw++ < 4)
                HLOG("watch", "sampler %u: min %u mag %u wrap %u %u %u compare %u/%u reduction %u lod %g..%g bias %g aniso %g border %g %g %g %g",
                     sid, si.min, si.mag, si.wrap[0], si.wrap[1], si.wrap[2], si.compare_mode, si.compare_func, si.reduction,
                     si.min_lod, si.max_lod, si.lod_bias, si.max_aniso, si.border[0], si.border[1], si.border[2], si.border[3]);
        }
        VkSampler smp = get_sampler(have_s ? si : nvn::SamplerInfo{});
        if (!smp) smp = get_sampler(nvn::SamplerInfo{});
        if (!smp) return;   // No valid sampler; never write a null sampler into the set.
        auto& w = g.samp_written[sid];
        if (w != (uint64_t)smp) {
            const bool deja_lie = w != 0;
            {
                static const long sw = getenv("RECOMP_SAMP_WATCH") ? atol(getenv("RECOMP_SAMP_WATCH")) : -1;
                static int nrw = 0;
                if ((long)sid == sw && nrw++ < 40)
                    HLOG("watch", "sampler slot %u rewritten (frame %llu, pool %llx, %s, compare %u, wrap %u): %llx → %llx",
                         sid, (unsigned long long)g.cur_frame + 1, (unsigned long long)samppool, have_s ? "present" : "MISSING → default",
                         si.compare_mode, si.wrap[0], (unsigned long long)w, (unsigned long long)(uint64_t)smp);
            }
            w = (uint64_t)smp;
            // emplacement compact de l'objet, attribué une fois pour toutes (dédupliqué par paramètres
            // via get_sampler : les identifiants de mêmes paramètres partagent l'emplacement)
            auto emplace = [&]() -> uint32_t {
                auto it = g.smp_slot.find((uint64_t)smp);
                if (it != g.smp_slot.end()) return it->second;
                if (g.smp_next >= SAMP_COMPACT) {
                    static bool plein = false;
                    if (!plein) {
                        plein = true;
                        HLOG("vk", "compact sampler table full (%u): further samplers fall back to the default", SAMP_COMPACT);
                    }
                    return 0;
                }
                const uint32_t slot = g.smp_next++;
                g.smp_slot[(uint64_t)smp] = slot;
                tw_site_sampler++;
    tex_write(8, slot, VK_DESCRIPTOR_TYPE_SAMPLER, {smp, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED});
                return slot;
            };
            const uint32_t slot = emplace();
            if (g.smt_logi[sid] != slot) {
                // Publication ordonnancée dans le flux de commandes. Les dessins lisent smt à leur exécution,
                // pas à leur enregistrement : une écriture hôte directe (première version) changerait la traduction
                // des dessins déjà enregistrés — et soumettre+vider pour la publier coupait l'enregistrement en
                // cours au milieu d'un dessin, qui reprenait dans un tampon de commandes terminé (plantage à la
                // génération de mipmaps, ≈ 94 s d'amorçage instrumenté). La version différée à la fin de l'image,
                // elle, laissait les dessins de la même image — mipmaps cuites incluses, tracées dans la même
                // image que leur texture source — utiliser la traduction périmée, et sa comparaison dans la
                // mémoire visible du GPU se désynchronisait dès un aller-retour dans la même image. La mise à
                // jour est donc enregistrée ici, en ordre avec les dessins : ceux qui précèdent lisent l'ancienne
                // traduction (leurs emplacements compacts, jamais réutilisés, sont toujours valides), ceux qui
                // suivent lisent la nouvelle. vkCmdUpdateBuffer copie la donnée à l'enregistrement ; il ne peut
                // pas paraître dans une passe de rendu, d'où end_render — la passe est rouverte automatiquement
                // plus bas avec LOAD, son contenu préservé. Deux barrières encadrent l'écriture : les lectures
                // des dessins antérieurs doivent finir avant elle, et elle doit être visible des dessins
                // postérieurs. Première publication et réécriture sont le même cas — l'emplacement 0 du
                // préremplissage n'a rien de spécial : une traduction déjà correcte ne déclenche simplement
                // rien (la mémoire GPU est nulle à l'initialisation, comme smt_logi).
                if (deja_lie) {
                    static int nvid = 0;
                    if (nvid++ < 8)
                        HLOG("vk", "sampler slot %u rewritten: in-stream publication ordered with the draws (frame %llu)",
                             sid, (unsigned long long)g.cur_frame + 1);
                }
                end_render(8);
                VkBufferMemoryBarrier2 mb1{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
                mb1.srcQueueFamilyIndex = mb1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                mb1.buffer = g.smtbuf;
                mb1.offset = sid * 4ull;
                mb1.size = sizeof(slot);
                mb1.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                // WAR : l'ordre d'exécution suffit ; WAW : rend disponible la dernière écriture.
                mb1.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                mb1.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
                mb1.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                VkDependencyInfo di1{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                di1.bufferMemoryBarrierCount = 1;
                di1.pBufferMemoryBarriers = &mb1;
                vkCmdPipelineBarrier2(g.cb, &di1);
                vkCmdUpdateBuffer(g.cb, g.smtbuf, mb1.offset, sizeof(slot), &slot);
                VkBufferMemoryBarrier2 mb2 = mb1;
                mb2.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
                mb2.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                mb2.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                mb2.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
                VkDependencyInfo di2{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                di2.bufferMemoryBarrierCount = 1;
                di2.pBufferMemoryBarriers = &mb2;
                vkCmdPipelineBarrier2(g.cb, &di2);
                g.smt_logi[sid] = slot;
                lie_samp_invalide(sid);
            }
        }
    }
}

// Cache des liaisons (2026-11-12). Chaque dessin relie toutes les poignées de son état (jusqu'à 64 par étage) : deux
// verrous, quatre recherches et la copie des descripteurs du jeu par poignée, ≈ 2,8 µs par dessin. Dans les scènes à
// 2 000 dessins par image, c'était 5,9 ms par image, la plus grosse part du fil du GPU (12,5 ms : ≈ 75 img/s au lieu
// de 120, partie d'essai en 1440p). Une liaison complète est maintenant retenue, par descripteur (texture × type) et
// par échantillonneur, avec le pool, sa génération (enregistrements du jeu) et l'image affichée en cours ; tant que
// rien de cela ne change, la même poignée ne refait rien. Une entrée tombe quand son descripteur est réécrit
// (tex_write), quand des images sont détruites (drop_images : g_lie_raz), et quand son image doit être renvoyée
// (initialized). La première liaison de chaque image affichée reste complète : contrôle des sources (flush_recheck)
// et dernière utilisation (last_use) comme avant. RECOMP_NO_BIND_CACHE=1 : sans cache. Rien n'est retenu pendant
// l'image détaillée de RECOMP_VK_DEBUG.
struct LieTex { uint64_t pool = 0, gen = 0, tampon = 0; Image* im = nullptr; };
struct LieSamp { uint64_t pool = 0, gen = 0, tampon = 0; };
std::vector<LieTex> g_lie_tex;     // tid * 8 + type
std::vector<LieSamp> g_lie_samp;   // sid
uint64_t g_lie_raz = 0;            // destructions d'images (drop_images) : toutes les entrées tombent
// Événements qui font tomber une entrée sans changer les tampons : descripteur réécrit (lie_tombe), image à renvoyer
// (initialized = false). Sert au saut d'un étage entier dans draw (LieEtage).
uint64_t g_lie_evt = 0;
std::atomic<uint64_t> g_lie_etages{0};   // RECOMP_PERF : étages sautés en entier
std::atomic<uint64_t> g_lie_evites{0}, g_lie_faits{0};   // RECOMP_PERF : liaisons évitées, liaisons complètes
// tampon de validité : image affichée en cours et nombre de destructions d'images
uint64_t lie_tampon() { return ((g.cur_frame + 1) << 16) ^ (g_lie_raz & 0xffff); }
void lie_raz() { g_lie_raz++; }
// un descripteur du jeu de textures est réécrit (tex_write) : son entrée tombe. Les échantillonneurs
// n'ont plus d'entrée à faire tomber ici : l'élément écrit est un emplacement compact attribué une
// fois pour toutes (jamais réécrit), pas un identifiant du jeu — la traduction change dans smt.
void lie_tombe(uint32_t binding, uint32_t element) {
    g_lie_evt++;
    if (binding < 8 && element < TEX_MAX && !g_lie_tex.empty()) g_lie_tex[element * 8 + binding].tampon = 0;
}

// la traduction d'un échantillonneur change dans smt (bind_samp_id, publication en flux) : son entrée tombe et
// les étages ne sont plus sautés — le descripteur compact, lui, ne change pas (lie_tombe ne suffit plus).
void lie_samp_invalide(uint32_t sid) {
    g_lie_evt++;
    if (!g_lie_samp.empty()) g_lie_samp[sid].tampon = 0;
}

// Générations des pools de l'état, lues une fois par dessin ou calcul
struct LieGens { uint64_t texpool = 0, texgen = 0, samppool = 0, sampgen = 0, tampon = 0; bool actif = false; };
LieGens lie_gens(uint64_t texpool, uint64_t samppool) {
    static const bool sans = getenv("RECOMP_NO_BIND_CACHE") != nullptr;
    LieGens l;
    l.texpool = texpool, l.samppool = samppool;
    if (sans || g.dbg) return l;
    {
        std::lock_guard<std::mutex> lk(nvn::g_desc_lk);
        nvn::g_texpool.with_key(texpool, [&](const nvn::TexPool& p) { l.texgen = p.gen; });
        nvn::g_samppool.with_key(samppool, [&](const nvn::SampPool& p) { l.sampgen = p.gen; });
    }
    if (g_lie_tex.empty()) g_lie_tex.resize((size_t)TEX_MAX * 8), g_lie_samp.resize(SAMP_MAX);
    l.tampon = lie_tampon();
    l.actif = true;
    return l;
}

// Types d'échantillonnage d'un shader (bits de 0 à 6 dans l'ordre de bind_tex_id), calculés une fois
uint32_t tex_mask(ShaderMod& sm) {
    if (sm.tex_mask >= 0) return (uint32_t)sm.tex_mask;
    static const char* names[] = {"1d", "2d", "3d", "cube", "1darray", "2darray", "cubearray"};
    uint32_t m = 0;
    for (auto& ty : sm.tex)
        for (uint32_t k = 0; k < 7; k++)
            if (ty == names[k]) m |= 1u << k;
    sm.tex_mask = (int)m;
    return m;
}

Image* bind_tex_c(uint32_t tid, const LieGens& l, const ShaderMod& sm, uint32_t mask, uint64_t handle) {
    if (l.actif && tid < TEX_MAX && mask && l.tampon == lie_tampon()) {
        bool ok = true;
        Image* hit = nullptr;
        for (uint32_t k = 0; k < 7 && ok; k++)
            if (mask >> k & 1) {
                const LieTex& e = g_lie_tex[tid * 8 + k];
                ok = e.tampon == l.tampon && e.pool == l.texpool && e.gen == l.texgen && (!e.im || e.im->initialized);
                if (ok && e.im) hit = e.im;
            }
        if (ok) {
            g_lie_evites++;
            return hit;
        }
    }
    g_lie_faits++;
    Image* im = bind_tex_id(tid, l.texpool, sm.tex, handle);
    // retenue avec le tampon d'après la liaison : une image détruite pendant celle-ci (drop_images) l'a changé
    if (l.actif && tid < TEX_MAX && l.tampon == lie_tampon())
        for (uint32_t k = 0; k < 7; k++)
            if (mask >> k & 1) g_lie_tex[tid * 8 + k] = {l.texpool, l.texgen, l.tampon, im};
    return im;
}

void bind_samp_c(uint32_t sid, const LieGens& l) {
    if (l.actif && sid < SAMP_MAX && l.tampon == lie_tampon()) {
        const LieSamp& e = g_lie_samp[sid];
        if (e.tampon == l.tampon && e.pool == l.samppool && e.gen == l.sampgen) {
            g_lie_evites++;
            return;
        }
    }
    g_lie_faits++;
    bind_samp_id(sid, l.samppool);
    if (l.actif && sid < SAMP_MAX && l.tampon == lie_tampon()) g_lie_samp[sid] = {l.samppool, l.sampgen, l.tampon};
}

// ================================================================ shaders
std::string exe_dir() {   // dossier des données (cache, pipelines, config), avec la barre finale
    // RECOMP_DATA_DIR : dossier inscriptible hors du paquet .app (le paquet signé reste intact).
    if (const char* e = getenv("RECOMP_DATA_DIR"); e && *e) {
        std::string d = e;
        if (d.back() != '/' && d.back() != '\\') d += PSEP;
        return d;
    }
    char exe[MAX_PATH];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string d = exe;
    return d.substr(0, d.find_last_of("\\/") + 1);
}
std::string cache_dir() { return exe_dir() + "shader_cache" PSEP; }

// modèle d'exécution du premier OpEntryPoint (0 sommets, 4 fragments, 5 calcul), -1 si illisible
int spirv_model(const std::vector<char>& code) {
    const uint32_t* w = (const uint32_t*)code.data();
    const size_t n = code.size() / 4;
    if (n < 5 || w[0] != 0x07230203) return -1;
    for (size_t i = 5; i < n;) {
        const uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len) break;
        if (op == 15 && i + 1 < n) return (int)w[i + 1];
        i += len;
    }
    return -1;
}

}  // namespace
bool shader_exclu(const std::string& hash);   // shaders_exclus.txt (plus bas, avec warm_up, hors de l'espace anonyme)
// Retire d'un module SPIR-V ce qui tient à SPV_KHR_quad_control : la capacité QuadControlKHR (5087), la déclaration de
// l'extension et les modes d'exécution QuadDerivativesKHR (5088) et RequireFullQuadsKHR (5089). Le module restant est
// celui que glslang aurait produit sans ces marques : pour les cartes où l'extension n'est pas activée.
void spirv_sans_quad_control(std::vector<char>& code) {
    if (code.size() < 20 || code.size() % 4) return;
    const uint32_t* w = (const uint32_t*)code.data();
    const size_t n = code.size() / 4;
    std::vector<uint32_t> out(w, w + 5);
    bool change = false;
    for (size_t i = 5; i < n;) {
        const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (!wc || i + wc > n) return;   // module mal formé : laissé tel quel
        bool retire = false;
        if (op == 17 && wc == 2 && w[i + 1] == 5087) retire = true;   // OpCapability QuadControlKHR
        else if (op == 10 && wc >= 2 && !strncmp((const char*)&w[i + 1], "SPV_KHR_quad_control", (wc - 1) * 4)) retire = true;
        else if (op == 16 && wc >= 3 && (w[i + 2] == 5088 || w[i + 2] == 5089)) retire = true;   // OpExecutionMode
        if (retire) change = true;
        else out.insert(out.end(), w + i, w + i + wc);
        i += wc;
    }
    if (!change) return;
    code.resize(out.size() * 4);
    memcpy(code.data(), out.data(), code.size());
}
// ESSAI, désactivé par défaut (RECOMP_NAN_MINMAX=1 l'active) : min, max et clamp qui éliminent les NaN, comme sur la
// console (2026-11-13). Mesuré le jour même : RECOMP_NAN_SCAN=30 ne trouve aucun pixel NaN ni infini sur une mission
// entière sans cette réécriture (1 000 relectures de ≈ 15 images), et l'artéfact noir candidat (débris d'un arbre
// détruit) a été capturé avec elle. Rien ne montre donc qu'elle corrige quelque chose : gardée pour un essai futur.
// glslang traduit min(), max() et clamp()
// du GLSL en FMin, FMax et FClamp de GLSL.std.450, dont le résultat est indéfini quand un opérande est un NaN. Les
// instructions du GPU de la console rendent alors l'autre opérande (IEEE 754-2008, minNum / maxNum), et les shaders du
// jeu s'en servent pour nettoyer leurs couleurs avant de les écrire (max(0, x) puis min(x, 65 000) à la fin de chaque
// matériau). Un NaN qui passe s'affiche en noir et reste dans l'historique de l'anticrénelage temporel jusqu'au
// changement de plan : c'est l'hypothèse retenue pour les artéfacts noirs des explosions vus par l'utilisateur. NMin,
// NMax et NClamp ont la sémantique voulue : seul le numéro de l'instruction étendue change, au chargement du module
// (le cache de shaders n'est pas à refaire). Rend le nombre d'instructions changées.
size_t spirv_minmax_nan(std::vector<char>& code) {
    if (code.size() < 20 || code.size() % 4) return 0;
    uint32_t* w = (uint32_t*)code.data();
    const size_t n = code.size() / 4;
    uint32_t jeu = 0;   // identifiant de l'import « GLSL.std.450 »
    size_t changes = 0;
    for (size_t i = 5; i < n;) {
        const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (!wc || i + wc > n) return changes;   // module mal formé : arrêt
        if (op == 11 && wc >= 3 && !strncmp((const char*)&w[i + 2], "GLSL.std.450", (wc - 2) * 4)) jeu = w[i + 1];
        else if (op == 12 && wc >= 5 && jeu && w[i + 3] == jeu) {   // OpExtInst type, résultat, jeu, instruction, …
            uint32_t& ins = w[i + 4];
            if (ins == 37) ins = 79, changes++;        // FMin → NMin
            else if (ins == 40) ins = 80, changes++;   // FMax → NMax
            else if (ins == 43) ins = 81, changes++;   // FClamp → NClamp
        }
        i += wc;
    }
    return changes;
}
namespace {
// FP16 (essai, RECOMP_FP16=1) : décore RelaxedPrecision les variables flottantes des shaders de fragments et de calcul,
// que MoltenVK traduit en `half` (débit ~double sur Apple). Opt-in : la précision réduite peut changer le rendu.
void spirv_fp16(std::vector<char>& code) {
    if (code.size() < 20 || code.size() % 4) return;
    const uint32_t* w = (const uint32_t*)code.data();
    const size_t n = code.size() / 4;
    const int model = spirv_model(code);
    if (model != 4 && model != 5) return;   // fragments et calcul seulement
    std::set<uint32_t> flottants;
    std::map<uint32_t, uint32_t> pointe, compose;
    std::set<uint32_t> deja;
    for (size_t i = 5; i < n;) {
        const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (!wc || i + wc > n) return;
        if (op == 22) flottants.insert(w[i + 1]);
        else if ((op == 23 || op == 24) && wc >= 3) compose[w[i + 1]] = w[i + 2];
        else if (op == 32 && wc >= 4) pointe[w[i + 1]] = w[i + 3];
        else if (op == 71 && wc >= 3 && w[i + 2] == 0) deja.insert(w[i + 1]);
        i += wc;
    }
    auto est_flottant = [&](uint32_t t) {
        if (flottants.count(t)) return true;
        auto c = compose.find(t);
        if (c != compose.end()) return flottants.count(c->second) > 0;
        auto p = pointe.find(t);
        if (p != pointe.end()) {
            const uint32_t b = p->second;
            if (flottants.count(b)) return true;
            auto cb = compose.find(b);
            return cb != compose.end() && flottants.count(cb->second) > 0;
        }
        return false;
    };
    std::vector<uint32_t> vars;
    for (size_t i = 5; i < n;) {
        const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (!wc || i + wc > n) return;
        if (op == 59 && wc >= 4 && est_flottant(w[i + 1]) && !deja.count(w[i + 3])) vars.push_back(w[i + 3]);
        i += wc;
    }
    if (vars.empty()) return;
    std::vector<uint32_t> out(w, w + 5);
    bool insere = false;
    for (size_t i = 5; i < n;) {
        const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (!wc || i + wc > n) return;
        if (!insere && op >= 19 && op <= 39) {   // première instruction de type : les décorations vont avant
            for (uint32_t id : vars) { out.push_back((3u << 16) | 71); out.push_back(id); out.push_back(0); }
            insere = true;
        }
        out.insert(out.end(), w + i, w + i + wc);
        i += wc;
    }
    if (insere) code.assign((const char*)out.data(), (const char*)out.data() + out.size() * 4);
}

// RECOMP_SHADOW_SCALE : la moitié des lecteurs d'ombre calcule leur filtre PCF avec les dimensions de
// l'atlas gravées en constantes SPIR-V (8192×4096, puis 1/8192 et 1/4096), pas avec cb1_6[84:87]. Ces
// constantes sont des OpConstant float32 ; elles ne sont retouchées que si le module contient une lecture
// Dref (sampler*Shadow), ce qui évite de réécrire une valeur numérique identique dans un shader ordinaire.
size_t spirv_shadow_scale_constants(std::vector<char>& code, float sc) {
    if (sc >= 1.0f || code.size() < 20 || code.size() % 4) return 0;
    uint32_t* w = (uint32_t*)code.data();
    const size_t n = code.size() / 4;
    if (w[0] != 0x07230203) return 0;
    std::set<uint32_t> f32;
    bool dref = false;
    for (size_t i = 5; i < n;) {
        const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (!wc || i + wc > n) return 0;
        if (op == 22 && wc >= 3 && w[i + 2] == 32) f32.insert(w[i + 1]);   // OpTypeFloat 32
        if (op == 89 || op == 90 || op == 93 || op == 94 || op == 97) dref = true;   // Dref impl/expl, ProjDref impl/expl, DrefGather (95=fetch et 96=gather ordinaires exclus)
        i += wc;
    }
    if (!dref) return 0;
    size_t changes = 0;
    for (size_t i = 5; i < n;) {
        const uint32_t op = w[i] & 0xffff, wc = w[i] >> 16;
        if (!wc || i + wc > n) return changes;
        if (op == 43 && wc == 4 && f32.count(w[i + 1])) {   // OpConstant float32 scalaire
            uint32_t& bits = w[i + 3];
            float v = 0.0f;
            bool touche = true;
            switch (bits) {
            case 0x46000000u: v = 8192.0f * sc; break;    // largeur de l'atlas
            case 0x45800000u: v = 4096.0f * sc; break;    // hauteur de l'atlas
            case 0x39000000u: v = (1.0f / 8192.0f) / sc; break;
            case 0x39800000u: v = (1.0f / 4096.0f) / sc; break;
            default: touche = false; break;
            }
            if (touche) {
                memcpy(&bits, &v, 4);
                changes++;
            }
        }
        i += wc;
    }
    return changes;
}

// Empreinte statique des textures lues par un shader de sommets (fusion précise des passes, active par
// défaut ; RECOMP_PASS_MERGE_PRECISE=0 la refuse). La preuve n'est acceptée que si le scanner SPIR-V et
// la ligne texh du compilateur disent exactement la même chose ; tout écart, dynamisme ou déplacement
// hors de la table de liaison rend le shader wide-open.
void scan_precise_texture_footprint(ShaderMod& sm, const std::vector<char>& code) {
    static const bool enabled = pass_merge_precise_enabled();
    if (!enabled || spirv_model(code) != 0) return;   // le danger tranché ici ne concerne que le VS
    // Largeurs de la table de liaison épinglées (revue agy §2.8) : les masques ont exactement le nombre
    // de bits des logements copiés en banque 2 (CacheBlocB2) ; toute divergence doit casser le build.
    static_assert(sizeof(uint32_t) * 8 == 32, "tmask suppose 32 logements combines");
    static_assert(sizeof(uint64_t) * 8 == 64, "smask suppose 64 logements separes");
    // Invariant dont dépend la preuve UMin(x, cbszm) = x (spirv_texture_scan.h) : la taille poussée de la
    // banque 2 est une constante de compilation et la fin de la table de textures (mot le plus haut
    // acceptable par la validation ci-dessous) reste strictement sous cette taille.
    static_assert((0x168 + 64 * 8) / 4 < 0x680 / 4, "table septex hors de la banque 2 poussee");
    static_assert((0x568 + 32 * 8) / 4 <= 0x680 / 4, "table sepsamp hors de la banque 2 poussee");
    // Interaction interdite (revue agy §2.6) : sous RECOMP_OPTIMAL_LAYOUTS les cibles passent en
    // disposition optimale pendant la passe alors que la relecture attend GENERAL — la fusion précise
    // élargirait cette fenêtre. Refus franc : aucun shader n'est jamais précis, repli conservateur partout.
    if (optimal_layouts()) {
        static bool dit = false;
        if (!dit) {
            dit = true;
            HLOG("texscan", "RECOMP_PASS_MERGE_PRECISE refused: optimal_layouts is on — target layouts are not GENERAL "
                            "in-pass, the precise merge proof does not apply (conservative split everywhere)");
        }
        return;
    }
    sm.texscan_scanned = true;
    const auto r = hos::vkr::spvtex::scan_texture_handles(code.data(), code.size());
    sm.texscan_accesses = r.accesses;
    sm.texscan_unknown = r.unknown;

    std::set<std::pair<uint32_t, uint32_t>> meta;
    for (const auto& e : sm.texh) meta.insert({(uint32_t)e.first, e.second});
    const bool missing_accesses = !sm.tex.empty() && r.accesses == 0;
    const bool exact = !r.malformed && r.unknown == 0 && r.refs == meta && !missing_accesses;
    sm.texscan_meta_match = exact;

    bool mapped = true;
    for (const auto& bw : r.refs) {
        const uint32_t bank = bw.first, off = bw.second;
        bool ok = false;
        if (bank == 2) {
            if (off >= 0x20 && off < 0x120 && (off - 0x20) % 8 == 0) {
                const uint32_t slot = (off - 0x20) / 8;
                if (slot < 32) {
                    sm.texscan_tmask |= 1u << slot;
                    ok = true;
                }
            } else if (off >= 0x168 && off < 0x168 + 64 * 8 && (off - 0x168) % 8 == 0) {
                const uint32_t slot = (off - 0x168) / 8;
                sm.texscan_smask |= 1ull << slot;
                ok = true;
            }
        }
        if (!ok) mapped = false;
    }
    sm.texscan_precise = exact && mapped;
    // Crochets de falsification hors production (revue agy §3 : l'ancien TAMPER_REAL écrasait slot_read
    // APRÈS la consultation du masque — il ne prouvait que le if final). Ici la faute est injectée AVANT
    // la consultation : TAMPER_MASK inverse les bits des masques prouvés (la lookup, les positions de
    // bits et le routage sep/combiné décident alors réellement du repli), TAMPER_WIDEOPEN force le
    // repli conservateur de chaque shader (la voie wide-open est exercée de bout en bout).
    static const bool tamper_mask = getenv("RECOMP_PASS_MERGE_PRECISE_TAMPER_MASK") != nullptr;
    static const bool tamper_wideopen = getenv("RECOMP_PASS_MERGE_PRECISE_TAMPER_WIDEOPEN") != nullptr;
    if (tamper_mask && sm.texscan_precise) {
        sm.texscan_tmask = ~sm.texscan_tmask;
        sm.texscan_smask = ~sm.texscan_smask;
    }
    if (tamper_wideopen)
        sm.texscan_precise = false;
    sm.texscan_reason = tamper_wideopen ? "tamper-wideopen"
                      : r.malformed ? (r.reason ? r.reason : "malformed-spirv")
                      : r.unknown ? (r.reason ? r.reason : "unknown-texture-handle")
                      : missing_accesses ? "texture-accesses-missing"
                      : !exact ? "texh-mismatch"
                      : !mapped ? "handle-outside-texture-table"
                      : nullptr;
    if (!sm.texscan_precise) {
        HLOG("texscan", "prog %s wide-open acc %u unk %u refs %zu meta %zu tmask %x smask %llx why %s",
             sm.hash.c_str(), sm.texscan_accesses, sm.texscan_unknown, r.refs.size(), meta.size(),
             sm.texscan_tmask, (unsigned long long)sm.texscan_smask, sm.texscan_reason ? sm.texscan_reason : "?");
    }
}

ShaderMod* get_shader(const std::string& hash) {
    auto it = g.shaders.find(hash);
    if (it != g.shaders.end()) return it->second.ok ? &it->second : nullptr;
    ShaderMod& sm = g.shaders[hash];
    sm.hash = hash;
    if (shader_exclu(hash)) {   // fait planter le compilateur de ce pilote (shaders_exclus.txt) : dessins ignorés
        HLOG("vk", "shader %s excluded for this driver: its draws are skipped", hash.c_str());
        return nullptr;
    }
    std::string base = cache_dir() + hash;
    std::ifstream f(base + ".spv", std::ios::binary);
    std::ifstream mf(base + ".meta");
    if (!f || !mf) {
        if (g.missing.insert(hash).second && g.missing.size() <= 50)
            HLOG("vk", "shader %s missing from the cache (run shaders/shaderc.py)", hash.c_str());
        return nullptr;
    }
    std::vector<char> code((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
#ifdef __APPLE__
    const auto contract = check_spirv_contract(code.data(), code.size(), DARWIN_INT64_ATOMICS);
    if (contract != SpirvContract::Compatible) {
        HLOG("vk", "cached shader %s rejected: %s", hash.c_str(),
             contract == SpirvContract::NeedsInt64Atomics ? "SPIR-V Int64Atomics is not enabled"
             : contract == SpirvContract::MissingBankGuard ?
               "constant banks without pushed sizes (rebuild the shader cache with shaders/shaderc.py)"
             : contract == SpirvContract::StaleSamplerAbi ?
               "SMP indexes without the smt translation table (rebuild the shader cache)"
             : contract == SpirvContract::StaleDepthImageAbi ?
               "depth=1 image type without the T2DSH mirror (rebuild the shader cache)"
             : "malformed SPIR-V word stream");
        return nullptr;
    }
#endif
    std::string line;
    while (std::getline(mf, line)) {
        std::istringstream ss(line);
        std::string key;
        ss >> key;
        if (key == "banks") for (int v; ss >> v;) sm.banks.push_back(v);
        else if (key == "vin") for (int v; ss >> v;) sm.vin.push_back(v);
        else if (key == "fout") for (int v; ss >> v;) sm.fout.push_back(v);
        else if (key == "tex") for (std::string v; ss >> v;) sm.tex.push_back(v);
        else if (key == "local") ss >> sm.local[0] >> sm.local[1] >> sm.local[2];
        else if (key == "glob") sm.glob = true;
        else if (key == "c0") {
            ss >> sm.c0[0] >> sm.c0[1] >> sm.c0[2];
            for (int k = 3; k < 7; k++)
                if (!(ss >> sm.c0[k])) sm.c0[k] = 0;
        }
        else if (key == "texh")
            for (std::string v; ss >> v;) {   // banque:déplacement
                size_t a = v.find(':');
                if (a != std::string::npos)
                    sm.texh.push_back({atoi(v.substr(0, a).c_str()), (uint32_t)strtoul(v.substr(a + 1).c_str(), nullptr, 0)});
            }
        else if (key == "img")
            for (std::string v; ss >> v;) {   // banque:déplacement:dim
                size_t a = v.find(':'), b = v.find(':', a + 1);
                if (a == std::string::npos || b == std::string::npos) continue;
                sm.img.push_back({atoi(v.substr(0, a).c_str()), (uint32_t)strtoul(v.substr(a + 1, b - a - 1).c_str(), nullptr, 0),
                                  v.substr(b + 1)});
            }
    }
    scan_precise_texture_footprint(sm, code);
    if (!g.quad_control) spirv_sans_quad_control(code);
    {
        static const bool sans_nan = getenv("RECOMP_NAN_MINMAX") != nullptr;   // essai, désactivé par défaut
        static bool dit = false;
        if (sans_nan && !dit) {
            dit = true;
            HLOG("vk", "shaders: min, max and clamp return the operand that is not a NaN (RECOMP_NAN_MINMAX)");
        }
        if (sans_nan) spirv_minmax_nan(code);
    }
    {
        static const bool fp16 = settings().fp16;   // recomp.ini / menu ; RECOMP_FP16 passe devant
        static bool dit = false;
        if (fp16 && !dit) {
            dit = true;
            HLOG("vk", "shaders: RelaxedPrecision (FP16) on fragment/compute float variables (RECOMP_FP16)");
        }
        if (fp16) spirv_fp16(code);
    }
    if (shadow_scale() < 1.0f) {
        const size_t npc = spirv_shadow_scale_constants(code, shadow_scale());
        if (npc) {
            static int nj = 0;
            if (nj++ < 8)
                HLOG("vk", "shader %s: %zu hardcoded shadow-atlas constants scaled for RECOMP_SHADOW_SCALE=%g",
                     hash.c_str(), npc, (double)shadow_scale());
        }
    }
    sm.model = spirv_model(code);
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = code.size();
    ci.pCode = (const uint32_t*)code.data();
    if (vkCreateShaderModule(g.dev, &ci, nullptr, &sm.mod) != VK_SUCCESS) return nullptr;
    sm.ok = true;
    return &sm;
}

// ================================================================ pipelines
VkBlendFactor bfac(uint8_t f) {
    switch (f) {
    case 1: return VK_BLEND_FACTOR_ZERO;
    case 2: return VK_BLEND_FACTOR_ONE;
    case 3: return VK_BLEND_FACTOR_SRC_COLOR;
    case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 7: return VK_BLEND_FACTOR_DST_ALPHA;
    case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 9: return VK_BLEND_FACTOR_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 16: return VK_BLEND_FACTOR_SRC1_COLOR;
    case 17: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case 18: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case 19: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    case 0x61: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x62: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x63: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x64: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: return VK_BLEND_FACTOR_ONE;
    }
}
VkBlendOp bop(uint8_t e) {
    switch (e) {
    case 2: return VK_BLEND_OP_SUBTRACT;
    case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 4: return VK_BLEND_OP_MIN;
    case 5: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}
VkCompareOp cmpop(uint8_t f) {
    switch (f) {
    case 1: return VK_COMPARE_OP_NEVER;
    case 2: return VK_COMPARE_OP_LESS;
    case 3: return VK_COMPARE_OP_EQUAL;
    case 4: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 5: return VK_COMPARE_OP_GREATER;
    case 6: return VK_COMPARE_OP_NOT_EQUAL;
    case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}
VkStencilOp stop(uint8_t o) {
    switch (o) {
    case 2: return VK_STENCIL_OP_ZERO;
    case 3: return VK_STENCIL_OP_REPLACE;
    case 4: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 5: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 6: return VK_STENCIL_OP_INVERT;
    case 7: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 8: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}
VkPrimitiveTopology topo(uint64_t p) {
    switch (p) {
    case 0: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    case 1: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case 3: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    case 5: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    case 6: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
    case 14: return VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
    default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}

uint64_t fnv(const void* p, size_t n, uint64_t h = 1469598103934665603ull) {
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}


// ================================================================ instantané PNG (diagnostic)
uint32_t crc32(const uint8_t* d, size_t n, uint32_t c = 0) {
    static uint32_t t[256];
    if (!t[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t v = i;
            for (int k = 0; k < 8; k++) v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1;
            t[i] = v;
        }
    c = ~c;
    for (size_t i = 0; i < n; i++) c = t[(c ^ d[i]) & 0xff] ^ (c >> 8);
    return ~c;
}
void write_png(const char* path, const uint8_t* rgba, uint32_t w, uint32_t h) {
    std::vector<uint8_t> raw;
    raw.reserve((size_t)(w * 3 + 1) * h);
    for (uint32_t y = 0; y < h; y++) {
        raw.push_back(0);
        for (uint32_t x = 0; x < w; x++) raw.insert(raw.end(), rgba + 4 * ((size_t)y * w + x), rgba + 4 * ((size_t)y * w + x) + 3);
    }
    std::vector<uint8_t> z = {0x78, 0x01};   // zlib, blocs non compressés
    uint32_t a = 1, b = 0;
    for (uint8_t v : raw) a = (a + v) % 65521, b = (b + a) % 65521;
    for (size_t i = 0; i < raw.size(); i += 65535) {
        uint16_t n = (uint16_t)std::min<size_t>(65535, raw.size() - i);
        z.push_back(i + n >= raw.size() ? 1 : 0);
        z.push_back(n & 0xff), z.push_back(n >> 8), z.push_back(~n & 0xff), z.push_back((~n >> 8) & 0xff);
        z.insert(z.end(), raw.begin() + i, raw.begin() + i + n);
    }
    uint32_t ad = (b << 16) | a;
    for (int k = 3; k >= 0; k--) z.push_back((uint8_t)(ad >> (8 * k)));
    FILE* f = fopen(path, "wb");
    if (!f) return;
    auto chunk = [&](const char* ty, const std::vector<uint8_t>& d) {
        uint8_t len[4] = {(uint8_t)(d.size() >> 24), (uint8_t)(d.size() >> 16), (uint8_t)(d.size() >> 8), (uint8_t)d.size()};
        fwrite(len, 1, 4, f);
        std::vector<uint8_t> td(ty, ty + 4);
        td.insert(td.end(), d.begin(), d.end());
        fwrite(td.data(), 1, td.size(), f);
        uint32_t c = crc32(td.data(), td.size());
        uint8_t cb[4] = {(uint8_t)(c >> 24), (uint8_t)(c >> 16), (uint8_t)(c >> 8), (uint8_t)c};
        fwrite(cb, 1, 4, f);
    };
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    fwrite(sig, 1, 8, f);
    std::vector<uint8_t> ihdr = {(uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w,
                                 (uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h, 8, 2, 0, 0, 0};
    chunk("IHDR", ihdr);
    chunk("IDAT", z);
    chunk("IEND", {});
    fclose(f);
}

// Diagnostic (RECOMP_TEX_DUMP=N, image N) : mémoire brute des textures « packagées », une par
// combinaison dimensions / format / octet de disposition, dans build/full/tex_dump/ (données du jeu :
// dossier privé). Décodage hors ligne avec la même disposition : shaders/texview.py.
void tex_dump() {
    CreateDirectoryA("tex_dump", nullptr);
    std::vector<std::pair<uint64_t, nvn::Tex>> list;
    {
        std::lock_guard<std::mutex> lk(nvn::g_tex.m);
        for (auto& [k, t] : nvn::g_tex.map)
            if (t.b.packaged && t.addr) list.push_back({k, t});
    }
    std::set<std::tuple<int, int, uint32_t, uint32_t, uint8_t>> seen;
    int n = 0;
    for (auto& [k, t] : list) {
        if (!seen.insert({t.b.w, t.b.h, t.b.format, t.b.levels, t.b.layout[0]}).second) continue;
        FmtInfo fi = nvn_format(t.b.format);
        bool bc = is_compressed(fi.vk);
        uint64_t bw = bc ? (uint64_t)(t.b.w + 3) / 4 : (uint64_t)t.b.w, bh = bc ? (uint64_t)(t.b.h + 3) / 4 : (uint64_t)t.b.h;
        uint64_t sz = bw * bh * std::max<uint32_t>(fi.bpp, 1) * 2 + 0x40000;
        while (sz > 0x1000 && !mem_valid(t.addr, sz)) sz /= 2;
        if (!mem_valid(t.addr, sz)) continue;
        char path[160];
        snprintf(path, sizeof path, "tex_dump/%016llx_%dx%d_f%u_n%u_L%02x%02x%02x%02x%02x%02x%02x%02x.bin", (unsigned long long)k,
                 t.b.w, t.b.h, t.b.format, t.b.levels, t.b.layout[0], t.b.layout[1], t.b.layout[2], t.b.layout[3],
                 t.b.layout[4], t.b.layout[5], t.b.layout[6], t.b.layout[7]);
        if (FILE* f = fopen(path, "wb")) {
            fwrite((const void*)GPTR(t.addr), 1, sz, f);
            fclose(f);
            n++;
        }
    }
    HLOG("vk", "textures dumped: %d (of %zu packaged) into tex_dump/", n, list.size());
}

// Copie la texture présentée (RGBA8) dans un PNG réduit de moitié : build/full/snapshot_<n>.png
// Réduction faite par le GPU (blit linéaire) dans une image persistante, relue dans un tampon
// mémoire « mise en cache » réutilisé : ≈ 1 ms par instantané. L'ancienne version allouait et
// relisait l'image pleine taille en mémoire non cachée (≈ 0,4 s : 2,5 img/s avec SNAPSHOT_EVERY=4).
struct SnapRes {
    uint32_t w = 0, h = 0;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory imem = VK_NULL_HANDLE;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory bmem = VK_NULL_HANDLE;
    uint8_t* ptr = nullptr;
    bool coherent = true;
} g_snap;
bool snap_resources(uint32_t w, uint32_t h, VkFormat fmt) {
    if (g_snap.img && g_snap.w == w && g_snap.h == h && g_snap.fmt == fmt) return true;
    if (g_snap.img) {   // taille changée : on recrée (après l'attente de l'image précédente)
        vkDestroyImage(g.dev, g_snap.img, nullptr);
        vkFreeMemory(g.dev, g_snap.imem, nullptr);
        vkUnmapMemory(g.dev, g_snap.bmem);
        vkDestroyBuffer(g.dev, g_snap.buf, nullptr);
        vkFreeMemory(g.dev, g_snap.bmem, nullptr);
        g_snap = SnapRes{};
    }
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent = {w, h, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (vkCreateImage(g.dev, &ci, nullptr, &g_snap.img) != VK_SUCCESS) return false;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(g.dev, g_snap.img, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(g.dev, &ai, nullptr, &g_snap.imem) != VK_SUCCESS) return false;
    vkBindImageMemory(g.dev, g_snap.img, g_snap.imem, 0);
    // tampon de relecture : mémoire hôte mise en cache (lecture processeur rapide)
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = (uint64_t)w * h * 4;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(g.dev, &bi, nullptr, &g_snap.buf) != VK_SUCCESS) return false;
    vkGetBufferMemoryRequirements(g.dev, g_snap.buf, &mr);
    uint32_t t = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT |
                                                 VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    g_snap.coherent = t != UINT32_MAX;
    if (t == UINT32_MAX) t = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (t == UINT32_MAX) t = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT),
                         g_snap.coherent = true;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = t;
    if (vkAllocateMemory(g.dev, &ai, nullptr, &g_snap.bmem) != VK_SUCCESS) return false;
    vkBindBufferMemory(g.dev, g_snap.buf, g_snap.bmem, 0);
    vkMapMemory(g.dev, g_snap.bmem, 0, VK_WHOLE_SIZE, 0, (void**)&g_snap.ptr);
    g_snap.w = w, g_snap.h = h, g_snap.fmt = fmt;
    return true;
}
// Relit l'image présentée réduite de moitié (blit GPU) dans g_snap.ptr (RGBA, lignes de haut en bas).
bool readback_half(Image& im, const int32_t* crop, uint32_t& w2, uint32_t& h2) {
    if (im.fmt != VK_FORMAT_R8G8B8A8_SRGB && im.fmt != VK_FORMAT_R8G8B8A8_UNORM) {
        static int fr = 0;
        if (fr++ < 4) HLOG("vk", "snapshot readback refused: presented format %d is not R8G8B8A8", (int)im.fmt);
        return false;
    }
    int32_t cx = 0, cy = 0;
    uint32_t cw = im.w, ch = im.h;
    if (crop && crop[2] > 0 && crop[3] > 0)
        cx = crop[0], cy = crop[1], cw = std::min<uint32_t>(crop[2], im.w - cx), ch = std::min<uint32_t>(crop[3], im.h - cy);
    static const bool plein = getenv("RECOMP_SNAPSHOT_FULL") != nullptr;   // diagnostic : instantanés non réduits
    w2 = std::max(1u, plein ? cw : cw / 2), h2 = std::max(1u, plein ? ch : ch / 2);
    if (!snap_resources(w2, h2, im.fmt)) return false;
    begin_frame();   // emplacement suivant (après le travail de l'image : barrière de tête)
    VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    ib.srcStageMask = ib.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    ib.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    ib.image = g_snap.img;
    ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &ib;
    vkCmdPipelineBarrier2(g.cb, &di);
    VkImageBlit bl{};
    bl.srcSubresource = bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    bl.srcOffsets[0] = {cx, cy, 0};
    bl.srcOffsets[1] = {cx + (int32_t)cw, cy + (int32_t)ch, 1};
    bl.dstOffsets[1] = {(int32_t)w2, (int32_t)h2, 1};
    vkCmdBlitImage(g.cb, im.img, VK_IMAGE_LAYOUT_GENERAL, g_snap.img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
    barrier_all();
    VkBufferImageCopy r{};
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {w2, h2, 1};
    vkCmdCopyImageToBuffer(g.cb, g_snap.img, VK_IMAGE_LAYOUT_GENERAL, g_snap.buf, 1, &r);
    barrier_all();
    flush_locked("capture");   // soumet et attend
    if (!g_snap.coherent) {
        VkMappedMemoryRange mrg{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        mrg.memory = g_snap.bmem;
        mrg.size = VK_WHOLE_SIZE;
        vkInvalidateMappedMemoryRanges(g.dev, 1, &mrg);
    }
    return true;
}
void snapshot(Image& im, uint64_t frame, const int32_t* crop) {
    uint32_t w2, h2;
    if (!readback_half(im, crop, w2, h2)) return;
    char path[160];
    static const char* dir = getenv("RECOMP_SNAPSHOT_DIR");   // dossier des instantanés (existant)
    if (dir) snprintf(path, sizeof path, "%s/snapshot_%06llu.png", dir, (unsigned long long)frame);
    else snprintf(path, sizeof path, "snapshot_%llu.png", (unsigned long long)frame);
    write_png(path, g_snap.ptr, w2, h2);
    static const bool quiet = getenv("RECOMP_SNAPSHOT_EVERY") != nullptr;
    if (!quiet) HLOG("vk", "snapshot: %s (%ux%u)", path, w2, h2);
}

}  // namespace

// ================================================================ métadonnées d'étendue (P1-T5c E3)
// Flux meta.log épinglé par work/perf/meta-log-format.md : identités par valeur, générations de
// soumission et événements de passe réellement consommés. Aucun raster n'est écrit ici ; la
// mutation fenêtrée ci-dessous ne touche que la copie sérialisée des preuves, jamais le rendu.
struct MetaCfg {
    bool on = false;
    std::string path;
};
const MetaCfg& meta_cfg() {
    static const MetaCfg c = [] {
        MetaCfg c;
        const char* mp = getenv("RECOMP_META_LOG");
        const char* ep = getenv("RECOMP_EXTENT_METADATA");
        const char* sel = nullptr;
        if (mp && *mp && strcmp(mp, "0")) sel = mp;
        else if (ep && *ep && strcmp(ep, "0")) sel = ep;
        if (!sel) return c;
        c.on = true;
        c.path = !strcmp(sel, "1") ? "meta.log" : sel;
        return c;
    }();
    return c;
}

FILE* meta_open() {
    const MetaCfg& cfg = meta_cfg();
    if (!cfg.on) return nullptr;
    static FILE* f = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        f = fopen(cfg.path.c_str(), "w");
        if (f) {
            fputs("{\"version\":1,\"stream\":\"extent-meta\"}\n", f);
            fflush(f);
            HLOG("meta", "extent metadata log: %s", cfg.path.c_str());
        } else {
            HLOG("meta", "RECOMP_EXTENT_METADATA/RECOMP_META_LOG=%s: cannot open, metadata disabled", cfg.path.c_str());
        }
    }
    return f;
}

struct MetaIdent {
    uint32_t sid = 0;
    uint64_t key = 0;
    uint32_t fmt = 0, w = 0, h = 0;
};
struct MetaEvent {
    uint64_t gen = 0;
    uint8_t mask = 0;
    uint32_t sid[3] = {0, 0, 0};   // ordre de rôle : rt0, rt1, profondeur
    uint64_t view = 0;
};
struct MetaFrame {
    uint64_t last_gen = 0, nbatches = 0;
    std::vector<MetaEvent> events;
};

uint64_t g_meta_generation = 0;
uint64_t g_meta_cur_frame = 0, g_meta_cur_gen = 0;
std::map<uint64_t, MetaFrame> g_meta_frames;
std::vector<MetaIdent> g_meta_by_sid;   // index sid-1 ; immutable après émission
std::unordered_map<uint64_t, std::vector<uint32_t>> g_meta_key_sids;
std::vector<MetaIdent> g_meta_pending_ids;

uint64_t meta_begin_submission(uint64_t frame_ord) {
    const uint64_t gen = ++g_meta_generation;
    g_meta_cur_frame = frame_ord;
    g_meta_cur_gen = gen;
    if (!meta_cfg().on) return gen;
    MetaFrame& fr = g_meta_frames[frame_ord];
    fr.last_gen = gen;
    fr.nbatches++;
    return gen;
}

const MetaIdent* meta_ident(uint32_t sid) {
    if (!sid || sid > g_meta_by_sid.size()) return nullptr;
    return &g_meta_by_sid[sid - 1];
}

uint32_t meta_intern(uint64_t key, const Image* im) {
    if (!key || !im) return 0;
    auto& vec = g_meta_key_sids[key];
    for (uint32_t sid : vec) {
        const MetaIdent& d = g_meta_by_sid[sid - 1];
        if (d.fmt == im->nvnfmt && d.w == im->w && d.h == im->h) return sid;
    }
    MetaIdent d;
    d.sid = (uint32_t)g_meta_by_sid.size() + 1;
    d.key = key;
    d.fmt = im->nvnfmt;
    d.w = im->w;
    d.h = im->h;
    g_meta_by_sid.push_back(d);
    g_meta_pending_ids.push_back(d);
    vec.push_back(d.sid);
    return d.sid;
}

uint64_t meta_encode_view(uint32_t l0, uint32_t a0, uint32_t l1, uint32_t a1, uint32_t ld, uint32_t ad) {
    uint64_t v = (uint64_t)(l0 & 0xf) | ((uint64_t)(l1 & 0xf) << 4) | ((uint64_t)(ld & 0xf) << 8) |
                 ((uint64_t)(a0 & 0xffff) << 12) | ((uint64_t)(a1 & 0xffff) << 28) | ((uint64_t)(ad & 0xffff) << 44);
    if (l0 > 15 || l1 > 15 || ld > 15 || a0 > 65535 || a1 > 65535 || ad > 65535) v |= 1ull << 63;
    return v;
}

uint32_t meta_level(uint64_t view, int role) { return (uint32_t)((view >> (4 * role)) & 0xf); }
uint32_t meta_layer(uint64_t view, int role) { return (uint32_t)((view >> (12 + 16 * role)) & 0xffff); }

uint64_t meta_set_role_view(uint64_t view, int role, uint32_t level, uint32_t layer) {
    const uint64_t lm = 0xfull << (4 * role);
    const uint64_t am = 0xffffull << (12 + 16 * role);
    view &= ~(lm | am);
    view |= (uint64_t)(level & 0xf) << (4 * role);
    view |= (uint64_t)(layer & 0xffff) << (12 + 16 * role);
    if (level > 15 || layer > 65535) view |= 1ull << 63;
    return view;
}

bool meta_effective_dims(uint32_t sid, uint64_t view, int role, uint32_t* w, uint32_t* h) {
    if (view & (1ull << 63)) return false;
    const MetaIdent* d = meta_ident(sid);
    if (!d || !d->w || !d->h) return false;
    const uint32_t level = meta_level(view, role);
    *w = std::max(1u, d->w >> level);
    *h = std::max(1u, d->h >> level);
    return true;
}

bool meta_role_relevant(const Image* im) {
    return im && (im->nvnfmt == 63 || im->nvnfmt == 19 || im->nvnfmt == 54);
}

// Passe dynamique réellement ouverte : les clés NVN déjà résolues en Image* sont la consommation
// Vulkan, pas seulement l'intention de l'état NVN. Appelé une fois par vkCmdBeginRendering.
void meta_note_pass(const nvn::GfxState& s, Image* const* rts, int nrt, const Image* ds) {
    if (!meta_cfg().on || !g_meta_cur_frame || !g_meta_cur_gen) return;
    const Image* r0 = nrt > 0 ? rts[0] : nullptr;
    const Image* r1 = nrt > 1 ? rts[1] : nullptr;
    if (!meta_role_relevant(r0) && !meta_role_relevant(r1) && !meta_role_relevant(ds)) return;
    auto it = g_meta_frames.find(g_meta_cur_frame);
    if (it == g_meta_frames.end()) return;
    MetaEvent ev;
    ev.gen = g_meta_cur_gen;
    if (r0) {
        ev.sid[0] = meta_intern(s.rt[0], r0);
        if (ev.sid[0]) ev.mask |= 1;
    }
    if (r1) {
        ev.sid[1] = meta_intern(s.rt[1], r1);
        if (ev.sid[1]) ev.mask |= 2;
    }
    if (ds) {
        ev.sid[2] = meta_intern(s.depth, ds);
        if (ev.sid[2]) ev.mask |= 4;
    }
    if (!ev.mask) return;
    // Les champs de vue des rôles absents sont canoniquement zéro : ils sont hors contrat et
    // ne doivent pas fuiter une valeur périmée de l'état NVN persistant.
    ev.view = meta_encode_view((ev.mask & 1) ? s.rt_level[0] : 0, (ev.mask & 1) ? s.rt_layer[0] : 0,
                               (ev.mask & 2) ? s.rt_level[1] : 0, (ev.mask & 2) ? s.rt_layer[1] : 0,
                               (ev.mask & 4) ? s.depth_level : 0, (ev.mask & 4) ? s.depth_layer : 0);
    it->second.events.push_back(ev);
}

bool meta_valid_triple(const MetaEvent& ev, uint32_t* ew, uint32_t* eh) {
    if (ev.mask != 7 || (ev.view & (1ull << 63))) return false;
    static const uint32_t need[3] = {63, 19, 54};
    uint32_t w0 = 0, h0 = 0;
    for (int role = 0; role < 3; role++) {
        const MetaIdent* d = meta_ident(ev.sid[role]);
        if (!d || d->fmt != need[role]) return false;
        uint32_t w = 0, h = 0;
        if (!meta_effective_dims(ev.sid[role], ev.view, role, &w, &h)) return false;
        if (!role) w0 = w, h0 = h;
        else if (w != w0 || h != h0) return false;
    }
    *ew = w0;
    *eh = h0;
    return true;
}

struct MetaMutWindow {
    bool actif = false;
    long debut = 0, count = 0;
};
MetaMutWindow meta_mut_window(const char* env) {
    const char* e = getenv(env);
    if (!e || !*e) return {};
    char* fin = nullptr;
    const long debut = strtol(e, &fin, 10);
    long count = 1;
    bool bad = fin == e || debut <= 0;
    if (!bad && *fin == '+') {
        char* fin2 = nullptr;
        count = strtol(fin + 1, &fin2, 10);
        bad = fin2 == fin + 1 || *fin2 || count <= 0;
    } else if (!bad && *fin) bad = true;
    if (bad) {
        HLOG("meta", "%s=%s: malformed N+K mutation window, fixture disabled", env, e);
        return {};
    }
    return {true, debut, count};
}

bool meta_window_active(const MetaMutWindow& w, uint64_t frame) {
    return w.actif && frame >= (uint64_t)w.debut && frame < (uint64_t)(w.debut + w.count);
}

struct MetaTripleInfo {
    size_t index = 0;
    uint32_t w = 0, h = 0;
    uint32_t sid[3] = {0, 0, 0};
    uint64_t view = 0;
};
struct MetaRt0Variant {
    uint32_t sid = 0, level = 0, layer = 0, w = 0, h = 0;
};

void meta_apply_mutations(uint64_t frame, MetaFrame& fr) {
    if (fr.events.empty()) return;
    static const MetaMutWindow mw_role = meta_mut_window("RECOMP_MUTATE_META_WRONG_ROLE");
    static const MetaMutWindow mw_size = meta_mut_window("RECOMP_MUTATE_META_WRONG_SIZE");
    static const MetaMutWindow mw_scratch = meta_mut_window("RECOMP_MUTATE_META_SCRATCH");
    const bool do_role = meta_window_active(mw_role, frame);
    const bool do_size = meta_window_active(mw_size, frame);
    const bool do_scratch = meta_window_active(mw_scratch, frame);
    if (!do_role && !do_size && !do_scratch) return;

    // Les candidats sont calculés sur la preuve non mutée : les substitutions ne cascadent pas.
    std::vector<MetaTripleInfo> triples;
    std::vector<MetaRt0Variant> rt0vars;
    for (size_t i = 0; i < fr.events.size(); i++) {
        const MetaEvent& ev = fr.events[i];
        uint32_t w = 0, h = 0;
        if (meta_valid_triple(ev, &w, &h)) {
            MetaTripleInfo t;
            t.index = i;
            t.w = w;
            t.h = h;
            memcpy(t.sid, ev.sid, sizeof t.sid);
            t.view = ev.view;
            triples.push_back(t);
        }
        if ((ev.mask & 1) && !(ev.view & (1ull << 63))) {
            const MetaIdent* d = meta_ident(ev.sid[0]);
            uint32_t vw = 0, vh = 0;
            if (d && d->fmt == 63 && meta_effective_dims(ev.sid[0], ev.view, 0, &vw, &vh)) {
                MetaRt0Variant v;
                v.sid = ev.sid[0];
                v.level = meta_level(ev.view, 0);
                v.layer = meta_layer(ev.view, 0);
                v.w = vw;
                v.h = vh;
                rt0vars.push_back(v);
            }
        }
    }

    if (do_role) {
        size_t n = 0;
        for (const MetaTripleInfo& t : triples) {
            MetaEvent& ev = fr.events[t.index];
            std::swap(ev.sid[0], ev.sid[1]);
            const uint32_t l0 = meta_level(ev.view, 0), a0 = meta_layer(ev.view, 0);
            const uint32_t l1 = meta_level(ev.view, 1), a1 = meta_layer(ev.view, 1);
            ev.view = meta_set_role_view(ev.view, 0, l1, a1);
            ev.view = meta_set_role_view(ev.view, 1, l0, a0);
            n++;
        }
        HLOG("meta", "frame %llu: wrong-role metadata mutation %s (%zu triple events)", (unsigned long long)frame,
             n ? "injected" : "requested but no eligible triple", n);
    }

    if (do_size) {
        size_t n = 0;
        for (const MetaTripleInfo& t : triples) {
            const MetaRt0Variant* sel = nullptr;
            for (const MetaRt0Variant& v : rt0vars)
                if (v.w != t.w || v.h != t.h) {
                    sel = &v;
                    break;
                }
            if (!sel) continue;
            MetaEvent& ev = fr.events[t.index];
            ev.sid[0] = sel->sid;
            ev.view = meta_set_role_view(ev.view, 0, sel->level, sel->layer);
            n++;
        }
        HLOG("meta", "frame %llu: wrong-size f63 metadata mutation %s (%zu triple events)", (unsigned long long)frame,
             n ? "injected" : "requested but no alternate extent", n);
    }

    if (do_scratch) {
        size_t scene = 0;
        uint64_t best = 0;
        for (size_t i = 0; i < triples.size(); i++) {
            const uint64_t area = (uint64_t)triples[i].w * triples[i].h;
            if (area > best) best = area, scene = i;
        }
        const MetaTripleInfo* donor = nullptr;
        if (!triples.empty()) {
            const uint32_t sw = triples[scene].w, sh = triples[scene].h;
            for (const MetaTripleInfo& t : triples)
                if (t.w != sw || t.h != sh) {
                    donor = &t;
                    break;
                }
        }
        size_t n = 0;
        if (donor) {
            for (const MetaTripleInfo& t : triples) {
                MetaEvent& ev = fr.events[t.index];
                memcpy(ev.sid, donor->sid, sizeof ev.sid);
                ev.view = donor->view;
                n++;
            }
        }
        HLOG("meta", "frame %llu: scratch-target metadata substitution %s (%zu triple events)", (unsigned long long)frame,
             n ? "injected" : "requested but no distinct coherent tuple", n);
    }
}

// Miroir de la cible vblank de nvn_gpu.cpp. Sous horloge virtuelle, rt_vclock_frames ne consomme
// pas de micro-pas ; quand tout l'intervalle possible du micro-pas a le même quotient de vblank
// (notamment vclock Hz == refresh Hz, configuration gelée des lignes T5c), la cible est exacte
// sans perturber l'horloge. Sinon, repli exact-local sur rt_cntvct (limitation documentée).
uint64_t meta_mirror_vb() {
    static uint64_t last = 0;
    const uint64_t per = vi_vblank_period();
    if (!per) return 0;
    uint64_t now = 0;
    bool have = false;
    const double vc = rt_vclock_hz();
    if (vc > 0.0) {
        const uint64_t frames = rt_vclock_frames();
        const double budget = (double)rt_cntfrq() / vc;
        const uint64_t base = (uint64_t)((double)frames * budget);
        const uint64_t cap = budget > 1.0 ? (uint64_t)budget - 1 : 0;
        const uint64_t hi = base + cap;
        if (base / per == hi / per) {
            now = base;
            have = true;
        }
    }
    if (!have) now = rt_cntvct();
    uint64_t vb = (now / per + 1) * per;
    if (vb <= last) vb = last + per;
    last = vb;
    return vb;
}

void meta_write_event(FILE* f, const MetaEvent& ev) {
    fprintf(f, "[%u", (unsigned)ev.mask);
    if (ev.mask & 1) fprintf(f, ",%u", ev.sid[0]);
    if (ev.mask & 2) fprintf(f, ",%u", ev.sid[1]);
    if (ev.mask & 4) fprintf(f, ",%u", ev.sid[2]);
    if (ev.view) fprintf(f, ",%llu", (unsigned long long)ev.view);
    fputc(']', f);
}

// Émis une fois par présentation exécutée, même si Vulkan échoue ensuite : l'ordinal ne dépend
// pas de la réussite de la copie swapchain. Les frames plus anciennes sans présentation sont
// abandonnées ici ; leur absence est déjà un trou d'ordinal fail-closed dans le flux.
void meta_emit_present(uint64_t frame, const nvn::StateSample* ss, std::chrono::steady_clock::time_point t_in) {
    if (!meta_cfg().on) return;
    MetaFrame fr;
    for (auto it = g_meta_frames.begin(); it != g_meta_frames.end();) {
        if (it->first < frame) it = g_meta_frames.erase(it);
        else ++it;
    }
    if (auto it = g_meta_frames.find(frame); it != g_meta_frames.end()) {
        fr = std::move(it->second);
        g_meta_frames.erase(it);
    }
    const uint64_t us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(t_in.time_since_epoch()).count();
    const uint64_t vb = meta_mirror_vb();
    FILE* f = meta_open();
    if (!f) {
        g_meta_pending_ids.clear();
        return;
    }
    meta_apply_mutations(frame, fr);
    static const MetaMutWindow mw_suppress = meta_mut_window("RECOMP_MUTATE_META_SUPPRESS");
    if (meta_window_active(mw_suppress, frame)) {
        HLOG("meta", "frame %llu: metadata record suppressed by fixture", (unsigned long long)frame);
        return;
    }

    fprintf(f, "{\"f\":%llu,\"us\":%llu,\"vb\":%llu,\"em\":%u,\"ev\":", (unsigned long long)frame,
            (unsigned long long)us, (unsigned long long)vb, ss ? ss->mask : 0u);
    const int nstate = ss ? std::min<int>(ss->n, 8) : 0;
    if (!nstate) {
        fputs("null", f);
    } else {
        fputc('[', f);
        for (int i = 0; i < nstate; i++) {
            if (i) fputc(',', f);
            if (ss->mask & (1u << i)) fprintf(f, "%u", (unsigned)ss->val[i]);
            else fputs("null", f);
        }
        fputc(']', f);
    }
    fprintf(f, ",\"gg\":[%llu,%llu],\"ids\":[", (unsigned long long)(fr.nbatches ? fr.last_gen : g_meta_generation),
            (unsigned long long)fr.nbatches);
    for (size_t i = 0; i < g_meta_pending_ids.size(); i++) {
        const MetaIdent& d = g_meta_pending_ids[i];
        fprintf(f, "%s[%u,\"%llx\",%u,%u,%u]", i ? "," : "", d.sid, (unsigned long long)d.key, d.fmt, d.w, d.h);
    }
    g_meta_pending_ids.clear();
    fputs("],\"rt\":[", f);

    std::map<uint64_t, std::vector<const MetaEvent*>> bygen;
    for (const MetaEvent& ev : fr.events) bygen[ev.gen].push_back(&ev);
    bool first_group = true;
    if (fr.nbatches) {
        const uint64_t first_gen = fr.last_gen - fr.nbatches + 1;
        for (const auto& [gen, evs] : bygen) {
            fprintf(f, "%s[%llu,[", first_group ? "" : ",", (unsigned long long)(gen - first_gen));
            first_group = false;
            bool first_ev = true;
            for (const MetaEvent* ev : evs) {
                if (!first_ev) fputc(',', f);
                first_ev = false;
                meta_write_event(f, *ev);
            }
            fputs("]]", f);
        }
    } else {
        // nb=0 : aucune génération de production n'existe pour cette image. Encore sérialiser
        // les groupes serait une contradiction ; ils sont impossibles par construction.
    }
    fputs("]}\n", f);
    fflush(f);
}


// ================================================================ interface (vk_render.h)
bool available() { return g.ok; }

void pool_flushed(uint64_t addr, uint64_t size) {
    if (size) flush_note(addr, addr + size);
    if (size && probe_lead_actif()) {
        std::lock_guard<std::mutex> lk(g_flush_mx);
        g_probe_flush[addr] = g.cur_frame;
    }
}

void probe_tex_init(uint64_t addr) {
    if (!addr || !probe_lead_actif()) return;
    std::lock_guard<std::mutex> lk(g_flush_mx);
    g_probe_init.emplace(addr, g.cur_frame);   // première création seulement
}

void pools_released(uint64_t addr, uint64_t size) {
    std::lock_guard<std::mutex> lk(g_vk_lk);
    if (g.ok) pools_released_locked(addr, size);
}

// nvnTextureFinalize : l'objet texture du jeu n'existe plus. Son image perd une référence ; sans référence, elle
// reste réemployable par adresse et entre dans le cache plafonné des images sans objet (evict_unreferenced).
void texture_released(uint64_t texkey) {
    std::lock_guard<std::mutex> lk(g_vk_lk);
    if (!g.ok) return;
    uint64_t ik = texkey;
    auto al = g.alias.find(texkey);
    if (al != g.alias.end()) {
        ik = al->second;
        g.alias.erase(al);
    }
    auto it = g.images.find(ik);
    if (it == g.images.end()) return;
    Image& im = it->second;
    if (im.refs && --im.refs == 0) {
        // plus d'objet texture : si le jeu écrit dans ses données rendues, il réemploie la mémoire (memory.cpp)
        if (im.rel_id) mem_release_vivant(im.rel_d, im.rel_f - im.rel_d, im.rel_id, false);
        g.unref_bytes += im.bytes;
        g.unref_q.push_back(ik);
        evict_unreferenced();
    }
}

// ================================================================ pipelines précompilés (voir Vk::gpl)
// États dynamiques de tous les pipelines graphiques : les bibliothèques de shaders ne dépendent ainsi ni du
// rejet des faces, ni du sens des faces, ni de la profondeur ou du stencil.
const VkDynamicState DYN_STATES[] = {
    VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
    VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
    VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
    VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE};
VkPipelineDynamicStateCreateInfo dyn_info() {
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = sizeof DYN_STATES / sizeof *DYN_STATES;
    dy.pDynamicStates = DYN_STATES;
    return dy;
}

// ---- cache de pipelines sur disque (build/full/pipelines.cache)
void pso_manifest_write();    // pipelines.pso : manifeste des pipelines complets rencontrés (revue agy)
void replay_pso_manifest();   // précompile au démarrage les pipelines du manifeste : élimine les misses isolés en jeu
std::string pcache_path() { return exe_dir() + "pipelines.cache"; }
void pcache_open() {
    std::vector<char> data;
    {
        std::ifstream f(pcache_path(), std::ios::binary);
        if (f) data.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    ci.initialDataSize = data.size();   // données d'un autre GPU ou pilote : ignorées par le pilote (en-tête vérifié)
    ci.pInitialData = data.empty() ? nullptr : data.data();
    if (vkCreatePipelineCache(g.dev, &ci, nullptr, &g.pcache) != VK_SUCCESS) {
        ci.initialDataSize = 0, ci.pInitialData = nullptr;
        if (vkCreatePipelineCache(g.dev, &ci, nullptr, &g.pcache) != VK_SUCCESS) g.pcache = VK_NULL_HANDLE;
    }
    HLOG("vk", "pipeline cache: %s (%.1f MB)", data.empty() ? "empty" : "loaded", data.size() / 1048576.0);
}
// écrit le cache (fichier temporaire, puis remplacement : jamais de cache à moitié écrit). Sans verrou : le cache de
// pipelines est synchronisé par le pilote.
std::mutex g_pc_file_lk;
bool pcache_write() {
    if (!g.pcache) return false;
    std::lock_guard<std::mutex> lk(g_pc_file_lk);
    size_t n = 0;
    if (vkGetPipelineCacheData(g.dev, g.pcache, &n, nullptr) != VK_SUCCESS || !n) return false;
    std::vector<char> d(n);
    if (vkGetPipelineCacheData(g.dev, g.pcache, &n, d.data()) != VK_SUCCESS) return false;
    const std::string p = pcache_path(), part = p + ".part";
    {
        std::ofstream o(part, std::ios::binary | std::ios::trunc);
        o.write(d.data(), (std::streamsize)n);
        if (!o) return false;
    }
    return MoveFileExA(part.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}
// En jeu : sauvegarde sur un autre thread si des pipelines ont été créés depuis la dernière. Jusqu'au 2026-11-11, une
// par minute : chaque sauvegarde relit les 157 Mo du cache (vkGetPipelineCacheData), les copie et les écrit sur le
// disque, soit ≈ 0,4 Go de mémoire pendant un instant et une écriture inutile en pleine partie. Le cache est de toute
// façon écrit à la fermeture du jeu (save_caches) et après une compilation au démarrage : en jeu, il n'est plus écrit
// que toutes les 10 minutes, et seulement s'il reste 8 Go validables libres. (Ce n'est pas la cause des pics de 2 Go
// observés le même jour : voir la section « Pics de mémoire en jeu » de recomp/README.md.)
std::atomic<bool> g_pc_saving{false};
void pcache_save_later() {
    using namespace std::chrono;
    if (!g.pc_dirty || steady_clock::now() - g.pc_saved < minutes(10)) return;
    if (memoire_validable_libre_go() < 8.0) return;   // retenté 600 images plus tard
    bool libre = false;
    if (!g_pc_saving.compare_exchange_strong(libre, true)) return;
    g.pc_dirty = 0;
    g.pc_saved = steady_clock::now();
    std::thread([] {
        pcache_write(); pso_manifest_write();
        g_pc_saving = false;
    }).detach();
}

// ---- bibliothèques
// (par référence : GCC copiait la structure passée par valeur avec une écriture AVX alignée sur 32 octets, alors que
// Windows n'aligne la pile que sur 16 → plantage ; voir aussi -muse-unaligned-vector-move dans link.py)
// Le pilote compile (création d'un pipeline ou d'une bibliothèque de shaders) : au-delà de 5 s de blocage cumulé
// (crédit rechargé de 5 s par minute), le compteur du jeu s'arrête jusqu'à la fin, pour que le chien de garde de son
// moteur n'arrête pas le jeu (runtime.cpp, rt_stall_begin ; cumulé depuis l'issue n° 26).
struct Blocage {
    Phase ph{"the driver is compiling a pipeline or a shader library"};
    std::chrono::steady_clock::time_point t0;
    Blocage() : t0(std::chrono::steady_clock::now()) { rt_stall_begin(); }
    ~Blocage() {
        const uint64_t ns = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - t0).count();
        g_fw.pso_compiles++;
        g_fw.pso_compile_ns += ns;
        rt_stall_end();
    }
    Blocage(const Blocage&) = delete;
    Blocage& operator=(const Blocage&) = delete;
};

VkPipeline make_library(VkGraphicsPipelineCreateInfo& gp, VkGraphicsPipelineLibraryFlagsEXT part) {
    Blocage bl;
    VkGraphicsPipelineLibraryCreateInfoEXT li{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
    li.flags = part;
    li.pNext = gp.pNext;
    gp.pNext = &li;
    gp.flags |= VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
    gp.layout = g.layout;
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(g.dev, g.pcache, 1, &gp, nullptr, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    gp.pNext = li.pNext;
    return p;
}
// avant rastérisation : shader de sommets, fenêtre (contrôle de la profondeur [-1, 1]), mode des polygones
VkPipeline create_vs_library(VkShaderModule m, VkPolygonMode mode, bool neg_one) {
    VkPipelineShaderStageCreateInfo st{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    st.stage = VK_SHADER_STAGE_VERTEX_BIT;
    st.module = m;
    st.pName = "main";
    VkPipelineViewportDepthClipControlCreateInfoEXT dcc{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT};
    dcc.negativeOneToOne = neg_one;
    VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vps.viewportCount = 1;
    vps.scissorCount = 1;
    vps.pNext = g.depth_clip_control ? &dcc : nullptr;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = mode;
    rs.lineWidth = 1.0f;
    VkPipelineRenderingCreateInfo pri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};   // viewMask 0
    VkPipelineDynamicStateCreateInfo dy = dyn_info();
    VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gp.pNext = &pri;
    gp.stageCount = 1;
    gp.pStages = &st;
    gp.pViewportState = &vps;
    gp.pRasterizationState = &rs;
    gp.pDynamicState = &dy;
    return make_library(gp, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT);
}
// fragments : shader de fragments ; profondeur et stencil dynamiques. Sans état multi-échantillon, la bibliothèque
// se lie à toute sortie (alpha → couverture compris).
VkPipeline create_fs_library(VkShaderModule m) {
    VkPipelineShaderStageCreateInfo st{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    st.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st.module = m;
    st.pName = "main";
    VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    dss.maxDepthBounds = 1.0f;
    VkPipelineRenderingCreateInfo pri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkPipelineDynamicStateCreateInfo dy = dyn_info();
    VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gp.pNext = &pri;
    gp.stageCount = 1;
    gp.pStages = &st;
    gp.pDepthStencilState = &dss;
    gp.pDynamicState = &dy;
    return make_library(gp, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT);
}
VkPipeline create_compute_pipeline(VkShaderModule m) {
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = m;
    ci.stage.pName = "main";
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO};
    rs.requiredSubgroupSize = 32;
    if (g.sg32) ci.stage.pNext = &rs;   // warps de 32 voies, comme sur la console (voir Vk::sg32)
    ci.layout = g.layout;
    VkPipeline p = VK_NULL_HANDLE;
    Blocage bl;
    if (vkCreateComputePipelines(g.dev, g.pcache, 1, &ci, nullptr, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    return p;
}
uint64_t vs_library_key(VkShaderModule m, VkPolygonMode mode, bool neg_one) {
    const uint64_t k[3] = {(uint64_t)m, (uint64_t)mode, (uint64_t)neg_one};
    return fnv(k, sizeof k);
}
// bibliothèques de shaders : précompilées (warm_up) ; sinon compilées ici, une fois (variante rare)
// Shader préparé au premier usage (shaders_on_demand, ou shader absent du cache) : au-delà de 50 ms, c'est une saccade
// et souvent une grosse compilation du pilote ; son nom est noté (les 40 premiers).
void lent_au_premier_usage(const char* etage, const std::string& hash, std::chrono::steady_clock::time_point debut) {
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - debut).count();
    static int dits = 0;
    if (ms > 50 && dits++ < 40)
        HLOG("vk", "%s shader %s prepared at first use in %.0f ms (frame %llu)", etage, hash.c_str(), ms,
             (unsigned long long)g.cur_frame);
}

VkPipeline vs_library(ShaderMod* vs, VkShaderModule mod, VkPolygonMode mode) {
    const bool neg_one = !nvn::g_depth_zero_one;
    const uint64_t key = vs_library_key(mod, mode, neg_one);
    auto it = g.lib_vs.find(key);
    if (it != g.lib_vs.end()) return it->second;
    const auto t_creation = std::chrono::steady_clock::now();
    VkPipeline p = create_vs_library(mod, mode, neg_one);
    g.lib_vs[key] = p;
    lent_au_premier_usage("vertex", vs->hash, t_creation);
    if (g.libs_on_demand++ < 20 && !g.libs_sur_demande)
        HLOG("vk", "vertex shader %s compiled in game (mode %d)", vs->hash.c_str(), (int)mode);
    return p;
}
VkPipeline fs_library(ShaderMod* fs) {
    auto it = g.lib_fs.find((uint64_t)fs->mod);
    if (it != g.lib_fs.end()) return it->second;
    const auto t_creation = std::chrono::steady_clock::now();
    VkPipeline p = create_fs_library(fs->mod);
    g.lib_fs[(uint64_t)fs->mod] = p;
    lent_au_premier_usage("fragment", fs->hash, t_creation);
    if (g.libs_on_demand++ < 20 && !g.libs_sur_demande) HLOG("vk", "fragment shader %s compiled in game", fs->hash.c_str());
    return p;
}
// ---- entrées de sommets entières sous MoltenVK (retypage SPIR-V par disposition)
//
// Les sommets du jeu arrivent en octets opaques : la traduction déclare toutes les entrées en vec4 et le corps des
// shaders bitcaste aussitôt (floatBitsToUint). Sous Vulkan les formats entiers alimentent quand même ces entrées —
// comportement indéfini mais uniforme en pratique. Metal valide les familles de types : une entrée float ne peut
// pas lire un format entier, et spirv-cross jette « Vertex attribute type mismatch between host and shader » pour
// les formats UINT8/UINT16 — tous les pipelines touchant les indices d'os (R8G8B8A8_UINT) échouaient. Comme un même
// module sert plusieurs dispositions, aucune déclaration statique ne convient : on retype les entrées des
// emplacements entiers en uvec4, à la volée, par variante de module gardée en mémoire. La donnée est strictement
// identique (bits de la conversion entière), et les bitcasts en aval restent exacts.
// variante retypée d'un module de sommets, gardée par (empreinte, emplacements entiers signés ou non)
#ifdef __APPLE__
std::map<std::pair<std::string, std::vector<uint32_t>>, VkShaderModule> g_variantes_entieres;
VkShaderModule module_entiers(ShaderMod* vs, const std::vector<uint32_t>& locs_ns, const std::vector<uint32_t>& locs_sg) {
    // clef : emplacements non signés puis signés, chacun trié, marqués par leur position relative
    std::vector<uint32_t> clefv(locs_ns.begin(), locs_ns.end());
    for (uint32_t l : locs_sg) clefv.push_back(l | 0x40000000u);
    const std::pair<std::string, std::vector<uint32_t>> clef{vs->hash, clefv};
    auto it = g_variantes_entieres.find(clef);
    if (it != g_variantes_entieres.end()) return it->second;
    VkShaderModule mod = VK_NULL_HANDLE;
    std::ifstream f(cache_dir() + vs->hash + ".spv", std::ios::binary);
    if (f) {
        std::vector<char> code((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        // les mêmes transformations que le module de base (get_shader) : la variante ne doit pas
        // réintroduire ce qui en a été retiré
        if (!g.quad_control) spirv_sans_quad_control(code);
        static const bool sans_nan = getenv("RECOMP_NAN_MINMAX") != nullptr;
        if (sans_nan) spirv_minmax_nan(code);
        std::vector<char> variante = retype_entrees_entieres(code, std::set<uint32_t>(locs_ns.begin(), locs_ns.end()),
                                                             std::set<uint32_t>(locs_sg.begin(), locs_sg.end()));
        if (!variante.empty()) {
            VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            ci.codeSize = variante.size();
            ci.pCode = (const uint32_t*)variante.data();
            Blocage bl;
            if (vkCreateShaderModule(g.dev, &ci, nullptr, &mod) != VK_SUCCESS) mod = VK_NULL_HANDLE;
        } else {
            static int nrefus = 0;
            if (nrefus++ < 10)
                HLOG("vk", "vertex shader %s: integer-input retype refused (unsupported IR shape) — attribute types may mismatch",
                     vs->hash.c_str());
        }
    }
    static int dits = 0;
    if (mod && dits++ < 20)
        HLOG("vk", "vertex shader %s: integer-input variant created for %zu location(s)", vs->hash.c_str(),
             locs_ns.size() + locs_sg.size());
    g_variantes_entieres[clef] = mod;
    return mod;
}
#endif
// Pipeline d'un dessin par bibliothèques : entrées de sommets et sortie (sans shader, rapides à créer, gardées par
// contenu), puis liaison rapide des quatre bibliothèques (gardée par quadruplet).
VkPipeline gpl_pipeline(ShaderMod* vs, VkShaderModule mod_vs, ShaderMod* fs, const VkPipelineVertexInputStateCreateInfo& vi, VkPrimitiveTopology tp,
                        VkPolygonMode pm, const VkPipelineColorBlendStateCreateInfo& cbs, const VkPipelineRenderingCreateInfo& pri,
                        bool a2c) {
    // RECOMP_PIPE_TIMING=1 : durée de chaque partie (entrées, sortie, liaison) des 200 premiers pipelines
    static const bool timing = getenv("RECOMP_PIPE_TIMING") != nullptr;
    static int n_timing = 0;
    using hr = std::chrono::high_resolution_clock;
    double t_vi = 0, t_fo = 0, t_link = 0;
    auto t = hr::now();
    auto lap = [&](double& acc) {
        const auto n = hr::now();
        acc += std::chrono::duration<double, std::milli>(n - t).count();
        t = n;
    };
    struct Rapport {
        bool on; double& vi; double& fo; double& link; const ShaderMod* vs; const ShaderMod* fs;
        ~Rapport() {
            if (on && n_timing++ < 200)
                HLOG("pipe", "pipeline %s/%s: inputs %.2f ms, output %.2f ms, linking %.2f ms", vs->hash.c_str(), fs->hash.c_str(), vi, fo, link);
        }
    } rapport{timing, t_vi, t_fo, t_link, vs, fs};
    VkPipeline libs[4] = {};
    {   // entrées de sommets
        uint64_t h = fnv(vi.pVertexAttributeDescriptions, vi.vertexAttributeDescriptionCount * sizeof(VkVertexInputAttributeDescription));
        h = fnv(vi.pVertexBindingDescriptions, vi.vertexBindingDescriptionCount * sizeof(VkVertexInputBindingDescription), h);
        h = fnv(&tp, sizeof tp, h);
        auto it = g.lib_vi.find(h);
        if (it != g.lib_vi.end()) {
            libs[0] = it->second;
        } else {
            VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
            ia.topology = tp;
            VkPipelineDynamicStateCreateInfo dy = dyn_info();
            VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
            gp.pVertexInputState = &vi;
            gp.pInputAssemblyState = &ia;
            gp.pDynamicState = &dy;
            libs[0] = g.lib_vi[h] = make_library(gp, VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
        }
    }
    lap(t_vi);
    // mod_vs : module effectivement lié — la variante retypée pour entrées entières quand elle
    // existe (le retypage vaut pour toutes les voies, pas seulement le pipeline complet)
    libs[1] = vs_library(vs, mod_vs, pm);
    libs[2] = fs_library(fs);
    t = hr::now();
    {   // sortie : formats des cibles, mélange, masques d'écriture, alpha → couverture
        uint64_t h = fnv(cbs.pAttachments, cbs.attachmentCount * sizeof(VkPipelineColorBlendAttachmentState));
        h = fnv(pri.pColorAttachmentFormats, pri.colorAttachmentCount * sizeof(VkFormat), h);
        const uint32_t x[4] = {pri.colorAttachmentCount, (uint32_t)pri.depthAttachmentFormat, (uint32_t)pri.stencilAttachmentFormat,
                               (uint32_t)a2c};
        h = fnv(x, sizeof x, h);
        auto it = g.lib_fo.find(h);
        if (it != g.lib_fo.end()) {
            libs[3] = it->second;
        } else {
            VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
            ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            ms.alphaToCoverageEnable = a2c;
            VkPipelineRenderingCreateInfo r = pri;
            r.pNext = nullptr;
            VkPipelineDynamicStateCreateInfo dy = dyn_info();
            VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
            gp.pNext = &r;
            gp.pColorBlendState = &cbs;
            gp.pMultisampleState = &ms;
            gp.pDynamicState = &dy;
            libs[3] = g.lib_fo[h] = make_library(gp, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT);
        }
    }
    lap(t_fo);
    for (VkPipeline l : libs)
        if (!l) return VK_NULL_HANDLE;
    const uint64_t lk = fnv(libs, sizeof libs);
    auto it = g.linked.find(lk);
    if (it != g.linked.end()) return it->second;
    VkPipelineLibraryCreateInfoKHR li{VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR};
    li.libraryCount = 4;
    li.pLibraries = libs;
    VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gp.pNext = &li;
    gp.layout = g.layout;
    // RECOMP_PIPE_NO_OPT=1 (essai) : demande au pilote de ne pas optimiser le pipeline lié. Après une liaison rapide,
    // un fil du pilote NVIDIA recompile le pipeline en arrière-plan (nvgpucomp64.dll) et prend ≈ 2 Go pendant quelques
    // secondes pour les gros shaders (mesuré le 2026-11-11 : c'est le pic de mémoire des changements de scène).
    static const bool sans_opt = getenv("RECOMP_PIPE_NO_OPT") != nullptr;
    if (sans_opt) gp.flags |= VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;
    VkPipeline p = VK_NULL_HANDLE;
    {
        Blocage bl;
        if (vkCreateGraphicsPipelines(g.dev, g.pcache, 1, &gp, nullptr, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    }
    lap(t_link);
    return g.linked[lk] = p;
}

// ---- shaders qui font planter le compilateur du pilote (issue GitHub n° 1) ----
// Chez certains joueurs (RTX 5070, pilote 617.42), le compilateur du pilote plante (0xC0000005) sur un shader pendant
// --precompile. precompile() isole alors le shader fautif et l'inscrit dans build/full/shaders_exclus.txt, sous le nom du
// pilote : pour ce pilote seulement, il n'est ni précompilé ni dessiné (dessins ignorés au lieu d'un plantage). Après une
// mise à jour du pilote, la liste ne vaut plus et le shader est réessayé.
std::string exclus_path() { return exe_dir() + "shaders_exclus.txt"; }
std::string suivi_path() { return exe_dir() + "precompile_en_cours.txt"; }
std::string pilote_id() {
    char b[64];
    snprintf(b, sizeof b, "pilote %04x:%04x %u", g.props.vendorID, g.props.deviceID, g.props.driverVersion);
    return b;
}
bool shader_exclu(const std::string& hash) {
    static const std::set<std::string> exclus = [] {   // lu au premier shader (Vulkan initialisé : pilote connu)
        std::set<std::string> s;
        std::ifstream f(exclus_path());
        const std::string moi = pilote_id();
        bool ce_pilote = false;
        for (std::string l; std::getline(f, l);) {
            if (!l.empty() && l.back() == '\r') l.pop_back();
            if (l.empty() || l[0] == '#') continue;
            if (l.rfind("pilote ", 0) == 0) ce_pilote = l == moi;
            else if (ce_pilote) s.insert(l);
        }
        if (!s.empty()) HLOG("vk", "%zu shader(s) excluded for this driver (shaders_exclus.txt)", s.size());
        return s;
    }();
    return exclus.count(hash) != 0;
}
// --precompile (processus enfant) : « +nom » avant de compiler un shader, « -nom » après. Après un plantage, les shaders
// ouverts sont ceux qui étaient en cours (un par fil de compilation).
FILE* g_suivi = nullptr;
std::mutex g_suivi_lk;
void suivre(char c, const std::string& hash) {
    if (!g_suivi) return;
    std::lock_guard<std::mutex> lk(g_suivi_lk);
    fprintf(g_suivi, "%c%s\n", c, hash.c_str());
    fflush(g_suivi);
}

// Crée, en parallèle, les bibliothèques de tous les shaders du cache et les pipelines de calcul. Depuis pipelines.cache,
// quelques dizaines de millisecondes ; sinon (premier lancement sans le launcher), la compilation complète.
// avance(k, n) : progression, appelée sur ce thread. Rend le nombre de shaders prêts.
// RECOMP_PRECOMPILE_SEULS=a,b,… : ces shaders seulement (isolement d'un plantage) ; RECOMP_PRECOMPILE_FILS=n : n fils ;
// RECOMP_PRECOMPILE_PLANTE=nom : plantage simulé sur ce shader (essai de l'isolement).
size_t warm_up(const std::function<void(size_t, size_t)>& avance) {
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<ShaderMod*> mods;   // chargés ici : get_shader n'est pas réentrant
    WIN32_FIND_DATAA fd;
    HANDLE fh = FindFirstFileA((cache_dir() + "*.spv").c_str(), &fd);
    if (fh != INVALID_HANDLE_VALUE) {
        do {
            const std::string n = fd.cFileName;
            if (ShaderMod* sm = get_shader(n.substr(0, n.size() - 4))) mods.push_back(sm);
        } while (FindNextFileA(fh, &fd));
        FindClose(fh);
    }
    const bool neg_one = !nvn::g_depth_zero_one;
    std::set<std::string> seuls;
    if (const char* e = getenv("RECOMP_PRECOMPILE_SEULS")) {
        std::stringstream ss(e);
        for (std::string h; std::getline(ss, h, ',');)
            if (!h.empty()) seuls.insert(h);
    }
    const char* plante = getenv("RECOMP_PRECOMPILE_PLANTE");
    struct Job { ShaderMod* sm; uint64_t key; VkPipeline out; };
    std::vector<Job> jobs;
    for (ShaderMod* sm : mods) {
        if (!seuls.empty() && !seuls.count(sm->hash)) continue;
        if (sm->model == 0 && g.gpl) {
            const uint64_t k = vs_library_key(sm->mod, VK_POLYGON_MODE_FILL, neg_one);
            if (!g.lib_vs.count(k)) jobs.push_back({sm, k, VK_NULL_HANDLE});
        } else if (sm->model == 4 && g.gpl) {
            if (!g.lib_fs.count((uint64_t)sm->mod)) jobs.push_back({sm, (uint64_t)sm->mod, VK_NULL_HANDLE});
        } else if (sm->model == 5) {
            if (!g.cpipelines.count((uint64_t)sm->mod)) jobs.push_back({sm, (uint64_t)sm->mod, VK_NULL_HANDLE});
        }
    }
    std::atomic<size_t> next{0}, done{0};
    auto travail = [&](bool rapporte) {
        for (size_t i; (i = next++) < jobs.size();) {
            Job& j = jobs[i];
            suivre('+', j.sm->hash);
#ifdef _WIN32
            if (plante && j.sm->hash == plante) RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
#else
            if (plante && j.sm->hash == plante) raise(SIGSEGV);
#endif
            if (j.sm->model == 0) j.out = create_vs_library(j.sm->mod, VK_POLYGON_MODE_FILL, neg_one);
            else if (j.sm->model == 4) j.out = create_fs_library(j.sm->mod);
            else j.out = create_compute_pipeline(j.sm->mod);
            suivre('-', j.sm->hash);
            const size_t d = ++done;
            if (rapporte) avance(d, jobs.size());
        }
    };
    const unsigned hc = std::thread::hardware_concurrency();
    unsigned nth = std::max(1u, std::min(16u, hc > 2 ? hc - 1 : 1u));
    if (const char* e = getenv("RECOMP_PRECOMPILE_FILS")) nth = std::max(1, std::min(16, atoi(e)));
    std::vector<std::thread> th;
    for (unsigned t = 1; t < nth; t++) th.emplace_back(travail, false);
    travail(true);
    for (auto& t : th) t.join();
    avance(jobs.size(), jobs.size());
    for (Job& j : jobs)
        if (!j.out)
            HLOG("vk", "pipeline preparation failed: %s shader %s", j.sm->model == 0 ? "vertex" : j.sm->model == 4 ? "fragment" : "compute",
                 j.sm->hash.c_str());
    size_t ko = 0, nvs = 0, nfs = 0, ncs = 0;
    for (Job& j : jobs) {
        ko += !j.out;
        if (j.sm->model == 0) g.lib_vs[j.key] = j.out, nvs++;
        else if (j.sm->model == 4) g.lib_fs[j.key] = j.out, nfs++;
        else g.cpipelines[j.key] = j.out, ncs++;
    }
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    HLOG("vk", "pipelines: %zu shaders from the cache, %zu prepared (%zu vertex, %zu fragment, %zu compute, %zu failures) in %.2f s",
         mods.size(), jobs.size(), nvs, nfs, ncs, ko, s);
    return jobs.size() - ko;
}

// Signature de ce que --precompile a compilé : GPU, pilote, mode des pipelines, liste des shaders (nombre, taille, date
// la plus récente) et exécutable (taille, date : le pilote NVIDIA garde aussi son propre cache par programme ; après
// un nouvel exécutable, le réchauffer pendant la précompilation, avec la progression dans le launcher, plutôt qu'au
// démarrage du jeu). pipelines.ok garde la signature de la dernière précompilation complète.
std::string pipelines_signature(uint64_t* nombre_out = nullptr) {
    uint64_t taille = 0, recent = 0, nombre = 0;
    WIN32_FIND_DATAA fd;
    HANDLE fh = FindFirstFileA((cache_dir() + "*.spv").c_str(), &fd);
    if (fh != INVALID_HANDLE_VALUE) {
        do {
            nombre++;
            taille += ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            recent = std::max(recent, ((uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime);
        } while (FindNextFileA(fh, &fd));
        FindClose(fh);
    }
    uint64_t exe_taille = 0, exe_date = 0;
    {
        char exe[MAX_PATH];
        GetModuleFileNameA(nullptr, exe, MAX_PATH);
        WIN32_FILE_ATTRIBUTE_DATA ad;
        if (GetFileAttributesExA(exe, GetFileExInfoStandard, &ad)) {
            exe_taille = ((uint64_t)ad.nFileSizeHigh << 32) | ad.nFileSizeLow;
            exe_date = ((uint64_t)ad.ftLastWriteTime.dwHighDateTime << 32) | ad.ftLastWriteTime.dwLowDateTime;
        }
    }
    char sig[320];
    std::string uuid;
    for (uint8_t b : g.props.pipelineCacheUUID) {
        char x[3];
        snprintf(x, sizeof x, "%02x", b);
        uuid += x;
    }
    snprintf(sig, sizeof sig, "v1 %04x:%04x pilote %u %s %s %llu %llu %llu exe %llu %llu", g.props.vendorID, g.props.deviceID,
             g.props.driverVersion, uuid.c_str(), g.gpl ? "gpl" : "complet", (unsigned long long)nombre, (unsigned long long)taille,
             (unsigned long long)recent, (unsigned long long)exe_taille, (unsigned long long)exe_date);
    if (nombre_out) *nombre_out = nombre;
    return sig;
}
std::string pipelines_marque() { return exe_dir() + "pipelines.ok"; }
// pipelines.cache contient déjà tous les shaders, pour ce GPU, ce pilote, ces shaders et cet exécutable
bool pipelines_a_jour(const std::string& sig) {
    std::ifstream f(pipelines_marque());
    std::string avant;
    std::getline(f, avant);
    return avant == sig && GetFileAttributesA(pcache_path().c_str()) != INVALID_FILE_ATTRIBUTES;
}

void ensure_init() {
    if (g.ok || g.failed) return;
    if (getenv("RECOMP_NO_VULKAN")) {
        g.failed = true;
        return;
    }
    HWND h = (HWND)gfx_window_handle();
    if (!h) return;
    g.ok = init(h);
    if (!g.ok) {
        g.failed = true;
        HLOG("vk", "Vulkan initialization failed: GDI presentation");
        return;
    }
    pcache_open();
    if (const char* e = getenv("RECOMP_STALL_TEST")) {   // essai : blocage simulé de n secondes, comme une longue compilation
        Blocage bl;
        HLOG("vk", "simulated stall of %d s (RECOMP_STALL_TEST)", atoi(e));
        Sleep((DWORD)atoi(e) * 1000);
        HLOG("vk", "simulated stall over");
    }
    // Shaders à la demande (recomp.ini, shaders_on_demand) : quand pipelines.cache contient déjà tout (précompilation du
    // launcher faite pour ce GPU, ce pilote, ces shaders et cet exécutable), les bibliothèques ne sont plus toutes
    // créées au démarrage mais au premier dessin, depuis le cache. Créées d'avance, elles prenaient ≈ 0,6 Go de
    // mémoire dans le pilote (0,75 Go à la première image) pour 150 à 250 shaders utilisés sur 2 388 en 5 minutes de
    // jeu, sans image perdue de plus à la demande (mesuré le 2026-11-11).
    if (settings().shaders_on_demand && pipelines_a_jour(pipelines_signature())) {
        HLOG("vk", "pipelines: shader libraries created at first use (pipelines.cache is complete for this GPU, driver "
                   "and game build)");
        g.libs_sur_demande = true;
        replay_pso_manifest();
        return;
    }
    // sinon : tous les shaders prêts avant la première image (compilation si pipelines.cache n'est pas à jour).
    // Un seul blocage pour le compteur du jeu : sur une carte AMD cette préparation peut dépasser le délai du chien de
    // garde du moteur (issue n° 13).
    Blocage bl;
    const auto t0 = std::chrono::steady_clock::now();
    int dernier = -1;
    warm_up([&](size_t k, size_t n) {
        const int pct = n ? (int)(k * 100 / n) : 100;
        if (pct / 5 == dernier / 5 || std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(500)) return;
        dernier = pct;
        char b[96];
        snprintf(b, sizeof b, "compiling shaders %d %%", pct);
        gfx_status(b);
    });
    if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(1)) pcache_write();   // c'était une compilation
    replay_pso_manifest();
}

// pipelines.cache écrit à la fermeture du jeu (fenêtre fermée)
void save_caches() {
    if (g.ok) { pcache_write(); pso_manifest_write(); }
}

// recomp_main --precompile : compile tous les shaders du cache (premier lancement, nouveau pilote, nouveaux shaders),
// sans fenêtre ni jeu, en écrivant l'avancement sur la sortie standard pour le launcher (« @progres x »).
// Le travail se fait dans un processus enfant (precompile_travail) : si le compilateur du pilote y plante, le parent
// (precompile_superviseur) isole le shader fautif, l'écarte pour ce pilote et recommence.
int precompile_travail() {
    auto dire = [](const char* f, auto... a) {
        printf(f, a...);
        fflush(stdout);
    };
    if (!init(nullptr)) {
        dire("@erreur Vulkan 1.3 unavailable\n");
        return 1;
    }
    dire("@%s\n", pilote_id().c_str());   // pour le parent : shaders_exclus.txt est rangé par pilote
    if (getenv("RECOMP_PRECOMPILE_SEULS")) {   // isolement : ces shaders un par un, sans rien écrire d'autre
        g_suivi = fopen(suivi_path().c_str(), "w");
        const size_t n = warm_up([](size_t, size_t) {});
        if (g_suivi) fclose(g_suivi), g_suivi = nullptr;
        dire("@info isolation: %zu shaders compiled without a crash\n", n);
        return 0;
    }
    uint64_t nombre = 0;
    const std::string sig = pipelines_signature(&nombre);
    const std::string marque = pipelines_marque();
    if (pipelines_a_jour(sig)) {
        dire("@saute shaders already compiled for this GPU and driver\n");
        return 0;
    }
    dire("@info %s: %llu shaders\n", g.props.deviceName, (unsigned long long)nombre);
    pcache_open();
    int dernier = -1;
    const auto t0 = std::chrono::steady_clock::now();
    g_suivi = fopen(suivi_path().c_str(), "w");
    const size_t n = warm_up([&](size_t k, size_t total) {
        const int pm = total ? (int)(k * 1000 / total) : 1000;
        if (pm == dernier) return;
        dernier = pm;
        dire("@progres %.3f\n", pm / 1000.0);
    });
    if (g_suivi) fclose(g_suivi), g_suivi = nullptr;
    replay_pso_manifest();   // précompile aussi les pipelines graphics du manifeste (pipelines.pso) dans le cache
    DeleteFileA(suivi_path().c_str());   // pas de plantage : rien en cours
    if (!pcache_write()) {
        dire("@erreur pipeline cache not written\n");
        return 1;
    }
    std::ofstream(marque) << sig << "\n";
    dire("@info %zu shaders compiled in %.1f s\n", n, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    return 0;
}

// Lance « recomp_main --precompile » en processus enfant (RECOMP_PRECOMPILE_ENFANT=1, plus `envs`), relaie sa sortie
// si `relayer`, retient sa ligne « @pilote … ». Rend son code de sortie (0 fini, 1 erreur annoncée, autre : plantage).
// Sa mémoire est surveillée dix fois par seconde : au-delà de `plafond` octets engagés, ou quand il reste moins de
// 2 Go validables libres sur le PC, il est arrêté (*manque : 1 plafond dépassé, 2 mémoire du PC presque épuisée) avant
// que le compilateur du pilote ne plante faute de mémoire, ou ne fasse tomber d'autres programmes.
#ifndef _WIN32
// Linux : même rôle, par fork/exec ; sortie de l'enfant lue par un tube, mémoire relevée dans /proc/<pid>/status.
DWORD precompile_enfant(const std::vector<std::pair<std::string, std::string>>& envs, bool relayer, const std::string& journal,
                        std::string& pilote, uint64_t plafond, int* manque) {
    *manque = 0;
    const std::string exe = plat_exe_path();
    int tube[2];
    if (pipe(tube)) {
        printf("@erreur recomp_main --precompile not started (pipe %d)\n", errno);
        fflush(stdout);
        return 1;
    }
    const pid_t pid = fork();
    if (pid == 0) {
        dup2(tube[1], 1);
        dup2(tube[1], 2);
        close(tube[0]);
        close(tube[1]);
        setenv("RECOMP_PRECOMPILE_ENFANT", "1", 1);
        for (auto& [k, v] : envs) setenv(k.c_str(), v.c_str(), 1);
        execl(exe.c_str(), exe.c_str(), "--log", journal.c_str(), "--precompile", (char*)nullptr);
        _exit(127);
    }
    close(tube[1]);
    if (pid < 0) {
        close(tube[0]);
        printf("@erreur recomp_main --precompile not started (%d)\n", errno);
        fflush(stdout);
        return 1;
    }
    std::atomic<bool> fini{false};
    std::atomic<int> arret{0};
    std::thread veille([&] {
        while (!fini.load()) {
            PROCESS_MEMORY_COUNTERS pmc{};
            pmc.cb = sizeof pmc;
            const bool lu = K32GetProcessMemoryInfo((HANDLE)(intptr_t)pid, &pmc, sizeof pmc) != 0;
            const double libre = memoire_validable_libre_go();
            if ((lu && pmc.PagefileUsage > plafond) || libre < 2.0) {
                arret = lu && pmc.PagefileUsage > plafond ? 1 : 2;
                HLOG("vk", "--precompile: compiler process stopped, %.1f GB committed, %.1f GB available memory on the PC",
                     pmc.PagefileUsage / 1073741824.0, libre);
                kill(pid, SIGKILL);
                return;
            }
            Sleep(100);
        }
    });
    std::string ligne;
    auto traiter = [&](const std::string& l) {
        if (l.rfind("@pilote ", 0) == 0) pilote = l.substr(1);
        else if (relayer) printf("%s\n", l.c_str()), fflush(stdout);
    };
    char buf[4096];
    for (ssize_t n; (n = read(tube[0], buf, sizeof buf)) != 0;) {
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == '\n') traiter(ligne), ligne.clear();
            else if (buf[i] != '\r') ligne += buf[i];
        }
    }
    if (!ligne.empty()) traiter(ligne);
    close(tube[0]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    fini = true;
    veille.join();
    *manque = arret.load();
    // code de sortie, ou 0xC0000005-like pour un signal : « plantage » pour le superviseur (ni 0 ni 1)
    if (WIFEXITED(st)) return (DWORD)WEXITSTATUS(st);
    return 0xC0000000ul | (DWORD)WTERMSIG(st);
}
#else
DWORD precompile_enfant(const std::vector<std::pair<std::string, std::string>>& envs, bool relayer, const std::string& journal,
                        std::string& pilote, uint64_t plafond, int* manque) {
    *manque = 0;
    char exe[MAX_PATH];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    SetEnvironmentVariableA("RECOMP_PRECOMPILE_ENFANT", "1");
    for (auto& [k, v] : envs) SetEnvironmentVariableA(k.c_str(), v.c_str());
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE lit = nullptr, ecrit = nullptr;
    CreatePipe(&lit, &ecrit, &sa, 0);
    SetHandleInformation(lit, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = ecrit;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    std::string cmd = std::string("\"") + exe + "\" --log \"" + journal + "\" --precompile";
    const BOOL ok = CreateProcessA(exe, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    SetEnvironmentVariableA("RECOMP_PRECOMPILE_ENFANT", nullptr);
    for (auto& [k, v] : envs) SetEnvironmentVariableA(k.c_str(), nullptr);
    CloseHandle(ecrit);
    if (!ok) {
        CloseHandle(lit);
        printf("@erreur recomp_main --precompile not started (%lu)\n", GetLastError());
        fflush(stdout);
        return 1;
    }
    std::atomic<bool> fini{false};
    std::atomic<int> arret{0};
    std::thread veille([&] {
        while (!fini.load()) {
            PROCESS_MEMORY_COUNTERS pmc{};
            pmc.cb = sizeof pmc;
            const bool lu = K32GetProcessMemoryInfo(pi.hProcess, &pmc, sizeof pmc) != 0;
            const double libre = memoire_validable_libre_go();
            if ((lu && pmc.PagefileUsage > plafond) || libre < 2.0) {
                arret = lu && pmc.PagefileUsage > plafond ? 1 : 2;
                HLOG("vk", "--precompile: compiler process stopped, %.1f GB committed, %.1f GB available commit on the PC",
                     pmc.PagefileUsage / 1073741824.0, libre);
                TerminateProcess(pi.hProcess, 0xC000012D);   // STATUS_COMMITMENT_LIMIT
                return;
            }
            Sleep(100);
        }
    });
    std::string ligne;
    auto traiter = [&](const std::string& l) {
        if (l.rfind("@pilote ", 0) == 0) pilote = l.substr(1);
        else if (relayer) printf("%s\n", l.c_str()), fflush(stdout);
    };
    char buf[4096];
    DWORD n = 0;
    while (ReadFile(lit, buf, sizeof buf, &n, nullptr) && n) {
        for (DWORD i = 0; i < n; i++) {
            if (buf[i] == '\n') traiter(ligne), ligne.clear();
            else if (buf[i] != '\r') ligne += buf[i];
        }
    }
    if (!ligne.empty()) traiter(ligne);
    CloseHandle(lit);
    WaitForSingleObject(pi.hProcess, INFINITE);
    fini = true;
    veille.join();
    *manque = arret.load();
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return code;
}
#endif

// Shaders commencés et pas finis au moment d'un plantage (precompile_en_cours.txt)
std::vector<std::string> precompile_en_cours() {
    std::vector<std::string> ouverts;
    std::ifstream f(suivi_path());
    for (std::string l; std::getline(f, l);) {
        if (!l.empty() && l.back() == '\r') l.pop_back();
        if (l.size() < 2) continue;
        const std::string h = l.substr(1);
        if (l[0] == '+') ouverts.push_back(h);
        else if (l[0] == '-') ouverts.erase(std::remove(ouverts.begin(), ouverts.end(), h), ouverts.end());
    }
    return ouverts;
}

// Ajoute `hash` aux shaders écartés de ce pilote (une seule section : celle du pilote actuel)
void ecarter_shader(const std::string& pilote, const std::string& hash) {
    std::vector<std::string> lignes;
    {
        std::ifstream f(exclus_path());
        for (std::string l; std::getline(f, l);) {
            if (!l.empty() && l.back() == '\r') l.pop_back();
            lignes.push_back(l);
        }
    }
    if (std::find(lignes.begin(), lignes.end(), pilote) == lignes.end())
        lignes = {"# shaders qui font planter le compilateur du pilote ci-dessous, ou lui font épuiser la mémoire : ni "
                  "précompilés ni dessinés",
                  pilote};
    if (std::find(lignes.begin(), lignes.end(), hash) == lignes.end()) lignes.push_back(hash);
    std::ofstream o(exclus_path(), std::ios::trunc);
    for (auto& l : lignes) o << l << "\n";
}

// Plafonds de mémoire engagée du processus de compilation (RECOMP_PRECOMPILE_MAX_MO pour les essais : les deux).
// Un shader seul : 8 Go (mesures du plus gros shader : 0,8 Go sur NVIDIA, plus de 11,5 Go sur AMD). Tous les fils
// ensemble : 16 Go, et jamais plus que ce que le PC a de libre moins 2 Go (surveillé à part).
uint64_t plafond_precompile(bool un_seul) {
    if (const char* e = getenv("RECOMP_PRECOMPILE_MAX_MO")) return (uint64_t)strtoull(e, nullptr, 10) << 20;
    return (un_seul ? 8ull : 16ull) << 30;
}

int precompile_superviseur() {
    auto dire = [](const char* f, auto... a) {
        printf(f, a...);
        fflush(stdout);
    };
    const std::string journal = exe_dir() + "precompile.log", journal_isole = exe_dir() + "precompile_isolement.log";
    std::vector<std::pair<std::string, std::string>> envs;   // compilation (sur un seul fil après un plantage non isolé)
    for (int tour = 0; tour < 12; tour++) {
        std::string pilote;
        int manque = 0;
        const DWORD code = precompile_enfant(envs, true, journal, pilote, plafond_precompile(!envs.empty()), &manque);
        if (!manque && (code == 0 || code == 1)) return (int)code;
        // plantage du pilote, ou mémoire épuisée par son compilateur : les shaders qui étaient en cours, recompilés un
        // par un, désignent le fautif
        const std::vector<std::string> suspects = precompile_en_cours();
        std::string liste;
        for (auto& s : suspects) liste += (liste.empty() ? "" : ",") + s;
        if (manque)
            dire("shader compilation stopped: the driver's compiler was %s; in progress: %s\n",
                 manque == 1 ? "taking too much memory" : "running the PC out of memory", liste.empty() ? "none" : liste.c_str());
        else
            dire("crash during shader compilation (code 0x%08lx); in progress: %s\n", code, liste.empty() ? "none" : liste.c_str());
        HLOG("vk", "--precompile: %s 0x%08lx, in progress: %s", manque ? "stopped for memory," : "crash", code, liste.c_str());
        if (manque && memoire_validable_libre_go() < 4.0) {   // le PC manque de mémoire même sans le compilateur
            dire("@erreur not enough free memory to compile the shaders (%.1f GB available): close other programs and "
                 "try again\n", memoire_validable_libre_go());
            return 2;
        }
        if (suspects.empty() || pilote.empty()) {
            dire("@erreur shader compilation %s (code 0x%08lx): see precompile.log\n", manque ? "ran out of memory" : "crashed", code);
            return 2;
        }
        dire("@info isolating the faulty shader\n");
        std::string pilote2;
        int manque2 = 0;
        const DWORD c2 = precompile_enfant({{"RECOMP_PRECOMPILE_SEULS", liste}, {"RECOMP_PRECOMPILE_FILS", "1"}}, false,
                                           journal_isole, pilote2, plafond_precompile(true), &manque2);
        if (manque2 == 2) {
            dire("@erreur not enough free memory to compile the shaders (%.1f GB available): close other programs and "
                 "try again\n", memoire_validable_libre_go());
            return 2;
        }
        const std::vector<std::string> fautif = !manque2 && (c2 == 0 || c2 == 1) ? std::vector<std::string>{} : precompile_en_cours();
        if (fautif.size() == 1) {
            ecarter_shader(pilote, fautif[0]);
            dire("shader %s excluded for this driver (%s): %s; its draws will be skipped\n", fautif[0].c_str(), pilote.c_str(),
                 manque2 ? "its compiler needs too much memory" : "it crashes its compiler");
            HLOG("vk", "--precompile: shader %s excluded for this %s (%s)", fautif[0].c_str(), pilote.c_str(),
                 manque2 ? "too much memory" : "crash");
            continue;
        }
        if (envs.empty()) {   // pas reproduit shader par shader : la compilation en parallèle elle-même ?
            envs = {{"RECOMP_PRECOMPILE_FILS", "1"}};
            dire("%s not reproduced shader by shader: compilation resumed on a single thread\n", manque ? "memory use" : "crash");
            continue;
        }
        dire("@erreur shader compilation %s (code 0x%08lx) with no shader identified: see precompile.log\n",
             manque ? "runs out of memory" : "crashes", code);
        return 2;
    }
    dire("@erreur too many shaders crash the driver: see precompile_controle.log\n");
    return 2;
}

int precompile() {
    if (getenv("RECOMP_PRECOMPILE_ENFANT")) return precompile_travail();
    return precompile_superviseur();
}

// RECOMP_PERF : temps CPU par étape de draw (µs cumulés)
std::atomic<uint64_t> g_dt[6], g_dn{0};
struct DrawTimer {
    // Sans RECOMP_PERF : rien. Jusqu'au 2026-11-12, chaque dessin lisait sept fois l'horloge, mesure demandée ou non
    // (profil d'une mission : ≈ 5 % des relevés du fil du GPU, soit ≈ 0,5 ms par image à 2 700 dessins).
    static bool actif() {
        static const bool a = getenv("RECOMP_PERF") != nullptr;
        return a;
    }
    std::chrono::steady_clock::time_point t;
    int k = 0;
    DrawTimer() {
        if (actif()) t = std::chrono::steady_clock::now();
    }
    void mark() {
        if (!actif()) return;
        auto n = std::chrono::steady_clock::now();
        const uint64_t d = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(n - t).count();
        g_dt[k] += d;
        g_fw.draw_phase_ns[k] += d;   // même mesure, ventilation par image pour RECOMP_FRAME_CSV
        k++;
        t = n;
    }
};
// Soumet le tampon de commandes de l'emplacement en cours (enregistrement terminé) en signalant la valeur
// chronologique suivante, et au besoin un sémaphore binaire (image d'écran) ; wait_bin : acquisition de
// l'image d'écran. Les tampons intermédiaires de l'enregistrement restent à l'emplacement jusqu'à sa
// réutilisation ; les relectures de diagnostic (captures) imposent d'attendre le GPU tout de suite.
uint64_t submit_cb(const char* where, VkSemaphore wait_bin = VK_NULL_HANDLE, VkSemaphore signal_bin = VK_NULL_HANDLE) {
    flush_tex_writes();   // RECOMP_TEX_WRITE_BATCH : écritures du jeu de textures de cet enregistrement (voir tex_write)
    g_fw.submits++;
    if (!strcmp(where, "presentation")) g_fw.submits_present++;
    Vk::Slot& s = g.slots[g.slot];
    const uint64_t val = ++g.submitted;
    VkSemaphore sig[2] = {g.timeline, signal_bin};
    const uint64_t sigv[2] = {val, 0}, waitv[1] = {0};
    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkTimelineSemaphoreSubmitInfo ts{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    ts.waitSemaphoreValueCount = wait_bin ? 1 : 0;
    ts.pWaitSemaphoreValues = waitv;
    ts.signalSemaphoreValueCount = signal_bin ? 2 : 1;
    ts.pSignalSemaphoreValues = sigv;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.pNext = &ts;
    si.waitSemaphoreCount = wait_bin ? 1 : 0;
    si.pWaitSemaphores = &wait_bin;
    si.pWaitDstStageMask = &ws;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g.cb;
    si.signalSemaphoreCount = signal_bin ? 2 : 1;
    si.pSignalSemaphores = sig;
    auto t_qs = std::chrono::steady_clock::now();
    check_vk(vkQueueSubmit(g.q, 1, &si, VK_NULL_HANDLE), where);
    g_fw.submit_call_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_qs).count();
    s.serial = val;
    s.staging.insert(s.staging.end(), g.staging.begin(), g.staging.end());
    g.staging.clear();
    g.staging_bytes = 0;
    s.batch = std::move(g.batch);
    g.batch.clear();
    g_lot_gen++;
    g.ring_peak = std::max(g.ring_peak, g.ringoff);
    if (!g_readbacks.empty()) {
        wait_serial(val, where);
        free_staging();   // écrit les relectures
    }
    return val;
}
// soumet le travail enregistré sans attendre le GPU (verrou g_vk_lk déjà pris) ; 0 si rien à soumettre
uint64_t submit_locked(const char* where) {
    if (!g.ok || !g.recording) return 0;
    g_fw.submits_midframe++;
    end_render(6);
    ft_end(false, 0);
    vkEndCommandBuffer(g.cb);
    g.recording = false;
    return submit_cb(where);
}
// soumet le travail enregistré et attend que le GPU ait tout fini (verrou g_vk_lk déjà pris)
void flush_locked(const char* where) {
    if (!g.ok) return;
    g_fw.fence_flushes++;
    submit_locked(where);
    wait_serial(g.submitted, where);
}
// Entre deux dessins : au-delà de 256 Mo de tampons de transit dans l'enregistrement en cours, il est soumis, le GPU
// attendu et les tampons rendus (voir free_done_staging). memory_saver = false : comme en 1.0.2, pas de borne.
// Borne relevée au niveau de mémoire 0 (2026-11-18) : les classes de tampons vont jusqu'à 256 Mo (arrondi à la
// puissance de 2), et à 256 Mo un chargement de 300 Mo soumettait et attendait le GPU au milieu de son image.
void borner_transit() {
    // Chevauchement (essai overlap_upload, macOS) : soumet les tampons de transit par morceaux de 128 Mo entre deux
    // dessins, SANS attendre : le GPU copie les premiers morceaux pendant que le CPU désentrelace les suivants, au lieu
    // de tout garder dans un seul lot soumis à la fin (à-coup GPU + débordement de l'arène de 512 Mo). Chemin async
    // existant (submit_locked, anneau à 6 emplacements), jamais au milieu d'un dessin. RECOMP_OVERLAP_MB : seuil (128).
    if (settings().overlap_upload && g.async) {
        static const uint64_t seuil = [] {
            const char* e = getenv("RECOMP_OVERLAP_MB");
            const unsigned long long mb = e && atoi(e) > 0 ? (unsigned long long)atoi(e) : 128ull;
            return mb << 20;
        }();
        if (g.staging_bytes >= seuil) {
            submit_locked("upload overlap");
            g.morceaux++;
            free_done_staging();
            return;
        }
    }
    const uint64_t TRANSIT_MAX = g_memoire_niveau == 0 && transit_reserve_n0() > TRANSIT_RESERVE_MAX ? 768ull << 20 : 256ull << 20;
    if (g.staging_bytes <= TRANSIT_MAX || !settings().memory_saver) return;
    flush_locked("texture uploads");
    free_done_staging();
}
// Soumissions partielles (soir du 2026-11-12). Le jeu attend la fin de l'image sur le GPU avant de soumettre la
// suivante, et tout le travail Vulkan d'une image n'était soumis qu'à son dernier FenceSync : le GPU restait sans rien
// faire pendant que le fil du GPU traduisait les dessins (≈ 9 ms à 2 600 dessins), puis dessinait tout d'un coup ;
// les deux durées s'ajoutaient. Entre deux dessins, dès que l'enregistrement en cours en compte `seuil`, il est soumis
// sans attendre : le GPU commence l'image pendant que la suite se traduit. Même mécanisme que les vidages existants
// (submit_locked, emplacement suivant, anneau et pools de descripteurs à part) ; les images légères ne changent pas.
// Mesuré à 512 dessins sur la mission de Corneria : 9,62 → 9,36 ms dans les fenêtres de 2 000 à 3 000 dessins, rien
// au-delà de 3 000 (le jeu garde deux images en vol : le GPU travaillait déjà pendant la traduction). Gain trop faible
// pour changer le rythme des soumissions de tous les joueurs : désactivé par défaut.
// RECOMP_PARTIAL_SUBMIT=<dessins> : seuil (0 par défaut : jamais).
bool soumettre_morceau() {
    static const uint32_t seuil = [] {
        const char* e = getenv("RECOMP_PARTIAL_SUBMIT");
        const int v = e ? atoi(e) : 0;
        if (v > 0) HLOG("vk", "partial submissions: every %d draws, the frame's work so far is sent to the GPU", v);
        return (uint32_t)(v < 0 ? 0 : v);
    }();
    if (!seuil || !g.async || g.cb_draws < seuil) return false;
    submit_locked("partial frame");
    g.morceaux++;
    return true;
}

// RECOMP_SYNC_FROM=N : à partir de l'image N, chaque dessin et chaque calcul est soumis et attendu seul
// (diagnostic : le lot qui bloque le GPU ne contient alors que le shader fautif)
bool sync_each() {
    static const long from = getenv("RECOMP_SYNC_FROM") ? atol(getenv("RECOMP_SYNC_FROM")) : -1;
    return from >= 0 && g.cur_frame + 1 >= (uint64_t)from;
}

// RECOMP_SHADER_USED=1 (diagnostic) : une ligne au premier usage de chaque shader par un dessin ou un calcul. Sert à
// savoir quels shaders une partie d'essai exerce vraiment (vérification d'un changement du traducteur : PR 40).
void shader_servi(const ShaderMod* sm, const std::string& label) {
    static const bool actif = getenv("RECOMP_SHADER_USED") != nullptr;
    if (!actif || !sm || sm->servi) return;
    sm->servi = true;
    HLOG("watch", "frame %llu: shader %s first used by '%s'", (unsigned long long)g.cur_frame + 1, sm->hash.c_str(),
         label.c_str());
}

// dessin ou calcul ignoré : compté par image ; chaque couple (cause, programme) est journalisé une fois
void skip(const char* why, const std::string& label) {
    g.frame_skipped++;
    static std::set<std::string> seen;
    if (seen.size() < 512 && seen.insert(std::string(why) + "|" + label).second)
        HLOG("vk", "draw skipped (%s): '%s'", why, label.c_str());
}

// RECOMP_SKIP=motif1,motif2 (diagnostic) : ignore les dessins et calculs dont l'étiquette du programme
// contient un des motifs, ou dont un shader a cette empreinte (ex. « volumetric_fog », « 24be96fb87506555 »).
bool user_skip(const std::string& label, const ShaderMod* a, const ShaderMod* b = nullptr) {
    static const std::vector<std::string> pats = [] {
        std::vector<std::string> v;
        if (const char* e = getenv("RECOMP_SKIP")) {
            std::string s(e), cur;
            for (char c : s + ",") {
                if (c == ',') {
                    if (!cur.empty()) v.push_back(cur);
                    cur.clear();
                } else {
                    cur += c;
                }
            }
        }
        return v;
    }();
    for (auto& p : pats)
        if (label.find(p) != std::string::npos || (a && a->hash == p) || (b && b->hash == p)) return true;
    return false;
}

// RECOMP_DLSS_PROBE=1 (2026-11-12) : entrées de la passe taa_resolve (fragment 7d70390948abb483), point de branchement
// prévu d'un DLSS réel : textures de la banque 2 (+0x70 profondeur, +0x78 couleur, +0x80 historique, +0x88 vecteurs de
// mouvement : poignées 10 à 13 de l'étage des fragments), cibles, et mots 2-5, 10-11 et 19 de la banque 6 (taille d'un
// pixel, bornes UV, gigue, seuil). Une fois toutes les 60 images, dans le journal (« dlss »). Ne change rien au rendu.
void dlss_sonde(const nvn::GfxState& s, Image* const* rts, int nrt) {
    static const char* noms[4] = {"depth", "color", "history", "motion"};
    std::string l;
    char b[200];
    for (int k = 0; k < 4; k++) {
        const uint64_t h = s.tex[1][10 + k];
        const uint32_t tid = h & 0xfffff;
        nvn::TexDesc td;
        bool have = false;
        {
            std::lock_guard<std::mutex> lk(nvn::g_desc_lk);
            nvn::g_texpool.with_key(s.texpool, [&](const nvn::TexPool& p) {
                auto it = p.desc.find(tid);
                if (it != p.desc.end()) td = it->second, have = true;
            });
        }
        Image* im = have ? get_image(td.tex) : nullptr;
        if (im) snprintf(b, sizeof b, " %s %ux%u fmt %u (vk %d)", noms[k], im->w, im->h, im->nvnfmt, (int)im->fmt);
        else snprintf(b, sizeof b, " %s ? (handle %llx)", noms[k], (unsigned long long)h);
        l += b;
    }
    for (int i = 0; i < nrt && i < 2; i++)
        if (rts[i]) {
            snprintf(b, sizeof b, " | target %d %ux%u fmt %u", i, rts[i]->w, rts[i]->h, rts[i]->nvnfmt);
            l += b;
        }
    const nvn::Range& u = s.ubo[1][3];   // banque 6 = emplacement 3 de l'étage des fragments
    if (u.addr && u.size >= 80 && mem_valid(u.addr, 80)) {
        const float* f = (const float*)GPTR(u.addr);
        snprintf(b, sizeof b, " | bank 6: texel %g %g, uv max %g %g, jitter %g %g, w19 %g", f[2], f[3], f[4], f[5], f[10],
                 f[11], f[19]);
        l += b;
    }
    HLOG("dlss", "taa_resolve frame %llu:%s", (unsigned long long)g.cur_frame + 1, l.c_str());
}

// ================================================================ DLSS à la place de taa_resolve (2026-11-12)
// Avec dlss = dlss4 ou dlss45 (recomp.ini) sur une carte NVIDIA RTX, le dessin de taa_resolve (fragment
// 7d70390948abb483) est remplacé par :
//  1. passe avant (dlss_avant.comp) : couleur YCoCg du moteur → RVB (compressé), vecteurs de mouvement NDC → pixels ;
//  2. évaluation du DLSS (dlss.cpp) : RVB, profondeur matérielle de la passe qui a écrit les vecteurs (D32F_S8,
//     inversée), vecteurs, gigue de la banque 6 ; sortie RGBA16F à la taille des cibles ;
//  3. passe après (dlss_apres.comp) : historique du moteur (cible 1) et couleur linéaire, copiée dans la cible 0.
// La texture « profondeur » de taa_resolve n'est pas celle du matériel mais une distance linéaire (ssao_sao_z_input,
// R32F) : elle ne convient pas au DLSS. Si quelque chose ne colle pas (formats, tailles, profondeur introuvable) ou
// si NGX refuse, le dessin d'origine reste et le journal dit pourquoi (« dlss », une fois par raison).
struct DlssImage {
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView vue = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
};
struct DlssPasses {
    bool tente = false, ok = false;
    VkDescriptorSetLayout dsl[3] = {};   // passes : 0 avant, 1 après, 2 recomposition (dlss_composer.comp)
    VkPipelineLayout pl[3] = {};
    VkPipeline pipe[3] = {};
    VkSampler lineaire = VK_NULL_HANDLE;   // échantillonneur bilinéaire de la recomposition (comme upsample.frag)
    VkDescriptorPool pools[Vk::NSLOT] = {};   // jeux de descripteurs des deux passes, par emplacement de soumission
    DlssImage rvb, mv, sortie, lin;
    DlssImage hist;              // historique écrit par la passe après quand la cible 1 ne convient pas (voir dlss_taa)
    DlssImage base;              // super résolution : copie de la cible 0 de taa_resolve telle que dlss_taa l'a laissée
    bool dans_partage = false;   // RECOMP_DLSS_SPLIT : dessin d'origine en cours (pas de DLSS)
    // Super résolution : cible de upsample.frag (agrandissement du moteur) et taille de l'image qu'il agrandit, relevées à
    // son dernier dessin ; image (g.cur_frame + 1) du dernier DLSS en super résolution, dont lin garde la sortie.
    uint32_t up_w = 0, up_h = 0, up_src_w = 0, up_src_h = 0;
    uint64_t sr_image = 0, sr_copies = 0, up_image = 0;   // up_image : g.cur_frame + 1 du dernier relevé
    uint64_t base_image = 0, recompositions = 0;           // image de la dernière copie dans base ; recompositions
    // Caméra de chaque vue, relevée à la passe qui écrit ses vecteurs de mouvement (banque 7 du fragment du prepass,
    // f14dbbfacf9715f3) : matrice vue-projection de l'image (mots 32-47, par colonnes), celle que le jeu donne pour
    // l'image précédente (mots 96-111, base des vecteurs de mouvement), et la nôtre de l'image précédente. image :
    // g.cur_frame + 1 du relevé. Mot 434 : 1 si l'image précédente vaut (le prepass multiplie ses vecteurs de mouvement
    // par ce booléen), 0 au premier dessin d'un nouveau plan (vecteurs nuls). Une caméra par image de vecteurs de
    // mouvement : le jeu peut rendre plusieurs vues par image (Area 6 : une petite vue de 306×265 en plus de la scène).
    struct Camera {
        uint64_t image = 0, prec_image = 0;
        float vp[16] = {}, vp_jeu_prec[16] = {}, vp_prec[16] = {};
        uint32_t mot434 = 1;
        bool mot434_lu = false;
    };
    std::unordered_map<VkImage, Camera> cameras;
    // Vue principale : la plus grande des cibles de taa_resolve vues récemment (aire, image où elle a été vue). Le DLSS
    // ne prend qu'elle ; les vues plus petites gardent l'anticrénelage du jeu (une fonction DLSS par vue serait
    // recréée à chaque changement de vue).
    uint64_t vue_aire = 0, vue_image = 0;
    // images remplacées, détruites quand le GPU a fini la soumission indiquée (dlss_emplacement)
    std::vector<std::pair<uint64_t, DlssImage>> morts;
    uint64_t derniere = 0;   // g.cur_frame + 1 de la dernière évaluation (0 : aucune)
    int echecs = 0;          // évaluations ratées d'affilée
    uint64_t evals = 0, coupes = 0;   // évaluations ; historiques remis à zéro par le jeu (changements de plan)
    // image des vecteurs de mouvement → clé de la profondeur de la même passe ; taille → dernière profondeur D32F
    std::unordered_map<VkImage, uint64_t> mv_prof;
    std::unordered_map<uint64_t, uint64_t> prof_taille;
};
DlssPasses g_dl;
std::set<uint64_t> g_snap_coupes;   // RECOMP_DLSS_SNAP_CUTS : images à capturer après un changement de plan

// Matrices de la caméra d'une vue, au premier dessin de l'image dans sa passe des vecteurs de mouvement (image `mv`).
void dlss_camera(const nvn::GfxState& s, VkImage mv) {
    const uint64_t image = g.cur_frame + 1;
    DlssPasses::Camera& k = g_dl.cameras[mv];
    if (k.image == image) return;
    const nvn::Range& u = s.ubo[1][4];   // banque 7 de l'étage des fragments
    if (!u.addr || u.size < 112 * 4 || !mem_valid(u.addr, 112 * 4)) return;
    const float* f = (const float*)GPTR(u.addr);
    if (k.image) memcpy(k.vp_prec, k.vp, sizeof k.vp), k.prec_image = k.image;
    memcpy(k.vp, f + 32, sizeof k.vp);
    memcpy(k.vp_jeu_prec, f + 96, sizeof k.vp_jeu_prec);
    k.mot434 = 1;
    k.mot434_lu = u.size >= 435 * 4 && mem_valid(u.addr, 435 * 4);
    if (k.mot434_lu) memcpy(&k.mot434, f + 434, 4);
    k.image = image;
}

// Changement de plan (nouveau plan d'une cinématique, téléportation de la caméra) à cette image, d'après la caméra
// relevée par dlss_camera. Signal du jeu lui-même, relevé le 2026-11-12 sur 7 048 images de la cinématique d'ouverture
// (RECOMP_DLSS_PROBE=2) : le mot 434 tombe à 0 exactement aux 13 changements de plan (1 partout ailleurs), et la
// matrice « précédente » donnée par le jeu cesse alors d'être celle de l'image d'avant (identique au bit près sinon).
// Le prepass écrit alors des vecteurs de mouvement nuls : le DLSS, qui croyait l'image immobile, reprenait le plan
// précédent (images fantômes). Mesures journalisées en plus avec RECOMP_DLSS_PROBE=2 (matrices par colonnes : élément
// [colonne × 4 + ligne]) : rotation de la visée (ligne w) et saut du centre de la caméra (point que les lignes x, y et
// w envoient sur 0), comparé à son pas moyen récent.
bool dlss_coupe_camera(uint64_t image, const float* c, VkImage mv) {
    auto it = g_dl.cameras.find(mv);
    if (it == g_dl.cameras.end() || it->second.image != image) return false;   // caméra pas relevée à cette image
    const DlssPasses::Camera& cam = it->second;
    if (cam.prec_image + 1 != image) return cam.mot434_lu && cam.mot434 == 0;
    const float* m = cam.vp;
    const float* p = cam.vp_prec;
    float dp = 0, n = 1e-30f;
    for (int k = 0; k < 16; k++)
        dp = std::max(dp, fabsf(cam.vp_jeu_prec[k] - p[k])), n = std::max(n, fabsf(m[k]));
    dp /= n;
    auto visee = [](const float* v, float* f) {
        const float l = sqrtf(v[3] * v[3] + v[7] * v[7] + v[11] * v[11]) + 1e-30f;
        f[0] = v[3] / l, f[1] = v[7] / l, f[2] = v[11] / l;
    };
    float a[3], b[3];
    visee(m, a), visee(p, b);
    const float angle = acosf(std::clamp(a[0] * b[0] + a[1] * b[1] + a[2] * b[2], -1.f, 1.f)) * 57.29578f;
    auto centre = [](const float* v, double* o) {   // A · C = −t, lignes x, y, w
        const double A[3][3] = {{v[0], v[4], v[8]}, {v[1], v[5], v[9]}, {v[3], v[7], v[11]}};
        const double t[3] = {-(double)v[12], -(double)v[13], -(double)v[15]};
        const double det = A[0][0] * (A[1][1] * A[2][2] - A[1][2] * A[2][1]) -
                           A[0][1] * (A[1][0] * A[2][2] - A[1][2] * A[2][0]) +
                           A[0][2] * (A[1][0] * A[2][1] - A[1][1] * A[2][0]);
        if (fabs(det) < 1e-30) return false;
        for (int k = 0; k < 3; k++) {
            double B[3][3];
            memcpy(B, A, sizeof B);
            for (int r = 0; r < 3; r++) B[r][k] = t[r];
            o[k] = (B[0][0] * (B[1][1] * B[2][2] - B[1][2] * B[2][1]) - B[0][1] * (B[1][0] * B[2][2] - B[1][2] * B[2][0]) +
                    B[0][2] * (B[1][0] * B[2][1] - B[1][1] * B[2][0])) / det;
        }
        return true;
    };
    double cc[3], cp[3];
    double saut = 0;
    const bool centres = centre(m, cc) && centre(p, cp);
    if (centres) saut = sqrt((cc[0] - cp[0]) * (cc[0] - cp[0]) + (cc[1] - cp[1]) * (cc[1] - cp[1]) + (cc[2] - cp[2]) * (cc[2] - cp[2]));
    static double pas = 0;   // pas moyen récent du centre (moyenne glissante sur ≈ 16 images, hors coupes)
    const bool coupe = (cam.mot434_lu && cam.mot434 == 0) || dp > 1e-4f;
    static const bool sonde = getenv("RECOMP_DLSS_PROBE") && atoi(getenv("RECOMP_DLSS_PROBE")) == 2;
    if (sonde)
        HLOG("dlss", "camera frame %llu: rotation %.2f deg, jump %.4g (recent step %.4g), game prev vs our last %.3g, "
             "center %.4g %.4g %.4g, w13 %.3g, w434 0x%x%s", (unsigned long long)image, angle, saut, pas, dp,
             centres ? cc[0] : 0.0, centres ? cc[1] : 0.0, centres ? cc[2] : 0.0, c[13], cam.mot434, coupe ? " CUT" : "");
    if (centres && !coupe) pas = pas * (15.0 / 16.0) + saut / 16.0;
    return coupe;
}

// Plans proche et lointain et angle de vue vertical d'une matrice vue-projection du jeu (par colonnes, profondeur
// inversée : 1 au plan proche, 0 au plan lointain), pour le FSR d'AMD. La ligne w est l'axe de visée (longueur λ) ; la
// ligne z vaut k × ligne w + (0, 0, 0, B) : à la distance d de la caméra, z = k + B / (λ d). Rien d'écrit si la
// matrice ne se lit pas ainsi (projection orthographique, valeurs aberrantes) ; lointain infini si k est nul.
void dlss_plans_camera(const float* v, float* proche, float* loin, float* fov) {
    const double wx = v[3], wy = v[7], wz = v[11], ww = v[15];
    const double l2 = wx * wx + wy * wy + wz * wz;
    const double ly = sqrt((double)v[1] * v[1] + (double)v[5] * v[5] + (double)v[9] * v[9]);
    if (!(l2 > 1e-12) || !(ly > 1e-12)) return;
    const double l = sqrt(l2);
    const double k = (v[2] * wx + v[6] * wy + v[10] * wz) / l2;
    const double b = (v[14] - k * ww) / l;
    const double n = b / (1.0 - k);
    if (!(n > 1e-6) || !std::isfinite(n) || !(k < 0.5)) return;
    *proche = (float)n;
    *loin = k < -1e-9 ? (float)(-b / k) : INFINITY;
    *fov = (float)(2.0 * atan(l / ly));
}

// Échelle de la ligne Y d'une projection perspective ; 0 si l'angle ou la matrice n'est pas exploitable.
double fov_vp_factor(const float* v, int fov) {
    if (fov == 100) return 1.0;
    const double l = std::hypot((double)v[3], v[7], v[11]);
    const double ly = std::hypot((double)v[1], v[5], v[9]);
    if (!std::isfinite(l) || !std::isfinite(ly) || l <= 1e-6 || ly <= 1e-6) return 0.0;
    const double native = l / ly;   // tan(demi-angle vertical), comme dlss_plans_camera
    const double half = std::atan(native) * (fov / 100.0);
    if (half >= std::acos(0.0)) return 0.0;   // ne pas franchir le pôle de tan ni retourner l'image
    return native / std::tan(half);
}

// Banque caméra commune aux deux étages ; deux entrées gardent aussi deux liaisons distinctes en cache.
// Un même tampon invité peut être modifié en place : comparer tout le contenu, pas seulement les VP.
void patch_fov_bank(uint64_t addr, int fov, VkDescriptorBufferInfo& bi) {
    struct Copie {
        uint64_t gen = 0, addr = 0, off = 0;
        int fov = 100;
        std::vector<uint8_t> raw;
    };
    static Copie copies[2];
    static unsigned suivante = 0;
    const auto* guest = (const uint8_t*)GPTR(addr);
    for (const Copie& c : copies) {
        if (c.gen == g_banques_gen && c.addr == addr && c.raw.size() == bi.range && c.fov == fov &&
            !memcmp(c.raw.data(), guest, bi.range)) {
            bi = {g.ring, c.off, bi.range};
            return;
        }
    }
    // Un débordement de ring_take écraserait les constantes d'anciens dessins de cette soumission.
    if (((g.ringoff + 255) & ~255ull) + bi.range > g.ringsize) return;
    float vp[16];
    memcpy(vp, guest + 32 * sizeof(float), sizeof vp);
    const double factor = fov_vp_factor(vp, fov);
    if (!(factor > 0.0) || !std::isfinite(factor)) return;

    float prev_vp[16];
    memcpy(prev_vp, guest + 96 * sizeof(float), sizeof prev_vp);
    const double prev_factor = fov_vp_factor(prev_vp, fov);
    Copie& c = copies[suivante];
    suivante ^= 1;
    c.raw.assign(guest, guest + bi.range);
    c.gen = g_banques_gen, c.addr = addr, c.fov = fov;
    c.off = ring_take(bi.range);
    auto* words = (float*)(g.ringptr + c.off);
    memcpy(words, c.raw.data(), bi.range);
    // Ligne Y entière (translation comprise), sans toucher à la gigue appliquée dans les shaders.
    for (int i : {17, 21, 25, 29, 33, 37, 41, 45}) words[i] *= factor;
    if (prev_factor > 0.0 && std::isfinite(prev_factor))
        for (int i : {97, 101, 105, 109}) words[i] *= prev_factor;
    bi = {g.ring, c.off, bi.range};
}

void dlss_detruire(DlssImage& d) {
    if (d.vue) vkDestroyImageView(g.dev, d.vue, nullptr);
    if (d.img) vkDestroyImage(g.dev, d.img, nullptr);
    if (d.mem) vkFreeMemory(g.dev, d.mem, nullptr);
    d = DlssImage{};
}

// Début d'un enregistrement (begin_frame) : jeux de descripteurs de l'emplacement remis à zéro, et ménage de ce que le
// DLSS a remplacé (images, fonctions NGX) une fois que le GPU a fini les soumissions qui pouvaient encore s'en servir.
void dlss_emplacement(int slot) {
    if (g_dl.pools[slot]) vkResetDescriptorPool(g.dev, g_dl.pools[slot], 0);
    if (g_dl.morts.empty() && !dlss::pret()) return;
    const uint64_t fini = gpu_done_serial();
    if (fini == ~0ull) return;   // périphérique perdu : ne plus rien libérer
    for (size_t i = 0; i < g_dl.morts.size();) {
        if (g_dl.morts[i].first > fini) {
            i++;
            continue;
        }
        dlss_detruire(g_dl.morts[i].second);
        g_dl.morts.erase(g_dl.morts.begin() + (std::ptrdiff_t)i);
    }
    dlss::menage(fini);
}

bool dlss_passes() {
    if (g_dl.tente) return g_dl.ok;
    g_dl.tente = true;
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(g.dev, &si, nullptr, &g_dl.lineaire) != VK_SUCCESS) return false;
    for (int k = 0; k < 3; k++) {
        // avant : 2 textures + 2 images ; après : 1 texture + 2 images ; recomposition : 2 textures échantillonnées + 1 image
        const int n = k == 0 ? 4 : 3, ntex = k == 0 ? 2 : k == 1 ? 1 : 2;
        const VkDescriptorType tex = k == 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        VkDescriptorSetLayoutBinding b[4] = {};
        for (int i = 0; i < n; i++)
            b[i] = {(uint32_t)i, i < ntex ? tex : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = (uint32_t)n;
        li.pBindings = b;
        if (vkCreateDescriptorSetLayout(g.dev, &li, nullptr, &g_dl.dsl[k]) != VK_SUCCESS) return false;
        VkPushConstantRange pc{VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &g_dl.dsl[k];
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &pc;
        if (vkCreatePipelineLayout(g.dev, &pli, nullptr, &g_dl.pl[k]) != VK_SUCCESS) return false;
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = k == 0 ? sizeof DLSS_AVANT_SPV : k == 1 ? sizeof DLSS_APRES_SPV : sizeof DLSS_COMPOSER_SPV;
        mi.pCode = k == 0 ? DLSS_AVANT_SPV : k == 1 ? DLSS_APRES_SPV : DLSS_COMPOSER_SPV;
        VkShaderModule m = VK_NULL_HANDLE;
        if (vkCreateShaderModule(g.dev, &mi, nullptr, &m) != VK_SUCCESS) return false;
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main",
                    nullptr};
        ci.layout = g_dl.pl[k];
        const VkResult r = vkCreateComputePipelines(g.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &g_dl.pipe[k]);
        vkDestroyShaderModule(g.dev, m, nullptr);
        if (r != VK_SUCCESS) return false;
    }
    for (auto& p : g_dl.pools) {
        VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 12}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 20},
                                      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8}};
        VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pci.maxSets = 12;
        pci.poolSizeCount = 3;
        pci.pPoolSizes = ps;
        if (vkCreateDescriptorPool(g.dev, &pci, nullptr, &p) != VK_SUCCESS) return false;
    }
    g_dl.ok = true;
    return true;
}

// Numéro de la soumission qui contiendra les commandes enregistrées maintenant (voir drop_images).
uint64_t dlss_serie() { return g.submitted + (g.recording ? 1 : 0); }

bool dlss_image(DlssImage& d, uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags u) {
    if (d.img && d.w == w && d.h == h && d.fmt == f) return true;
    if (d.img) {   // des commandes enregistrées mais pas encore exécutées peuvent encore s'en servir : plus tard
        g_dl.morts.emplace_back(dlss_serie(), d);
        d = DlssImage{};
    }
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = f;
    ci.extent = {w, h, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = u;
    if (vkCreateImage(g.dev, &ci, nullptr, &d.img) != VK_SUCCESS) return false;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(g.dev, d.img, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(g.dev, &ai, nullptr, &d.mem) != VK_SUCCESS) {
        vkDestroyImage(g.dev, d.img, nullptr);
        d.img = VK_NULL_HANDLE;
        return false;
    }
    vkBindImageMemory(g.dev, d.img, d.mem, 0);
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = d.img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = f;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(g.dev, &vi, nullptr, &d.vue) != VK_SUCCESS) return false;
    d.w = w, d.h = h, d.fmt = f;
    return true;
}

// image Vulkan d'une poignée de texture du jeu (pool de textures de l'état)
Image* image_poignee(const nvn::GfxState& s, uint64_t h) {
    const uint32_t tid = h & 0xfffff;
    nvn::TexDesc td;
    bool have = false;
    {
        std::lock_guard<std::mutex> lk(nvn::g_desc_lk);
        nvn::g_texpool.with_key(s.texpool, [&](const nvn::TexPool& p) {
            auto it = p.desc.find(tid);
            if (it != p.desc.end()) td = it->second, have = true;
        });
    }
    return have ? get_image(td.tex) : nullptr;
}

VkImageMemoryBarrier2 barriere_image(VkImage img, VkImageAspectFlags asp, VkPipelineStageFlags2 ss, VkAccessFlags2 sa,
                                     VkPipelineStageFlags2 ds, VkAccessFlags2 da, VkImageLayout avant,
                                     VkImageLayout apres) {
    VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    ib.srcStageMask = ss, ib.srcAccessMask = sa, ib.dstStageMask = ds, ib.dstAccessMask = da;
    ib.oldLayout = avant, ib.newLayout = apres;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = img;
    ib.subresourceRange = {asp, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    return ib;
}
// barrières d'images, plus (memoire) une barrière mémoire : toutes les écritures précédentes → lectures du calcul
void barrieres_images(const VkImageMemoryBarrier2* b, uint32_t n, bool memoire = false) {
    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = memoire ? 1 : 0;
    di.pMemoryBarriers = &mb;
    di.imageMemoryBarrierCount = n;
    di.pImageMemoryBarriers = b;
    vkCmdPipelineBarrier2(g.cb, &di);
}

void draw_verrouille(const DrawCall& d, DrawTimer& dtm);

// Remplace le dessin de taa_resolve par le DLSS. Faux : le dessin d'origine suit (le jeu garde son anticrénelage).
// RECOMP_DLSS_SPLIT=1 (essais) : écran partagé sur la même image, anticrénelage du jeu à gauche (son dessin d'origine,
// avec son propre historique), DLSS à droite (moitié droite de sa sortie copiée par-dessus).
bool dlss_taa(const DrawCall& d, const nvn::GfxState& s, Image* const* rts, int nrt) {
    static const bool partage = getenv("RECOMP_DLSS_SPLIT") != nullptr;
    if (!dlss_passes()) {
        dlss::couper("compute passes not created");
        return false;
    }
    auto refus = [](const char* raison) {
        static std::set<std::string> vus;
        if (vus.size() < 16 && vus.insert(raison).second) HLOG("dlss", "taa_resolve kept: %s", raison);
        return false;
    };
    if (nrt < 2 || !rts[0] || !rts[1]) return refus("targets missing");
    Image* coul = image_poignee(s, s.tex[1][11]);   // poignées de la banque 2 : +0x78 couleur, +0x88 vecteurs
    Image* mv = image_poignee(s, s.tex[1][13]);
    if (!coul || !mv) return refus("color or motion vectors not found");
    Image* prof = nullptr;
    if (auto it = g_dl.mv_prof.find(mv->img); it != g_dl.mv_prof.end()) prof = get_image(it->second);
    if (!prof || !is_depth(prof->fmt) || prof->w != mv->w || prof->h != mv->h) {
        prof = nullptr;
        if (auto it = g_dl.prof_taille.find((uint64_t)mv->w << 32 | mv->h); it != g_dl.prof_taille.end())
            prof = get_image(it->second);
    }
    if (!prof || !is_depth(prof->fmt) || prof->w != mv->w || prof->h != mv->h)
        return refus("hardware depth of the motion vectors' pass not found");
    if (coul->fmt != VK_FORMAT_R16G16B16A16_UNORM || mv->fmt != VK_FORMAT_R16G16_SNORM ||
        rts[1]->fmt != VK_FORMAT_R16G16B16A16_UNORM || !rts[1]->storage || is_depth(rts[0]->fmt) ||
        is_compressed(rts[0]->fmt) || coul->layers != 1 || mv->layers != 1 || rts[0]->layers != 1 ||
        rts[1]->layers != 1 || s.rt_level[0] || s.rt_level[1] || s.rt_layer[0] || s.rt_layer[1])
        return refus("unexpected formats");
    const uint32_t ow = rts[0]->w, oh = rts[0]->h;   // cibles de taa_resolve : taille du rendu 3D
    if (rts[1]->w != ow || rts[1]->h != oh) return refus("targets of different sizes");
    // Super résolution (rendu 3D sous 100 %) : quand upsample.frag agrandit ensuite cette sortie (relevé à son dernier
    // dessin), le DLSS sort directement à la taille de sa cible, et dlss_agrandir remplace ce dessin par une copie.
    const bool sr = g_dl.up_src_w == ow && g_dl.up_src_h == oh && g_dl.up_w > ow && g_dl.up_h > oh;
    const uint32_t sw = sr ? g_dl.up_w : ow, sh = sr ? g_dl.up_h : oh;   // taille de sortie du DLSS
    // Vue principale seulement (DlssPasses::vue_aire) : la plus grande cible de taa_resolve vue dans les 300 dernières
    // images. Une vue de moins de la moitié de cette aire (Area 6 : 306×265 en plus de la scène) garde l'anticrénelage
    // du jeu : avec une seule fonction DLSS, elle était recréée à chaque changement de vue, deux fois par image.
    const uint64_t aire = (uint64_t)ow * oh;
    if (aire > g_dl.vue_aire || g.cur_frame + 1 > g_dl.vue_image + 300) g_dl.vue_aire = aire;
    if (aire * 2 < g_dl.vue_aire) return refus("smaller secondary view: the game's anti-aliasing is kept for it");
    g_dl.vue_image = g.cur_frame + 1;
    // Super résolution demandée (Qualité à Ultra performances) : attendre de connaître l'agrandissement du moteur
    // (upsample.frag, relevé à son premier dessin) plutôt que de créer une fonction DLAA remplacée aussitôt.
    if (dlss::echelle_dlss() > 0 && !sr) return refus("super resolution: the game's upscale pass not seen yet");
    // banque 6 : bornes UV de la zone rendue dans les entrées (mots 4-5), gigue en UV des entrées (10-11, y de signe
    // opposé), compression de la couleur (mot 14, bit 0 : x / (1 + x), sinon racine carrée)
    const nvn::Range& u = s.ubo[1][3];
    if (!u.addr || u.size < 80 || !mem_valid(u.addr, 80)) return refus("constants (bank 6) not readable");
    float c[20];
    memcpy(c, (const void*)GPTR(u.addr), sizeof c);
    uint32_t mot14;
    memcpy(&mot14, (const uint8_t*)GPTR(u.addr) + 56, 4);
    if (!(c[4] > 0 && c[4] <= 1.0001f && c[5] > 0 && c[5] <= 1.0001f)) return refus("UV bounds invalid");
    const uint32_t rw = std::min<uint32_t>((uint32_t)lroundf(c[4] * coul->w), std::min(coul->w, mv->w));
    const uint32_t rh = std::min<uint32_t>((uint32_t)lroundf(c[5] * coul->h), std::min(coul->h, mv->h));
    if (rw > ow || rh > oh || rw < 32 || rh < 32) return refus("render size larger than the output or too small");
    // RECOMP_DLSS_JITTER_FLIP, RECOMP_DLSS_MV_FLIP (essais) : 1 inverse x, 2 inverse y
    static const int inv_gigue = getenv("RECOMP_DLSS_JITTER_FLIP") ? atoi(getenv("RECOMP_DLSS_JITTER_FLIP")) : 0;
    static const int inv_mv = getenv("RECOMP_DLSS_MV_FLIP") ? atoi(getenv("RECOMP_DLSS_MV_FLIP")) : 0;
    end_render();
    const VkImageUsageFlags u_es = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!dlss_image(g_dl.rvb, rw, rh, VK_FORMAT_R16G16B16A16_SFLOAT, u_es) ||
        !dlss_image(g_dl.mv, rw, rh, VK_FORMAT_R16G16_SFLOAT, u_es) ||
        !dlss_image(g_dl.sortie, sw, sh, VK_FORMAT_R16G16B16A16_SFLOAT, u_es) ||
        !dlss_image(g_dl.lin, sw, sh, VK_FORMAT_R16G16B16A16_SFLOAT,
                    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ||
        ((partage || sr) && !dlss_image(g_dl.hist, sw, sh, VK_FORMAT_R16G16B16A16_UNORM, VK_IMAGE_USAGE_STORAGE_BIT))) {
        dlss::couper("video memory refused for its images");
        return false;
    }
    // Historique écrit par la passe après : dans la cible 1 du jeu (son anticrénelage peut reprendre à tout moment), ou
    // dans une image à part en écran partagé (le jeu garde le sien) et en super résolution (cible 1 plus petite).
    const bool hist_a_part = partage || sr;
    const VkImage hist_img = hist_a_part ? g_dl.hist.img : rts[1]->img;
    const VkImageView hist_vue = hist_a_part ? g_dl.hist.vue : rts[1]->view;
    VkDescriptorSet sets[2] = {};
    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = g_dl.pools[g.slot];
    dai.descriptorSetCount = 2;
    dai.pSetLayouts = g_dl.dsl;
    if (vkAllocateDescriptorSets(g.dev, &dai, sets) != VK_SUCCESS) return refus("descriptor sets exhausted");
    const VkDescriptorImageInfo ii[7] = {
        {VK_NULL_HANDLE, coul->view, VK_IMAGE_LAYOUT_GENERAL},     {VK_NULL_HANDLE, mv->view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, g_dl.rvb.vue, VK_IMAGE_LAYOUT_GENERAL},   {VK_NULL_HANDLE, g_dl.mv.vue, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, g_dl.sortie.vue, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, hist_vue, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, g_dl.lin.vue, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet w[7];
    for (int i = 0; i < 7; i++) {
        const bool avant = i < 4;
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[i].dstSet = sets[avant ? 0 : 1];
        w[i].dstBinding = (uint32_t)(avant ? i : i - 4);
        w[i].descriptorCount = 1;
        w[i].descriptorType = (avant ? i < 2 : i == 4) ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w[i].pImageInfo = &ii[i];
    }
    vkUpdateDescriptorSets(g.dev, 7, w, 0, nullptr);
    g_fw.desc_writes += 7;
    constexpr VkImageAspectFlags COUL = VK_IMAGE_ASPECT_COLOR_BIT;
    constexpr VkPipelineStageFlags2 CALCUL = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, TOUT = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                    COPIE = VK_PIPELINE_STAGE_2_TRANSFER_BIT, RIEN = VK_PIPELINE_STAGE_2_NONE;
    constexpr VkAccessFlags2 ECRIT = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, LIT = VK_ACCESS_2_SHADER_READ_BIT,
                             MEM = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    // 1. passe avant
    VkImageMemoryBarrier2 b[4];
    b[0] = barriere_image(g_dl.rvb.img, COUL, RIEN, 0, CALCUL, ECRIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    b[1] = barriere_image(g_dl.mv.img, COUL, RIEN, 0, CALCUL, ECRIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    barrieres_images(b, 2, true);
    vkCmdBindPipeline(g.cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_dl.pipe[0]);
    bind_desc_tracked(VK_PIPELINE_BIND_POINT_COMPUTE, g_dl.pl[0], 0, 1, &sets[0]);
    const struct {
        float echelle_mv[2];
        int32_t taille[2];
    } pc0 = {{-0.5f * (float)rw * (inv_mv & 1 ? -1.f : 1.f), 0.5f * (float)rh * (inv_mv & 2 ? -1.f : 1.f)},
             {(int32_t)rw, (int32_t)rh}};
    vkCmdPushConstants(g.cb, g_dl.pl[0], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc0, &pc0);
    vkCmdDispatch(g.cb, (rw + 7) / 8, (rh + 7) / 8, 1);
    g_fw.dispatches++;
    // 2. DLSS : entrées en lecture, sortie en écriture (états demandés par NGX)
    b[0] = barriere_image(g_dl.rvb.img, COUL, CALCUL, ECRIT, CALCUL, LIT, VK_IMAGE_LAYOUT_GENERAL,
                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    b[1] = barriere_image(g_dl.mv.img, COUL, CALCUL, ECRIT, CALCUL, LIT, VK_IMAGE_LAYOUT_GENERAL,
                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    b[2] = barriere_image(prof->img, prof->aspect, TOUT, VK_ACCESS_2_MEMORY_WRITE_BIT, CALCUL, LIT,
                          VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    b[3] = barriere_image(g_dl.sortie.img, COUL, RIEN, 0, CALCUL, LIT | ECRIT, VK_IMAGE_LAYOUT_UNDEFINED,
                          VK_IMAGE_LAYOUT_GENERAL);
    barrieres_images(b, 4);
    dlss::Evaluation e;
    e.couleur = {g_dl.rvb.img, g_dl.rvb.vue, VK_FORMAT_R16G16B16A16_SFLOAT, COUL, rw, rh};
    e.vecteurs = {g_dl.mv.img, g_dl.mv.vue, VK_FORMAT_R16G16_SFLOAT, COUL, rw, rh};
    e.profondeur = {prof->img, prof->view, prof->fmt, VK_IMAGE_ASPECT_DEPTH_BIT, prof->w, prof->h};
    e.sortie = {g_dl.sortie.img, g_dl.sortie.vue, VK_FORMAT_R16G16B16A16_SFLOAT, COUL, sw, sh};
    e.rw = rw, e.rh = rh;
    // gigue : la couleur rendue est décalée de (c10, −c11) en UV des entrées (taa_resolve la relit à uv + ce décalage)
    e.gigue[0] = c[10] * (float)coul->w * (inv_gigue & 1 ? -1.f : 1.f);
    e.gigue[1] = -c[11] * (float)coul->h * (inv_gigue & 2 ? -1.f : 1.f);
    const uint64_t image = g.cur_frame + 1;
    e.compression = mot14 & 1 ? 1 : 2;
    if (auto it = g_dl.cameras.find(mv->img); it != g_dl.cameras.end() && it->second.image == image)
        dlss_plans_camera(it->second.vp, &e.proche, &e.loin, &e.fov);
    const bool creation = !dlss::fonction_prete(rw, rh, sw, sh);
    // Remise à zéro de l'historique : création, reprise après une pause du rendu 3D, ou changement de plan (caméra qui
    // saute d'une image à l'autre, dlss_coupe_camera). Le TAA du jeu s'en passe (il borne l'historique au voisinage de
    // l'image courante) ; sans elle, le DLSS mélangeait quelques images le plan précédent au suivant (images fantômes).
    // RECOMP_DLSS_NO_CUT_RESET=1 (essais) : sans cette remise à zéro, comme avant ; RECOMP_DLSS_SNAP_CUTS=n : instantanés
    // des images 0, 1, 2 et 4 après chacun des n premiers changements de plan (avec RECOMP_SNAPSHOT_DIR).
    static const bool sans_coupe = getenv("RECOMP_DLSS_NO_CUT_RESET") != nullptr;
    static const long snap_coupes = getenv("RECOMP_DLSS_SNAP_CUTS") ? atol(getenv("RECOMP_DLSS_SNAP_CUTS")) : 0;
    const bool coupe = dlss_coupe_camera(image, c, mv->img);
    e.reset = creation || !g_dl.derniere || image > g_dl.derniere + 4 || (coupe && !sans_coupe);
    if (coupe) {
        if (g_dl.coupes < 12) HLOG("dlss", "camera cut: history reset (frame %llu)", (unsigned long long)image);
        if ((long)g_dl.coupes < snap_coupes)
            for (uint64_t k : {0, 1, 2, 4}) g_snap_coupes.insert(image + k);
        g_dl.coupes++;
    }
    if (creation) rt_stall_begin();   // création : quelques centaines de ms, hors du temps du jeu
    const bool ok = dlss::evaluer(g.cb, e, dlss_serie());
    if (creation) rt_stall_end();
    g.dyn = Vk::Dyn{};   // NGX et le FSR enregistrent leurs propres commandes : état dynamique des dessins à redonner
    b[0] = barriere_image(prof->img, prof->aspect, CALCUL, LIT, TOUT, MEM, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_IMAGE_LAYOUT_GENERAL);
    if (!ok) {
        barrieres_images(b, 1);
        if (++g_dl.echecs >= 3) dlss::couper("3 evaluations failed in a row");
        return false;
    }
    // 3. passe après : historique (cible 1) et couleur linéaire
    b[1] = barriere_image(g_dl.sortie.img, COUL, CALCUL, ECRIT | VK_ACCESS_2_SHADER_WRITE_BIT, CALCUL, LIT,
                          VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
    b[2] = barriere_image(g_dl.lin.img, COUL, RIEN, 0, CALCUL, ECRIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    b[3] = barriere_image(hist_img, COUL, hist_a_part ? RIEN : TOUT, hist_a_part ? 0 : MEM, CALCUL, ECRIT,
                          hist_a_part ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
    barrieres_images(b, 4);
    vkCmdBindPipeline(g.cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_dl.pipe[1]);
    bind_desc_tracked(VK_PIPELINE_BIND_POINT_COMPUTE, g_dl.pl[1], 0, 1, &sets[1]);
    const struct {
        int32_t taille[2];
        uint32_t reinhard, rien;
    } pc1 = {{(int32_t)sw, (int32_t)sh}, mot14 & 1u, 0};
    vkCmdPushConstants(g.cb, g_dl.pl[1], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc1, &pc1);
    vkCmdDispatch(g.cb, (sw + 7) / 8, (sh + 7) / 8, 1);
    g_fw.dispatches++;
    if (partage) {   // écran partagé : dessin d'origine (anticrénelage du jeu) dans les deux cibles, DLSS à droite
        g_dl.dans_partage = true;
        DrawTimer dtm;
        draw_verrouille(d, dtm);
        g_dl.dans_partage = false;
        end_render();
    }
    // 4. couleur linéaire → cible 0 (RGBA8 sRGB, sans écriture possible par un shader de calcul) : copie qui encode. En
    // super résolution, réduite à la taille du rendu (filtre linéaire) pour qui relirait la cible 0 ; c'est upsample.frag,
    // remplacé par dlss_agrandir, qui reçoit la sortie pleine taille. En écran partagé et super résolution, la cible 0
    // garde l'anticrénelage du jeu : le partage se fait à l'agrandissement.
    b[0] = barriere_image(g_dl.lin.img, COUL, CALCUL, ECRIT, COPIE, VK_ACCESS_2_TRANSFER_READ_BIT,
                          VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
    b[1] = barriere_image(rts[0]->img, COUL, TOUT, MEM, COPIE, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_GENERAL,
                          VK_IMAGE_LAYOUT_GENERAL);
    barrieres_images(b, 2);
    if (!(sr && partage)) {
        VkImageBlit bl{};
        const int32_t x0 = partage ? (int32_t)(ow / 2) : 0;
        bl.srcSubresource = {COUL, 0, 0, 1};
        bl.srcOffsets[0] = {x0, 0, 0};   // écran partagé : seulement sans super résolution (mêmes tailles)
        bl.srcOffsets[1] = {(int32_t)sw, (int32_t)sh, 1};
        bl.dstSubresource = {COUL, 0, 0, 1};
        bl.dstOffsets[0] = {x0, 0, 0};
        bl.dstOffsets[1] = {(int32_t)ow, (int32_t)oh, 1};
        vkCmdBlitImage(g.cb, g_dl.lin.img, VK_IMAGE_LAYOUT_GENERAL, rts[0]->img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl,
                       sr ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    }
    // 5. super résolution : copie de la cible 0 telle qu'elle est maintenant (sortie du DLSS réduite, ou anticrénelage
    // du jeu en écran partagé), pour que dlss_agrandir reconnaisse ce que le jeu y dessinera encore d'ici
    // l'agrandissement (le viseur) et le reprenne de son image (dlss_composer.comp).
    bool base_ok = false;
    if (sr && dlss_image(g_dl.base, ow, oh, rts[0]->fmt, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        b[0] = barriere_image(rts[0]->img, COUL, TOUT, MEM, COPIE, VK_ACCESS_2_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL,
                              VK_IMAGE_LAYOUT_GENERAL);
        b[1] = barriere_image(g_dl.base.img, COUL, RIEN, 0, COPIE, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                              VK_IMAGE_LAYOUT_GENERAL);
        barrieres_images(b, 2);
        VkImageCopy cp{};
        cp.srcSubresource = cp.dstSubresource = {COUL, 0, 0, 1};
        cp.extent = {ow, oh, 1};
        vkCmdCopyImage(g.cb, rts[0]->img, VK_IMAGE_LAYOUT_GENERAL, g_dl.base.img, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
        base_ok = true;
    }
    barrier_all();
    g_dl.base_image = base_ok ? image : 0;
    g_dl.sr_image = sr ? image : 0;
    g_dl.derniere = image;
    g_dl.echecs = 0;
    if (g_dl.evals++ == 0)
        HLOG("dlss", "first frame through %s: %s (color compression: %s)", dlss::technique(), dlss::description(),
             (mot14 & 1) ? "x/(1+x)" : "square root");
    return true;
}

// upsample.frag (fragment 45f8409ea692850d), rendu 3D sous 100 % : un seul échantillon bilinéaire de la sortie de
// taa_resolve (poignée +0x70 de la banque 2, coordonnées × mots 8-9 de la banque 6), vers la cible de la taille de
// l'écran, avant l'interface ; avec le bit 0x80 du mot 10, le shader encode lui-même en sRGB. Sa cible et sa source sont
// relevées pour dlss_taa (taille de sortie de la super résolution) ; quand le DLSS vient de produire cette image en
// super résolution, le dessin est remplacé par la copie de sa sortie (en écran partagé : moitié droite par-dessus le
// dessin d'origine). Faux : le dessin d'origine suit.
bool dlss_agrandir(const DrawCall& d, const nvn::GfxState& s, Image* const* rts, int nrt) {
    static const bool partage = getenv("RECOMP_DLSS_SPLIT") != nullptr;
    if (nrt < 1 || !rts[0]) return false;
    Image* src = image_poignee(s, s.tex[1][10]);
    if (!src) return false;
    // une petite vue agrandie à part ne remplace pas le relevé de l'agrandissement de la scène (vue principale)
    const uint64_t aire = (uint64_t)rts[0]->w * rts[0]->h, aire_up = (uint64_t)g_dl.up_w * g_dl.up_h;
    if (aire * 2 < aire_up && g.cur_frame + 1 <= g_dl.up_image + 300) return false;
    g_dl.up_w = rts[0]->w, g_dl.up_h = rts[0]->h, g_dl.up_src_w = src->w, g_dl.up_src_h = src->h;
    g_dl.up_image = g.cur_frame + 1;
    if (g_dl.sr_image != g.cur_frame + 1 || g_dl.lin.w != rts[0]->w || g_dl.lin.h != rts[0]->h) return false;
    const nvn::Range& u = s.ubo[1][3];
    uint32_t mot10 = 0;
    if (u.addr && u.size >= 44 && mem_valid(u.addr, 44)) memcpy(&mot10, (const uint8_t*)GPTR(u.addr) + 40, 4);
    if ((mot10 & 0x80) || rts[0]->fmt != VK_FORMAT_R8G8B8A8_SRGB || s.rt_level[0] || s.rt_layer[0] ||
        rts[0]->layers != 1) {
        static bool dit = false;
        if (!dit) dit = true, HLOG("dlss", "upsample kept (target format %d, word 10 = 0x%x)", (int)rts[0]->fmt, mot10);
        return false;
    }
    if (partage) {
        g_dl.dans_partage = true;
        DrawTimer dtm;
        draw_verrouille(d, dtm);
        g_dl.dans_partage = false;
    }
    end_render();
    constexpr VkImageAspectFlags COUL = VK_IMAGE_ASPECT_COLOR_BIT;
    constexpr VkPipelineStageFlags2 TOUT = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, COPIE = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    constexpr VkAccessFlags2 MEM = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    VkImageMemoryBarrier2 b[2];
    // Recomposition (dlss_composer.comp) : ce que le jeu a encore dessiné dans la cible de taa_resolve depuis le DLSS
    // (le viseur de l'Arwing…) est repris de son image agrandie en bilinéaire, comme upsample.frag le ferait.
    float echelle[2] = {1.f, 1.f};   // mots 8-9 de la banque 6 : bornes UV de la source (1 avec le bit 0x100 du mot 10)
    if (!(mot10 & 0x100) && u.addr && u.size >= 40 && mem_valid(u.addr, 40)) memcpy(echelle, (const uint8_t*)GPTR(u.addr) + 32, 8);
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (g_dl.base_image == g.cur_frame + 1 && g_dl.base.w == src->w && g_dl.base.h == src->h && echelle[0] > 0 &&
        echelle[0] <= 1.0001f && echelle[1] > 0 && echelle[1] <= 1.0001f) {
        VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dai.descriptorPool = g_dl.pools[g.slot];
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &g_dl.dsl[2];
        if (vkAllocateDescriptorSets(g.dev, &dai, &set) != VK_SUCCESS) set = VK_NULL_HANDLE;
    }
    if (set) {
        const VkDescriptorImageInfo ii[3] = {{g_dl.lineaire, src->view, VK_IMAGE_LAYOUT_GENERAL},
                                             {g_dl.lineaire, g_dl.base.vue, VK_IMAGE_LAYOUT_GENERAL},
                                             {VK_NULL_HANDLE, g_dl.lin.vue, VK_IMAGE_LAYOUT_GENERAL}};
        VkWriteDescriptorSet wr[3];
        for (int i = 0; i < 3; i++) {
            wr[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            wr[i].dstSet = set;
            wr[i].dstBinding = (uint32_t)i;
            wr[i].descriptorCount = 1;
            wr[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            wr[i].pImageInfo = &ii[i];
        }
        vkUpdateDescriptorSets(g.dev, 3, wr, 0, nullptr);
        g_fw.desc_writes += 3;
        b[0] = barriere_image(g_dl.lin.img, COUL, TOUT, MEM, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                              VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                              VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        barrieres_images(b, 1, true);   // + toutes les écritures (cible du jeu, copie base) → lectures du calcul
        vkCmdBindPipeline(g.cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_dl.pipe[2]);
        bind_desc_tracked(VK_PIPELINE_BIND_POINT_COMPUTE, g_dl.pl[2], 0, 1, &set);
        const struct {
            int32_t taille[2];
            float echelle_uv[2];
        } pc = {{(int32_t)g_dl.lin.w, (int32_t)g_dl.lin.h}, {echelle[0], echelle[1]}};
        vkCmdPushConstants(g.cb, g_dl.pl[2], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
        vkCmdDispatch(g.cb, (g_dl.lin.w + 7) / 8, (g_dl.lin.h + 7) / 8, 1);
        g_fw.dispatches++;
        if (g_dl.recompositions++ == 0)
            HLOG("dlss", "what the game draws after taa_resolve (crosshair...) is taken back from its image");
    }
    b[0] = barriere_image(g_dl.lin.img, COUL, TOUT, MEM, COPIE, VK_ACCESS_2_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL,
                          VK_IMAGE_LAYOUT_GENERAL);
    b[1] = barriere_image(rts[0]->img, COUL, TOUT, MEM, COPIE, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_GENERAL,
                          VK_IMAGE_LAYOUT_GENERAL);
    barrieres_images(b, 2);
    const uint32_t w = rts[0]->w, h = rts[0]->h;
    const int32_t x0 = partage ? (int32_t)(w / 2) : 0;
    VkImageBlit bl{};
    bl.srcSubresource = bl.dstSubresource = {COUL, 0, 0, 1};
    bl.srcOffsets[0] = bl.dstOffsets[0] = {x0, 0, 0};
    bl.srcOffsets[1] = bl.dstOffsets[1] = {(int32_t)w, (int32_t)h, 1};
    vkCmdBlitImage(g.cb, g_dl.lin.img, VK_IMAGE_LAYOUT_GENERAL, rts[0]->img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl,
                   VK_FILTER_NEAREST);
    barrier_all();
    if (g_dl.sr_copies++ == 0)
        HLOG("dlss", "the game's upscale (upsample.frag) replaced by the %s output: %s", dlss::technique(),
             dlss::description());
    return true;
}

// Programmes résolus par clé de programme NVN (voir draw) : version, copie du programme, shaders trouvés
struct ProgResolu {
    uint32_t version = 0;
    nvn::ProgramInfo info;
    ShaderMod* vs = nullptr;
    ShaderMod* fs = nullptr;
};
std::unordered_map<uint64_t, ProgResolu> g_progs;

void draw(const DrawCall& d) {
    DrawTimer dtm;
    g_dn++;
    std::lock_guard<std::mutex> lk(g_vk_lk);
    draw_verrouille(d, dtm);
}
// corps de draw, verrou pris (rappelé aussi par dlss_taa pour la comparaison en écran partagé)
// ---- RECOMP_VB_VRAM=1 : sommets et index lus en mémoire vidéo (2b ; désactivé par défaut tant qu'il est à l'essai).
// Mesuré (2026-11-16, runs 7 et 8) : le GPU lit les sommets et les index dans la mémoire du jeu importée, donc dans la
// RAM du PC à travers le PCIe ; les passes limitées par les sommets (ombres, personnages animés) y plafonnaient à
// 0,3-1 G sommets/s, et allaient 3 à 8 fois plus vite sur une copie en mémoire vidéo. Une copie faite une fois pour
// toutes fige les tampons que le jeu réécrit (clignotements), et un filtre par contenu sur de grandes plages n'en
// gardait presque rien (run 9 : 3 Mo copiés). Ici, la mémoire du jeu est suivie par morceaux de 64 Ko, dans des
// cellules de 32 Mo alignées (une copie en mémoire vidéo par cellule) :
//   * un dessin dit les octets qu'il lit (index : count × taille ; sommets : bornes des index, mises en cache, ou
//     first + count ; flux par instance : base_instance + instances). Tous propres : il lit la copie ; sinon il lit
//     l'import comme avant, et les morceaux qui manquent sont demandés ;
//   * en tête du tampon de commandes suivant (begin_frame), les morceaux demandés passent en lecture seule
//     (VirtualProtect) puis sont copiés depuis l'import (vkCmdCopyBuffer), par suites ;
//   * une écriture du jeu ou du runtime dans un morceau protégé faute (vbw_faute, gestionnaire de host_main.cpp) :
//     le morceau repasse en lecture-écriture, sa copie est périmée, les dessins relisent l'import jusqu'à la copie
//     suivante. Écritures sans faute : noyau (ReadFile, IPC : mem_ensure), remappage (mem_commit_lazy, mem_decommit),
//     données de textures rendues (mem_release), copies GPU (CopyBufferToBuffer), tampons de stockage des calculs à
//     mémoire globale : vbw_ecriture. Pools libérés : vbw_oublie. Fenêtres des calculs : copiées (RECOMP_VB_VRAM_CALC=0 : jamais) ;
//   * un morceau réécrit trois fois de suite moins de 30 images après sa copie est « chaud » (tampon dynamique) :
//     laissé sur l'import pendant 1200 images ;
//   * la protection n'est posée que garde du noyau libre (aucun ReadFile en cours dans la mémoire du jeu).
// RECOMP_VB_VRAM_MO : plafond de mémoire vidéo (2048 Mo par défaut, soit 64 cellules).
constexpr uint64_t VBW_CELL = 32ull << 20, VBW_P = 64ull << 10;
constexpr uint32_t VBW_NP = (uint32_t)(VBW_CELL / VBW_P);
enum : uint8_t { VW_ABSENT, VW_DEMANDE, VW_PROPRE, VW_SALE, VW_CHAUD };
struct VbCell {
    uint64_t base = 0;
    VkBuffer b = VK_NULL_HANDLE;
    VkDeviceMemory m = VK_NULL_HANDLE;
    uint8_t st[VBW_NP] = {};
    uint8_t coups[VBW_NP] = {};      // réécritures de suite peu après une copie
    uint32_t gen[VBW_NP] = {};       // réécritures (cache des bornes d'index)
    uint32_t copie[VBW_NP] = {};     // image de la dernière copie
    uint32_t attente[VBW_NP] = {};   // chaud ou refusé : pas redemandé avant cette image
    std::atomic<uint64_t> propre[VBW_NP / 64] = {};   // copie à jour et protégée : lu sans verrou par les dessins
};
SRWLOCK g_vbw_lk = SRWLOCK_INIT;   // états des morceaux (fil de rendu, gestionnaire d'exceptions, noyau)
std::map<uint64_t, VbCell*> g_vbw;   // par base ; insertion par le fil de rendu seul, verrou tenu
std::atomic<int> g_vbw_n{0};
std::atomic<uint32_t> g_vbw_img{0};
std::vector<uint64_t> g_vbw_dem;   // morceaux demandés (fil de rendu)
thread_local bool t_vbw_muet = false;   // import d'une fenêtre : mem_ensure n'écrit rien
std::atomic<uint64_t> g_vbw_fautes{0}, g_vbw_ecrits{0}, g_vbw_chauds{0};
uint64_t g_vbw_copie = 0, g_vbw_servis = 0, g_vbw_repli = 0, g_vbw_refus = 0, g_vbw_hors = 0, g_vbw_reportes = 0;
// liaisons restées sur l'import, par raison : bornes des index inconnues (index pas encore copiés), plage qui touche
// un morceau chaud, refusé (fenêtre de calcul, hors import), pas encore copié (demandé)
uint64_t g_vbw_r_bornes = 0, g_vbw_r_chaud = 0, g_vbw_r_refus = 0, g_vbw_r_attente = 0;
struct VbIdx { uint32_t count = 0, isz = 0; uint64_t gsum = 0; uint32_t mn = 0, mx = 0; };
std::unordered_map<uint64_t, VbIdx> g_vbw_idx;

bool vbv_actif() {
#ifdef _WIN32
    static const bool on = settings().vertex_buffers_vram;   // recomp.ini ou RECOMP_VB_VRAM
#else
    // Linux : toujours désactivé. Le suivi protège les morceaux en écriture et compte sur le gestionnaire de fautes
    // pour les rendre ; celui de Linux ne le fait pas, et la première écriture du jeu plantait à l'écran titre.
    static const bool on = [] {
        if (settings().vertex_buffers_vram) HLOG("vk", "vertex_buffers_vram ignored: not supported on Linux");
        return false;
    }();
#endif
    return on;
}

inline void vbw_bit(VbCell& c, uint32_t i, bool on) {
    const uint64_t m = 1ull << (i & 63);
    if (on) c.propre[i >> 6].fetch_or(m, std::memory_order_release);
    else c.propre[i >> 6].fetch_and(~m, std::memory_order_release);
}

bool vbw_propres(const VbCell& c, uint32_t i0, uint32_t i1) {   // [i0, i1]
    for (uint32_t w = i0 >> 6; w <= (i1 >> 6); w++) {
        uint64_t m = ~0ull;
        if (w == (i0 >> 6)) m &= ~0ull << (i0 & 63);
        if (w == (i1 >> 6)) m &= ~0ull >> (63 - (i1 & 63));
        if ((c.propre[w].load(std::memory_order_acquire) & m) != m) return false;
    }
    return true;
}

// [i0, i1) de la cellule, verrou tenu : morceaux protégés rendus en lecture-écriture ; nouvel état VW_SALE (écrits
// sans faute) ou VW_ABSENT (mémoire libérée)
void vbw_marquer_cellule(VbCell& c, uint32_t i0, uint32_t i1, uint8_t nouvel) {
    DWORD av = 0;
    for (uint32_t i = i0; i < i1;) {
        if (c.st[i] != VW_PROPRE) {
            if (nouvel == VW_ABSENT && c.st[i] != VW_DEMANDE) c.st[i] = VW_ABSENT, c.coups[i] = 0, c.attente[i] = 0;
            i++;
            continue;
        }
        uint32_t j = i;
        while (j < i1 && c.st[j] == VW_PROPRE) j++;
        if (!VirtualProtect((void*)GPTR(c.base + i * VBW_P), (j - i) * VBW_P, PAGE_READWRITE, &av))
            for (uint32_t k = i; k < j; k++)   // une partie n'est plus engagée : le reste quand même
                VirtualProtect((void*)GPTR(c.base + k * VBW_P), VBW_P, PAGE_READWRITE, &av);
        for (uint32_t k = i; k < j; k++) {
            c.st[k] = nouvel;
            c.gen[k]++;
            vbw_bit(c, k, false);
        }
        i = j;
    }
}

void vbw_marquer(uint64_t addr, uint64_t size, uint8_t nouvel) {
    if (!size || !g_vbw_n.load(std::memory_order_acquire)) return;
    const uint64_t fin = addr + size;
    AcquireSRWLockExclusive(&g_vbw_lk);
    for (auto it = g_vbw.lower_bound(addr & ~(VBW_CELL - 1)); it != g_vbw.end() && it->first < fin; ++it) {
        VbCell& c = *it->second;
        const uint32_t i0 = addr > c.base ? (uint32_t)((addr - c.base) / VBW_P) : 0;
        const uint32_t i1 = (uint32_t)std::min<uint64_t>(VBW_NP, (fin - c.base + VBW_P - 1) / VBW_P);
        vbw_marquer_cellule(c, i0, i1, nouvel);
    }
    ReleaseSRWLockExclusive(&g_vbw_lk);
}

void vbw_ecriture(uint64_t addr, uint64_t size) {
    if (t_vbw_muet || !g_vbw_n.load(std::memory_order_acquire)) return;
    g_vbw_ecrits++;
    vbw_marquer(addr, size, VW_SALE);
}

void vbw_oublie(uint64_t base, uint64_t size) { vbw_marquer(base, size, VW_ABSENT); }

bool vbw_faute(uint64_t addr) {
    if (!g_vbw_n.load(std::memory_order_acquire)) return false;
    thread_local uint64_t der = 0;
    thread_local int rep = 0;
    const uint64_t page = addr & ~0xfffull;
    bool ok = false;
    AcquireSRWLockExclusive(&g_vbw_lk);
    auto it = g_vbw.find(addr & ~(VBW_CELL - 1));
    if (it != g_vbw.end()) {
        VbCell& c = *it->second;
        const uint32_t i = (uint32_t)((addr - c.base) / VBW_P);
        DWORD av = 0;
        if (c.st[i] == VW_PROPRE) {
            ok = VirtualProtect((void*)GPTR(c.base + i * VBW_P), VBW_P, PAGE_READWRITE, &av) != 0;
            c.gen[i]++;
            vbw_bit(c, i, false);
            c.st[i] = ok ? VW_SALE : VW_ABSENT;
            if (ok) {
                g_vbw_fautes++;
                const uint32_t img = g_vbw_img.load(std::memory_order_relaxed);
                if (img - c.copie[i] < 30) {
                    if (++c.coups[i] >= 3) {
                        c.st[i] = VW_CHAUD;
                        c.attente[i] = img + 1200;
                        c.coups[i] = 0;
                        g_vbw_chauds++;
                    }
                } else {
                    c.coups[i] = 0;
                }
            }
            der = page, rep = 0;
        } else if (page != der || rep < 2) {
            // déjà rendu en écriture par un autre fil au même instant : l'instruction reprend (deux fois au plus :
            // une page qui faute encore est protégée par autre chose, mem_fault s'en occupe)
            rep = page == der ? rep + 1 : 1;
            der = page;
            ok = VirtualProtect((void*)GPTR(c.base + i * VBW_P), VBW_P, PAGE_READWRITE, &av) != 0;
        }
    }
    ReleaseSRWLockExclusive(&g_vbw_lk);
    return ok;
}

VbCell* vbw_cellule(uint64_t cb) {
    auto it = g_vbw.find(cb);
    if (it != g_vbw.end()) return it->second;
    static const uint64_t plafond =
        (uint64_t)std::max(32, settings().vertex_buffers_vram_mb) << 20;   // recomp.ini ou RECOMP_VB_VRAM_MO
    if ((g_vbw.size() + 1) * VBW_CELL > plafond) return nullptr;
    VbCell* c = new VbCell;
    c->base = cb;
    AcquireSRWLockExclusive(&g_vbw_lk);
    g_vbw[cb] = c;
    ReleaseSRWLockExclusive(&g_vbw_lk);
    g_vbw_n.store((int)g_vbw.size(), std::memory_order_release);
    return c;
}

// Copie à lier pour lire [lo, hi) d'un tampon qui commence à `addr` (décalage de liaison). Faux : lire l'import ;
// les morceaux qui manquent sont demandés pour le tampon de commandes suivant.
bool vbw_lier(uint64_t addr, uint64_t lo, uint64_t hi, VkBuffer* b, uint64_t* off) {
    if (hi <= lo || addr > lo) return false;
    const uint64_t cb = lo & ~(VBW_CELL - 1);
    if (((hi - 1) & ~(VBW_CELL - 1)) != cb || (addr & ~(VBW_CELL - 1)) != cb) {
        g_vbw_hors++, g_vbw_repli++;
        return false;
    }
    VbCell* c = vbw_cellule(cb);
    if (!c) {
        g_vbw_repli++, g_vbw_r_refus++;
        return false;
    }
    const uint32_t i0 = (uint32_t)((lo - cb) / VBW_P), i1 = (uint32_t)((hi - 1 - cb) / VBW_P);
    if (c->b && vbw_propres(*c, i0, i1)) {
        *b = c->b, *off = addr - cb;
        g_vbw_servis++;
        return true;
    }
    g_vbw_repli++;
    const uint32_t img = (uint32_t)g.cur_frame;
    bool chaud = false, refuse = false;
    AcquireSRWLockExclusive(&g_vbw_lk);
    for (uint32_t i = i0; i <= i1; i++) {
        uint8_t& e = c->st[i];
        if ((e == VW_ABSENT || e == VW_CHAUD) && (int32_t)(img - c->attente[i]) < 0) {
            (e == VW_CHAUD ? chaud : refuse) = true;
            continue;
        }
        if (e == VW_ABSENT || e == VW_SALE || e == VW_CHAUD) {
            e = VW_DEMANDE;
            g_vbw_dem.push_back(cb + i * VBW_P);
        }
    }
    ReleaseSRWLockExclusive(&g_vbw_lk);
    (chaud ? g_vbw_r_chaud : refuse ? g_vbw_r_refus : g_vbw_r_attente)++;
    return false;
}

// Plus petit et plus grand index de [addr, addr + count × isz) (valeur de redémarrage exclue), quand ces index sont
// déjà copiés et protégés : en cache tant qu'aucun de leurs morceaux n'a été réécrit. Faux : bornes inconnues.
bool vbw_index_bornes(uint64_t addr, uint32_t count, uint32_t isz, uint32_t* mn, uint32_t* mx) {
    if (!count || (isz != 2 && isz != 4)) return false;
    const uint64_t fin = addr + (uint64_t)count * isz, cb = addr & ~(VBW_CELL - 1);
    if (((fin - 1) & ~(VBW_CELL - 1)) != cb) return false;
    auto it = g_vbw.find(cb);
    if (it == g_vbw.end() || !it->second->b) return false;
    const VbCell& c = *it->second;
    const uint32_t i0 = (uint32_t)((addr - cb) / VBW_P), i1 = (uint32_t)((fin - 1 - cb) / VBW_P);
    if (!vbw_propres(c, i0, i1)) return false;
    uint64_t gs = 0;
    for (uint32_t i = i0; i <= i1; i++) gs += c.gen[i];
    auto e = g_vbw_idx.find(addr);
    if (e != g_vbw_idx.end() && e->second.count == count && e->second.isz == isz && e->second.gsum == gs) {
        *mn = e->second.mn, *mx = e->second.mx;
        return true;
    }
    uint32_t a = UINT32_MAX, z = 0;
    if (isz == 2) {
        const uint16_t* p = (const uint16_t*)GPTR(addr);
        for (uint32_t k = 0; k < count; k++)
            if (p[k] != 0xffff) a = std::min<uint32_t>(a, p[k]), z = std::max<uint32_t>(z, p[k]);
    } else {
        const uint32_t* p = (const uint32_t*)GPTR(addr);
        for (uint32_t k = 0; k < count; k++)
            if (p[k] != 0xffffffffu) a = std::min(a, p[k]), z = std::max(z, p[k]);
    }
    if (a > z || !vbw_propres(c, i0, i1)) return false;   // réécrits pendant la lecture : pas de cache
    if (g_vbw_idx.size() > 200000) g_vbw_idx.clear();
    g_vbw_idx[addr] = {count, isz, gs, a, z};
    *mn = a, *mx = z;
    return true;
}

// Flux de sommets `st` du dessin : copie en mémoire vidéo si les octets lus y sont à jour.
bool vbw_flux(const nvn::GfxState& s, uint32_t st, const DrawCall& d, int64_t vmin, int64_t vmax, VkBuffer* b,
              uint64_t* o) {
    const uint64_t addr = s.vb[st].addr, size = s.vb[st].size;
    const uint64_t stride = st < (uint32_t)s.nstream ? s.streams[st][0] : 0;
    const bool inst = st < (uint32_t)s.nstream && s.streams[st][1];
    int64_t e0 = vmin, e1 = vmax;
    if (inst) e0 = d.base_instance, e1 = (int64_t)d.base_instance + std::max(1u, d.instances) - 1;
    if (e0 < 0 || e1 < e0) {   // index pas encore copiés (ou réécrits) : bornes inconnues, flux lu sur l'import
        g_vbw_r_bornes++, g_vbw_repli++;
        return false;
    }
    uint64_t lo = addr + (uint64_t)e0 * stride, hi = addr + ((uint64_t)e1 + 1) * stride + 64;   // + décalage d'attribut
    if (!stride) lo = addr, hi = addr + 64;
    if (size) hi = std::min(hi, addr + size);
    return vbw_lier(addr, lo, hi, b, o);
}

void vbw_bilan() {
    static uint64_t prochain = 600;
    if (g.cur_frame < prochain) return;
    prochain = g.cur_frame + 600;
    uint64_t propres = 0, sales = 0, chauds = 0, cellules = 0;
    for (auto& [cb, c] : g_vbw) {   // lecture sans verrou : ordre de grandeur
        if (c->b) cellules++;
        for (uint32_t i = 0; i < VBW_NP; i++) {
            const uint8_t e = c->st[i];
            propres += e == VW_PROPRE, sales += e == VW_SALE || e == VW_DEMANDE, chauds += e == VW_CHAUD;
        }
    }
    const uint64_t liaisons = g_vbw_servis + g_vbw_repli;
    HLOG("vk", "VB_VRAM: %llu cells (%.0f MB of video memory), %.0f MB copied and watched, %llu pieces waiting for a "
               "copy, %llu hot (left on the import); last 600 frames: %.0f MB copied, %llu write faults, %llu writes "
               "outside the processor, %.1f %% of the bindings from video memory (%llu on the import), %llu refused, "
               "%llu outside a cell, %llu protections postponed (kernel busy); left on the import because of: index bounds "
               "unknown %llu, hot pieces %llu, refused pieces %llu, not copied yet %llu",
         (unsigned long long)cellules, cellules * (VBW_CELL / 1048576.0), propres * (VBW_P / 1048576.0),
         (unsigned long long)sales, (unsigned long long)chauds, g_vbw_copie / 1048576.0,
         (unsigned long long)g_vbw_fautes.exchange(0), (unsigned long long)g_vbw_ecrits.exchange(0),
         liaisons ? 100.0 * g_vbw_servis / liaisons : 0.0, (unsigned long long)g_vbw_repli,
         (unsigned long long)g_vbw_refus, (unsigned long long)g_vbw_hors, (unsigned long long)g_vbw_reportes,
         (unsigned long long)g_vbw_r_bornes, (unsigned long long)g_vbw_r_chaud, (unsigned long long)g_vbw_r_refus,
         (unsigned long long)g_vbw_r_attente);
    g_vbw_copie = g_vbw_servis = g_vbw_repli = g_vbw_refus = g_vbw_hors = g_vbw_reportes = 0;
    g_vbw_r_bornes = g_vbw_r_chaud = g_vbw_r_refus = g_vbw_r_attente = 0;
}

// Tête d'un tampon de commandes (begin_frame, après la barrière) : morceaux demandés protégés puis copiés.
void vbw_copier() {
    g_vbw_img.store((uint32_t)g.cur_frame, std::memory_order_relaxed);
    vbw_bilan();
    if (g_vbw_dem.empty()) return;
    std::sort(g_vbw_dem.begin(), g_vbw_dem.end());
    g_vbw_dem.erase(std::unique(g_vbw_dem.begin(), g_vbw_dem.end()), g_vbw_dem.end());
    // sources, hors verrou (un import peut se faire ici : mem_ensure) ; tampons des cellules créés au besoin
    struct Src { uint64_t p; VbCell* c; VkBuffer buf; uint64_t base; };
    std::vector<Src> srcs;
    srcs.reserve(g_vbw_dem.size());
    for (uint64_t p : g_vbw_dem) {
        VbCell* c = g_vbw.find(p & ~(VBW_CELL - 1))->second;
        if (!c->b && !make_buffer(VBW_CELL, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                                VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                  VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &c->b, &c->m))
            c->b = VK_NULL_HANDLE;
        VkBuffer buf = VK_NULL_HANDLE;
        uint64_t base = 0;
        // Fenêtres des calculs : 9 des 26 fenêtres au run 10. Ce que les calculs écrivent par la mémoire globale
        // est déjà marqué par vbw_ecriture. RECOMP_VB_VRAM_CALC=0 :
        // fenêtres des calculs jamais copiées (le GPU pourrait y écrire ailleurs, par adresse).
        static const bool sans_calc = getenv("RECOMP_VB_VRAM_CALC") && atoi(getenv("RECOMP_VB_VRAM_CALC")) == 0;
        PoolBuf* pb = c->b ? find_import(p, VBW_P) : nullptr;
        if (pb && !(sans_calc && pb->calc) && p + VBW_P <= pb->base + pb->size) {
            buf = pb->buf, base = pb->base;
            if (sans_calc)
                for (const PoolBuf& q : g.pools)   // une fenêtre de calcul couvre ce morceau : le GPU peut y écrire
                    if (q.calc && q.base < p + VBW_P && p < q.base + q.size) buf = VK_NULL_HANDLE;
        }
        srcs.push_back({p, c, buf, base});
    }
    if (!mem_noyau_essayer()) {   // un ReadFile écrit peut-être dans ces pages : au tampon suivant
        g_vbw_reportes++;
        return;
    }
    std::map<std::pair<VkBuffer, VkBuffer>, std::vector<VkBufferCopy>> lots;
    const uint32_t img = (uint32_t)g.cur_frame;
    AcquireSRWLockExclusive(&g_vbw_lk);
    auto idx = [](const Src& s) { return (uint32_t)((s.p - s.c->base) / VBW_P); };
    for (size_t k = 0; k < srcs.size();) {
        VbCell& c = *srcs[k].c;
        const uint32_t ik = idx(srcs[k]);
        if (c.st[ik] != VW_DEMANDE) {   // oublié ou écrit entre-temps
            k++;
            continue;
        }
        if (!srcs[k].buf) {
            c.st[ik] = VW_ABSENT;
            c.attente[ik] = img + 600;
            g_vbw_refus++;
            k++;
            continue;
        }
        size_t j = k;
        while (j + 1 < srcs.size() && srcs[j + 1].c == srcs[k].c && srcs[j + 1].p == srcs[j].p + VBW_P &&
               srcs[j + 1].buf == srcs[k].buf && srcs[j + 1].base == srcs[k].base && c.st[idx(srcs[j + 1])] == VW_DEMANDE)
            j++;
        const uint64_t a = srcs[k].p, n = (j - k + 1) * VBW_P;
        DWORD av = 0;
        const bool ok = VirtualProtect((void*)GPTR(a), n, PAGE_READONLY, &av) != 0;
        for (size_t q = k; q <= j; q++) {
            const uint32_t i = idx(srcs[q]);
            if (ok) {
                c.st[i] = VW_PROPRE;
                c.copie[i] = img;
                vbw_bit(c, i, true);
            } else {
                c.st[i] = VW_ABSENT;
                c.attente[i] = img + 600;
                g_vbw_refus++;
            }
        }
        if (ok) {
            lots[{srcs[k].buf, c.b}].push_back({a - srcs[k].base, a - c.base, n});
            g_vbw_copie += n;
        }
        k = j + 1;
    }
    ReleaseSRWLockExclusive(&g_vbw_lk);
    mem_noyau_liberer();
    g_vbw_dem.clear();
    if (lots.empty()) return;
    for (auto& [bb, cps] : lots) vkCmdCopyBuffer(g.cb, bb.first, bb.second, (uint32_t)cps.size(), cps.data());
    barrier_all();   // copies finies avant les lectures de sommets et d'index qui suivent
}

// ---- précompilation parallèle des pipelines (revue agy) : clés/descripteurs canoniques partagés avec draw_verrouille.
// Le pré-balayage des lots Cmds (fil GPU) compile en parallèle les pipelines manquants avant le premier dessin qui les
// utilise, ce qui supprime les gels de compilation à froid en rafale (Corneria f28144 : 23 pipelines d'un coup).
struct PsoKey {
    uint64_t vs, fs;
    VkFormat rtf[8], dsf;
    uint8_t blend[8][8];
    uint32_t chmask, color, poly, nrt;
    uint8_t dsst[8];
    uint32_t attribs[32];
    uint32_t streams[32][2];
    uint32_t topo, origin;
};

struct PsoDesc {
    uint64_t kh = 0;
    VkShaderModule vs_mod = VK_NULL_HANDLE, fs_mod = VK_NULL_HANDLE;
    VkVertexInputAttributeDescription va[32]{};
    VkVertexInputBindingDescription vb[32]{};
    uint32_t nva = 0, nvb = 0;
    VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPolygonMode poly_mode = VK_POLYGON_MODE_FILL;
    bool neg_one = false, a2c = false;
    uint32_t nrt = 0;
    VkFormat rtf[8]{}, dsf = VK_FORMAT_UNDEFINED;
    VkPipelineColorBlendAttachmentState cba[8]{};
    std::string label, vs_hash;
};

template <class State>
PsoKey make_pso_key(const State& s, const ShaderMod* vs, const ShaderMod* fs,
                    const VkFormat (&rtf)[8], int nrt, VkFormat dsf, uint64_t prim) {
    PsoKey key{};
    key.vs = (uint64_t)vs->mod;
    key.fs = fs ? (uint64_t)fs->mod : 0;
    key.nrt = (uint32_t)nrt;
    for (int i = 0; i < nrt; i++) key.rtf[i] = rtf[i];
    key.dsf = dsf;
    const uint32_t active_mask = (nrt >= 8) ? 0xffffffffu : (nrt <= 0 ? 0u : ((1u << (4 * nrt)) - 1u));
    const uint32_t nrt_bits = (1u << nrt) - 1u;
    key.chmask = fs ? (s.chmask & active_mask) : 0;
    key.color = fs ? (s.color & nrt_bits) : 0;
    if (fs) {
        for (int i = 0; i < nrt; i++)
            if ((key.color >> i) & 1) memcpy(key.blend[i] + 1, s.blend[i] + 1, 6);
    }
    const uint32_t mode = (s.poly >> 16) & 0xff;
    key.poly = (mode <= 1) ? mode : 2u;
    key.dsst[0] = s.ms[1] ? 1 : 0;

    uint32_t used_streams = 0;
    for (int loc : vs->vin) {
        if (loc < 0 || loc >= 32) continue;
        key.attribs[loc] = loc < s.nattr ? s.attribs[loc] : 0;
        used_streams |= 1u << ((key.attribs[loc] >> 10) & 0x1f);
    }
    for (int st = 0; st < 32; st++) {
        if (!(used_streams & (1u << st))) continue;
        if (st < s.nstream) {
            key.streams[st][0] = s.streams[st][0];
            key.streams[st][1] = s.streams[st][1] ? 1u : 0u;
        }
    }
    key.topo = (uint32_t)topo(prim);
    key.origin = nvn::g_depth_zero_one ? 1u : 0u;
    return key;
}

// P1-T3 design v2 §4 / v3 E: one effective-mode mapping shared by PSO keys and pipeline creation.
// When fillModeNonSolid is effectively off (kosmickrisp policy clear), non-FILL modes clamp to FILL at
// the assignment sites, so keys and creation can never diverge on invisible requested-mode bits.
// Coarse emission accounting for now: global clamp counter + first-hit diagnosis. The design's full
// emission-time per-draw/per-ordinal accounting and taint fencing are T5-coupled and land with its
// column work — KK timing arms must not run before that exists.
VkPolygonMode clamp_polygon_mode(VkPolygonMode m, unsigned guest_mode) {
    if (m == VK_POLYGON_MODE_FILL || g_fill_mode_nonSolid) return m;
    if (g_poly_clamps.fetch_add(1, std::memory_order_relaxed) == 0)
        HLOG("vk", "polygon mode clamp: guest mode %u (%s) requested with fillModeNonSolid off — FILL substituted",
             guest_mode, m == VK_POLYGON_MODE_POINT ? "POINT" : "LINE");
    return VK_POLYGON_MODE_FILL;
}

template <class State>
PsoDesc make_pso_desc(uint64_t kh, const State& s, ShaderMod* vs, const ShaderMod* fs,
                      const VkFormat (&rtf)[8], int nrt, VkFormat dsf, uint64_t prim,
                      const std::string& label) {
    PsoDesc d{};
    d.kh = kh;
    d.vs_mod = vs->mod;
    d.fs_mod = fs ? fs->mod : VK_NULL_HANDLE;
    d.topology = topo(prim);
    const uint8_t mode = (s.poly >> 16) & 0xff;
    d.poly_mode = clamp_polygon_mode(mode == 0 ? VK_POLYGON_MODE_POINT : mode == 1 ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL, mode);
    d.neg_one = !nvn::g_depth_zero_one;
    d.a2c = s.ms[1] != 0;
    d.nrt = (uint32_t)nrt;
    for (int i = 0; i < nrt; i++) d.rtf[i] = rtf[i];
    d.dsf = dsf;
    d.label = label;
    d.vs_hash = vs->hash;

    uint32_t used_streams = 0;
    for (int loc : vs->vin) {
        if (loc < 0 || loc >= 32 || d.nva >= 32) continue;
        const uint32_t a = loc < s.nattr ? s.attribs[loc] : 0;
        VkFormat f = vertex_format(a & 0x3ff);
        if (f == VK_FORMAT_UNDEFINED) f = VK_FORMAT_R32G32B32A32_SFLOAT;
        const uint32_t stream = (a >> 10) & 0x1f;
        d.va[d.nva++] = {(uint32_t)loc, stream, f, a >> 15};
        used_streams |= 1u << stream;
    }
    for (uint32_t st = 0; st < 32 && d.nvb < 32; st++) {
        if (!(used_streams & (1u << st))) continue;
        const uint32_t stride = st < (uint32_t)s.nstream ? s.streams[st][0] : 0;
        const uint32_t div = st < (uint32_t)s.nstream ? s.streams[st][1] : 0;
        d.vb[d.nvb++] = {st, stride, div ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
    }
#ifdef __APPLE__
    {
        std::vector<uint32_t> entiers_ns, entiers_sg;
        for (uint32_t i = 0; i < d.nva; i++) {
            const int cl = format_entier_signe(d.va[i].format);
            if (cl == 1) entiers_ns.push_back(d.va[i].location);
            else if (cl == 2) entiers_sg.push_back(d.va[i].location);
        }
        if (!entiers_ns.empty() || !entiers_sg.empty()) {
            std::sort(entiers_ns.begin(), entiers_ns.end());
            entiers_ns.erase(std::unique(entiers_ns.begin(), entiers_ns.end()), entiers_ns.end());
            std::sort(entiers_sg.begin(), entiers_sg.end());
            entiers_sg.erase(std::unique(entiers_sg.begin(), entiers_sg.end()), entiers_sg.end());
            if (VkShaderModule variante = module_entiers(vs, entiers_ns, entiers_sg)) d.vs_mod = variante;
        }
    }
#endif
    for (int i = 0; i < nrt; i++) {
        const uint8_t* b = s.blend[i];
        VkPipelineColorBlendAttachmentState& c = d.cba[i];
        c.blendEnable = (fs && ((s.color >> i) & 1)) ? VK_TRUE : VK_FALSE;
        c.srcColorBlendFactor = bfac(b[1]);
        c.dstColorBlendFactor = bfac(b[2]);
        c.srcAlphaBlendFactor = bfac(b[3]);
        c.dstAlphaBlendFactor = bfac(b[4]);
        c.colorBlendOp = bop(b[5]);
        c.alphaBlendOp = bop(b[6]);
        c.colorWriteMask = fs ? ((s.chmask >> (4 * i)) & 0xf) : 0;
    }
    return d;
}

// Pipeline complet (pas de bibliothèques) : cull/sens/profondeur/stencil/biais sont dynamiques (DYN_STATES), donc
// absents d'ici — réglés après la liaison, comme dans draw_verrouille.
VkPipeline compile_pso_desc(const PsoDesc& d) {
    VkPipelineShaderStageCreateInfo stg[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                              {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    stg[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stg[0].module = d.vs_mod;
    stg[0].pName = "main";
    stg[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stg[1].module = d.fs_mod;
    stg[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = d.nvb;
    vi.pVertexBindingDescriptions = d.vb;
    vi.vertexAttributeDescriptionCount = d.nva;
    vi.pVertexAttributeDescriptions = d.va;

    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = d.topology;

    VkPipelineViewportDepthClipControlCreateInfoEXT dcc{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT};
    dcc.negativeOneToOne = d.neg_one;
    VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vps.viewportCount = 1;
    vps.scissorCount = 1;
    vps.pNext = g.depth_clip_control ? &dcc : nullptr;

    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.polygonMode = d.poly_mode;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    ms.alphaToCoverageEnable = d.a2c ? VK_TRUE : VK_FALSE;

    VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cbs.attachmentCount = d.nrt;
    cbs.pAttachments = d.cba;
    VkPipelineDynamicStateCreateInfo dy = dyn_info();

    VkPipelineRenderingCreateInfo pri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    pri.colorAttachmentCount = d.nrt;
    pri.pColorAttachmentFormats = d.rtf;
    pri.depthAttachmentFormat = d.dsf;
    pri.stencilAttachmentFormat = has_stencil(d.dsf) ? d.dsf : VK_FORMAT_UNDEFINED;

    VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gp.pNext = &pri;
    gp.stageCount = d.fs_mod ? 2 : 1;
    gp.pStages = stg;
    gp.pVertexInputState = &vi;
    gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vps;
    gp.pRasterizationState = &rs;
    gp.pMultisampleState = &ms;
    gp.pDepthStencilState = &dss;
    gp.pColorBlendState = &cbs;
    gp.pDynamicState = &dy;
    gp.layout = g.layout;

    VkPipeline pipe = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(g.dev, g.pcache, 1, &gp, nullptr, &pipe) != VK_SUCCESS) pipe = VK_NULL_HANDLE;
    return pipe;
}

// Format d'une cible en lecture seule (sans get_image ni création d'objet GPU) pour le pré-balayage.
VkFormat peek_rt_format(uint64_t texkey) {
    if (!texkey) return VK_FORMAT_UNDEFINED;
    if (auto it = g.images.find(texkey); it != g.images.end()) return it->second.fmt;
    if (auto al = g.alias.find(texkey); al != g.alias.end()) {
        if (auto ai = g.images.find(al->second); ai != g.images.end()) return ai->second.fmt;
    }
    nvn::Tex t;
    if (!nvn::g_tex.find_key(texkey, &t)) return VK_FORMAT_UNDEFINED;
    const VkFormat nf = nvn_format(t.b.format).vk;
    if (nf == VK_FORMAT_UNDEFINED) return VK_FORMAT_UNDEFINED;
    if (t.addr && !t.b.packaged) {
        if (auto bai = g.by_addr.find(t.addr); bai != g.by_addr.end()) {
            for (size_t ci = bai->second.size(); ci-- > 0;) {
                auto oit = g.images.find(bai->second[ci]);
                if (oit == g.images.end()) continue;
                const Image& o = oit->second;
                if (o.guest_w == (uint32_t)std::max(1, t.b.w) && o.guest_h == (uint32_t)std::max(1, t.b.h) &&
                    o.target == t.b.target && !o.packaged && same_layout(o.fmt, nf))
                    return o.fmt;
            }
        }
    }
    return nf;
}

// ---- manifeste de pipelines (pipelines.pso) : enregistre chaque pipeline complet rencontré (empreintes de shaders +
// état, sans poignées Vulkan qui changent d'une exécution à l'autre), et le rejoue au démarrage pour précompiler même
// les pipelines isolés (le lot parallèle ne couvre que les rafales ≥2). Élimine la saccade d'un miss seul en combat.
struct PsoRecord {
    char vs_hash[17] = {}, fs_hash[17] = {};
    uint64_t prim = 0;
    int32_t nrt = 0, nattr = 0, nstream = 0, pad = 0;
    VkFormat rtf[8] = {}, dsf = VK_FORMAT_UNDEFINED;
    uint8_t blend[8][8] = {};
    uint32_t chmask = 0xffffffffu, color = 0, poly = 0;
    uint8_t ms[4] = {};
    uint32_t attribs[32] = {};
    uint32_t streams[32][2] = {};
};
std::mutex g_pso_lk;
std::unordered_map<uint64_t, PsoRecord> g_pso_manifest;   // clé : empreinte stable du contenu (pas des poignées)
bool g_pso_dirty = false;
std::string pso_manifest_path() { return exe_dir() + "pipelines.pso"; }

template <class State>
void note_pso(uint64_t, const ShaderMod* vs, const ShaderMod* fs, const State& s,
              const VkFormat (&rtf)[8], int nrt, VkFormat dsf, uint64_t prim) {
    if (!vs || g.gpl) return;   // pipelines complets seulement (macOS sans bibliothèques GPL)
    PsoRecord r{};
    r.prim = prim; r.nrt = nrt; r.nattr = s.nattr; r.nstream = s.nstream;
    snprintf(r.vs_hash, sizeof r.vs_hash, "%s", vs->hash.c_str());
    if (fs) snprintf(r.fs_hash, sizeof r.fs_hash, "%s", fs->hash.c_str());
    for (int i = 0; i < 8; i++) r.rtf[i] = rtf[i];
    r.dsf = dsf;
    memcpy(r.blend, s.blend, sizeof r.blend);
    r.chmask = s.chmask; r.color = s.color; r.poly = s.poly;
    memcpy(r.ms, s.ms, sizeof r.ms);
    memcpy(r.attribs, s.attribs, sizeof r.attribs);
    memcpy(r.streams, s.streams, sizeof r.streams);
    const uint64_t sk = hash_bloc((const uint8_t*)&r, sizeof r);
    std::lock_guard<std::mutex> lk(g_pso_lk);
    if (g_pso_manifest.count(sk)) return;
    g_pso_manifest[sk] = r;
    g_pso_dirty = true;
}

void pso_manifest_write() {
    std::lock_guard<std::mutex> lk(g_pso_lk);
    if (!g_pso_dirty || g_pso_manifest.empty()) return;
    const std::string p = pso_manifest_path(), part = p + ".part";
    std::ofstream o(part, std::ios::binary | std::ios::trunc);
    if (!o) return;
    const uint32_t magic = 0x314f5350, ver = 1;   // « PSO1 »
    const uint32_t n = (uint32_t)g_pso_manifest.size();
    o.write((const char*)&magic, 4); o.write((const char*)&ver, 4); o.write((const char*)&n, 4);
    for (auto& [sk, r] : g_pso_manifest) o.write((const char*)&r, sizeof r);
    o.close();
    if (!o) return;
    remove(p.c_str());
    rename(part.c_str(), p.c_str());
    g_pso_dirty = false;
}

void replay_pso_manifest() {
    if (g.gpl || getenv("RECOMP_NO_PSO_MANIFEST")) return;   // sans GPL : pipelines complets précompilés ici
    std::vector<PsoRecord> recs;
    {
        std::ifstream f(pso_manifest_path(), std::ios::binary);
        if (!f) return;
        uint32_t magic = 0, ver = 0, n = 0;
        f.read((char*)&magic, 4); f.read((char*)&ver, 4); f.read((char*)&n, 4);
        if (magic != 0x314f5350 || ver != 1 || n > 100000) return;
        recs.resize(n);
        for (auto& r : recs) f.read((char*)&r, sizeof r);
        if (!f) return;
    }
    struct Job { PsoDesc desc; VkPipeline out = VK_NULL_HANDLE; };
    std::vector<Job> jobs;
    std::unordered_set<uint64_t> queued;
    for (PsoRecord& r : recs) {   // get_shader non réentrant : résolution séquentielle avant les ouvriers
        ShaderMod* vs = get_shader(r.vs_hash);
        ShaderMod* fs = r.fs_hash[0] ? get_shader(r.fs_hash) : nullptr;
        if (!vs) continue;
        PsoState s{};
        s.nrt = r.nrt; s.nattr = r.nattr; s.nstream = r.nstream;
        memcpy(s.blend, r.blend, sizeof s.blend);
        s.chmask = r.chmask; s.color = r.color; s.poly = r.poly;
        memcpy(s.ms, r.ms, sizeof s.ms);
        memcpy(s.attribs, r.attribs, sizeof s.attribs);
        memcpy(s.streams, r.streams, sizeof s.streams);
        const PsoKey key = make_pso_key(s, vs, fs, r.rtf, r.nrt, r.dsf, r.prim);
        const uint64_t kh = hash_bloc((const uint8_t*)&key, sizeof key);   // clé de CETTE exécution (poignées courantes)
        if (g.pipelines.count(kh) || !queued.insert(kh).second) continue;
        jobs.push_back({make_pso_desc(kh, s, vs, fs, r.rtf, r.nrt, r.dsf, r.prim, ""), VK_NULL_HANDLE});
    }
    if (jobs.empty()) return;
    const auto t0 = std::chrono::steady_clock::now();
    std::atomic<size_t> next{0};
    unsigned hc = std::thread::hardware_concurrency();
    unsigned nth = std::max(1u, std::min(8u, hc > 2 ? hc - 1 : 1u));
    if (const char* e = getenv("RECOMP_PRECOMPILE_FILS")) nth = (unsigned)std::max(1, std::min(16, atoi(e)));
    nth = (unsigned)std::min<size_t>(nth, jobs.size());
    {
        Blocage bl;
        auto work = [&] {
#ifdef __APPLE__
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
            for (size_t i; (i = next.fetch_add(1, std::memory_order_relaxed)) < jobs.size();)
                jobs[i].out = compile_pso_desc(jobs[i].desc);
        };
        std::vector<std::thread> th;
        th.reserve(nth - 1);
        for (unsigned t = 1; t < nth; t++) th.emplace_back(work);
        work();
        for (auto& t : th) t.join();
    }
    size_t ok = 0;
    for (Job& j : jobs) {
        g.pipelines[j.desc.kh] = j.out;
        if (j.out) ok++, g.pc_dirty++;
    }
    HLOG("vk", "PSO manifest replay: %zu/%zu pipelines precompiled in %.0f ms", ok, jobs.size(),
         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
}

size_t precompile_ops(const std::vector<const std::vector<nvn::Op>*>& batches, PsoState s) {
    if (batches.empty()) return 0;
    struct MesurePre {
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        ~MesurePre() { g_fw.pso_pre_ns += hz_ns(t0); }   // attente du verrou, balayage et compilation : tout est hors run_item
    } mesure_pre;
    std::lock_guard<std::mutex> lk(g_vk_lk);
    ensure_init();
    if (!g.ok) return 0;

    struct PsoJob { PsoDesc desc; VkPipeline out = VK_NULL_HANDLE; };
    std::vector<PsoJob> jobs;
    std::unordered_set<uint64_t> queued;

    VkFormat rtf[8]{}, dsf = VK_FORMAT_UNDEFINED;
    int nrt = 0;
    bool rt_dirty = true, st_dirty = true;
    uint64_t last_prim = ~0ull;
    ShaderMod *vs = nullptr, *fs = nullptr;
    std::string label;
    size_t scanned = 0;

    for (const std::vector<nvn::Op>* batch : batches) {
        if (!batch) { scanned++; continue; }
        bool stop_batch = false;
        for (const nvn::Op& o : *batch) {
            using OT = nvn::OpType;
            switch (o.t) {
            case OT::WaitSync:
                stop_batch = true;   // ne pas spéculer au-delà d'une attente jeu/GPU
                break;
            case OT::RenderTargets: {
                if (o.blob.size() < 8 * 9) break;
                const uint64_t* b = (const uint64_t*)o.blob.data();
                s.nrt = 0;
                for (int i = 0; i < 8; i++) {
                    s.rt[i] = (b[i] && mem_valid(b[i], 8)) ? nvn::obj_key(b[i]) : 0;
                    if (s.rt[i]) s.nrt = i + 1;
                }
                s.depth = (b[8] && mem_valid(b[8], 8)) ? nvn::obj_key(b[8]) : 0;
                rt_dirty = st_dirty = true;
                break;
            }
            case OT::BlendState:
                if (o.blob.size() >= 8) memcpy(s.blend[o.blob[0] & 7], o.blob.data(), 8), st_dirty = true;
                break;
            case OT::ChannelMaskState:
                if (o.blob.size() >= 4) memcpy(&s.chmask, o.blob.data(), 4), st_dirty = true;
                break;
            case OT::ColorState:
                if (o.blob.size() >= 4) memcpy(&s.color, o.blob.data(), 4), st_dirty = true;
                break;
            case OT::MultisampleState:
                if (o.blob.size() >= 4) memcpy(s.ms, o.blob.data(), 4), st_dirty = true;
                break;
            case OT::PolygonState:
                if (o.blob.size() >= 4) memcpy(&s.poly, o.blob.data(), 4), st_dirty = true;
                break;
            case OT::VertexAttribState:
                s.nattr = (int)std::min<uint64_t>(o.a[0], 32);
                if (o.blob.size() >= 4u * s.nattr) memcpy(s.attribs, o.blob.data(), 4 * s.nattr);
                st_dirty = true;
                break;
            case OT::VertexStreamState:
                s.nstream = (int)std::min<uint64_t>(o.a[0], 32);
                if (o.blob.size() >= 8u * s.nstream) memcpy(s.streams, o.blob.data(), 8 * s.nstream);
                st_dirty = true;
                break;
            case OT::Program:
                s.program = o.a[0];
                st_dirty = true;
                break;
            case OT::DrawArrays: case OT::DrawArraysInstanced:
            case OT::DrawElements: case OT::DrawElementsInstanced: {
                const uint64_t prim = o.a[0];
                if (!st_dirty && !rt_dirty && prim == last_prim) break;
                last_prim = prim;
                if (rt_dirty) {
                    rt_dirty = false;
                    nrt = s.nrt;
                    for (int i = 0; i < 8; i++) {
                        VkFormat f = i < s.nrt ? peek_rt_format(s.rt[i]) : VK_FORMAT_UNDEFINED;
                        rtf[i] = (f != VK_FORMAT_UNDEFINED && !is_compressed(f)) ? f : VK_FORMAT_UNDEFINED;
                    }
                    dsf = peek_rt_format(s.depth);
                }
                if (st_dirty) {
                    st_dirty = false;
                    vs = fs = nullptr;
                    uint32_t ver = 0;
                    if (!nvn::g_prog.with_key(s.program, [&](const nvn::ProgramInfo& p) { ver = p.version; })) break;
                    auto pr = g_progs.find(s.program);
                    if (pr != g_progs.end() && pr->second.version == ver) {
                        vs = pr->second.vs, fs = pr->second.fs, label = pr->second.info.label;
                    } else {
                        nvn::ProgramInfo pi;
                        if (!nvn::g_prog.find_key(s.program, &pi)) break;
                        bool bad = false;
                        for (auto& st : pi.stages) {
                            if (st.stage == 0) vs = get_shader(st.hash);
                            else if (st.stage == 1) fs = get_shader(st.hash);
                            else bad = true;
                        }
                        if (bad || !vs) { vs = fs = nullptr; break; }
                        ProgResolu& r = g_progs[s.program];
                        r.version = pi.version, r.info = pi, r.vs = vs, r.fs = fs;
                        label = r.info.label;
                    }
                }
                if (!vs || (g.gpl && fs) || user_skip(label, vs, fs)) break;
                const PsoKey key = make_pso_key(s, vs, fs, rtf, nrt, dsf, prim);
                const uint64_t kh = hash_bloc((const uint8_t*)&key, sizeof key);
                if (g.pipelines.count(kh) || !queued.insert(kh).second) break;
                jobs.push_back({make_pso_desc(kh, s, vs, fs, rtf, nrt, dsf, prim, label), VK_NULL_HANDLE});
                note_pso(kh, vs, fs, s, rtf, nrt, dsf, prim);
                break;
            }
            default:
                break;
            }
            if (stop_batch) break;
        }
        scanned++;
        if (stop_batch) break;
    }

    g_fw.pso_pre_calls++;
    g_fw.pso_pre_jobs += jobs.size();
    g_fw.pso_pre_scanned += scanned;
    if (jobs.size() < 2) return scanned;   // un seul pipeline manquant : draw_verrouille s'en charge sans surcoût thread

    const auto t0 = std::chrono::steady_clock::now();
    std::atomic<size_t> next{0};
    unsigned hc = std::thread::hardware_concurrency();
    unsigned nth = std::max(1u, std::min(8u, hc > 2 ? hc - 1 : 1u));
    if (const char* e = getenv("RECOMP_PRECOMPILE_FILS")) nth = (unsigned)std::max(1, std::min(16, atoi(e)));
    nth = (unsigned)std::min<size_t>(nth, jobs.size());

    {
        Blocage bl;   // un seul Blocage sur le fil GPU ; les ouvriers ne touchent ni g_gpu_phase ni g_vk_lk
        auto work = [&] {
#ifdef __APPLE__
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
            for (size_t i; (i = next.fetch_add(1, std::memory_order_relaxed)) < jobs.size();)
                jobs[i].out = compile_pso_desc(jobs[i].desc);
        };
        std::vector<std::thread> th;
        th.reserve(nth - 1);
        for (unsigned t = 1; t < nth; t++) th.emplace_back(work);
        work();
        for (auto& t : th) t.join();
    }

    size_t ok_n = 0;
    for (PsoJob& j : jobs) {
        g.pipelines[j.desc.kh] = j.out;
        if (j.out) ok_n++, g.pc_dirty++;
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (ms > 50.0)
        HLOG("vk", "parallel batch compiled %zu/%zu full pipelines on %u threads in %.0f ms (frame %llu)", ok_n,
             jobs.size(), nth, ms, (unsigned long long)g.cur_frame + 1);
    return scanned;
}

void draw_verrouille(const DrawCall& d, DrawTimer& dtm) {
    ensure_init();
    if (!g.ok) return;
    begin_frame();
    const auto& s = *d.st;
    // les effacements ne dépendent pas du programme lié (souvent un programme de calcul à ce moment :
    // ils étaient alors ignorés, et les cibles gardaient le contenu de l'image précédente)
    const bool clear = d.kind == DrawCall::ClearColor || d.kind == DrawCall::ClearDepth;
    // Programme résolu (2026-11-12) : retenu par clé de programme et version (nvnProgramSetShaders), avec ses shaders.
    // Copier le ProgramInfo à chaque dessin (vecteur, chaînes) puis chercher ses shaders par nom coûtait ≈ 0,3 µs par
    // dessin. Seuls les programmes complets sont retenus ; les autres passent par la copie comme avant.
    static const nvn::ProgramInfo prog_vide;
    const nvn::ProgramInfo* pp = &prog_vide;
    nvn::ProgramInfo prog_copie;
    ShaderMod* vs = nullptr;
    ShaderMod* fs = nullptr;
    if (!clear) {
        uint32_t version = 0;
        if (!nvn::g_prog.with_key(s.program, [&](const nvn::ProgramInfo& p) { version = p.version; })) return;
        auto pr = g_progs.find(s.program);
        if (pr != g_progs.end() && pr->second.version == version) {
            pp = &pr->second.info, vs = pr->second.vs, fs = pr->second.fs;
        } else {
            if (!nvn::g_prog.find_key(s.program, &prog_copie)) return;
            pp = &prog_copie;
            for (auto& st : prog_copie.stages) {
                if (st.stage == 0) vs = get_shader(st.hash);
                else if (st.stage == 1) fs = get_shader(st.hash);
                else { skip(st.stage == 5 ? "compute program bound" : "geometry/tessellation stage", prog_copie.label); return; }
                if ((st.stage == 0 && !vs) || (st.stage == 1 && !fs)) {
                    skip(st.stage == 0 ? "missing vertex shader" : "missing fragment shader", prog_copie.label);
                    return;
                }
            }
            if (!vs) {
                skip("no vertex shader", prog_copie.label);
                return;
            }
            ProgResolu& r = g_progs[s.program];
            r.version = prog_copie.version, r.info = prog_copie, r.vs = vs, r.fs = fs;
            pp = &r.info;
        }
        if (user_skip(pp->label, vs, fs)) {
            skip("RECOMP_SKIP", pp->label);
            return;
        }
    }
    const nvn::ProgramInfo& prog = *pp;
    // cibles
    Image* rts[8] = {};
    VkFormat rtf[8] = {};
    int nrt = 0;
    for (int i = 0; i < s.nrt; i++) {
        rts[i] = get_image(s.rt[i]);
        if (rts[i] && is_compressed(rts[i]->fmt)) rts[i] = nullptr;
        if (rts[i]) image_to_general(*rts[i]), rtf[i] = rts[i]->fmt;
        nrt = i + 1;
    }
    Image* ds = get_image(s.depth);
    if (ds) image_to_general(*ds);
    for (int i = 0; i < nrt; i++)
        if (rts[i] && rts[i]->target == 2) {   // RECOMP_3D_LOG : volume 3D en cible de rendu, qui, quelle tranche
            static const bool log3d = getenv("RECOMP_3D_LOG") != nullptr;
            static int n3 = 0;
            if (log3d && n3++ < 24)
                HLOG("vk", "3D render target %ux%u fmt %u, level %u layer %u, kind %d, frame %llu: '%s' (fs %s)", rts[i]->w,
                     rts[i]->h, rts[i]->nvnfmt, s.rt_level[i], s.rt_layer[i], (int)d.kind,
                     (unsigned long long)g.cur_frame + 1, prog.label.c_str(), fs ? fs->hash.c_str() : "-");
        }
    if (dlss::pret()) {   // DLSS (dlss_taa) : profondeur des passes de vecteurs de mouvement, puis taa_resolve remplacé
        if (ds && (ds->fmt == VK_FORMAT_D32_SFLOAT_S8_UINT || ds->fmt == VK_FORMAT_D32_SFLOAT)) {
            static uint64_t dern_cle = 0, dern_taille = 0;   // la plupart des dessins gardent la profondeur du précédent
            const uint64_t taille = (uint64_t)ds->w << 32 | ds->h;
            if (s.depth != dern_cle || taille != dern_taille)
                g_dl.prof_taille[taille] = s.depth, dern_cle = s.depth, dern_taille = taille;
            for (int i = 0; i < nrt; i++)
                if (rts[i] && rts[i]->fmt == VK_FORMAT_R16G16_SNORM) {
                    g_dl.mv_prof[rts[i]->img] = s.depth;
                    if (fs && fs->hash == "f14dbbfacf9715f3") dlss_camera(s, rts[i]->img);
                }
        }
        if (fs && fs->hash == "7d70390948abb483" && !g_dl.dans_partage && dlss_taa(d, s, rts, nrt)) return;
        if (fs && fs->hash == "45f8409ea692850d" && !g_dl.dans_partage && dlss_agrandir(d, s, rts, nrt)) return;
    }
    if (g.dbg) {
        static const std::vector<std::string> vider = [] {   // RECOMP_DBG_TEX_DUMP=morceau1,morceau2,…
            std::vector<std::string> v;
            const char* e = getenv("RECOMP_DBG_TEX_DUMP");
            for (std::string reste = e ? e : ""; !reste.empty();) {
                const size_t c = reste.find(',');
                if (c) v.push_back(reste.substr(0, c));
                reste = c == std::string::npos ? "" : reste.substr(c + 1);
            }
            return v;
        }();
        g.dbg_dump = false;
        for (auto& m : vider)
            if (prog.label.find(m) != std::string::npos) g.dbg_dump = true;
        HLOG("vkdbg", "draw %d '%s' vs %s fs %s", (int)d.kind, prog.label.c_str(), vs ? vs->hash.c_str() : "-",
             fs ? fs->hash.c_str() : "-");
        for (int i = 0; i < s.nrt; i++) dbg_tex("rt", i, s.rt[i]);
        if (s.depth) dbg_tex("ds", 0, s.depth);
    }
    shader_servi(vs, prog.label);
    shader_servi(fs, prog.label);
    {   // RECOMP_SHADER_WATCH=hash,hash : où ces shaders sont employés (diagnostic)
        static const std::string suivis = getenv("RECOMP_SHADER_WATCH") ? std::string(",") + getenv("RECOMP_SHADER_WATCH") + "," : std::string();
        if (!suivis.empty()) {
            static std::map<std::string, uint64_t> dit;
            for (ShaderMod* sm : {vs, fs})
                if (sm && suivis.find("," + sm->hash + ",") != std::string::npos) {
                    uint64_t& quand = dit[sm->hash + prog.label];
                    if (!quand || g.cur_frame >= quand + 600) {
                        quand = g.cur_frame + 1;
                        HLOG("watch", "frame %llu: shader %s used by '%s' (targets %d, %s%s)", (unsigned long long)g.cur_frame + 1,
                             sm->hash.c_str(), prog.label.c_str(), s.nrt, rts[0] ? "first target " : "no colour target",
                             rts[0] ? (std::to_string(rts[0]->w) + "x" + std::to_string(rts[0]->h) + " fmt " +
                                       std::to_string(rts[0]->nvnfmt)).c_str() : "");
                    }
                }
        }
    }
    // zone de rendu : taille du niveau de mipmap visé par la vue de la première cible
    const uint32_t lv0 = rts[0] ? s.rt_level[0] : s.depth_level;
    uint32_t W = rts[0] ? rts[0]->w : (ds ? ds->w : 1), H = rts[0] ? rts[0]->h : (ds ? ds->h : 1);
    W = std::max(1u, W >> lv0), H = std::max(1u, H >> lv0);
    // Cibles d'ombre réduites : les coordonnées viewport/scissor/copies arrivent dans la grille invitée.
    // Toutes les cibles réduites d'un dessin partagent normalement le même facteur ; le premier sert de
    // conversion, et une combinaison mixte est journalisée (elle n'apparaît pas dans les passes d'ombre).
    float rt_scale = 1.0f;
    bool rt_scale_found = false, rt_scale_mixed = false, rt_scale_unscaled = false;
    auto note_scale = [&](const Image* im) {
        if (!im) return;
        if (!im->shadow_scaled) {
            if (rt_scale_found) rt_scale_mixed = true;   // une cible réduite précède, celle-ci ne l'est pas
            rt_scale_unscaled = true;
            return;
        }
        if (rt_scale_unscaled) rt_scale_mixed = true;
        if (!rt_scale_found) rt_scale = im->scale_x, rt_scale_found = true;
        else if (std::fabs(im->scale_x - rt_scale) > 1e-6f || std::fabs(im->scale_y - rt_scale) > 1e-6f)
            rt_scale_mixed = true;
    };
    note_scale(ds);
    for (int i = 0; i < nrt; i++) note_scale(rts[i]);
    if (rt_scale_mixed) {
        static bool dit = false;
        if (!dit) {
            HLOG("vk", "RECOMP_SHADOW_SCALE: mixed scaled/unscaled render target scales in one draw; using the first");
            dit = true;
        }
    }
    float vp_x = (float)s.vp[0] * rt_scale, vp_y = (float)s.vp[1] * rt_scale;
    float vp_w = (float)s.vp[2] * rt_scale, vp_h = (float)s.vp[3] * rt_scale;
    if (s.vp[2] <= 0 || s.vp[3] <= 0) vp_w = (float)W, vp_h = (float)H, vp_x = vp_y = 0.0f;
    auto pix = [](float v) { return (int)std::lrint(v); };
    // RECOMP_PROBE_SKIP_BIGDEPTH=1 (diagnostic différentiel) : saute les dessins profondeur-seule des grandes
    // cibles carrées (cascades 4096²). Les deux dimensions doivent passer le seuil : la prépasse principale
    // 2580×1080 dépasse 2048 en largeur, mais n'est pas une cascade. Interception avant liaison/passe ; les
    // effacements ClearDepth ne sont pas filtrés ici et continuent d'exécuter leur passe normalement.
    static const bool probe_skip_bigdepth = getenv("RECOMP_PROBE_SKIP_BIGDEPTH") != nullptr;
    if (probe_skip_bigdepth && !clear && nrt == 0 && ds && W >= 2048 && H >= 2048) {
        skip("RECOMP_PROBE_SKIP_BIGDEPTH", prog.label);
        return;
    }
    {   // RECOMP_DRAW_WATCH=hash : liaisons des dessins de ce shader (textures séparées → image, cible en cours ?)
        static const char* watch = getenv("RECOMP_DRAW_WATCH");
        static int nlog = 0;
        if (watch && nlog < 400 && ((vs && vs->hash == watch) || (fs && fs->hash == watch))) {
            nlog++;
            auto desc = [&](uint64_t h) -> std::string {
                uint32_t tid = h & 0xfffff;
                nvn::TexDesc td;
                bool have = false;
                {
                    std::lock_guard<std::mutex> lk(nvn::g_desc_lk);
                    nvn::g_texpool.with_key(s.texpool, [&](const nvn::TexPool& p) {
                        auto it = p.desc.find(tid);
                        if (it != p.desc.end()) td = it->second, have = true;
                    });
                }
                if (!have) return "absente";
                Image* im = get_image(td.tex);
                if (!im) return "no image";
                char b[200];
                bool cur = im == ds;
                for (int i = 0; i < nrt; i++) cur |= im == rts[i];
                // échantillonneur de la poignée combinée (bits 20-31) : filtres NVN min/mag (base 0 : mag 0 NEAREST, 1 LINEAR)
                const uint32_t sid = (uint32_t)(h >> 20) & 0xfff;
                nvn::SamplerInfo si;
                bool have_s = false;
                {
                    std::lock_guard<std::mutex> lk(nvn::g_desc_lk);
                    nvn::g_samppool.with_key(s.samppool, [&](const nvn::SampPool& p) {
                        auto it = p.desc.find(sid);
                        if (it != p.desc.end()) si = it->second, have_s = true;
                    });
                }
                snprintf(b, sizeof b, "%ux%u×%u fmt %u target %u key %llx smp %u%s%u/%u%s", im->w, im->h, im->layers, im->nvnfmt,
                         im->target, (unsigned long long)td.tex, sid, have_s ? " " : " missing ", si.min, si.mag,
                         cur ? " = CURRENT TARGET" : "");
                return b;
            };
            std::string l;
            for (int k = 0; k < 64; k++)
                if (uint64_t h = s.septex[1][k]) l += " st" + std::to_string(k) + "=" + std::to_string(h & 0xfffff) + "(" + desc(h) + ")";
            for (int k = 0; k < 32; k++)
                if (uint64_t h = s.tex[1][k]) l += " t" + std::to_string(k) + "=" + std::to_string(h & 0xfffff) + "(" + desc(h) + ")";
            std::string rt;
            for (int i = 0; i < nrt; i++)
                rt += rts[i] ? " rt" + std::to_string(i) + "=" + std::to_string(rts[i]->w) + "x" + std::to_string(rts[i]->h) +
                                   "/fmt" + std::to_string(rts[i]->nvnfmt)
                             : " rt" + std::to_string(i) + "=-";
            char st[320];
            const uint8_t* bl = s.blend[0];
            snprintf(st, sizeof st, " | blend %08x (funcs %u %u %u %u eq. %u %u, constant %g %g %g %g) mask %08x ds %02x%02x%02x%02x%02x%02x%02x%02x poly %08x",
                     s.color, bl[1], bl[2], bl[3], bl[4], bl[5], bl[6], s.blend_color[0], s.blend_color[1], s.blend_color[2],
                     s.blend_color[3], s.chmask, s.ds[0], s.ds[1], s.ds[2], s.ds[3], s.ds[4], s.ds[5], s.ds[6], s.ds[7], s.poly);
            static std::string last;   // n'imprime que les changements de liaisons ou d'état
            std::string all = rt + st + l;
            if (all != last) {
                last = all;
                HLOG("watch", "frame %llu draw %llu '%s' depth %s%s%s:%s", (unsigned long long)g.cur_frame + 1,
                     (unsigned long long)g.frame_draws, prog.label.c_str(),
                     ds ? (std::to_string(ds->w) + "x" + std::to_string(ds->h) + " fmt " + std::to_string(ds->nvnfmt)).c_str() : "-",
                     rt.c_str(), st, l.c_str());
            } else {
                nlog--;
            }
        }
    }
    dtm.mark();   // 0 : programme, shaders, cibles
    // audit FS : textures liées par l'étage fragments de ce dessin, évaluées une fois la passe décidée
    // (la fermeture rtkey intervient après la scrutation des liaisons). Statique : capacité réutilisée.
    static std::vector<std::pair<Image*, int>> fshaz_cand;
    fshaz_cand.clear();
    // textures liées : images créées et initialisées avant d'ouvrir la passe de rendu (cache des liaisons : bind_tex_c)
    if (d.kind != DrawCall::ClearColor && d.kind != DrawCall::ClearDepth) {
        const LieGens lg = lie_gens(s.texpool, s.samppool);
        // Étage sauté en entier (soir du 2026-11-12) : même shader, mêmes poignées, mêmes générations et même tampon
        // qu'à son dessin précédent, où chaque liaison était déjà retenue (aucune liaison complète), et aucune entrée
        // tombée depuis (g_lie_evt) : repasser les 192 poignées ne ferait que retrouver les mêmes entrées.
        // RECOMP_NO_BIND_SKIP=1 : comme avant.
        struct LieEtage {
            const ShaderMod* sm = nullptr;
            LieGens lg;
            uint64_t evt = 0;
            bool propre = false;   // dernier passage : toutes les liaisons étaient retenues
            bool has_rt_tex = false;   // une texture de cet étage a déjà servi de cible de rendu (revue agy)
            uint64_t tex[64], sep[64], samp[64];
        };
        static LieEtage dern[2];
        // audit FS : textures déjà cibles liées par l'étage fragments de ce dessin, évaluées une fois
        // la passe de ce dessin décidée (la fermeture rtkey intervient après la scrutation des liaisons).
        static const bool sans_saut = getenv("RECOMP_NO_BIND_SKIP") != nullptr;
        for (int si = 0; si < 2; si++) {
            ShaderMod* sm = si == 0 ? vs : fs;
            if (!sm || std::find(sm->banks.begin(), sm->banks.end(), 2) == sm->banks.end()) continue;
            LieEtage& de = dern[si];
            if (!sans_saut && !(si == 0 && de.has_rt_tex) && lg.actif && de.propre && de.sm == sm && de.evt == g_lie_evt && de.lg.texpool == lg.texpool &&
                de.lg.texgen == lg.texgen && de.lg.samppool == lg.samppool && de.lg.sampgen == lg.sampgen &&
                de.lg.tampon == lg.tampon && lg.tampon == lie_tampon() && !memcmp(de.tex, s.tex[si], sizeof de.tex) &&
                !memcmp(de.sep, s.septex[si], sizeof de.sep) && !memcmp(de.samp, s.sepsamp[si], sizeof de.samp)) {
                g_lie_etages++;
                continue;
            }
            const uint64_t faits_avant = g_lie_faits.load(std::memory_order_relaxed);
            const uint32_t mask = tex_mask(*sm);
            bool need_vs_sync = false, any_rt_tex = false;
            // RECOMP_PASS_MERGE=1 (essai, inactif par défaut) : dans un dessin à cible de profondeur seule,
            // un VS qui échantillonne la cible de profondeur même du dessin ne ferme plus la passe. La fin
            // puis réouverture à l'identique n'apportait qu'une visibilité immédiate des écritures que le jeu
            // ne demande pas (aucune barrière NVN par dessin sur la console : les vraies dépendances passent
            // par OpType::Barrier, qui continue de fermer la passe) et fragmentait la cascade en une passe
            // par dessin (272 fins why=2 pour 282 dessins sur la même cible 4096², image témoin 1995-2024).
            static const bool pass_merge = getenv("RECOMP_PASS_MERGE") != nullptr;
            // Fusion précise (active par défaut ; RECOMP_PASS_MERGE_PRECISE=0 la refuse) : ne supprime
            // une fin why=2 que lorsque l'empreinte statique du VS prouve qu'aucune lecture possible
            // n'occupe ce logement.
            // Contrairement à l'essai brutal ci-dessus, la règle vaut donc aussi pour les cibles couleur.
            static const bool pass_precise = pass_merge_precise_enabled();
            // Falsification hors production : voir scan_precise_texture_footprint — l'injection a lieu
            // AVANT la consultation des masques (TAMPER_MASK) ou force le repli wide-open
            // (TAMPER_WIDEOPEN) ; l'ancien TAMPER_REAL, qui écrasait slot_read après la consultation,
            // a été retiré comme circulaire (revue agy §3).
            auto note_tex = [&](Image* im, int slot, bool sep) {
                if (si == 1 && im) {
                    // audit FS (revue agy §2.5) : toute texture liée par l'étage fragments est retenue
                    // pour le verdict différé — le filtre ever_rt ne peut pas être posé ici : la passe
                    // de ce dessin n'est pas encore ouverte et une texture peut y devenir cible pour la
                    // première fois (feedback intra-dessin compris).
                    fshaz_cand.push_back({im, slot});
                }
                if (si == 0 && im && im->ever_rt) {
                    any_rt_tex = true;
                    if (im->rt_epoch == g.vs_rt_epoch) {
                        bool slot_read = false;
                        if (pass_precise && sm->texscan_precise) {
                            if (sep) slot_read = slot < 64 && ((sm->texscan_smask >> slot) & 1) != 0;
                            else slot_read = slot < 32 && ((sm->texscan_tmask >> slot) & 1) != 0;
                        }
                        const bool scanned_slot_read = slot_read;
                        const bool phantom = pass_precise && sm->texscan_precise && !slot_read;
                        const bool legacy_merge = !pass_precise && pass_merge && nrt == 0 && im == ds;
                        if (pass_precise) {
                            g_fw.vshaz_events++;
                            if (phantom) {
                                g_fw.vshaz_phantom++;
                                if (nrt == 0) g_fw.vshaz_phantom_depthpass++; else g_fw.vshaz_phantom_colorpass++;
                            } else {
                                g_fw.vshaz_real++;
                                if (nrt == 0) g_fw.vshaz_real_depthpass++; else g_fw.vshaz_real_colorpass++;
                                if (!sm->texscan_precise) g_fw.vshaz_wideopen++;
                                else if (scanned_slot_read) g_fw.vshaz_slotread++;
                            }
                        }
                        // vshaz (diagnostic, fenêtre RECOMP_PASSLOG) : une ligne par couple (shader, logement)
                        // dont la liaison déclenche le danger VS. scan=1 : empreinte exacte ; read=1 : ce
                        // logement y figure ; act dit si la fin de passe est retenue, fusionnée par preuve,
                        // ou fusionnée par l'ancien essai brutal depth-only.
                        if (passlog_on()) {
                            static std::set<std::string> vshaz_seen;
                            std::string key = sm->hash + "|" + (sep ? "s" : "t") + std::to_string(slot) + "|" + std::to_string((uintptr_t)im);
                            if (vshaz_seen.insert(key).second) {
                                std::string th, tt;
                                for (auto& e : sm->texh) { char b[32]; snprintf(b, sizeof b, "%d:%x,", e.first, e.second); th += b; }
                                for (auto& t : sm->tex) tt += t + ",";
                                const char* act = phantom ? "phantom" : legacy_merge ? "legacy" : "split";
                                HLOG("vshaz", "prog %s slot %s%d imds %d nrt %d tex %s texh %s scan %d read %d act %s",
                                     sm->hash.c_str(), sep ? "s" : "", slot, im == ds ? 1 : 0, nrt, tt.c_str(), th.c_str(),
                                     sm->texscan_precise ? 1 : 0, scanned_slot_read ? 1 : 0, act);
                            }
                        }
                        if (phantom || legacy_merge) return;
                        need_vs_sync = true;
                    }
                }
            };
            for (int k = 0; k < 64; k++)
                if (uint64_t h = s.tex[si][k]) {
                    note_tex(bind_tex_c(h & 0xfffff, lg, *sm, mask, h), k, false);
                    bind_samp_c((h >> 20) & 0xfff, lg);
                }
            // poignées séparées (BindSeparateTextures / Samplers) : combinées par le shader (TEX bindless)
            for (int k = 0; k < 64; k++) {
                if (uint64_t h = s.septex[si][k]) note_tex(bind_tex_c(h & 0xfffff, lg, *sm, mask, h), k, true);
                if (uint64_t h = s.sepsamp[si][k]) bind_samp_c((h >> 20) & 0xfff, lg);
            }
            if (need_vs_sync) {   // RAW à la demande : un VS échantillonne une cible écrite plus tôt dans ce CB
                end_render(2);
                VkMemoryBarrier2 vsb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
                vsb.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                                   VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                vsb.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                vsb.dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;
                vsb.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
                VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                di.memoryBarrierCount = 1;
                di.pMemoryBarriers = &vsb;
                vkCmdPipelineBarrier2(g.cb, &di);
                g.vs_rt_epoch++;
            }
            de.has_rt_tex = any_rt_tex;
            de.sm = sm, de.lg = lg, de.evt = g_lie_evt;
            de.propre = lg.actif && g_lie_faits.load(std::memory_order_relaxed) == faits_avant;
            memcpy(de.tex, s.tex[si], sizeof de.tex);
            memcpy(de.sep, s.septex[si], sizeof de.sep);
            memcpy(de.samp, s.sepsamp[si], sizeof de.samp);
        }
        static const bool sonde = getenv("RECOMP_DLSS_PROBE") != nullptr;   // entrées de taa_resolve (dlss_sonde)
        if (sonde && fs && fs->hash == "7d70390948abb483" && g.cur_frame % 60 == 0) dlss_sonde(s, rts, nrt);
    }
    dtm.mark();   // 1 : liaison des textures
    // rendu dynamique (recommencé quand les cibles changent)
    uint64_t rtkey[18];   // cibles, puis niveau | couche << 16 de chaque vue
    for (int i = 0; i < 8; i++) {
        rtkey[i] = i < nrt ? s.rt[i] : 0;
        rtkey[9 + i] = i < nrt ? s.rt_level[i] | (uint64_t)s.rt_layer[i] << 16 : 0;
    }
    rtkey[8] = s.depth;
    rtkey[17] = s.depth_level | (uint64_t)s.depth_layer << 16;
    // LOAD_OP_CLEAR (TBDR, revue agy) : un effacement plein écran qui ouvre la passe est fondu dans loadOp=CLEAR,
    // ce qui évite de charger la tuile depuis la DRAM avant de l'effacer. RECOMP_NO_LOAD_CLEAR=1 : LOAD + clear d'avant.
    static const bool load_clear = !getenv("RECOMP_NO_LOAD_CLEAR");
    int load_cleared_color = -1;
    bool load_cleared_depth = false;
    if (!g.in_render || memcmp(rtkey, g.cur_rt, sizeof rtkey)) {
        end_render(1);
        VkRenderingAttachmentInfo ca[8];
        for (int i = 0; i < nrt; i++) {
            ca[i] = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            ca[i].imageView = rts[i] ? render_view(*rts[i], s.rt_level[i], s.rt_layer[i]) : VK_NULL_HANDLE;
            ca[i].imageLayout = optimal_layouts() ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        }
        if (load_clear && d.kind == DrawCall::ClearColor && d.index < nrt && rts[d.index]) {
            ca[d.index].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            memcpy(ca[d.index].clearValue.color.float32, d.color, 16);
            load_cleared_color = d.index;
        }
        VkRenderingAttachmentInfo da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        da.imageView = ds ? render_view(*ds, s.depth_level, s.depth_layer) : VK_NULL_HANDLE;
        da.imageLayout = optimal_layouts() ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
        da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        // profondeur : seulement si on efface profondeur ET (stencil ou pas de stencil) — loadOp CLEAR efface les deux
        // aspects de l'image ; un effacement profondeur seule avec stencil présent doit garder ClearAttachments.
        if (load_clear && d.kind == DrawCall::ClearDepth && ds && d.depth_mask &&
            (d.stencil_mask || !has_stencil(ds->fmt))) {
            da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            da.clearValue.depthStencil = {d.depth, (uint32_t)d.stencil};
            load_cleared_depth = true;
        }
        if (optimal_layouts()) {   // GENERAL -> disposition optimale avant la passe
            VkImageMemoryBarrier2 pb[9];
            int npb = 0;
            for (int i = 0; i < nrt && npb < 9; i++)
                if (rts[i]) {
                    VkImageMemoryBarrier2& b = pb[npb++];
                    b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
                    b.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
                    b.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT;
                    b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
                    b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                    b.image = rts[i]->img;
                    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
                }
            if (ds && npb < 9) {
                VkImageMemoryBarrier2& b = pb[npb++];
                b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
                b.dstStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                b.dstAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
                b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
                b.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                b.image = ds->img;
                b.subresourceRange = {ds->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
            }
            if (npb) {
                VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                di.imageMemoryBarrierCount = npb;
                di.pImageMemoryBarriers = pb;
                vkCmdPipelineBarrier2(g.cb, &di);
            }
        }
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {W, H}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = nrt;
        ri.pColorAttachments = ca;
        ri.pDepthAttachment = ds ? &da : nullptr;
        ri.pStencilAttachment = ds && has_stencil(ds->fmt) ? &da : nullptr;
        vkCmdBeginRendering(g.cb, &ri);
        g.in_render = true;
        g_fw.rt_begins++;
        g.pass_serial++;
        g.att.clear();
        for (int i = 0; i < nrt; i++)
            if (rts[i]) {
                g.att.push_back({rts[i]->img, VK_IMAGE_ASPECT_COLOR_BIT});
                rts[i]->rt_epoch = g.vs_rt_epoch;
                rts[i]->att_pass_serial = g.pass_serial;
                rts[i]->ever_rt = true;
            }
        if (ds) {
            g.att.push_back({ds->img, ds->aspect});
            ds->rt_epoch = g.vs_rt_epoch;
            ds->att_pass_serial = g.pass_serial;
            ds->ever_rt = true;
        }
        memcpy(g.cur_rt, rtkey, sizeof rtkey);
        // Oracle T5c §8.3 : la passe dynamique vient d'être ouverte avec ces vues ;
        // c'est le point de consommation exact des cibles, une fois par passe et non par dessin.
        meta_note_pass(s, rts, nrt, ds);
        if (true) {   // g_seg sert aussi à RECOMP_PASS_TS : capture inconditionnelle (coût négligeable)
            g_seg.open = true;
            g_seg.depth_key = s.depth;
            g_seg.dw = ds ? (int)ds->w : 0;
            g_seg.dh = ds ? (int)ds->h : 0;
            g_seg.dfmt = ds ? (int)ds->nvnfmt : -1;
            g_seg.dlevel = (int)s.depth_level;
            g_seg.dlayer = (int)s.depth_layer;
            g_seg.nrt = nrt;
            g_seg.rt0 = nrt ? s.rt[0] : 0;
            g_seg.draws0 = g.frame_draws;
            g_seg.idx++;
        }
    }
    // audit FS (revue agy §2.5) : verdict in-pass maintenant que la passe de ce dessin est décidée.
    // att_pass_serial == pass_serial signifie que la texture lue est une cible attachée dans la passe
    // dynamique même où le dessin va s'exécuter — un feedback loop au sens Vulkan, jamais synchronisé.
    if (!fshaz_cand.empty()) {
        for (const auto& fc : fshaz_cand) {
            Image* im = fc.first;
            if (!im->ever_rt) continue;
            g_fw.fshaz_events++;
            if (g.in_render && im->att_pass_serial == g.pass_serial) {
                g_fw.fshaz_inpass++;
                static std::set<std::pair<uintptr_t, int>> fshaz_seen;
                if (fshaz_seen.insert({(uintptr_t)im, fc.second}).second)
                    HLOG("fshaz", "FS in-pass read: image %p slot %d frame %llu — the fragment stage samples a target attached in the very pass of this draw",
                         (void*)im, fc.second, (unsigned long long)g.cur_frame + 1);
            }
        }
    }
    if (d.kind == DrawCall::ClearColor || d.kind == DrawCall::ClearDepth) {
        if ((d.kind == DrawCall::ClearColor && load_cleared_color == d.index) ||
            (d.kind == DrawCall::ClearDepth && load_cleared_depth))
            return;   // déjà effacé par loadOp=CLEAR à l'ouverture de la passe
        VkClearAttachment ca{};
        VkClearRect cr{{{0, 0}, {W, H}}, 0, 1};
        if (d.kind == DrawCall::ClearColor) {
            if (d.index >= nrt || !rts[d.index]) return;
            ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            ca.colorAttachment = d.index;
            memcpy(ca.clearValue.color.float32, d.color, 16);
        } else {
            if (!ds) return;
            ca.aspectMask = (d.depth_mask ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                            (has_stencil(ds->fmt) && d.stencil_mask ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
            if (!ca.aspectMask) return;
            ca.clearValue.depthStencil = {d.depth, (uint32_t)d.stencil};
        }
        vkCmdClearAttachments(g.cb, 1, &ca, 1, &cr);
        return;
    }
    // programme sans shader de fragments (masque de profondeur de l'interface vui_depth_mask) : la
    // profondeur seule est écrite, les cibles couleur liées restent intactes (masque d'écriture nul)
    static const bool no_depth_only = getenv("RECOMP_NO_DEPTH_ONLY") != nullptr;   // diagnostic
    if (!fs && nrt && no_depth_only) {
        skip("no fragment shader with targets", prog.label);
        return;
    }
    dtm.mark();   // 2 : passe de rendu, effacements
    // ---- pipeline
    // Clé canonique partagée avec la précompilation (make_pso_key) : les bits d'état inutilisés (attributs/courants/
    // mélange hors cibles actives) ne distinguent plus deux pipelines identiques → moins de compilations dupliquées.
    const PsoKey key = make_pso_key(s, vs, fs, rtf, nrt, ds ? ds->fmt : VK_FORMAT_UNDEFINED, d.prim);
    // Clé identique à celle du dessin précédent : même pipeline, sans empreinte ni recherche ; sinon empreinte par
    // mots de 8 octets (hash_bloc). L'empreinte FNV octet par octet de cette clé de ≈ 600 octets coûtait ≈ 0,5 µs par
    // dessin, ≈ 1 ms par image dans les scènes à 2 000 dessins (2026-11-12). Les pipelines ne sont jamais détruits ;
    // l'empreinte ne sert qu'à la table en mémoire (g.pipelines).
    static PsoKey cle_prec;
    static VkPipeline pipe_prec = VK_NULL_HANDLE;
    const bool meme_cle = pipe_prec && !memcmp(&key, &cle_prec, sizeof key);
    const uint64_t kh = meme_cle ? 0 : hash_bloc((const uint8_t*)&key, sizeof key);
    VkPipeline pipe = meme_cle ? pipe_prec : VK_NULL_HANDLE;
    auto pit = meme_cle ? g.pipelines.end() : g.pipelines.find(kh);
    if (meme_cle) {
    } else if (pit != g.pipelines.end()) {
        pipe = pit->second;
    } else {
        VkPipelineShaderStageCreateInfo stg[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                                  {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
        stg[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stg[0].module = vs->mod;
        stg[0].pName = "main";
        stg[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stg[1].module = fs ? fs->mod : VK_NULL_HANDLE;
        stg[1].pName = "main";
        // entrées de sommets : uniquement les emplacements lus par le shader
        std::vector<VkVertexInputAttributeDescription> va;
        std::vector<VkVertexInputBindingDescription> vb;
        std::set<uint32_t> used_streams;
        for (int loc : vs->vin) {
            uint32_t a = loc < s.nattr ? s.attribs[loc] : 0;
            VkFormat f = vertex_format(a & 0x3ff);
            if (f == VK_FORMAT_UNDEFINED) f = VK_FORMAT_R32G32B32A32_SFLOAT;
            uint32_t stream = (a >> 10) & 0x1f;
            va.push_back({(uint32_t)loc, stream, f, a >> 15});
            used_streams.insert(stream);
        }
        for (uint32_t st : used_streams) {
            uint32_t stride = st < (uint32_t)s.nstream ? s.streams[st][0] : 0;
            uint32_t div = st < (uint32_t)s.nstream ? s.streams[st][1] : 0;
            vb.push_back({st, stride, div ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX});
        }
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        vi.vertexBindingDescriptionCount = (uint32_t)vb.size();
        vi.pVertexBindingDescriptions = vb.data();
        vi.vertexAttributeDescriptionCount = (uint32_t)va.size();
        vi.pVertexAttributeDescriptions = va.data();
        // formats entiers sous MoltenVK : module retypé pour ces emplacements, sinon le pipeline échoue
        // (« Vertex attribute type mismatch between host and shader ») — voir retype_entrees_entieres
#ifdef __APPLE__
        {
            std::vector<uint32_t> entiers_ns, entiers_sg;
            for (const VkVertexInputAttributeDescription& a : va) {
                const int cl = format_entier_signe(a.format);
                if (cl == 1) entiers_ns.push_back(a.location);
                else if (cl == 2) entiers_sg.push_back(a.location);
            }
            if (!entiers_ns.empty() || !entiers_sg.empty()) {
                std::sort(entiers_ns.begin(), entiers_ns.end());
                entiers_ns.erase(std::unique(entiers_ns.begin(), entiers_ns.end()), entiers_ns.end());
                std::sort(entiers_sg.begin(), entiers_sg.end());
                entiers_sg.erase(std::unique(entiers_sg.begin(), entiers_sg.end()), entiers_sg.end());
                if (VkShaderModule variante = module_entiers(vs, entiers_ns, entiers_sg)) stg[0].module = variante;
            }
        }
#endif
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = topo(d.prim);
        VkPipelineViewportDepthClipControlCreateInfoEXT dcc{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT};
        dcc.negativeOneToOne = !nvn::g_depth_zero_one;
        VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vps.viewportCount = 1;
        vps.scissorCount = 1;
        vps.pNext = g.depth_clip_control ? &dcc : nullptr;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        uint8_t cull = s.poly & 0xff, front = (s.poly >> 8) & 0xff, mode = (s.poly >> 16) & 0xff;
        rs.cullMode = cull == 1 ? VK_CULL_MODE_FRONT_BIT : cull == 2 ? VK_CULL_MODE_BACK_BIT : cull == 3 ? VK_CULL_MODE_FRONT_AND_BACK : VK_CULL_MODE_NONE;
        // le retournement de Y (origine bas-gauche) inverse le sens des faces
        bool ccw = front == 1;
        if (!nvn::g_origin_upper_left) ccw = !ccw;
        static const bool flip_front = getenv("RECOMP_FLIP_FRONT") != nullptr;   // diagnostic
        if (flip_front) ccw = !ccw;
        rs.frontFace = ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
        rs.polygonMode = clamp_polygon_mode(mode == 0 ? VK_POLYGON_MODE_POINT : mode == 1 ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL, mode);
        rs.lineWidth = 1.0f;
        rs.depthBiasEnable = ((s.poly >> 24) & 0xff) != 0;
        static const bool no_bias = getenv("RECOMP_NO_DEPTH_BIAS") != nullptr, no_cull = getenv("RECOMP_NO_CULL") != nullptr;
        if (no_bias) rs.depthBiasEnable = VK_FALSE;   // diagnostic
        if (no_cull) rs.cullMode = VK_CULL_MODE_NONE;  // diagnostic
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        ms.alphaToCoverageEnable = s.ms[1];
        VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        dss.depthTestEnable = ds ? s.ds[0] : VK_FALSE;
        dss.depthWriteEnable = ds ? s.ds[1] : VK_FALSE;
        dss.depthCompareOp = cmpop(s.ds[2]);
        static const char* eq_as = getenv("RECOMP_DEPTH_EQUAL_AS");   // diagnostic : 7 = GEQUAL, 8 = ALWAYS
        if (eq_as && s.ds[2] == 3) dss.depthCompareOp = cmpop((uint8_t)atoi(eq_as));
        dss.stencilTestEnable = ds && has_stencil(ds->fmt) ? s.ds[3] : VK_FALSE;
        uint32_t ops = s.ds[5] | (s.ds[6] << 8) | (s.ds[7] << 16);
        dss.front = {stop(ops & 0xf), stop((ops >> 8) & 0xf), stop((ops >> 4) & 0xf), cmpop(s.ds[4] & 0xf), 0xff, 0xff, 0};
        dss.back = {stop((ops >> 12) & 0xf), stop((ops >> 20) & 0xf), stop((ops >> 16) & 0xf), cmpop(s.ds[4] >> 4), 0xff, 0xff, 0};
        VkPipelineColorBlendAttachmentState cba[8];
        for (int i = 0; i < nrt; i++) {
            cba[i] = {};
            const uint8_t* b = s.blend[i];
            cba[i].blendEnable = ((s.color >> i) & 1) != 0;
            cba[i].srcColorBlendFactor = bfac(b[1]);
            cba[i].dstColorBlendFactor = bfac(b[2]);
            cba[i].srcAlphaBlendFactor = bfac(b[3]);
            cba[i].dstAlphaBlendFactor = bfac(b[4]);
            cba[i].colorBlendOp = bop(b[5]);
            cba[i].alphaBlendOp = bop(b[6]);
            uint32_t m = (s.chmask >> (4 * i)) & 0xf;
            cba[i].colorWriteMask = fs ? m : 0;
        }
        VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cbs.attachmentCount = nrt;
        cbs.pAttachments = cba;
        VkPipelineDynamicStateCreateInfo dy = dyn_info();
        VkPipelineRenderingCreateInfo pri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        pri.colorAttachmentCount = nrt;
        pri.pColorAttachmentFormats = rtf;
        pri.depthAttachmentFormat = ds ? ds->fmt : VK_FORMAT_UNDEFINED;
        pri.stencilAttachmentFormat = ds && has_stencil(ds->fmt) ? ds->fmt : VK_FORMAT_UNDEFINED;
        VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gp.pNext = &pri;
        gp.stageCount = fs ? 2 : 1;
        gp.pStages = stg;
        gp.pVertexInputState = &vi;
        gp.pInputAssemblyState = &ia;
        gp.pViewportState = &vps;
        gp.pRasterizationState = &rs;
        gp.pMultisampleState = &ms;
        gp.pDepthStencilState = &dss;
        gp.pColorBlendState = &cbs;
        gp.pDynamicState = &dy;
        gp.layout = g.layout;
        // bibliothèques précompilées + liaison rapide ; sinon (pas de shader de fragments, GPU sans bibliothèques)
        // pipeline complet, compilé ici une fois (puis gardé dans pipelines.cache)
        const auto t_pipe = std::chrono::steady_clock::now();
        {
            Blocage bl;
            if (g.gpl && fs) pipe = gpl_pipeline(vs, stg[0].module, fs, vi, ia.topology, rs.polygonMode, cbs, pri, ms.alphaToCoverageEnable);
            else if (vkCreateGraphicsPipelines(g.dev, g.pcache, 1, &gp, nullptr, &pipe) != VK_SUCCESS) pipe = VK_NULL_HANDLE;
        }
        const double pipe_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_pipe).count();
        static const bool pipe_timing = getenv("RECOMP_PIPE_TIMING") != nullptr;
        if (pipe_timing)
            HLOG("pipe", "frame %llu: pipeline %s ('%s') in %.2f ms", (unsigned long long)g.cur_frame + 1,
                 g.gpl && fs ? "from libraries" : "full", prog.label.c_str(), pipe_ms);
        // voie pipeline complet (pas de bibliothèques — toute la compilation se fait ici) : au-delà de 50 ms c'est
        // une saccade visible au premier usage ; notée comme lent_au_premier_usage le fait pour les bibliothèques,
        // couverture qui manquait à la mesure de l'item 1 (les compilations complètes étaient invisibles)
        // lent ou non, réussi ou non : la saccade existe même quand la compilation échoue — pas de
        // condition sur pipe ; numérotation d'image 1-base, cohérente avec le journal RECOMP_PIPE_TIMING
        if (!(g.gpl && fs)) {
            static int lents = 0;
            if (pipe_ms > 50 && lents++ < 40)
                HLOG("vk", "full pipeline '%s' (vertex %s) compiled at first use in %.0f ms (frame %llu)", prog.label.c_str(),
                     vs->hash.c_str(), pipe_ms, (unsigned long long)g.cur_frame + 1);
        }
        if (!pipe) {
            std::string attrs;
            for (const VkVertexInputAttributeDescription& a : va) {
                if (!attrs.empty()) attrs += ",";
                char x[40];
                snprintf(x, sizeof x, "%u:f%d/o%u", a.location, (int)a.format, a.offset);
                attrs += x;
            }
            HLOG("vk", "pipeline creation failed (prog '%s', vertex shader %s, attrs %s)", prog.label.c_str(), vs->hash.c_str(),
                 attrs.c_str());
        }
        g.pipelines[kh] = pipe;
        note_pso(kh, vs, fs, s, rtf, nrt, ds ? ds->fmt : VK_FORMAT_UNDEFINED, d.prim);
        g.pc_dirty++;
    }
    if (!pipe) {
        skip("pipeline not created", prog.label);
        return;
    }
    cle_prec = key, pipe_prec = pipe;
    vkCmdBindPipeline(g.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    {   // ---- états dynamiques du pipeline, réglés quand ils changent dans ce tampon de commandes
        static const bool no_bias = getenv("RECOMP_NO_DEPTH_BIAS") != nullptr, no_cull = getenv("RECOMP_NO_CULL") != nullptr;
        static const bool flip_front = getenv("RECOMP_FLIP_FRONT") != nullptr;   // diagnostic
        static const char* eq_as = getenv("RECOMP_DEPTH_EQUAL_AS");               // diagnostic : 7 = GEQUAL, 8 = ALWAYS
        const uint8_t cull = s.poly & 0xff, front = (s.poly >> 8) & 0xff;
        const int cm = no_cull ? VK_CULL_MODE_NONE
                       : cull == 1 ? VK_CULL_MODE_FRONT_BIT
                       : cull == 2 ? VK_CULL_MODE_BACK_BIT
                       : cull == 3 ? VK_CULL_MODE_FRONT_AND_BACK
                                   : VK_CULL_MODE_NONE;
        bool ccw = front == 1;
        if (!nvn::g_origin_upper_left) ccw = !ccw;   // le retournement de Y (origine bas-gauche) inverse le sens des faces
        if (flip_front) ccw = !ccw;
        const int ff = ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
        const int bias = ((s.poly >> 24) & 0xff) != 0 && !no_bias;
        const int dt = ds ? s.ds[0] != 0 : 0, dw = ds ? s.ds[1] != 0 : 0;
        const int dop = cmpop(eq_as && s.ds[2] == 3 ? (uint8_t)atoi(eq_as) : s.ds[2]);
        const int st = ds && has_stencil(ds->fmt) ? s.ds[3] != 0 : 0;
        const uint32_t ops = s.ds[5] | (s.ds[6] << 8) | (s.ds[7] << 16);
        const uint32_t sf = (ops & 0xfff) | (uint32_t)(s.ds[4] & 0xf) << 12, sb = ((ops >> 12) & 0xfff) | (uint32_t)(s.ds[4] >> 4) << 12;
        Vk::Dyn& y = g.dyn;
        if (y.cull != cm) vkCmdSetCullMode(g.cb, (VkCullModeFlags)cm), y.cull = cm;
        if (y.front != ff) vkCmdSetFrontFace(g.cb, (VkFrontFace)ff), y.front = ff;
        if (y.bias != bias) vkCmdSetDepthBiasEnable(g.cb, bias), y.bias = bias;
        if (y.dt != dt) vkCmdSetDepthTestEnable(g.cb, dt), y.dt = dt;
        if (y.dw != dw) vkCmdSetDepthWriteEnable(g.cb, dw), y.dw = dw;
        if (y.dop != dop) vkCmdSetDepthCompareOp(g.cb, (VkCompareOp)dop), y.dop = dop;
        if (y.st != st) vkCmdSetStencilTestEnable(g.cb, st), y.st = st;
        if (y.sf != sf)
            vkCmdSetStencilOp(g.cb, VK_STENCIL_FACE_FRONT_BIT, stop(ops & 0xf), stop((ops >> 8) & 0xf), stop((ops >> 4) & 0xf),
                              cmpop(s.ds[4] & 0xf)),
                y.sf = sf;
        if (y.sb != sb)
            vkCmdSetStencilOp(g.cb, VK_STENCIL_FACE_BACK_BIT, stop((ops >> 12) & 0xf), stop((ops >> 20) & 0xf), stop((ops >> 16) & 0xf),
                              cmpop(s.ds[4] >> 4)),
                y.sb = sb;
    }
    note_shader(vs);
    note_shader(fs);
    dtm.mark();   // 3 : pipeline
    // ---- descripteurs : banques de constantes (sommets → jeu 0, fragments → jeu 1)
    // Cache par étage (soir du 2026-11-12) : quand le même shader retrouve exactement les mêmes tampons qu'au dessin
    // précédent (courant pour l'étage des fragments), son jeu de descripteurs est repris tel quel, sans allocation ni
    // écriture. Les blocs de la banque 2 (poignées des textures, 0x680 octets) et de la banque 0x18 ne sont réécrits
    // dans l'anneau que si leur contenu change. Tout cela vaut le temps d'un enregistrement (anneau et pools de
    // descripteurs de l'emplacement) : g_banques_gen. RECOMP_NO_BANK_CACHE=1 : comme avant (tout refait à chaque dessin).
    constexpr int NBQ = 40;   // banques par étage (35 au plus : 0x18, 2 et les 32 tampons uniformes)
    struct CacheEtage {
        uint64_t gen = 0;                // enregistrement où set vaut (0 : jamais)
        const ShaderMod* sm = nullptr;   // nullptr : jeu sans contenu utile (étage absent)
        VkDescriptorSet set = VK_NULL_HANDLE;
        int n = 0;
        int banques[NBQ];
        VkDescriptorBufferInfo infos[NBQ];
    };
    // Les blocs de l'anneau sont réutilisés par contenu, indépendamment des jeux de descripteurs : une
    // éviction du cache ci-dessus ne fait plus réécrire la banque 2 ni les constantes pilote.
    struct CacheBlocB2 {
        uint64_t gen = 0, off = 0;
        uint64_t tex[32], img[8], sep[64], samp[32];
    };
    struct CacheBlocPilote {
        uint64_t gen = 0, off = 0;
        uint32_t wh[2];
        int32_t vp[4];
    };
    constexpr int CCH = 2048;   // tables directes : l'empreinte choisit l'entrée, les collisions évincent
    static CacheEtage cache[2][CCH];
    static CacheBlocB2 b2cache[CCH];
    static CacheBlocPilote pcache[CCH];
    static const bool sans_cache = getenv("RECOMP_NO_BANK_CACHE") != nullptr;
    static const char* const watch = getenv("RECOMP_DRAW_WATCH");
    static const bool dbg_ssbo = getenv("RECOMP_DBG_SSBO") != nullptr;
    const bool surveille = watch && fs && fs->hash == watch;   // dessin surveillé : blocs et jeu des fragments neufs
    auto fnv1a = [](const void* data, size_t n, uint64_t h) {
        const uint8_t* p = (const uint8_t*)data;
        for (size_t k = 0; k < n; k++) {
            h ^= p[k];
            h *= 1099511628211ull;
        }
        return h;
    };
    auto emplacement_cache = [&](const ShaderMod*, int n, const int* bq, const VkDescriptorBufferInfo* ii) {
        uint64_t h = 14695981039346656037ull;
        if (n > 0) {
            h = fnv1a(bq, (size_t)n * sizeof(int), h);
            h = fnv1a(ii, (size_t)n * sizeof(VkDescriptorBufferInfo), h);
        }
        return (uint32_t)(h & (CCH - 1));
    };
    if (dbg_ssbo && surveille && !g.dbgbuf) {
        if (!make_buffer(65536, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         &g.dbgbuf, &g.dbgmem) ||
            vkMapMemory(g.dev, g.dbgmem, 0, VK_WHOLE_SIZE, 0, (void**)&g.dbgptr) != VK_SUCCESS) {
            if (g.dbgbuf) vkDestroyBuffer(g.dev, g.dbgbuf, nullptr);
            if (g.dbgmem) vkFreeMemory(g.dev, g.dbgmem, nullptr);
            g.dbgbuf = VK_NULL_HANDLE;
            g.dbgmem = VK_NULL_HANDLE;
            skip("shader debug buffer unavailable", prog.label);
            return;
        }
        memset(g.dbgptr, 0, 65536);
    }
    VkDescriptorSet sets[2] = {};
    VkDescriptorBufferInfo infos[2][NBQ];
    int banques[2][NBQ];
    int nb[2] = {0, 0};
    // Tailles vraies des banques (mots) poussées aux shaders, qui bornent leurs lectures de constantes
    // (zéros au-delà, comme sur la console) : vsz à l'indice 0, fsz à l'indice 32 (octet 128).
    uint32_t szs[BANK_SIZES_BYTES / 4] = {};
    bool repris[2] = {false, false};
    uint32_t cache_slot[2] = {0, 0};
    bool cache_hit[2] = {false, false};
    uint64_t watch_ring = ~0ull;   // RECOMP_DRAW_WATCH : banque 2 (fragments) du dessin surveillé
    const int fov = g.fov;
    for (int si = 0; si < 2; si++) {
        ShaderMod* sm = si == 0 ? vs : fs;
        if (!sm) {   // étage absent : n'importe quel jeu de cet enregistrement convient (aucun shader ne le lit)
            cache_slot[si] = emplacement_cache(nullptr, 0, banques[si], infos[si]);
            CacheEtage& ce = cache[si][cache_slot[si]];
            if (!sans_cache) {
                if (ce.gen == g_banques_gen && ce.set) {
                    sets[si] = ce.set, repris[si] = true, cache_hit[si] = true;
                    g_fw.bank_cache_hits++;
                } else {
                    g_fw.bank_cache_misses++;
                }
            } else {
                g_fw.bank_cache_bypasses++;
            }
            continue;
        }
        const int nvst = si;   // étage NVN
        uint32_t* stg = szs + (si ? BANK_SIZES_FSZ_OFFSET : BANK_SIZES_VSZ_OFFSET) / 4;
        for (int bank : sm->banks) {
            if (nb[si] >= NBQ) break;
            VkDescriptorBufferInfo bi{g.ring, 0, 256};
            bool ubo_ok = false;   // banque invitée résolue : sinon sa taille reste nulle (zéros, pas de lecture hors plage)
            if (bank == 2) {
                // banque 2 (établie sur les lectures des shaders et les liaisons du jeu) :
                //   0x020 + 8k : 32 poignées combinées (BindTextures)   0x120 + 8k : images (BindImages)
                //   0x168 + 8k : 128 textures séparées                  0x568 + 8k : 32 échantillonneurs séparés
                // (0x168 / 0x568 et non 0x160 / 0x560 : avec ces bases, chaque lecture du matériau
                // principal tombe sur une texture du bon type — carte d'ombre D16 pour la comparaison,
                // tableaux 2D, volumes 3D — et sur un échantillonneur lié, ss10-12)
                constexpr uint32_t SZ = 0x680;
                uint64_t h = 14695981039346656037ull;
                h = fnv1a(s.tex[nvst], 32 * sizeof(uint64_t), h);
                h = fnv1a(s.img[nvst], 8 * sizeof(uint64_t), h);
                h = fnv1a(s.septex[nvst], 64 * sizeof(uint64_t), h);
                h = fnv1a(s.sepsamp[nvst], 32 * sizeof(uint64_t), h);
                CacheBlocB2& bc = b2cache[h & (CCH - 1)];
                const bool meme = !sans_cache && !surveille && bc.gen == g_banques_gen &&
                                  !memcmp(bc.tex, s.tex[nvst], sizeof bc.tex) &&
                                  !memcmp(bc.img, s.img[nvst], sizeof bc.img) &&
                                  !memcmp(bc.sep, s.septex[nvst], sizeof bc.sep) &&
                                  !memcmp(bc.samp, s.sepsamp[nvst], sizeof bc.samp);
                uint64_t off = bc.off;
                if (meme) g_fw.bank_b2_hits++;
                else g_fw.bank_b2_misses++;
                if (!meme) {
                    off = ring_take(SZ);
                    uint8_t* p = g.ringptr + off;
                    memset(p, 0, SZ);
                    memcpy(p + 0x20, s.tex[nvst], sizeof bc.tex);
                    memcpy(p + 0x120, s.img[nvst], sizeof bc.img);
                    memcpy(p + 0x168, s.septex[nvst], sizeof bc.sep);
                    memcpy(p + 0x568, s.sepsamp[nvst], sizeof bc.samp);
                    memcpy(bc.tex, s.tex[nvst], sizeof bc.tex);
                    memcpy(bc.img, s.img[nvst], sizeof bc.img);
                    memcpy(bc.sep, s.septex[nvst], sizeof bc.sep);
                    memcpy(bc.samp, s.sepsamp[nvst], sizeof bc.samp);
                    bc.gen = g_banques_gen, bc.off = off;
                }
                bi = {g.ring, off, SZ};
                if (surveille && nvst == 1) watch_ring = off;   // relu après le dessin
            } else if (bank == 0x18) {   // constantes pilote : taille de cible, viewport
                const int32_t vpl[4] = {pix(vp_x), pix(vp_y), pix(vp_w), pix(vp_h)};
                const uint32_t wh[2] = {(uint32_t)W, (uint32_t)H};
                uint64_t h = 14695981039346656037ull;
                h = fnv1a(wh, sizeof wh, h);
                h = fnv1a(vpl, sizeof vpl, h);
                CacheBlocPilote& pc = pcache[h & (CCH - 1)];
                const bool meme = !sans_cache && pc.gen == g_banques_gen && pc.wh[0] == wh[0] &&
                                  pc.wh[1] == wh[1] && !memcmp(pc.vp, vpl, sizeof vpl);
                uint64_t off = pc.off;
                if (meme) g_fw.bank_pilot_hits++;
                else g_fw.bank_pilot_misses++;
                if (!meme) {
                    off = ring_take(0x100);
                    float* f = (float*)(g.ringptr + off);
                    int32_t* i = (int32_t*)f;
                    memset(f, 0, 0x100);
                    f[0] = 1.0f / W, f[1] = 1.0f / H, f[2] = (float)W, f[3] = (float)H;
                    i[0x50 / 4] = pix(vp_x), i[0x54 / 4] = pix(vp_y);
                    i[0x58 / 4] = std::max(0, pix(vp_w) - 1), i[0x5c / 4] = std::max(0, pix(vp_h) - 1);
                    pc.wh[0] = wh[0], pc.wh[1] = wh[1];
                    memcpy(pc.vp, vpl, sizeof vpl);
                    pc.gen = g_banques_gen, pc.off = off;
                }
                bi = {g.ring, off, 0x100};
            } else if (bank >= 3 && bank - 3 < 32 && s.ubo[nvst][bank - 3].addr) {
                // tampon uniforme de l'emplacement k → banque k + 3 (comme en calcul) ; établi en
                // recalculant un shader de sommets sur les données du jeu (k + 2 lisait les matrices
                // dans le mauvais tampon : positions nulles, aucune géométrie)
                auto& u = s.ubo[nvst][bank - 3];
                ubo_ok = bank_from_guest(u.addr, u.size, &bi);
                // Brouillard analytique de secours (perf) : volumetric_fog coupé laisse cb1_6[156]=0, et le moteur
                // retombe sur un brouillard de distance/hauteur analytique aux réglages d'intérieur (densité distance
                // cb1_6[143], hauteur cb1_6[151]). À distance orbitale (Great Fox du titre, ~16 000 unités) l'opacité
                // sature à 1.0 et fma(fog-lit,1,lit) efface tout l'éclairage : coque et planète invisibles. On annule
                // les deux densités dans une COPIE du tampon (anneau, sans toucher la mémoire invitée) pour que la
                // porte P0=((0<[151])||(0<[143]))&&(0==[156]) soit fausse. Le brouillard volumétrique actif n'est pas
                // affecté (on ne copie que si volumetric_fog est coupé). Voir fox-agy-analysis2.md.
                const bool patch_fog = ubo_ok && nvst == 1 && bank == 6 && !settings().volumetric_fog && u.size >= 0x260;
                // RECOMP_SHADOW_SCALE : cb1_6[84:87] est la taille de la shadowmap puis son inverse (preuve UBO
                // cinématique : 8192, 8192, 1/8192, 1/8192). Le moteur calcule les positions PCF en texels avec
                // ces constantes ; sans correction, réduire la texture durcirait le filtre autant que la grille.
                // Comme le brouillard ci-dessus, on corrige une copie en anneau, jamais la mémoire invitée. La
                // forme dimension×inverse est exigée avant retouche : un autre contenu de banque n'est pas deviné.
                const bool patch_shadow = ubo_ok && nvst == 1 && bank == 6 && shadow_scale() < 1.0f && u.size >= 88 * sizeof(float);
                if (patch_fog || patch_shadow) {
                    uint64_t off = ring_take(u.size);
                    memcpy(g.ringptr + off, (const void*)GPTR(u.addr), u.size);
                    if (patch_fog) {
                        memset(g.ringptr + off + 143 * 4, 0, 4);
                        memset(g.ringptr + off + 151 * 4, 0, 4);
                    }
                    if (patch_shadow) {
                        float* f = (float*)(g.ringptr + off);
                        auto inverse_pair = [](float dim, float inv) {
                            return std::isfinite(dim) && std::isfinite(inv) && dim > 0.0f && inv > 0.0f &&
                                   std::fabs((double)dim * (double)inv - 1.0) < 1e-3;
                        };
                        if (inverse_pair(f[84], f[86]) && inverse_pair(f[85], f[87]) &&
                            shadow_guest_dims().count({(uint32_t)std::lrint(f[84]), (uint32_t)std::lrint(f[85])})) {
                            const float sc = shadow_scale();
                            f[84] *= sc, f[85] *= sc;
                            f[86] /= sc, f[87] /= sc;
                        } else if (inverse_pair(f[84], f[86]) && inverse_pair(f[85], f[87])) {
                            // paires dimension/inverse cohérentes mais sans atlas d'ombre réduit correspondant :
                            // pas une banque d'ombre (p. ex. viewport) — jamais retouchée, journalisé à titre diagnostique
                            static int nw = 0;
                            if (nw++ < 4)
                                HLOG("vk", "RECOMP_SHADOW_SCALE: bank 6 inverse pair (%g,%g / %g,%g) matches no scaled shadow atlas, constants left unchanged",
                                     (double)f[84], (double)f[85], (double)f[86], (double)f[87]);
                        }
                    }
                    bi = {g.ring, off, u.size};
                }
                // Projection (16-31), VP (32-47) et VP précédent (96-111). La taille du descripteur ne
                // garantit pas à elle seule que toute la plage invitée est lisible.
                if (ubo_ok && bank == 7 && fov != 100 && bi.range >= 112 * sizeof(float) &&
                    mem_valid(u.addr, bi.range)) {
                    patch_fov_bank(u.addr, fov, bi);
                }
                if (g.dbg && g.dbg_dump && nvst == 1 && mem_valid(u.addr, 96)) {   // RECOMP_DBG_TEX_DUMP : constantes
                    const uint32_t* w = (const uint32_t*)GPTR(u.addr);
                    char b[320];
                    int n = 0;
                    for (int i = 0; i < 24; i++) n += snprintf(b + n, sizeof b - n, " %08x", w[i]);
                    HLOG("vkdbg", "    ubo bank %d @%llx +%llu:%s", bank, (unsigned long long)u.addr,
                         (unsigned long long)u.size, b);
                    // RECOMP_DBG_UBO_DUMP=11,16 : contenu entier de ces banques (une fois par image, banque et adresse)
                    static const std::string voulues =
                        getenv("RECOMP_DBG_UBO_DUMP") ? std::string(",") + getenv("RECOMP_DBG_UBO_DUMP") + "," : std::string();
                    static std::set<std::pair<uint64_t, uint64_t>> faits;
                    if (!voulues.empty() && voulues.find("," + std::to_string(bank) + ",") != std::string::npos &&
                        u.size && u.size <= (64ull << 20) && mem_valid(u.addr, u.size) &&
                        faits.insert({(uint64_t)g.cur_frame * 64 + (uint64_t)bank, u.addr}).second) {
                        CreateDirectoryA("tex_dump", nullptr);
                        char nom[160];
                        snprintf(nom, sizeof nom, "tex_dump/i%06llu_ubo%02d_%llx_%llu.bin", (unsigned long long)g.cur_frame + 1,
                                 bank, (unsigned long long)u.addr, (unsigned long long)u.size);
                        std::vector<uint8_t> copie((const uint8_t*)GPTR(u.addr), (const uint8_t*)GPTR(u.addr) + u.size);
                        if (FILE* fu = fopen(nom, "wb")) {
                            fwrite(copie.data(), 1, copie.size(), fu);
                            fclose(fu);
                        }
                    }
                }
            }
            if (bank < BANK_UBOS) {
                if (bank == 2) stg[bank] = 0x680 / 4;
                else if (bank == 0x18) stg[bank] = 0x100 / 4;
                else if (bank >= 3 && bank - 3 < 32 && s.ubo[nvst][bank - 3].addr && ubo_ok)
                    stg[bank] = (uint32_t)(std::min<uint64_t>(s.ubo[nvst][bank - 3].size, bi.range) / 4);   // plancher : l'arrondi supérieur lisait jusqu'à 3 octets après la fin du tampon
            }
            banques[si][nb[si]] = bank;
            infos[si][nb[si]++] = bi;
        }
        cache_slot[si] = emplacement_cache(sm, nb[si], banques[si], infos[si]);
        static const bool bank_stats = getenv("RECOMP_BANK_CACHE_STATS") != nullptr;
        if (bank_stats) {
            // Bornes idéales de la réutilisation dans cet enregistrement : exacte avec/sans l'identité
            // du shader, puis en ignorant les décalages (potentiel d'une liaison à décalage dynamique).
            static uint64_t gen_ideal = 0;
            static std::set<uint64_t> vus[3][2];
            if (gen_ideal != g_banques_gen) {
                for (auto& par_stage : vus) for (auto& ensemble : par_stage) ensemble.clear();
                gen_ideal = g_banques_gen;
            }
            uint64_t hc = 14695981039346656037ull;
            if (nb[si] > 0) {
                hc = fnv1a(banques[si], (size_t)nb[si] * sizeof(int), hc);
                hc = fnv1a(infos[si], (size_t)nb[si] * sizeof(VkDescriptorBufferInfo), hc);
            }
            uint64_t hs = hc;
            const uintptr_t sp = (uintptr_t)sm;
            hs = fnv1a(&sp, sizeof sp, hs);
            uint64_t hd = 14695981039346656037ull;
            if (nb[si] > 0) {
                hd = fnv1a(banques[si], (size_t)nb[si] * sizeof(int), hd);
                for (int k = 0; k < nb[si]; k++) {
                    hd = fnv1a(&infos[si][k].buffer, sizeof infos[si][k].buffer, hd);
                    hd = fnv1a(&infos[si][k].range, sizeof infos[si][k].range, hd);
                }
            }
            if (vus[0][si].insert(hs).second) g_fw.ideal_shader_misses++; else g_fw.ideal_shader_hits++;
            if (vus[1][si].insert(hc).second) g_fw.ideal_content_misses++; else g_fw.ideal_content_hits++;
            if (vus[2][si].insert(hd).second) g_fw.ideal_dyn_misses++; else g_fw.ideal_dyn_hits++;
        }
        CacheEtage& ce = cache[si][cache_slot[si]];
        if (!sans_cache && !(surveille && si == 1)) {
            if (ce.gen == g_banques_gen && ce.n == nb[si] &&
                !memcmp(ce.banques, banques[si], (size_t)nb[si] * sizeof(int)) &&
                !memcmp(ce.infos, infos[si], (size_t)nb[si] * sizeof(VkDescriptorBufferInfo))) {
                sets[si] = ce.set, repris[si] = true, cache_hit[si] = true;
                g_fw.bank_cache_hits++;
            } else {
                g_fw.bank_cache_misses++;
            }
        } else {
            g_fw.bank_cache_bypasses++;
        }
    }
    {
        VkDescriptorSet neufs[2] = {};
        const uint32_t besoin = (repris[0] ? 0u : 1u << 0) | (repris[1] ? 0u : 1u << 1);
        if (besoin && !alloc_bank_sets(besoin, neufs)) {
            skip("descriptors exhausted", prog.label);
            return;
        }
        uint32_t k = 0;
        for (int si = 0; si < 2; si++)
            if (!repris[si]) sets[si] = neufs[k++];
    }
    VkWriteDescriptorSet writes[2 * NBQ + 1];
    uint32_t nw = 0;
    for (int si = 0; si < 2; si++) {
        if (repris[si]) continue;
        for (int k = 0; k < nb[si]; k++) {
            VkWriteDescriptorSet& w = writes[nw++];
            w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = sets[si];
            w.dstBinding = (uint32_t)banques[si][k];
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            w.pBufferInfo = &infos[si][k];
        }
        CacheEtage& ce = cache[si][cache_slot[si]];
        if (!sans_cache && ce.gen == g_banques_gen && ce.set) g_fw.bank_cache_evicts++;
        ce.gen = surveille && si == 1 ? 0 : g_banques_gen;   // jeu du dessin surveillé : jamais repris
        ce.sm = si == 0 ? vs : fs;
        ce.set = sets[si];
        ce.n = nb[si];
        memcpy(ce.banques, banques[si], (size_t)nb[si] * sizeof(int));
        memcpy(ce.infos, infos[si], (size_t)nb[si] * sizeof(VkDescriptorBufferInfo));
    }
    VkDescriptorBufferInfo dbg_info{};
    if (dbg_ssbo && surveille) {
        // RECOMP_DBG_SSBO (avec RECOMP_DRAW_WATCH) : tampon de débogage inscriptible en jeu 1, liaison 31,
        // pour un shader modifié à la main qui y range des valeurs de registres (lues après chaque image)
        dbg_info = {g.dbgbuf, 0, 65536};
        VkWriteDescriptorSet& w = writes[nw++];
        w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = sets[1];
        w.dstBinding = 31;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &dbg_info;
    }
    if (nw) { vkUpdateDescriptorSets(g.dev, nw, writes, 0, nullptr); g_fw.desc_writes += nw; }
    g.banques_repris += (repris[0] ? 1 : 0) + (repris[1] ? 1 : 0);
    g.banques_faits += (repris[0] ? 0 : 1) + (repris[1] ? 0 : 1);
    VkDescriptorSet all[3] = {sets[0], sets[1], g.texset};
    bind_desc_tracked(VK_PIPELINE_BIND_POINT_GRAPHICS, g.layout, 0, 3, all);
    vkCmdPushConstants(g.cb, g.layout, BANK_ALL_STAGES, 0, BANK_SIZES_BYTES, szs);
    dtm.mark();   // 4 : descripteurs
    // ---- tampons de sommets (chaque flux une fois par dessin : plusieurs attributs lisent souvent le même)
    // RECOMP_VB_VRAM : sommets lus par ce dessin (bornes des index, ou first + count), base_vertex compris
    const bool vbw = vbv_actif();
    int64_t vmin = 0, vmax = -1;
    if (vbw) {
        uint32_t a, z;
        if (d.kind == DrawCall::Arrays) vmin = d.first, vmax = (int64_t)d.first + d.count - 1;
        else if (d.index_type != 0 && vbw_index_bornes(d.index_addr, d.count, d.index_type == 1 ? 2 : 4, &a, &z))
            vmin = (int64_t)a + d.base_vertex, vmax = (int64_t)z + d.base_vertex;
    }
    uint32_t flux_lies = 0;
    for (int loc : vs->vin) {
        uint32_t a = loc < s.nattr ? s.attribs[loc] : 0;
        uint32_t st = (a >> 10) & 0x1f;
        if (flux_lies & (1u << st)) continue;
        flux_lies |= 1u << st;
        VkBuffer b = g.ring;
        uint64_t o = 0;
        if (st < 32 && s.vb[st].addr &&
            !(vbw && vbw_flux(s, st, d, vmin, vmax, &b, &o)) &&
            !find_pool(s.vb[st].addr, std::max<uint64_t>(s.vb[st].size, 1), &b, &o)) {
            // Repli (DARWIN-DEFERRED #8) : mémoire non importable → copie dans un tampon de transit lié comme sommet,
            // au lieu de lire l'anneau de constantes à 0 (sommets faux). RECOMP_NO_VB_STAGING=1 : ancien comportement.
            static const bool sans_repli = getenv("RECOMP_NO_VB_STAGING") != nullptr;
            const uint64_t sz = std::max<uint64_t>(s.vb[st].size, 1);
            VkBuffer sb = VK_NULL_HANDLE;
            VkDeviceMemory sm = VK_NULL_HANDLE;
            if (!sans_repli && mem_valid(s.vb[st].addr, sz) &&
                make_buffer(sz, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &sb, &sm)) {
                void* p = nullptr;
                if (vkMapMemory(g.dev, sm, 0, VK_WHOLE_SIZE, 0, &p) == VK_SUCCESS && p) {
                    memcpy(p, (const void*)GPTR(s.vb[st].addr), sz);
                    vkUnmapMemory(g.dev, sm);
                    b = sb, o = 0;
                    g.staging.push_back({sb, sm});
                    g.staging_bytes += sz;
                    static int nst = 0;
                    if (nst++ < 16)
                        HLOG("vk", "vertex buffer staged (unimportable): stream %u at 0x%llx +%llu ('%s')", st,
                             (unsigned long long)s.vb[st].addr, (unsigned long long)sz, prog.label.c_str());
                } else {
                    vkDestroyBuffer(g.dev, sb, nullptr);
                    vkFreeMemory(g.dev, sm, nullptr);
                }
            }
            if (b == g.ring) {
                static std::set<std::string> seen;
                if (seen.size() < 64 && seen.insert(prog.label + "|" + std::to_string(st)).second)
                    HLOG("vk", "vertex buffer not found: stream %u at 0x%llx ('%s')", st,
                         (unsigned long long)s.vb[st].addr, prog.label.c_str());
            }
        }
        vkCmdBindVertexBuffers(g.cb, st, 1, &b, &o);
    }
    // ---- état dynamique
    VkViewport vp;
    float vx = vp_x, vy = vp_y, vw = vp_w, vh = vp_h;
    // NVN suit glClipControl : en origine haut-gauche, Y normalisé +1 va à la ligne vy (haut), comme en
    // D3D, alors que Vulkan y met -1 → hauteur négative. Établi sur la cinématique : avec une hauteur
    // positive, la scène était rangée à l'envers en mémoire et chaque passe plein écran dont les UV
    // viennent d'un attribut de sommet (flou de mouvement, mise à l'échelle finale) la retournait.
    static const bool vp_vk = getenv("RECOMP_VIEWPORT_VK") != nullptr;   // diagnostic : ancienne convention
    if (nvn::g_origin_upper_left) {
        vp = vp_vk ? VkViewport{vx, vy, vw, vh, s.dr[0], s.dr[1]} : VkViewport{vx, vy + vh, vw, -vh, s.dr[0], s.dr[1]};
    } else {   // origine bas-gauche : y retourné
        vp = {vx, (float)H - vy, vw, -vh, s.dr[0], s.dr[1]};
    }
    static const bool sans_dyn = getenv("RECOMP_NO_DYN_CACHE") != nullptr;
    Vk::Dyn& ye = g.dyn;
    if (sans_dyn) ye.vp_ok = ye.sc_ok = ye.st_ok = ye.bl_ok = ye.db_ok = false;
    if (!ye.vp_ok || memcmp(&ye.vp, &vp, sizeof vp)) vkCmdSetViewport(g.cb, 0, 1, &vp), ye.vp = vp, ye.vp_ok = true;
    VkRect2D sc;
    if (s.sc[2] > 0 && s.sc[3] > 0) {
        int sy = nvn::g_origin_upper_left ? pix((float)s.sc[1] * rt_scale)
                                          : (int)H - pix((float)(s.sc[1] + s.sc[3]) * rt_scale);
        sc = {{std::max(0, pix((float)s.sc[0] * rt_scale)), std::max(0, sy)},
              {(uint32_t)std::max(1, pix((float)s.sc[2] * rt_scale)), (uint32_t)std::max(1, pix((float)s.sc[3] * rt_scale))}};
    } else {
        sc = {{0, 0}, {W, H}};
    }
    if (!ye.sc_ok || memcmp(&ye.sc, &sc, sizeof sc)) vkCmdSetScissor(g.cb, 0, 1, &sc), ye.sc = sc, ye.sc_ok = true;
    if (!ye.st_ok || ye.sref != (uint32_t)s.stencil_ref || ye.svm != (uint32_t)s.stencil_vmask ||
        ye.swm != (uint32_t)s.stencil_wmask) {
        vkCmdSetStencilReference(g.cb, VK_STENCIL_FACE_FRONT_AND_BACK, s.stencil_ref);
        vkCmdSetStencilCompareMask(g.cb, VK_STENCIL_FACE_FRONT_AND_BACK, s.stencil_vmask);
        vkCmdSetStencilWriteMask(g.cb, VK_STENCIL_FACE_FRONT_AND_BACK, s.stencil_wmask);
        ye.sref = (uint32_t)s.stencil_ref, ye.svm = (uint32_t)s.stencil_vmask, ye.swm = (uint32_t)s.stencil_wmask;
        ye.st_ok = true;
    }
    if (!ye.bl_ok || memcmp(ye.blend, s.blend_color, sizeof ye.blend)) {
        vkCmdSetBlendConstants(g.cb, s.blend_color);
        memcpy(ye.blend, s.blend_color, sizeof ye.blend);
        ye.bl_ok = true;
    }
    if (!ye.db_ok || memcmp(ye.dbias, s.poly_offset, sizeof ye.dbias)) {
        vkCmdSetDepthBias(g.cb, s.poly_offset[1], s.poly_offset[2], s.poly_offset[0]);
        memcpy(ye.dbias, s.poly_offset, sizeof ye.dbias);
        ye.db_ok = true;
    }
    // ---- dessin
    std::string mk;
    if (g.checkpoints) {
        char b[256];
        snprintf(b, sizeof b, "frame %llu draw %llu (%s n %u ×%u) '%s' vs %s fs %s", (unsigned long long)g.cur_frame + 1,
                 (unsigned long long)g.frame_draws, d.kind == DrawCall::Arrays ? "array" : "indexed", d.count, d.instances,
                 prog.label.c_str(), vs->hash.c_str(), fs ? fs->hash.c_str() : "-");
        mk = b;
        mark("before " + mk);
    }
    const int pq = prof_begin();
    if (d.kind == DrawCall::Arrays) {
        vkCmdDraw(g.cb, d.count, d.instances, d.first, d.base_instance);
    } else {
        VkBuffer b;
        uint64_t o;
        uint32_t isz = d.index_type == 0 ? 1 : d.index_type == 1 ? 2 : 4;
        if (d.index_type == 0 ||
            (!(vbw && vbw_lier(d.index_addr, d.index_addr, d.index_addr + (uint64_t)d.count * isz, &b, &o)) &&
             !find_pool(d.index_addr, (uint64_t)d.count * isz, &b, &o))) {
            skip(d.index_type == 0 ? "8-bit index" : "index buffer not found", prog.label);
            prof_end(pq, "(draw skipped)", "skipped");
            return;
        }
        vkCmdBindIndexBuffer(g.cb, b, o, d.index_type == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(g.cb, d.count, d.instances, 0, d.base_vertex, d.base_instance);
    }
    if (pq >= 0) {   // sans fragment shader : le vertex shader identifie le programme (20 variantes du même fichier)
        char pass[64];
        snprintf(pass, sizeof pass, "%ux%u%s", W, H, rts[0] ? "" : " depth only");
        prof_end(pq, prog.label + (fs ? " [fs " + fs->hash + "]" : " [no fs, vs " + vs->hash + "]"), pass,
                 (uint64_t)d.count * std::max(1u, (uint32_t)d.instances));
    }
    if (g.checkpoints) mark("after " + mk);
    if (watch_ring != ~0ull) {   // banque 2 vue par le GPU à l'exécution, contre son contenu à l'enregistrement
        static int nw = 0;
        if (getenv("RECOMP_DRAW_WATCH_PEEK") && nw++ < 40) {
            constexpr uint32_t SZ = 0x660;
            char path[96];
            snprintf(path, sizeof path, "drawdump/bank2_%llu_%llu", (unsigned long long)g.cur_frame + 1, (unsigned long long)g.frame_draws);
            _mkdir("drawdump");
            if (FILE* f = fopen((std::string(path) + ".rec.bin").c_str(), "wb")) fwrite(g.ringptr + watch_ring, 1, SZ, f), fclose(f);
            end_render();
            Readback r{};
            r.raw_addr = (uint64_t)(g.ringptr + watch_ring), r.raw_size = SZ; r.raw_host = true;
            if (make_buffer(SZ, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &r.b, &r.m)) {
                VkBufferCopy c{watch_ring, 0, SZ};
                vkCmdCopyBuffer(g.cb, g.ring, r.b, 1, &c);
                barrier_all();
                r.path = path;
                g_readbacks.push_back(r);
            }
        }
    }
    // RECOMP_GPU_SERIAL=1 : chaque dessin se termine avant le suivant (même lot : la cadence processeur /
    // GPU ne change pas) ; les marqueurs désignent alors exactement le dessin fautif
    static const bool serial = getenv("RECOMP_GPU_SERIAL") != nullptr;
    if (serial) end_render(), barrier_all();
    g.frame_draws++;
    g.cb_draws++;
    g.last_label = prog.label;
    if (sync_each()) flush_locked("isolated draw");
    else if (!soumettre_morceau()) borner_transit();
    dtm.mark();   // 5 : sommets, état dynamique, dessin
}

// ================================================================ calcul
// dimension NAK des images (0 1D, 2 1DArray, 3 2D, 4 2DArray, 5 3D) depuis le nom du traducteur
int img_dim_code(const std::string& d) {
    if (d == "1d") return 0;
    if (d == "1darray") return 2;
    if (d == "2d") return 3;
    if (d == "2darray") return 4;
    if (d == "3d") return 5;
    return -1;
}
// Promotion paresseuse vers STORAGE_BIT (revue agy) : recrée l'image avec STORAGE_BIT à la première liaison en
// image de stockage, en copiant l'ancien contenu. Les cibles couleur restent sans STORAGE_BIT tant qu'elles ne
// servent pas au calcul, ce qui garde la compression sans perte AGX. Les volumes 3D et RECOMP_EAGER_STORAGE gardent
// STORAGE_BIT dès la création. Mute Image en place (Image*/alias/by_addr restent valides) ; l'ancienne poignée part
// dans g.dead_images (retraite après la soumission qui peut encore la lire).
bool promote_storage(Image& im) {
    if (im.storage) return true;
    if (im.storage_failed || is_depth(im.fmt) || is_compressed(im.fmt)) return false;
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(g.pd, im.fmt, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
        im.storage_failed = true;
        return false;
    }
    const bool is3d = im.target == 2;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = is3d ? VK_IMAGE_TYPE_3D : (im.target == 0 || im.target == 3 ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D);
    ci.format = im.fmt;
    ci.extent = {im.w, ci.imageType == VK_IMAGE_TYPE_1D ? 1u : im.h, is3d ? std::max(1u, im.depth) : 1u};
    ci.mipLevels = im.levels;
    ci.arrayLayers = im.layers;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
               VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    if (im.target == 8 || im.target == 9) ci.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    ci.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    VkImage nimg = VK_NULL_HANDLE;
    if (vkCreateImage(g.dev, &ci, nullptr, &nimg) != VK_SUCCESS) {
        im.storage_failed = true;
        return false;
    }
    VkMemoryRequirements mr{};
    vkGetImageMemoryRequirements(g.dev, nimg, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkDeviceMemory nmem = VK_NULL_HANDLE;
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(g.dev, &ai, nullptr, &nmem) != VK_SUCCESS) {
        vkDestroyImage(g.dev, nimg, nullptr);
        im.storage_failed = true;
        return false;
    }
    vkBindImageMemory(g.dev, nimg, nmem, 0);
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = nimg;
    vi.viewType = is3d ? VK_IMAGE_VIEW_TYPE_3D
                       : (ci.imageType == VK_IMAGE_TYPE_1D ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_2D_ARRAY);
    vi.format = im.fmt;
    vi.subresourceRange = {im.aspect, 0, 1, 0, im.layers};
    if (!is3d && im.layers == 1) vi.viewType = ci.imageType == VK_IMAGE_TYPE_1D ? VK_IMAGE_VIEW_TYPE_1D : VK_IMAGE_VIEW_TYPE_2D;
    VkImageView nview = VK_NULL_HANDLE;
    if (vkCreateImageView(g.dev, &vi, nullptr, &nview) != VK_SUCCESS) {
        vkDestroyImage(g.dev, nimg, nullptr);
        vkFreeMemory(g.dev, nmem, nullptr);
        im.storage_failed = true;
        return false;
    }
    const bool was_init = im.initialized;
    const bool had_views = !im.views.empty() || !im.sviews.empty();
    // tex_write() met à jour g.texset sur l'hôte aussitôt (sans RECOMP_TEX_WRITE_BATCH) : vider et attendre le GPU
    // avant de retirer/remplacer les vues existantes évite tout prélèvement sur nimg avant sa copie.
    if (was_init || had_views) {
        flush_locked("promote storage");
        begin_frame();
        if (!g.ok) {
            vkDestroyImageView(g.dev, nview, nullptr);
            vkDestroyImage(g.dev, nimg, nullptr);
            vkFreeMemory(g.dev, nmem, nullptr);
            return false;
        }
    }
    if (g.in_render) end_render();
    if (was_init) {
        VkImageMemoryBarrier2 prep{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        prep.srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        prep.srcAccessMask = 0;
        prep.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        prep.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        prep.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        prep.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        prep.image = nimg;
        prep.subresourceRange = {im.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        VkDependencyInfo di0{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di0.imageMemoryBarrierCount = 1;
        di0.pImageMemoryBarriers = &prep;
        vkCmdPipelineBarrier2(g.cb, &di0);
        std::vector<VkImageCopy> cps;
        cps.reserve(im.levels);
        for (uint32_t l = 0; l < im.levels; l++) {
            VkImageCopy c{};
            c.srcSubresource = {im.aspect, l, 0, im.layers};
            c.dstSubresource = {im.aspect, l, 0, im.layers};
            c.extent = {std::max(1u, im.w >> l),
                        ci.imageType == VK_IMAGE_TYPE_1D ? 1u : std::max(1u, im.h >> l),
                        is3d ? std::max(1u, im.depth >> l) : 1u};
            cps.push_back(c);
        }
        vkCmdCopyImage(g.cb, im.img, VK_IMAGE_LAYOUT_GENERAL, nimg, VK_IMAGE_LAYOUT_GENERAL, (uint32_t)cps.size(), cps.data());
        VkImageMemoryBarrier2 post{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        post.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        post.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        post.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        post.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        post.oldLayout = post.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        post.image = nimg;
        post.subresourceRange = {im.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        VkDependencyInfo di1{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di1.imageMemoryBarrierCount = 1;
        di1.pImageMemoryBarriers = &post;
        vkCmdPipelineBarrier2(g.cb, &di1);
    }
    Image old{};
    old.img = im.img;
    old.mem = im.mem;
    old.bloc = im.bloc;
    old.moff = im.moff;
    old.mtaille = im.mtaille;
    old.view = im.view;
    old.views = std::move(im.views);
    old.sviews = std::move(im.sviews);
    im.views.clear();
    im.sviews.clear();
    old.bytes = im.bytes;
    if (im.refs == 0) {
        g.unref_bytes -= std::min(g.unref_bytes, old.bytes);
        g.unref_bytes += mr.size;
    }
    im.img = nimg;
    im.mem = nmem;
    im.view = nview;
    im.bloc = -1;
    im.moff = 0;
    im.mtaille = 0;
    im.bytes = mr.size;
    im.storage = true;
    if (old.img) {
        if (auto it = g_dl.mv_prof.find(old.img); it != g_dl.mv_prof.end()) {
            uint64_t dk = it->second;
            g_dl.mv_prof.erase(it);
            g_dl.mv_prof[im.img] = dk;
        }
        if (auto it = g_dl.cameras.find(old.img); it != g_dl.cameras.end()) {
            DlssPasses::Camera cam = std::move(it->second);
            g_dl.cameras.erase(it);
            g_dl.cameras.emplace(im.img, std::move(cam));
        }
        // N'invalider que les emplacements qui montraient les vues remplacées. Le vidage global
        // d'avant faisait réécrire toutes les textures déjà liées après chaque promotion STORAGE_BIT
        // (plusieurs milliers de descripteurs dans la transition Corneria, 2026-12-19).
        auto invalide_ecrites = [](std::unordered_map<uint32_t, uint64_t>& ecrites, const Image& vieille) {
            std::set<uint64_t> mortes;
            if (vieille.view) mortes.insert((uint64_t)vieille.view);
            for (const auto& [k, v] : vieille.views) if (v) mortes.insert((uint64_t)v);
            for (const auto& [k, v] : vieille.sviews) if (v) mortes.insert((uint64_t)v);
            for (auto it = ecrites.begin(); it != ecrites.end();)
                it = mortes.count(it->second) ? ecrites.erase(it) : std::next(it);
        };
        invalide_ecrites(g.tex_written, old);
        invalide_ecrites(g.img_written, old);
        const uint64_t retire = g.submitted + (g.recording ? 1 : 0);
        g.dead_images.emplace_back(retire, std::move(old));
        lie_raz();
        g_lie_evt++;
    }
    static int nlog = 0;
    if (nlog++ < 16)
        HLOG("vk", "promoted %ux%u fmt %u to STORAGE_BIT (was_init=%d, frame %llu)", im.w, im.h, im.nvnfmt, (int)was_init,
             (unsigned long long)g.cur_frame + 1);
    return true;
}
VkImageView storage_view(Image& im, int dim) {
    auto it = im.sviews.find(dim);
    if (it != im.sviews.end()) return it->second;
    bool is3d = im.target == 2;
    static const VkImageViewType vt[] = {VK_IMAGE_VIEW_TYPE_1D, VK_IMAGE_VIEW_TYPE_1D, VK_IMAGE_VIEW_TYPE_1D_ARRAY,
                                         VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_VIEW_TYPE_3D};
    if (!im.storage || dim < 0 || dim > 5 || (dim == 5) != is3d) return im.sviews[dim] = VK_NULL_HANDLE;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = im.img;
    vi.viewType = vt[dim];
    vi.format = im.fmt;
    uint32_t layers = (dim == 2 || dim == 4) ? im.layers : 1;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
    VkImageView v = VK_NULL_HANDLE;
    vkCreateImageView(g.dev, &vi, nullptr, &v);
    return im.sviews[dim] = v;
}
// Écrit le descripteur d'image de stockage de la poignée (id de texture dans les bits 0-19).
void bind_image(uint64_t handle, uint64_t texpool, int dim) {
    uint32_t tid = handle & 0xfffff;
    nvn::TexDesc td;
    bool have = false;
    {
        std::lock_guard<std::mutex> lk(nvn::g_desc_lk);
        nvn::g_texpool.with_key(texpool, [&](const nvn::TexPool& p) {
            auto it = p.desc.find(tid);
            if (it != p.desc.end()) td = it->second, have = true;
        });
    }
    if (!have || tid >= TEX_MAX) return;
    Image* im = get_image(td.tex);
    if (g.dbg) dbg_tex("img", (int)tid, td.tex);
    if (!im) return;
    if (im->target == 2) {   // RECOMP_3D_LOG : volume 3D écrit par un calcul
        static const bool log3d = getenv("RECOMP_3D_LOG") != nullptr;
        static int n3 = 0;
        if (log3d && n3++ < 24)
            HLOG("vk", "3D storage image %ux%u fmt %u (texture %u) bound, frame %llu, last program '%s'", im->w, im->h,
                 im->nvnfmt, tid, (unsigned long long)g.cur_frame + 1, g.last_label.c_str());
    }
    const bool is3d_bind = im->target == 2;
    if (dim >= 0 && dim <= 5 && (dim == 5) == is3d_bind) promote_storage(*im);   // promotion paresseuse (revue agy)
    image_to_general(*im);
    VkImageView v = storage_view(*im, dim);
    if (!v) {
        static int nw = 0;
        if (nw++ < 8) HLOG("vk", "image %u (NVN fmt %u, target %u) not bindable as storage dim %d", tid, im->nvnfmt, im->target, dim);
        return;
    }
    auto& w = g.img_written[tid * 8 + dim];
    if (w == (uint64_t)v) return;
    w = (uint64_t)v;
    tw_site_storage++;
    tex_write(10 + dim, tid, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, {VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_GENERAL});
}

void dispatch(const nvn::GfxState& s, uint32_t gx, uint32_t gy, uint32_t gz) {
    std::lock_guard<std::mutex> lk(g_vk_lk);
    ensure_init();
    if (!g.ok) return;
    begin_frame();
    nvn::ProgramInfo prog;
    if (!nvn::g_prog.find_key(s.program, &prog)) return;
    ShaderMod* cs = nullptr;
    for (auto& st : prog.stages)
        if (st.stage == 5) cs = get_shader(st.hash);
    if (!cs) {
        skip("missing compute shader", prog.label);
        return;
    }
    static const bool no_glob = getenv("RECOMP_NO_GLOBAL_MEM") != nullptr;   // diagnostic
    if (cs->glob && no_glob) {
        skip("compute with global memory disabled", prog.label);
        return;
    }
    if (user_skip(prog.label, cs)) {
        skip("RECOMP_SKIP", prog.label);
        return;
    }
    {   // RECOMP_DISPATCH_LOG=1 : chaque programme de calcul exécuté (une fois), disposition de sa banque 0
        static const bool dlog = getenv("RECOMP_DISPATCH_LOG") != nullptr;
        static std::set<std::string> seen;
        if (dlog && seen.insert(cs->hash).second)
            HLOG("vk", "compute %s '%s' %ux%ux%u: UBO %d, storage buffers %d, inline words %d%s", cs->hash.c_str(),
                 prog.label.c_str(), gx, gy, gz, cs->c0[0], cs->c0[4], cs->c0[3], cs->glob ? ", global memory" : "");
    }
    end_render(4);
    shader_servi(cs, prog.label);
    if (g.dbg) {
        g.dbg_dump = false;
        HLOG("vkdbg", "dispatch %ux%ux%u '%s'", gx, gy, gz, prog.label.c_str());
    }
    // Banque 0 du calcul : en-tête 0x10, puis 16 o par tampon uniforme, 8 o par texture combinée k,
    // 8 o par image k. Les nombres viennent de la section de contrôle (ligne « c0 » des métadonnées) ;
    // règle vérifiée sur 10 étages (taille totale = mot 0xb8). Ex. : SDF du texte (2 tampons, 0 texture)
    // image 0 en 0x30 ; intégration du brouillard t0 en 0x20, image 1 en 0x30 ; effacement de
    // l'accumulation images 5-7 en 0x48-0x58. À défaut : un tampon, textures jusqu'à la dernière lue.
    // Disposition complète (établie sur 0098, b775, ff25 et la lumière du brouillard avec la taille totale de
    // l'octet 0xba) : 0x10 + données en ligne (octet 0xa9, en mots, arrondies à 16 o ;
    // nvnCommandBufferPushComputeConstants) + 16 o par tampon uniforme + 16 o par tampon de stockage (adresse
    // invitée, taille) + 8 o par texture + 8 o par texture séparée + 8 o par échantillonneur séparé + 8 o par image.
    uint32_t ntex = 0, tex_base = 0x20;
    const uint32_t inl = ((uint32_t)std::max(0, cs->c0[3]) * 4 + 15) & ~15u;
    const uint32_t nssbo = (uint32_t)std::max(0, cs->c0[4]);
    const uint32_t nsept = (uint32_t)std::max(0, cs->c0[5]), nseps = (uint32_t)std::max(0, cs->c0[6]);
    const uint32_t ssbo_base = 0x10 + inl + 0x10 * (uint32_t)std::max(0, cs->c0[0]);
    if (cs->c0[0] >= 0) {
        tex_base = ssbo_base + 0x10 * nssbo;
        ntex = (uint32_t)cs->c0[1];
    } else {
        for (auto& th : cs->texh)
            if (th.first == 0 && th.second >= 0x20) ntex = std::max(ntex, (th.second - 0x20) / 8 + 1);
    }
    const uint32_t sept_base = tex_base + 8 * ntex, seps_base = sept_base + 8 * nsept;
    const uint32_t img_base = seps_base + 8 * nseps;
    auto img_slot = [&](uint32_t off) -> int {
        int k = off >= img_base ? (int)((off - img_base) / 8) : -1;
        return k >= 0 && k < 64 ? k : -1;
    };
    for (auto& ih : cs->img) {
        int slot = ih.bank == 0 ? img_slot(ih.off) : -1;
        uint64_t h = slot >= 0 ? s.img[5][slot] : 0;
        if (h) {
            bind_image(h, s.texpool, img_dim_code(ih.dim));
            bind_handle(h, s.texpool, s.samppool, cs->tex);   // TXQ sur la même poignée
        }
    }
    for (uint32_t k = 0; k < ntex && k < 32; k++)
        if (uint64_t h = s.tex[5][k]) bind_handle(h, s.texpool, s.samppool, cs->tex);
    for (uint32_t k = 0; k < nsept && k < 64; k++)   // textures et échantillonneurs séparés (combinés par le shader)
        if (uint64_t h = s.septex[5][k]) bind_tex_id((uint32_t)(h & 0xfffff), s.texpool, cs->tex, h);
    for (uint32_t k = 0; k < nseps && k < 64; k++)
        if (uint64_t h = s.sepsamp[5][k]) bind_samp_id((uint32_t)((h >> 20) & 0xfff), s.samppool);
    // pipeline
    VkPipeline pipe = VK_NULL_HANDLE;
    auto pit = g.cpipelines.find((uint64_t)cs->mod);
    if (pit != g.cpipelines.end()) {
        pipe = pit->second;
    } else {   // précompilé d'habitude (warm_up) : shader absent du cache au démarrage
        const auto t_creation = std::chrono::steady_clock::now();
        pipe = create_compute_pipeline(cs->mod);
        lent_au_premier_usage("compute", cs->hash, t_creation);
        if (!pipe) HLOG("vk", "compute pipeline creation failed ('%s')", prog.label.c_str());
        g.cpipelines[(uint64_t)cs->mod] = pipe;
        g.pc_dirty++;
    }
    if (!pipe) {
        skip("compute pipeline not created", prog.label);
        return;
    }
    // banques : 0 = pilote (poignées d'images), 3 + k = tampon uniforme k (hypothèse : lue en c[3])
    VkDescriptorSet set;
    if (!alloc_bank_sets(1u << 0, &set)) {  // compute constant banks use set 0
        skip("compute descriptors exhausted", prog.label);
        return;
    }
    std::vector<VkDescriptorBufferInfo> infos(cs->banks.size());
    // Tailles vraies des banques (mots), moitié vsz lue par le calcul (glsl.py) ; zéro ailleurs.
    uint32_t szs[BANK_SIZES_BYTES / 4] = {};
    std::vector<VkWriteDescriptorSet> writes;
    for (size_t k = 0; k < cs->banks.size(); k++) {
        int bank = cs->banks[k];
        VkDescriptorBufferInfo bi{g.ring, 0, 256};
        bool ubo_ok = false;   // banque invitée résolue : sinon sa taille reste nulle (zéros, pas de lecture hors plage)
        if (bank == 0) {
            // 0x000-0x5ff : banque 0 de NVN ; 0x600-0xfff : table de traduction de la mémoire globale
            // (glsl.py, GTAB) : nombre de pools, puis en 0x610 + 32 k : base invitée, adresse Vulkan, taille
            constexpr uint32_t B0 = 0x1000, GTAB = 0x600;
            const uint64_t off = ring_take(B0);
            uint8_t* p = g.ringptr + off;
            memset(p, 0, B0);
            uint32_t ng[3] = {gx, gy, gz};
            memcpy(p, ng, 12);   // nombre de groupes (emplacement supposé)
            if (inl) memcpy(p + 0x10, s.pushc, std::min<uint32_t>(inl, sizeof s.pushc));
            for (uint32_t k = 0; k < (uint32_t)std::max(0, cs->c0[0]) && k < 32; k++) {
                const uint64_t d[2] = {s.ubo[5][k].addr, s.ubo[5][k].size};
                if (0x10 + inl + 16 * k + 16 <= GTAB) memcpy(p + 0x10 + inl + 16 * k, d, 16);
            }
            for (uint32_t k = 0; k < nssbo && k < 32; k++) {
                const nvn::Range& r = s.ssbo[5][k];
                if (cs->glob && r.addr && r.size) vbw_ecriture(r.addr, r.size);   // RECOMP_VB_VRAM : écrit par le GPU
                const uint64_t d[2] = {r.addr, r.size};
                if (ssbo_base + 16 * k + 16 <= GTAB) memcpy(p + ssbo_base + 16 * k, d, 16);
                if (cs->glob && r.addr && r.size && !getenv("RECOMP_GLOB_RETOUR_SEUL") && !guest_devaddr(r.addr, r.size)) {   // importe sa fenêtre au besoin
                    static int nmiss = 0;
                    if (nmiss++ < 10)
                        HLOG("vk", "storage buffer %u of compute '%s' outside the pools (0x%llx +0x%llx): accesses skipped", k,
                             prog.label.c_str(), (unsigned long long)r.addr, (unsigned long long)r.size);
                }
            }
            if (cs->glob) {   // table des fenêtres importées que le calcul peut lire par adresse (voir glob_fenetre)
                glob_retour();
                // RECOMP_GLOB_RETOUR_SEUL=1 (essai) : ni pré-import ni balayage, le tampon de retour fait tout le travail
                static const bool retour_seul = getenv("RECOMP_GLOB_RETOUR_SEUL") != nullptr;
                const bool tout = imports_entiers();   // comme en 1.0.2 : tous les pools, en entier
                if (tout) import_all_pools();
                const auto plages = retour_seul || tout ? std::vector<std::pair<uint64_t, uint64_t>>() : nvn_pool_plages();
                for (uint32_t k = 0; !retour_seul && k < (uint32_t)std::max(0, cs->c0[0]) && k < 32; k++) {
                    glob_fenetre(s.ubo[5][k].addr, s.ubo[5][k].size);
                    if (!tout) glob_balayer(s.ubo[5][k], 0x10000, plages);
                }
                for (uint32_t k = 0; !retour_seul && k < nssbo && k < 32; k++) {
                    glob_fenetre(s.ssbo[5][k].addr, s.ssbo[5][k].size);
                    if (!tout) glob_balayer(s.ssbo[5][k], 0x40000, plages);
                }
                std::vector<const PoolBuf*> ordre;   // fenêtres des calculs d'abord, puis les plus récentes
                for (auto& pl : g.pools)
                    if (pl.dev) ordre.push_back(&pl);
                std::stable_sort(ordre.begin(), ordre.end(), [](const PoolBuf* a, const PoolBuf* b) {
                    return a->calc != b->calc ? a->calc : a->last > b->last;
                });
                uint32_t n = 0;
                for (const PoolBuf* pl : ordre) {
                    if (0x610 + 32 * n + 32 > B0) break;
                    const uint64_t t[4] = {pl->base, pl->dev, pl->size, 0};
                    memcpy(p + 0x610 + 32 * n, t, 32);
                    n++;
                }
                memcpy(p + GTAB, &n, 4);
                memcpy(p + GTAB + 8, &g.fb_dev, 8);   // tampon de retour des adresses absentes (gxl_miss, glsl.py)
                static bool plein = false;
                if (!plein && n < ordre.size() && ordre[n]->calc) {
                    plein = true;
                    HLOG("vk", "global memory table full: %zu compute windows for %u entries", ordre.size(), n);
                }
            }
            for (uint32_t t = 0; t < ntex && t < 32; t++) if (tex_base + 8 * t + 8 <= GTAB) memcpy(p + tex_base + 8 * t, &s.tex[5][t], 8);
            for (uint32_t t = 0; t < nsept && t < 64; t++) if (sept_base + 8 * t + 8 <= GTAB) memcpy(p + sept_base + 8 * t, &s.septex[5][t], 8);
            for (uint32_t t = 0; t < nseps && t < 64; t++) if (seps_base + 8 * t + 8 <= GTAB) memcpy(p + seps_base + 8 * t, &s.sepsamp[5][t], 8);
            for (auto& ih : cs->img) {
                int slot = ih.bank == 0 ? img_slot(ih.off) : -1;
                if (slot >= 0 && ih.off + 8 <= GTAB) memcpy(p + ih.off, &s.img[5][slot], 8);
            }
            bi = {g.ring, off, B0};
        } else if (bank >= 3 && bank - 3 < 32 && s.ubo[5][bank - 3].addr) {
            auto& u = s.ubo[5][bank - 3];
            ubo_ok = bank_from_guest(u.addr, u.size, &bi);
        }
        infos[k] = bi;
        if (bank < BANK_UBOS) {
            if (bank == 0) szs[bank] = 0x1000 / 4;   // banque pilote : entièrement établie par le runtime
            else if (bank >= 3 && bank - 3 < 32 && s.ubo[5][bank - 3].addr && ubo_ok)
                szs[bank] = (uint32_t)(std::min<uint64_t>(s.ubo[5][bank - 3].size, bi.range) / 4);   // plancher : voir le chemin des dessins
        }
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set;
        w.dstBinding = bank;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        w.pBufferInfo = &infos[k];
        writes.push_back(w);
    }
    if (!writes.empty()) vkUpdateDescriptorSets(g.dev, (uint32_t)writes.size(), writes.data(), 0, nullptr);
    vkCmdBindPipeline(g.cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    note_shader(cs);
    bind_desc_tracked(VK_PIPELINE_BIND_POINT_COMPUTE, g.layout, 0, 1, &set);
    bind_desc_tracked(VK_PIPELINE_BIND_POINT_COMPUTE, g.layout, 2, 1, &g.texset);
    vkCmdPushConstants(g.cb, g.layout, BANK_ALL_STAGES, 0, BANK_SIZES_BYTES, szs);
    std::string mk;
    if (g.checkpoints) {
        char b[256];
        snprintf(b, sizeof b, "frame %llu compute %llu (%ux%ux%u) '%s' cs %s", (unsigned long long)g.cur_frame + 1,
                 (unsigned long long)g.frame_dispatches, gx, gy, gz, prog.label.c_str(), cs->hash.c_str());
        mk = b;
        mark("before " + mk);
    }
    const int pq = prof_begin();
    vkCmdDispatch(g.cb, gx, gy, gz);
    g_fw.dispatches++;
    if (pq >= 0) prof_end(pq, prog.label + " [calcul " + cs->hash + "]");
    if (g.checkpoints) mark("after " + mk);
    barrier_all();
    g.frame_dispatches++;
    g.last_label = prog.label + " (calcul)";
    if (sync_each()) flush_locked("isolated compute");
    else borner_transit();
}

std::atomic<uint64_t> g_flush_us{0}, g_flush_n{0};   // vidages (FenceSync) : temps cumulé (soumission et attentes)
uint64_t flush_async() {
    std::lock_guard<std::mutex> lk(g_vk_lk);
    if (!g.ok) return 0;
    auto t0 = std::chrono::steady_clock::now();
    submit_locked("vidage");
    if (!g.async) wait_serial(g.submitted, "vidage");
    g_flush_us += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
    g_flush_n++;
    return g.submitted;
}
void flush() {
    const uint64_t v = flush_async();
    std::lock_guard<std::mutex> lk(g_vk_lk);
    if (g.ok) wait_serial(v, "vidage");
}

// Fil de complétion : exécute les rappels (signal des syncs NVN) quand le GPU atteint leur valeur.
namespace {
std::mutex g_cq_lk;
std::condition_variable g_cq_cv;
std::deque<std::pair<uint64_t, std::function<void()>>> g_cq;   // valeurs croissantes
void completion_thread() {
    for (;;) {
        uint64_t want;
        {
            std::unique_lock<std::mutex> lk(g_cq_lk);
            g_cq_cv.wait(lk, [] { return !g_cq.empty(); });
            want = g_cq.front().first;
        }
        VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wi.semaphoreCount = 1;
        wi.pSemaphores = &g.timeline;
        wi.pValues = &want;
        VkResult r = vkWaitSemaphores(g.dev, &wi, 50000000ull);   // 50 ms, puis nouvel essai
        uint64_t done = gpu_done_serial();
        if ((r != VK_SUCCESS && r != VK_TIMEOUT) || g.lost) done = ~0ull;   // périphérique perdu : tout libérer
        std::vector<std::function<void()>> run;
        uint64_t premiere = 0, derniere = 0;
        {
            std::lock_guard<std::mutex> lk(g_cq_lk);
            while (!g_cq.empty() && g_cq.front().first <= done) {
                if (!premiere) premiere = g_cq.front().first;
                derniere = g_cq.front().first;
                run.push_back(std::move(g_cq.front().second));
                g_cq.pop_front();
            }
        }
        if (!run.empty() && g_svc_timing.load(std::memory_order_relaxed))
            HLOG("gsync", "completion serial %llu: running %zu callback(s), serials %llu..%llu",
                 (unsigned long long)done, run.size(), (unsigned long long)premiere,
                 (unsigned long long)derniere);
        for (auto& f : run) f();
    }
}
}  // namespace
void when_done(uint64_t serial, std::function<void()> fn) {
    const bool deja = !serial || !g.ok || g.lost || gpu_done_serial() >= serial;
    if (g_svc_timing.load(std::memory_order_relaxed))
        HLOG("gsync", "when_done serial %llu: %s", (unsigned long long)serial, deja ? "already complete" : "queued");
    if (deja) {
        fn();
        return;
    }
    static std::once_flag once;
    std::call_once(once, [] { std::thread(completion_thread).detach(); });
    {
        std::lock_guard<std::mutex> lk(g_cq_lk);
        g_cq.emplace_back(serial, std::move(fn));
    }
    g_cq_cv.notify_one();
}

void barrier(bool elide) {
    std::lock_guard<std::mutex> lk(g_vk_lk);
    if (!g.ok || !g.recording) return;
    g_fw.bar_total++;
    // Élision par continuité (RECOMP_BARRIER_ELIDE, preuve par analyse du flux dans nvn_execute) : la passe se
    // poursuit sur les mêmes cibles sans qu'aucune lecture d'une cible écrite, copie, calcul ou vidage ne sépare
    // les dessins — l'ordre de rastérisation à l'intérieur de la passe couvre déjà les écritures de cibles, et les
    // lectures antérieures des autres ressources sont ordonnancées par les fins de passe/copies où elles ont lieu.
    if (elide && g.in_render) {
        g_fw.bar_elided++;
        return;
    }
    end_render(3);
    barrier_all();
}


// RECOMP_POOL_AUDIT=N : toutes les N images, 256 octets par Mo de chaque pool importé sont relus par le
// GPU et comparés au processeur (date le moment où un import ne voit plus la mémoire du jeu)
void pool_audit(uint64_t frame) {
    constexpr uint64_t S = 256, STEP = 0x100000;
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof pmc;
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof pmc))
        HLOG("vk", "check frame %llu: working set %.0f MB, private memory %.0f MB, page faults %lu",
             (unsigned long long)frame, pmc.WorkingSetSize / 1048576.0, pmc.PrivateUsage / 1048576.0, pmc.PageFaultCount);
    if (g.mem_budget && vkGetPhysicalDeviceMemoryProperties2) {
        VkPhysicalDeviceMemoryBudgetPropertiesEXT bp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
        VkPhysicalDeviceMemoryProperties2 mp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
        mp.pNext = &bp;
        vkGetPhysicalDeviceMemoryProperties2(g.pd, &mp);
        for (uint32_t h = 0; h < mp.memoryProperties.memoryHeapCount; h++)
            HLOG("vk", "check frame %llu: heap %u (%s, %.0f MB): used %.0f MB / budget %.0f MB", (unsigned long long)frame, h,
                 (mp.memoryProperties.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? "video" : "system",
                 mp.memoryProperties.memoryHeaps[h].size / 1048576.0, bp.heapUsage[h] / 1048576.0, bp.heapBudget[h] / 1048576.0);
    }
    for (auto& pb : g.pools) {
        Readback r{};
        std::vector<VkBufferCopy> cps;
        for (uint64_t o = 0; o + S <= pb.size; o += STEP) {
            r.audit.push_back({pb.base + o, S, (uint64_t)cps.size() * S});
            cps.push_back({o, (uint64_t)cps.size() * S, S});
        }
        if (cps.empty() || !make_buffer(cps.size() * S, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &r.b, &r.m))
            continue;
        barrier_all();
        vkCmdCopyBuffer(g.cb, pb.buf, r.b, (uint32_t)cps.size(), cps.data());
        barrier_all();
        r.raw_addr = pb.base;
        r.audit_frame = frame;
        r.path = "contrôle";
        g_readbacks.push_back(std::move(r));
    }
}

// Diagnostic : copie par le GPU d'une plage de mémoire invitée, lue à travers le pool importé ; à la fin
// du travail GPU, comparée au contenu que voit le processeur au même instant (import périmé ?)
// Région NVN {x, y, z, l, h, p} → sous-ressource et étendue Vulkan (z / p = couches des tableaux)
static bool copy_region(const Image& im, uint32_t level, uint32_t layer, const int32_t* r, VkImageSubresourceLayers* sub,
                        VkOffset3D* off, VkExtent3D* ext) {
    const bool arr = im.layers > 1 || im.target == 4 || im.target == 8 || im.target == 9;
    if (r[3] <= 0 || r[4] <= 0 || level >= im.levels) return false;
    const int32_t z = std::max(0, r[2]), d = std::max(1, r[5]);
    *sub = {im.aspect & ~VK_IMAGE_ASPECT_STENCIL_BIT ? im.aspect & ~VK_IMAGE_ASPECT_STENCIL_BIT : im.aspect, level,
            arr ? layer + (uint32_t)z : layer, arr ? (uint32_t)d : 1u};
    if (sub->baseArrayLayer + sub->layerCount > im.layers) return false;
    // région bornée au niveau (une copie hors de l'image fait perdre le périphérique). Pour une image réduite,
    // la région NVN reste dans la grille invitée : conversion par continuité [x,x+l) → [floor(x s),ceil((x+l) s)),
    // exacte pour les facteurs alignés sur la grille 1/1024 exigés par RECOMP_SHADOW_SCALE.
    const uint32_t lw = std::max(1u, im.w >> level), lh = std::max(1u, im.h >> level);
    const uint32_t gx = (uint32_t)std::max(0, r[0]), gy = (uint32_t)std::max(0, r[1]);
    const uint32_t x = (uint32_t)std::floor((double)gx * im.scale_x);
    const uint32_t y = (uint32_t)std::floor((double)gy * im.scale_y);
    if (x >= lw || y >= lh || (!arr && z > 0)) return false;   // volumes 3D : non gérés ici
    const uint32_t x1 = (uint32_t)std::ceil(((double)gx + (uint32_t)r[3]) * im.scale_x);
    const uint32_t y1 = (uint32_t)std::ceil(((double)gy + (uint32_t)r[4]) * im.scale_y);
    *off = {(int32_t)x, (int32_t)y, 0};
    *ext = {std::min(std::max(1u, x1 - x), lw - x), std::min(std::max(1u, y1 - y), lh - y), 1u};
    // formats compressés : décalage et étendue en blocs entiers (sauf bord du niveau)
    if (is_compressed(im.fmt) && ((x | y) & 3)) return false;
    return true;
}

void copy_buffer_to_texture(uint64_t src, uint64_t texkey, uint32_t level, uint32_t layer, const int32_t* region) {
    std::lock_guard<std::mutex> lk(g_vk_lk);
    ensure_init();
    if (!g.ok) return;
    g_fw.copies++;
    begin_frame();
    Image* im = get_image(texkey);
    if (!im) return;
    static const char* no_copy = getenv("RECOMP_NO_COPY_TEX");   // diagnostic : 0 = toutes, sinon largeur cible
    if (no_copy && (atoi(no_copy) == 0 || (uint32_t)atoi(no_copy) == im->w)) return;
    // Ancien contournement (README, limite 28, résolue) : RECOMP_SKIP_COPY_TEX_1X1=1 laisse les textures 1×1
    // par défaut en gris neutre. Le texte en pavés venait de la source lue trop tard (voir plus bas).
    static const bool skip_1x1 = getenv("RECOMP_SKIP_COPY_TEX_1X1") != nullptr;
    if (im->w == 1 && im->h == 1 && skip_1x1) return;
    VkBufferImageCopy c{};
    if (im->target == 2) {   // RECOMP_3D_LOG : volume 3D rempli par une copie, région demandée
        static const bool log3d = getenv("RECOMP_3D_LOG") != nullptr;
        static int n3 = 0;
        if (log3d && n3++ < 24)
            HLOG("vk", "CopyBufferToTexture to a 3D texture %ux%u fmt %u level %u: region %d,%d,%d %dx%dx%d, frame %llu", im->w,
                 im->h, im->nvnfmt, level, region[0], region[1], region[2], region[3], region[4], region[5],
                 (unsigned long long)g.cur_frame + 1);
    }
    if (!copy_region(*im, level, layer, region, &c.imageSubresource, &c.imageOffset, &c.imageExtent)) return;
    // données serrées : lignes de blocs 4×4 pour les formats compressés
    const uint32_t unit = is_compressed(im->fmt) ? 4 : 1;
    const uint64_t row = (uint64_t)((c.imageExtent.width + unit - 1) / unit) * im->bpu;
    const uint64_t size = row * ((c.imageExtent.height + unit - 1) / unit) * c.imageExtent.depth * c.imageSubresource.layerCount;
    VkBuffer b;
    uint64_t o;
    if (!find_pool(src, size, &b, &o)) {
        static int n = 0;
        if (n++ < 20) HLOG("vk", "CopyBufferToTexture: source 0x%llx +0x%llx outside the pools", (unsigned long long)src, (unsigned long long)size);
        return;
    }
    {   // RECOMP_COPY_ARRAY_LOG=1 (diagnostic) : chaque copie vers une texture en tableau
        static const bool tab = getenv("RECOMP_COPY_ARRAY_LOG") != nullptr;
        static int nt = 0;
        if (tab && im->layers > 1 && nt++ < 4000)
            HLOG("vk", "frame %llu: array copy to %ux%ux%u fmt %u (key %llx): level %u layer %u +%u, %llu bytes from 0x%llx, "
                       "hash %016llx", (unsigned long long)g.cur_frame + 1, im->w, im->h, im->layers, im->nvnfmt,
                 (unsigned long long)texkey, c.imageSubresource.mipLevel, c.imageSubresource.baseArrayLayer,
                 c.imageSubresource.layerCount, (unsigned long long)size, (unsigned long long)src,
                 (unsigned long long)hash_bloc((const uint8_t*)GPTR(src), std::min<uint64_t>(size, 4096)));
    }
    {   // une ligne par type de texture cible (taille, couches, format)
        static std::set<std::array<uint32_t, 4>> seen;
        if (seen.size() < 64 && seen.insert({im->w, im->h, im->layers, im->nvnfmt}).second)
            HLOG("vk", "CopyBufferToTexture 0x%llx → %ux%u×%u fmt %u level %u layer %u: %d,%d %ux%u ×%u (%llu bytes)",
                 (unsigned long long)src, im->w, im->h, im->layers, im->nvnfmt, level, c.imageSubresource.baseArrayLayer,
                 c.imageOffset.x, c.imageOffset.y, c.imageExtent.width, c.imageExtent.height, c.imageSubresource.layerCount,
                 (unsigned long long)size);
    }
    if (getenv("RECOMP_COPY_LOG") && size <= 64) {   // diagnostic : octets copiés (petites textures)
        std::string hex;
        for (uint64_t k = 0; k < size; k++) {
            char b[4];
            snprintf(b, sizeof b, "%02x", ((const uint8_t*)GPTR(src))[k]);
            hex += b;
        }
        HLOG("vk", "  copy to %ux%u fmt %u (key %llx): %s", im->w, im->h, im->nvnfmt, (unsigned long long)texkey, hex.c_str());
    }
    image_to_general(*im);   // contenu initial d'abord, la copie ne doit pas être écrasée ensuite
    end_render(5);
    // Source figée au moment de la soumission (petites copies) : le GPU n'exécute la copie qu'au vidage
    // suivant, et le jeu réécrit entre-temps son tampon de transfert. Les textures 1×1 par défaut lisaient
    // ainsi (16, …, 92) au lieu du blanc copié : texte en pavés (README, limite 28, résolue).
    static const bool no_snap = getenv("RECOMP_COPY_IN_PLACE") != nullptr;   // diagnostic : ancien comportement
    if (size <= (4u << 20) && !no_snap) {
        VkBuffer sb;
        VkDeviceMemory sm;
        if (make_buffer(std::max<uint64_t>(size, 4), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &sb, &sm)) {
            void* p = nullptr;
            vkMapMemory(g.dev, sm, 0, VK_WHOLE_SIZE, 0, &p);
            memcpy(p, (const void*)GPTR(src), size);
            vkUnmapMemory(g.dev, sm);
            c.bufferOffset = 0;
            barrier_all();
            vkCmdCopyBufferToImage(g.cb, sb, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
            barrier_all();
            g.staging.push_back({sb, sm});
            g.staging_bytes += size;
            return;
        }
    }
    // vkCmdCopyBufferToImage : décalage multiple de 4 et de la taille d'un texel ou d'un bloc
    if (o % 4 || o % im->bpu) return;
    c.bufferOffset = o;
    barrier_all();
    vkCmdCopyBufferToImage(g.cb, b, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    barrier_all();
}

void clear_texture(uint64_t texkey, uint32_t level, uint32_t layer, const int32_t* region, const float* color) {
    std::lock_guard<std::mutex> lk(g_vk_lk);
    ensure_init();
    if (!g.ok) return;
    begin_frame();
    Image* im = get_image(texkey);
    if (!im || is_compressed(im->fmt)) return;
    VkImageSubresourceLayers sub;
    VkOffset3D off;
    VkExtent3D ext;
    if (!copy_region(*im, level, layer, region, &sub, &off, &ext)) return;
    {
        static int n = 0;
        if (n++ < 40)
            HLOG("vk", "ClearTexture %ux%u×%u fmt %u level %u: %d,%d %ux%u color %g %g %g %g", im->w, im->h, im->layers,
                 im->nvnfmt, sub.mipLevel, off.x, off.y, ext.width, ext.height, color[0], color[1], color[2], color[3]);
    }
    image_to_general(*im);
    end_render(5);
    barrier_all();
    VkImageSubresourceRange rr{sub.aspectMask, sub.mipLevel, 1, sub.baseArrayLayer, sub.layerCount};
    // région entière seulement (vkCmdClearColorImage n'a pas de rectangle) ; sinon, approximation par
    // la sous-ressource entière, journalisée
    const bool whole = off.x == 0 && off.y == 0 && ext.width >= std::max(1u, im->w >> level) && ext.height >= std::max(1u, im->h >> level);
    if (!whole) {
        static int n = 0;
        if (n++ < 10) HLOG("vk", "ClearTexture partial %ux%u at %d,%d on %ux%u: whole level cleared", ext.width, ext.height, off.x, off.y, im->w, im->h);
    }
    if (is_depth(im->fmt)) {
        VkClearDepthStencilValue v{color[0], 0};
        vkCmdClearDepthStencilImage(g.cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &rr);
    } else {
        VkClearColorValue v;
        memcpy(v.float32, color, 16);
        vkCmdClearColorImage(g.cb, im->img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &rr);
    }
    barrier_all();
}

// nvnCommandBufferCopyBufferToBuffer dans l'ordre du GPU (vkCmdCopyBuffer entre pools importés). L'ancienne
// copie par le processeur, au moment de la soumission, passait avant les calculs et dessins qui la précèdent
// dans la file : faux dès qu'un calcul écrit la source. Faux si hors des pools ou plages chevauchantes.
bool copy_buffer(uint64_t src, uint64_t dst, uint64_t size) {
    std::lock_guard<std::mutex> lk(g_vk_lk);
    ensure_init();
    if (!g.ok || !size) return false;
    g_fw.copies++;
    if (src < dst + size && dst < src + size) return false;   // chevauchement : copie processeur (memmove)
    VkBuffer sb, db;
    uint64_t so, dof;
    if (!find_pool(src, size, &sb, &so) || !find_pool(dst, size, &db, &dof)) return false;
    begin_frame();
    end_render();
    barrier_all();
    // source figée à la soumission (jusqu'à 4 Mo) : le jeu réécrit son tampon de transfert avant que le
    // GPU n'exécute la copie (même défaut que les textures 1×1) ; l'écriture de la cible reste ordonnée
    VkBuffer stb = VK_NULL_HANDLE;
    VkDeviceMemory stm = VK_NULL_HANDLE;
    if (size <= (4u << 20) && make_buffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &stb, &stm)) {
        void* p = nullptr;
        vkMapMemory(g.dev, stm, 0, VK_WHOLE_SIZE, 0, &p);
        memcpy(p, (const void*)GPTR(src), size);
        vkUnmapMemory(g.dev, stm);
        sb = stb, so = 0;
        g.staging.push_back({stb, stm});
        g.staging_bytes += size;
    }
    VkBufferCopy c{so, dof, size};
    vkCmdCopyBuffer(g.cb, sb, db, 1, &c);
    barrier_all();
    vbw_ecriture(dst, size);   // RECOMP_VB_VRAM : écrit par le GPU, sans faute
    static int nlog = 0;
    if (nlog++ < 6) HLOG("vk", "CopyBufferToBuffer 0x%llx → 0x%llx (%llu bytes): on the GPU", (unsigned long long)src,
                         (unsigned long long)dst, (unsigned long long)size);
    return true;
}

// nvnCommandBufferCopyTextureToTexture, ignoré jusqu'ici (README, limite 18) : le jeu en fait plusieurs par
// image pendant la cinématique ; une copie manquée laisse un contenu périmé dans la texture cible.
// Même taille et formats de même taille de texel : vkCmdCopyImage ; sinon vkCmdBlitImage (drapeaux NVN :
// 1 filtre linéaire, 4 / 8 miroir X / Y). Profondeur ↔ couleur : non pris en charge par Vulkan, journalisé.
void copy_texture_to_texture(uint64_t skey, uint32_t slevel, uint32_t slayer, const int32_t* sr, uint64_t dkey,
                             uint32_t dlevel, uint32_t dlayer, const int32_t* dr, uint32_t flags) {
    std::lock_guard<std::mutex> lk(g_vk_lk);
    ensure_init();
    if (!g.ok) return;
    g_fw.copies++;
    begin_frame();
    static const bool no_c2c = getenv("RECOMP_NO_TEX_COPY") != nullptr;   // diagnostic : ancien comportement
    if (no_c2c) return;
    Image* si = get_image(skey);
    Image* di = get_image(dkey);
    if (!si || !di || si == di) return;
    VkImageSubresourceLayers ss, ds;
    VkOffset3D so, dof;
    VkExtent3D se, de;
    if (!copy_region(*si, slevel, slayer, sr, &ss, &so, &se) || !copy_region(*di, dlevel, dlayer, dr, &ds, &dof, &de)) return;
    const bool sdepth = is_depth(si->fmt), ddepth = is_depth(di->fmt);
    const bool same = se.width == de.width && se.height == de.height && !(flags & 0xc);
    const bool copyable = same && sdepth == ddepth && (si->fmt == di->fmt || (!sdepth && si->bpu == di->bpu &&
                                                                            is_compressed(si->fmt) == is_compressed(di->fmt)));
    const bool blittable = !copyable && sdepth == ddepth && !is_compressed(si->fmt) && !is_compressed(di->fmt) &&
                           (!sdepth || si->fmt == di->fmt);
    // profondeur ↔ couleur (Vulkan interdit vkCmdCopyImage et le blit entre les deux) : par un tampon
    // intermédiaire, octets de texel égaux (aspect profondeur : 2 o en D16, 4 o sinon)
    auto texel = [](const Image* im) -> uint32_t {
        if (!is_depth(im->fmt)) return im->bpu;
        return im->fmt == VK_FORMAT_D16_UNORM ? 2u : im->fmt == VK_FORMAT_S8_UINT ? 1u : 4u;
    };
    if (same && sdepth != ddepth && !is_compressed(si->fmt) && !is_compressed(di->fmt) && texel(si) == texel(di)) {
        {
            static std::set<std::array<uint32_t, 4>> seen;
            if (seen.size() < 16 && seen.insert({si->nvnfmt, di->nvnfmt, se.width, se.height}).second)
                HLOG("vk", "CopyTextureToTexture %ux%u fmt %u → %ux%u fmt %u: depth ↔ color via buffer", si->w,
                     si->h, si->nvnfmt, di->w, di->h, di->nvnfmt);
        }
        const uint32_t layers = std::min(ss.layerCount, ds.layerCount);
        const uint64_t size = (uint64_t)se.width * se.height * texel(si) * layers;
        VkBuffer b;
        VkDeviceMemory m;
        if (!make_buffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &b, &m))
            return;
        image_to_general(*si);
        image_to_general(*di);
        end_render();
        barrier_all();
        ss.layerCount = ds.layerCount = layers;
        if (sdepth) ss.aspectMask = si->fmt == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
        if (ddepth) ds.aspectMask = di->fmt == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
        VkBufferImageCopy r1{0, 0, 0, ss, so, {se.width, se.height, 1}};
        vkCmdCopyImageToBuffer(g.cb, si->img, VK_IMAGE_LAYOUT_GENERAL, b, 1, &r1);
        barrier_all();
        VkBufferImageCopy r2{0, 0, 0, ds, dof, {se.width, se.height, 1}};
        vkCmdCopyBufferToImage(g.cb, b, di->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r2);
        barrier_all();
        g.staging.push_back({b, m});
        return;
    }
    {
        static std::set<std::array<uint32_t, 8>> seen;
        if (seen.size() < 32 && seen.insert({si->w, si->h, si->nvnfmt, di->w, di->h, di->nvnfmt, flags, copyable}).second)
            HLOG("vk", "CopyTextureToTexture %ux%u fmt %u (%d,%d %ux%u) → %ux%u fmt %u (%d,%d %ux%u), flags %u: %s", si->w,
                 si->h, si->nvnfmt, so.x, so.y, se.width, se.height, di->w, di->h, di->nvnfmt, dof.x, dof.y, de.width, de.height,
                 flags, copyable ? "copy" : blittable ? "blit" : "NOT SUPPORTED");
    }
    if (!copyable && !blittable) return;
    image_to_general(*si);
    image_to_general(*di);
    end_render();
    barrier_all();
    ss.layerCount = ds.layerCount = std::min(ss.layerCount, ds.layerCount);
    if (copyable) {
        VkImageCopy c{ss, so, ds, dof, {std::min(se.width, de.width), std::min(se.height, de.height), 1}};
        if (sdepth) c.srcSubresource.aspectMask = c.dstSubresource.aspectMask = si->aspect & di->aspect;
        vkCmdCopyImage(g.cb, si->img, VK_IMAGE_LAYOUT_GENERAL, di->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    } else {
        VkImageBlit b{};
        b.srcSubresource = ss;
        b.dstSubresource = ds;
        b.srcOffsets[0] = so;
        b.srcOffsets[1] = {so.x + (int32_t)se.width, so.y + (int32_t)se.height, 1};
        b.dstOffsets[0] = dof;
        b.dstOffsets[1] = {dof.x + (int32_t)de.width, dof.y + (int32_t)de.height, 1};
        if (flags & 4) std::swap(b.dstOffsets[0].x, b.dstOffsets[1].x);   // miroir X
        if (flags & 8) std::swap(b.dstOffsets[0].y, b.dstOffsets[1].y);   // miroir Y
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(g.pd, si->fmt, &fp);
        const bool lin = (flags & 1) && !sdepth && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
        vkCmdBlitImage(g.cb, si->img, VK_IMAGE_LAYOUT_GENERAL, di->img, VK_IMAGE_LAYOUT_GENERAL, 1, &b,
                       lin ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    }
    barrier_all();
}

void gpu_peek(uint64_t addr, uint64_t size, const char* path) {
    std::lock_guard<std::mutex> lk(g_vk_lk);
    if (!g.ok || !size) return;
    VkBuffer src;
    uint64_t off;
    if (!find_pool(addr, size, &src, &off)) {
        HLOG("vk", "GPU readback %s: 0x%llx +0x%llx outside the pools", path, (unsigned long long)addr, (unsigned long long)size);
        return;
    }
    for (auto& p : g.pools)
        if (p.buf == src) HLOG("vk", "GPU readback %s: served by import 0x%llx +0x%llx", path, (unsigned long long)p.base, (unsigned long long)p.size);
    {
        std::lock_guard<std::mutex> pl(nvn::g_pool.m);
        for (auto& [k, p] : nvn::g_pool.map)
            if (p.storage && addr >= p.storage && addr < p.storage + p.size)
                HLOG("vk", "GPU readback %s: current NVN pool 0x%llx +0x%llx flags 0x%x", path,
                     (unsigned long long)p.storage, (unsigned long long)p.size, p.flags);
    }
    begin_frame();
    end_render();
    Readback r{};
    r.raw_addr = addr, r.raw_size = size;
    if (!make_buffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &r.b, &r.m))
        return;
    barrier_all();
    VkBufferCopy c{off, 0, size};
    vkCmdCopyBuffer(g.cb, src, r.b, 1, &c);
    barrier_all();
    r.path = path;
    g_readbacks.push_back(r);
}

// RECOMP_TEX3D_DUMP=N (diagnostic) : niveau 0 de chaque texture 3D non compressée, relu après l'attente du GPU et
// écrit brut dans tex3d_<image>_<clé>_<l>x<h>x<p>_f<format NVN>.bin (dossier courant). Sert à comparer le contenu
// d'une table de couleurs entre deux cartes graphiques.
void tex3d_dump(uint64_t frame) {
    begin_frame();
    end_render();
    for (auto& [key, im] : g.images) {
        if (im.target != 2 || !im.initialized || is_compressed(im.fmt) || is_depth(im.fmt)) continue;
        nvn::Tex t;
        if (!nvn::g_tex.find_key(key, &t)) continue;
        const uint32_t d = (uint32_t)std::max(1, t.b.d);
        const uint64_t size = (uint64_t)im.w * im.h * d * im.bpu;
        if (!size || size > (64ull << 20)) continue;
        Readback r{};
        if (!make_buffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &r.b, &r.m))
            continue;
        barrier_all();
        VkBufferImageCopy c{};
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.imageExtent = {im.w, im.h, d};
        vkCmdCopyImageToBuffer(g.cb, im.img, VK_IMAGE_LAYOUT_GENERAL, r.b, 1, &c);
        barrier_all();
        char path[160];
        snprintf(path, sizeof path, "tex3d_%llu_%016llx_%ux%ux%u_f%u.bin", (unsigned long long)frame, (unsigned long long)key,
                 im.w, im.h, d, im.nvnfmt);
        r.path = path;
        r.dump3d = size;
        g_readbacks.push_back(r);
    }
}

// RECOMP_NAN_SCAN=n (diagnostic) : toutes les n images affichées, chaque image de rendu en virgule flottante d'au
// moins 640 pixels de large est relue et ses pixels NaN ou infinis sont comptés (ligne [nan] du journal, seulement s'il
// y en a ; le compte des images contrôlées est donné toutes les 50 relectures). Un NaN s'affiche en noir et se propage
// par l'anticrénelage temporel et le flou lumineux.
void nan_scan(uint64_t frame) {
    begin_frame();
    end_render();
    static uint64_t tours = 0, relues = 0;
    for (auto& [key, im] : g.images) {
        const int f = im.fmt == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ? 1 : im.fmt == VK_FORMAT_R16G16B16A16_SFLOAT ? 2 : 0;
        if (!f || im.target != 1 || im.layers != 1 || !im.initialized || im.packaged || im.w < 640) continue;
        const uint64_t size = (uint64_t)im.w * im.h * (f == 1 ? 4 : 8);
        Readback r{};
        if (!make_buffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &r.b, &r.m))
            continue;
        barrier_all();
        VkBufferImageCopy c{};
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.imageExtent = {im.w, im.h, 1};
        vkCmdCopyImageToBuffer(g.cb, im.img, VK_IMAGE_LAYOUT_GENERAL, r.b, 1, &c);
        barrier_all();
        r.w = im.w, r.h = im.h;
        r.nan_fmt = f, r.nan_key = key, r.nan_frame = frame;
        g_readbacks.push_back(r);
        relues++;
    }
    if (++tours % 50 == 0)
        HLOG("nan", "frame %llu: %llu float render images checked so far in %llu passes", (unsigned long long)frame,
             (unsigned long long)relues, (unsigned long long)tours);
}

void capture(uint64_t texkey, uint64_t frame, const char* label) {
    std::lock_guard<std::mutex> lk(g_vk_lk);
    if (!g.ok) return;
    Image* im = get_image(texkey);
    if (!im || !im->initialized || is_compressed(im->fmt)) return;
    if (is_depth(im->fmt)) {   // profondeur : copie directe du plan de profondeur (pleine taille)
        if (im->fmt == VK_FORMAT_S8_UINT) return;
        if ((uint64_t)im->w * im->h > 4096ull * 4096) return;   // atlas géants : PNG de 200 Mo inutiles
        begin_frame();
        end_render();
        Readback r{};
        r.w = im->w, r.h = im->h;
        r.depth = im->fmt == VK_FORMAT_D16_UNORM ? 2 : 4;
        r.dfloat = im->fmt == VK_FORMAT_D32_SFLOAT || im->fmt == VK_FORMAT_D32_SFLOAT_S8_UINT;
        if (!make_buffer((uint64_t)r.w * r.h * r.depth, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &r.b, &r.m))
            return;
        VkBufferImageCopy c{};
        c.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
        c.imageExtent = {r.w, r.h, 1};
        vkCmdCopyImageToBuffer(g.cb, im->img, VK_IMAGE_LAYOUT_GENERAL, r.b, 1, &c);
        barrier_all();
        char path[128];
        snprintf(path, sizeof path, "rt_%llu_%03zu_%s_f%u_%ux%u.png", (unsigned long long)frame, g_readbacks.size(), label,
                 im->nvnfmt, im->w, im->h);
        r.path = path;
        g_readbacks.push_back(r);
        return;
    }
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(g.pd, im->fmt, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) return;
    begin_frame();
    end_render();
    uint32_t w = std::max(1u, im->w / 2), h = std::max(1u, im->h / 2);
    Readback r{};
    r.w = w, r.h = h;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    // Destination sRGB pour une source sRGB (revue agy 2026-12-20) : le blit convertit sinon les
    // texels encodés sRGB en linéaire, ce qui comprime les valeurs sombres (jusqu'à ~4,4× aux bas
    // niveaux) — une corruption dans une scène sombre devenait d'autant moins visible dans la
    // comparaison des captures. Même format des deux côtés : copie exacte, sans conversion ; les
    // octets encodés sRGB aboutissent tels quels dans le PNG (ce qu'un lecteur de PNG attend).
    ci.format = im->fmt == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {w, h, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (vkCreateImage(g.dev, &ci, nullptr, &r.tmp) != VK_SUCCESS) return;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(g.dev, r.tmp, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(g.dev, &ai, nullptr, &r.tmpm) != VK_SUCCESS) return;
    vkBindImageMemory(g.dev, r.tmp, r.tmpm, 0);
    if (!make_buffer((uint64_t)w * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &r.b, &r.m))
        return;
    VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    ib.srcStageMask = ib.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    ib.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    ib.image = r.tmp;
    ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &ib;
    vkCmdPipelineBarrier2(g.cb, &di);
    VkImageBlit bl{};
    bl.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    bl.srcOffsets[1] = {(int32_t)im->w, (int32_t)im->h, 1};
    bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    bl.dstOffsets[1] = {(int32_t)w, (int32_t)h, 1};
    bool integer = fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT ? false : true;
    vkCmdBlitImage(g.cb, im->img, VK_IMAGE_LAYOUT_GENERAL, r.tmp, VK_IMAGE_LAYOUT_GENERAL, 1, &bl,
                   integer ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    barrier_all();
    VkBufferImageCopy c{};
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageExtent = {w, h, 1};
    vkCmdCopyImageToBuffer(g.cb, r.tmp, VK_IMAGE_LAYOUT_GENERAL, r.b, 1, &c);
    barrier_all();
    char path[128];
    snprintf(path, sizeof path, "rt_%llu_%03zu_%s_f%u_%ux%u.png", (unsigned long long)frame, g_readbacks.size(), label,
             im->nvnfmt, im->w, im->h);
    r.path = path;
    g_readbacks.push_back(r);
}

// Relit l'image de présentation et la rend à son appelant en TRANSFER_DST_OPTIMAL.
static void capture_swapchain(VkImage image, const char* dir, uint64_t frame, const char* suffix) {
    Readback r{};
    r.w = g.scext.width;
    r.h = g.scext.height;
    r.bgra = g.scfmt == VK_FORMAT_B8G8R8A8_SRGB || g.scfmt == VK_FORMAT_B8G8R8A8_UNORM;
    if (!make_buffer((uint64_t)r.w * r.h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &r.b, &r.m))
        return;
    VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    ib.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    ib.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    ib.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    ib.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
    ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = image;
    ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &ib;
    vkCmdPipelineBarrier2(g.cb, &dep);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {r.w, r.h, 1};
    vkCmdCopyImageToBuffer(g.cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r.b, 1, &copy);
    ib.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    ib.srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
    ib.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    ib.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    std::swap(ib.oldLayout, ib.newLayout);
    VkBufferMemoryBarrier2 bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
    bb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    bb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    bb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    bb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    bb.srcQueueFamilyIndex = bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bb.buffer = r.b;
    bb.size = VK_WHOLE_SIZE;
    dep.bufferMemoryBarrierCount = 1;
    dep.pBufferMemoryBarriers = &bb;
    vkCmdPipelineBarrier2(g.cb, &dep);
    r.path = std::string(dir) + "/swap_" + std::to_string(frame) + "_" + suffix + ".png";
    g_readbacks.push_back(std::move(r));
}

// RECOMP_PERF=1 : temps par étape de la présentation (moyennes et pires cas toutes les 120 images)
struct PerfAcc {
    double sum[6] = {}, mx[6] = {};
    int n = 0;
    std::chrono::steady_clock::time_point last{};
};
PerfAcc g_perf;
inline double ms_since(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

// RECOMP_STALL_SERIES=image,nombre,ms (essai) : à cette image, une série de blocages simulés de ms chacun, comme
// autant de pipelines compilés en entier par un pilote sans bibliothèques (issue n° 26).
void stall_series(uint64_t frame) {
    static const char* e = getenv("RECOMP_STALL_SERIES");
    if (!e) return;
    static unsigned long long image = 0;
    static int nombre = 0, ms = 0, lu = sscanf(e, "%llu,%d,%d", &image, &nombre, &ms);
    static bool fait = false;
    if (lu != 3 || fait || frame < image) return;
    fait = true;
    HLOG("vk", "simulated series of %d stalls of %d ms (RECOMP_STALL_SERIES), frame %llu", nombre, ms,
         (unsigned long long)frame);
    for (int i = 0; i < nombre; i++) {
        Blocage bl;
        Sleep((DWORD)ms);
    }
    HLOG("vk", "simulated series over: %llu ms hidden from the game clock so far",
         (unsigned long long)rt_stall_cache_ms());
}

// Fil de surveillance : sans image livrée depuis 5, 20 puis 50 s, une ligne dit où en est le fil du GPU et ce que la
// carte n'a pas fini. Le chien de garde du moteur arrête le jeu à 60 s : la dernière ligne le précède.
void surveillance_blocages() {
    uint64_t vu = 0;
    auto depuis = std::chrono::steady_clock::now();
    int palier = 0;
    static const int paliers[] = {5, 20, 50};
    for (;;) {
        Sleep(1000);
        const uint64_t n = g_gpu_images.load();
        const auto la = std::chrono::steady_clock::now();
        const double s = std::chrono::duration<double>(la - depuis).count();
        if (n != vu) {
            if (palier) HLOG("vk", "frames are delivered again after %.0f s without one", s);
            vu = n, depuis = la, palier = 0;
            continue;
        }
        if (!n || palier >= 3 || s < paliers[palier]) continue;   // pas encore de première image, ou tout est dit
        palier++;
        std::string lot = " (not read: the renderer is busy)", prog = "?";
        {
            std::unique_lock<std::mutex> lk(g_vk_lk, std::defer_lock);
            for (int k = 0; k < 30 && !lk.try_lock(); k++) Sleep(10);
            if (lk.owns_lock()) lot = batch_desc(), prog = g.last_label;
        }
        HLOG("vk", "NO FRAME DELIVERED BY THE GAME FOR %.0f s. Graphics thread: %s. Submissions: %llu sent, %llu finished by "
                   "the graphics card. Last program: '%s'. Shaders of the unfinished submissions (* = never completed "
                   "before):%s",
             s, g_gpu_phase.load(), (unsigned long long)g.submitted, (unsigned long long)gpu_done_serial(), prog.c_str(),
             lot.c_str());
    }
}

bool present(uint64_t texkey, uint64_t frame, const int32_t* crop, const nvn::StateSample* ss) {
    // ss : état invité transporté par l'élément de file (oracle T5c, contrat v4 §8.3),
    // sérialisé dans meta.log à l'entrée verrouillée de la présentation ci-dessous.
    {
        g_gpu_images++;
        static std::once_flag une;
        std::call_once(une, [] { std::thread(surveillance_blocages).detach(); });
        // RECOMP_HANG_TEST=image,secondes (essai) : le fil du GPU dort à cette image, pour voir la surveillance
        static long img = -1, sec = 0;
        static const bool essai = [] {
            const char* e = getenv("RECOMP_HANG_TEST");
            return e && sscanf(e, "%ld,%ld", &img, &sec) == 2;
        }();
        if (essai && (long)frame == img) {
            Phase ph("RECOMP_HANG_TEST (simulated hang)");
            Sleep((DWORD)sec * 1000);
        }
    }
    stall_series(frame);
    static const bool perf = getenv("RECOMP_PERF") != nullptr;
    auto t_in = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lk(g_vk_lk);
    double t_lock = ms_since(t_in);
    g_fw.lock_ms += t_lock;
    // Une ligne meta.log par présentation de la file, avant tout retour prématuré de Vulkan :
    // l'ordinal de couverture ne doit jamais dépendre de la réussite de la copie swapchain.
    meta_emit_present(frame, ss, t_in);
    ensure_init();
    if (!g.ok) return false;
    begin_frame();
    end_render();
    Image* src = get_image(texkey);
    if (src) image_to_general(*src);
    dbg_tex("presented", 0, texkey);
    uint32_t idx = 0;
    auto t_acq = std::chrono::steady_clock::now();
    // Swapchain périmée (fenêtre réduite, redimensionnée) : recréée dès que la fenêtre a une taille.
    // Sans image d'écran, le travail de l'image est quand même soumis (et l'instantané pris).
    if (!g.sc_stale && g.sc && g.hwnd) {   // fenêtre redimensionnée (Alt+Entrée, bascule de mode) : nouvelle taille
        VkSurfaceCapabilitiesKHR caps;
        if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g.pd, g.surf, &caps) == VK_SUCCESS &&
            caps.currentExtent.width != UINT32_MAX &&
            (caps.currentExtent.width != g.scext.width || caps.currentExtent.height != g.scext.height))
            g.sc_stale = true;
#ifndef _WIN32
        // Wayland : la surface n'a pas de taille (currentExtent vaut UINT32_MAX), c'est la swapchain qui la donne.
        // Taille de la fenêtre en pixels comparée à celle de la swapchain : sans cela, une fenêtre redimensionnée par
        // le bureau (cadre libdecor de GNOME, F11, à la main) gardait une swapchain d'une autre taille, et le pilote
        // NVIDIA n'en montrait rien (fond gris du cadre).
        else if (caps.currentExtent.width == UINT32_MAX) {
            int pw = 0, ph = 0;
            gfx_window_pixels(&pw, &ph);
            if (pw > 0 && ph > 0 && ((uint32_t)pw != g.scext.width || (uint32_t)ph != g.scext.height)) g.sc_stale = true;
        }
#endif
    }
    if (g.sc_stale && g.hwnd) {
        VkSurfaceCapabilitiesKHR caps;
        if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g.pd, g.surf, &caps) == VK_SUCCESS && caps.currentExtent.width &&
            caps.currentExtent.height) {
            vkDeviceWaitIdle(g.dev);
            menu::vk::images_fenetre(VK_FORMAT_UNDEFINED, {});   // vues des images de l'ancienne swapchain (menu en jeu)
            for (VkSemaphore sm : g.sem_img) vkDestroySemaphore(g.dev, sm, nullptr);   // recréés avec les images
            g.sem_img.clear();
            VkSwapchainKHR old = g.sc;
            g.sc = VK_NULL_HANDLE;
            g.sc_stale = false;
            if (!create_swapchain(g.hwnd, old)) g.sc = VK_NULL_HANDLE, g.sc_stale = true;
            if (old) vkDestroySwapchainKHR(g.dev, old, nullptr);
            HLOG("vk", "swapchain recreated (%ux%u)", g.scext.width, g.scext.height);
        }
    }
    bool have = false;
    Vk::Slot& sl = g.slots[g.slot];   // emplacement de l'enregistrement en cours (begin_frame ci-dessus)
    if (g.sc && !g.sc_stale) {
        Phase ph("vkAcquireNextImageKHR (waiting for a free display image)");
        VkResult ar = vkAcquireNextImageKHR(g.dev, g.sc, UINT64_MAX, sl.sem_acq, VK_NULL_HANDLE, &idx);
        have = ar == VK_SUCCESS || ar == VK_SUBOPTIMAL_KHR;
        if (ar == VK_SUBOPTIMAL_KHR || ar == VK_ERROR_OUT_OF_DATE_KHR) g.sc_stale = true;
        static int nwarn = 0;
        if (!have && nwarn++ < 5) HLOG("vk", "display image acquisition failed (%d): frame not shown", (int)ar);
    }
    double d_acq = ms_since(t_acq);
    g_fw.acquire_ms += d_acq;
    VkImage dst = have ? g.scimgs[idx] : VK_NULL_HANDLE;
    VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    ib.srcStageMask = ib.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    ib.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ib.image = dst;
    ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &ib;
    if (have) vkCmdPipelineBarrier2(g.cb, &di);
    if (!have) {
    } else if (src) {
        VkImageBlit bl{};
        bl.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        // origine bas-gauche : l'image est rangée retournée en mémoire
        int cx = 0, cy = 0, cw = (int)src->w, ch = (int)src->h;
        if (crop && crop[2] > 0 && crop[3] > 0)   // zone présentée (nvnWindowSetCrop)
            cx = crop[0], cy = crop[1], cw = std::min(crop[2], (int)src->w - cx), ch = std::min(crop[3], (int)src->h - cy);
        if (nvn::g_origin_upper_left) bl.srcOffsets[0] = {cx, cy, 0}, bl.srcOffsets[1] = {cx + cw, cy + ch, 1};
        else bl.srcOffsets[0] = {cx, cy + ch, 0}, bl.srcOffsets[1] = {cx + cw, cy, 1};
        bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        // Format conservé (bandes noires si la fenêtre n'a pas les proportions de l'image) ; copie au plus
        // proche quand les tailles coïncident (pixel pour pixel), linéaire sinon.
        const int W = (int)g.scext.width, H = (int)g.scext.height;
        int dw = W, dh = H;
        if (cw > 0 && ch > 0) {
            if ((int64_t)W * ch > (int64_t)H * cw) dw = (int)((int64_t)H * cw / ch);
            else dh = (int)((int64_t)W * ch / cw);
        }
        const int dx = (W - dw) / 2, dy = (H - dh) / 2;
        if (dw != W || dh != H) {
            VkClearColorValue black{{0.0f, 0.0f, 0.0f, 1.0f}};
            vkCmdClearColorImage(g.cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &ib.subresourceRange);
            VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            mb.srcStageMask = mb.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            mb.srcAccessMask = mb.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            VkDependencyInfo mdi{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            mdi.memoryBarrierCount = 1;
            mdi.pMemoryBarriers = &mb;
            vkCmdPipelineBarrier2(g.cb, &mdi);
        }
        bl.dstOffsets[0] = {dx, dy, 0};
        bl.dstOffsets[1] = {dx + dw, dy + dh, 1};
        const bool exact = dw == cw && dh == ch;
        vkCmdBlitImage(g.cb, src->img, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl,
                       exact ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
        static int nlog = 0;
        if (nlog < 4 && (W != g.last_present_w || H != g.last_present_h)) {
            nlog++;
            g.last_present_w = W, g.last_present_h = H;
            HLOG("vk", "presentation: frame %dx%d → window %dx%d (area %dx%d at %d,%d, %s)", cw, ch, W, H, dw, dh, dx, dy,
                 exact ? "pixel for pixel" : "linear scaling");
        }
    } else {
        VkClearColorValue c{{0.1f, 0.0f, 0.1f, 1.0f}};
        vkCmdClearColorImage(g.cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &ib.subresourceRange);
    }
    // Menu en jeu (menu.h, F1), compteur d'images : par-dessus l'image du jeu, à la taille de la fenêtre. L'image
    // d'écran est en TRANSFER_DST_OPTIMAL avant et après ; rien n'est enregistré quand rien ne se montre.
    const char* sc_dir = getenv("RECOMP_SWAPCHAIN_SNAPSHOT_DIR");
    static const char* sc_every_env = getenv("RECOMP_SWAPCHAIN_SNAPSHOT_EVERY");
    static const long sc_every = sc_every_env ? atol(sc_every_env) : 300;
    // RECOMP_SWAPCHAIN_SNAPSHOT_FRAMES="2050,3100,4200" : liste explicite d'images à capturer — les
    // repères de l'oracle se placent sur des temps forts du gameplay, imposés par le contenu du jeu
    // et non alignables sur une grille arithmétique. Prévaut sur le mode modulo quand posée.
    static const std::set<uint64_t> sc_frames = [] {
        std::set<uint64_t> out;
        const char* e = getenv("RECOMP_SWAPCHAIN_SNAPSHOT_FRAMES");
        if (!e || !*e) return out;
        const char* p = e;
        while (*p) {
            char* fin = nullptr;
            const unsigned long long v = strtoull(p, &fin, 10);
            if (fin == p) break;
            if (v > 0) out.insert((uint64_t)v);
            p = (*fin == ',') ? fin + 1 : fin;
            if (fin != p && *p == ' ') break;
            if (*fin == ' ') break;
        }
        return out;
    }();
    const bool sc_capture = have && g.sc_readback && sc_dir && *sc_dir &&
        (!sc_frames.empty() ? sc_frames.count(frame) != 0
                            : (sc_every > 0 && frame % (uint64_t)sc_every == 0));
    if (sc_capture) capture_swapchain(dst, sc_dir, frame, "before");
    if (have) menu::vk::presenter(g.cb, idx, g.scext.width, g.scext.height);
    // « closed_after » signifie menu fermé : le compteur d'images (show_fps) peut encore dessiner par-dessus.
    // Les comparaisons avant/après doivent le désactiver (RECOMP_SHOW_FPS=false), comme le harnais de vérification.
    if (sc_capture) capture_swapchain(dst, sc_dir, frame, menu::ouvert() ? "open_after" : "closed_after");
    ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ib.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    ib.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    ib.dstAccessMask = 0;
    if (have) vkCmdPipelineBarrier2(g.cb, &di);
    static const long audit_every = getenv("RECOMP_POOL_AUDIT") ? atol(getenv("RECOMP_POOL_AUDIT")) : 0;
    if (audit_every > 0 && frame % (uint64_t)audit_every == 0) pool_audit(frame);
    ft_end(true, frame);
    vkEndCommandBuffer(g.cb);
    g.recording = false;
    // fin de copie vers l'image d'écran : un sémaphore par image (réutilisé quand l'image revient)
    VkSemaphore done_sem = VK_NULL_HANDLE;
    if (have) {
        while (g.sem_img.size() <= idx) {
            VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            VkSemaphore sm = VK_NULL_HANDLE;
            vkCreateSemaphore(g.dev, &sci, nullptr, &sm);
            g.sem_img.push_back(sm);
        }
        done_sem = g.sem_img[idx];
    }
    auto t_sub = std::chrono::steady_clock::now();
    g.cur_frame = frame;
    const uint64_t serial = submit_cb("presentation", have ? sl.sem_acq : VK_NULL_HANDLE, done_sem);
    double d_sub = ms_since(t_sub);
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &done_sem;
    pi.swapchainCount = 1;
    pi.pSwapchains = &g.sc;
    pi.pImageIndices = &idx;
    auto t_pr = std::chrono::steady_clock::now();
    if (perf) {
        // Régularité des présentations à l'écran réel (issue n° 41) : écart de chaque intervalle entre deux appels à
        // la période de l'écran virtuel. Les temps d'image du jeu peuvent être plats et ces instants irréguliers : sur
        // un écran à fréquence fixe, une image dure alors un balayage de plus ou de moins que sa voisine.
        static std::chrono::steady_clock::time_point avant;
        static double s1 = 0, s2 = 0, pire = 0;
        static int n = 0, hors1 = 0, hors2 = 0, demi = 0;
        if (avant.time_since_epoch().count()) {
            const double per = 1000.0 / settings().refresh_rate;
            const double e = std::chrono::duration<double, std::milli>(t_pr - avant).count() - per;
            s1 += e, s2 += e * e, n++;
            pire = std::max(pire, fabs(e));
            hors1 += fabs(e) > 1.0, hors2 += fabs(e) > 2.0, demi += fabs(e) > per / 2;
            if (n == 120) {
                HLOG("perf", "present calls: interval error sd %.2f ms, worst %.2f ms; off by more than 1 ms: %d, 2 ms: %d, "
                             "half a period: %d (of 120, period %.2f ms)",
                     sqrt(std::max(0.0, s2 / n - (s1 / n) * (s1 / n))), pire, hors1, hors2, demi, per);
                s1 = s2 = pire = 0, n = hors1 = hors2 = demi = 0;
            }
        }
        avant = t_pr;
    }
    if (have) {
        Phase ph("vkQueuePresentKHR (handing the frame to the display)");
        VkResult pr = vkQueuePresentKHR(g.q, &pi);
        if (pr == VK_SUBOPTIMAL_KHR || pr == VK_ERROR_OUT_OF_DATE_KHR) g.sc_stale = true;
    }
    double d_pr = ms_since(t_pr);
    g_fw.present_call_ms += d_pr;
    // signature de travail de l'image qui se présente : figée ici, avant la ligne CSV, pour que la
    // ligne porte les compteurs de CETTE image (la remise à zéro a lieu tout de suite après — le peu
    // de travail de la fin de la présentation, sans dessins, rejoint l'image suivante).
    g_fw_last = g_fw, g_fw = FrameWork();
    {
        static const bool precise_haz = pass_merge_precise_enabled() && getenv("RECOMP_HAZ_SUMMARY") != nullptr;
        if (precise_haz && (g_fw_last.vshaz_events || g_fw_last.fshaz_events)) {
            HLOG("vshazsum", "frame %llu events %llu real %llu phantom %llu real_d %llu real_c %llu phantom_d %llu phantom_c %llu slotread %llu wideopen %llu fsevents %llu fsinpass %llu",
                 (unsigned long long)frame,
                 (unsigned long long)g_fw_last.vshaz_events,
                 (unsigned long long)g_fw_last.vshaz_real,
                 (unsigned long long)g_fw_last.vshaz_phantom,
                 (unsigned long long)g_fw_last.vshaz_real_depthpass,
                 (unsigned long long)g_fw_last.vshaz_real_colorpass,
                 (unsigned long long)g_fw_last.vshaz_phantom_depthpass,
                 (unsigned long long)g_fw_last.vshaz_phantom_colorpass,
                 (unsigned long long)g_fw_last.vshaz_slotread,
                 (unsigned long long)g_fw_last.vshaz_wideopen,
                 (unsigned long long)g_fw_last.fshaz_events,
                 (unsigned long long)g_fw_last.fshaz_inpass);
        }
    }
    {
        static const bool bank_stats = getenv("RECOMP_BANK_CACHE_STATS") != nullptr;
        if (bank_stats) {
            const uint64_t total = g_fw_last.bank_cache_hits + g_fw_last.bank_cache_misses;
            const double rate = total ? 100.0 * g_fw_last.bank_cache_hits / total : 0.0;
            HLOG("perf", "bank cache frame %llu: hits=%llu misses=%llu evicts=%llu bypasses=%llu hit_rate=%.2f b2=%llu/%llu pilot=%llu/%llu ideal_s=%llu/%llu ideal_c=%llu/%llu ideal_dyn=%llu/%llu",
                 (unsigned long long)frame, (unsigned long long)g_fw_last.bank_cache_hits,
                 (unsigned long long)g_fw_last.bank_cache_misses, (unsigned long long)g_fw_last.bank_cache_evicts,
                 (unsigned long long)g_fw_last.bank_cache_bypasses, rate,
                 (unsigned long long)g_fw_last.bank_b2_hits, (unsigned long long)g_fw_last.bank_b2_misses,
                 (unsigned long long)g_fw_last.bank_pilot_hits, (unsigned long long)g_fw_last.bank_pilot_misses,
                 (unsigned long long)g_fw_last.ideal_shader_hits, (unsigned long long)g_fw_last.ideal_shader_misses,
                 (unsigned long long)g_fw_last.ideal_content_hits, (unsigned long long)g_fw_last.ideal_content_misses,
                 (unsigned long long)g_fw_last.ideal_dyn_hits, (unsigned long long)g_fw_last.ideal_dyn_misses);
        }
    }
    // RECOMP_FRAME_CSV=chemin : une ligne par image présentée (P0-T4, schéma v1).
    // Sémantique honnête des colonnes :
    //  - frame : numéro d'image du jeu ; gpu_frame : l'image À LAQUELLE APPARTIENT gpu_ms (jonction à
    //    l'analyse — la relecture des horodatages accuse ~3 images de retard, l'attribution est exacte) ;
    //  - interval_ms : MANDATAIRE hôte — intervalle entre appels de présentation, PAS la cadence
    //    d'affichage réelle ; inclut l'appel vkQueuePresentKHR depuis le P0-T3 ;
    //  - compteurs de travail (passes…fence_flushes) : signature de l'image, figée avant la ligne ;
    //  - submit_call_ms : temps DANS vkQueueSubmit (marqueur de régime) ; acquire/present_call/lock :
    //    chemin de présentation ; gpu_wait : attentes du GPU — en mode synchrone, l'attente de la
    //    présentation elle-même (rare en fif3) échoit à l'image suivante (résidu documenté) ;
    //  - traduction/enregistrement : non mesurés — reste = interval - somme des phases, à l'analyse.
    // RECOMP_FRAME_CSV=chemin : intervalle réel de présentation par image (ms) + temps GPU de la dernière
    // image bilan, pour les percentiles p50/p95/p99 hors profilage. Indépendant de RECOMP_PERF (qui fausse
    // la cadence). N'écrit rien tant que la variable n'est pas posée.
    {
        static const char* csv = getenv("RECOMP_FRAME_CSV");
        static FILE* fcsv = nullptr;
        static bool csv_init = false;
        static std::chrono::steady_clock::time_point prev_pr;
        if (csv && !csv_init) { csv_init = true; fcsv = fopen(csv, "w"); if (fcsv) fprintf(fcsv, "frame,interval_ms,gpu_ms,gpu_frame,passes,rt_begins,dispatches,copies,submits,submits_midframe,submits_present,desc_allocs,desc_writes,desc_binds,fence_flushes,submit_call_ms,acquire_ms,present_call_ms,gpu_wait_ms,lock_ms,tex_uploads,tex_upload_bytes,tex_upload_ms,pso_compiles,pso_compile_ms,tex_up_valid_ms,tex_up_restore_ms,tex_up_eparse_ms,tex_up_source_ms,tex_up_staging_ms,tex_up_desw_ms,tex_up_copy_ms,tex_up_hashbook_ms,tex_up_release_ms,tex_up_serial_batches,tex_up_parallel_batches,tex_up_jobs,tex_up_serial_bytes,tex_up_parallel_bytes,tex_up_work_ms,tex_up_capacity_ms,tex_up_peak_threads,tex_up_le1mb,tex_up_1_4mb,tex_up_gt4mb,tex_up_le1mb_bytes,tex_up_1_4mb_bytes,tex_up_gt4mb_bytes,tex_up_max_bytes,tex_img_creates,tex_img_create_ms,tex_img_inits,tex_img_init_ms,pso_pre_ms,pso_pre_jobs,pso_pre_calls,pso_pre_scanned,draw_prog_ms,draw_tex_ms,draw_pass_ms,draw_pipeline_ms,draw_desc_ms,draw_end_ms,bt_calls,bt_ms,bt_pool_ms,bt_get_ms,bt_flush_ms,bt_init_ms,bt_view_ms,bt_write_ms,sv_calls,sv_creates,sv_create_ms\n"); }
        if (fcsv && prev_pr.time_since_epoch().count()) {
            const double iv = std::chrono::duration<double, std::milli>(t_pr - prev_pr).count();
            fprintf(fcsv, "%llu,%.4f,%.4f,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%.4f,%.4f,%.4f,%.4f,%.4f,%llu,%llu,%.4f,%llu,%.4f", (unsigned long long)frame, iv, g_ft_last, (unsigned long long)g_ft_last_frame,
                    (unsigned long long)g_fw_last.passes, (unsigned long long)g_fw_last.rt_begins, (unsigned long long)g_fw_last.dispatches,
                    (unsigned long long)g_fw_last.copies, (unsigned long long)g_fw_last.submits, (unsigned long long)g_fw_last.submits_midframe,
                    (unsigned long long)g_fw_last.submits_present, (unsigned long long)g_fw_last.desc_allocs, (unsigned long long)g_fw_last.desc_writes,
                    (unsigned long long)g_fw_last.desc_binds, (unsigned long long)g_fw_last.fence_flushes,
                    g_fw_last.submit_call_ms, g_fw_last.acquire_ms, g_fw_last.present_call_ms, g_fw_last.gpu_wait_ms, g_fw_last.lock_ms,
                    (unsigned long long)g_fw_last.tex_uploads, (unsigned long long)g_fw_last.tex_upload_bytes,
                    g_fw_last.tex_upload_ns / 1e6, (unsigned long long)g_fw_last.pso_compiles, g_fw_last.pso_compile_ns / 1e6);
            fprintf(fcsv, ",%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%llu,%llu,%llu,%llu,%llu,%.4f,%.4f,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%.4f,%llu,%.4f,%.4f,%llu,%llu,%llu,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%llu,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%llu,%llu,%.4f\n",
                    g_fw_last.tex_up_valid_ns / 1e6, g_fw_last.tex_up_restore_ns / 1e6, g_fw_last.tex_up_eparse_ns / 1e6,
                    g_fw_last.tex_up_source_ns / 1e6, g_fw_last.tex_up_staging_ns / 1e6, g_fw_last.tex_up_desw_ns / 1e6,
                    g_fw_last.tex_up_copy_ns / 1e6, g_fw_last.tex_up_hashbook_ns / 1e6, g_fw_last.tex_up_release_ns / 1e6,
                    (unsigned long long)g_fw_last.tex_up_serial_batches, (unsigned long long)g_fw_last.tex_up_parallel_batches,
                    (unsigned long long)g_fw_last.tex_up_jobs, (unsigned long long)g_fw_last.tex_up_serial_bytes,
                    (unsigned long long)g_fw_last.tex_up_parallel_bytes, g_fw_last.tex_up_work_ns / 1e6,
                    g_fw_last.tex_up_capacity_ns / 1e6, (unsigned long long)g_fw_last.tex_up_peak_threads,
                    (unsigned long long)g_fw_last.tex_up_le1mb, (unsigned long long)g_fw_last.tex_up_1_4mb,
                    (unsigned long long)g_fw_last.tex_up_gt4mb, (unsigned long long)g_fw_last.tex_up_le1mb_bytes,
                    (unsigned long long)g_fw_last.tex_up_1_4mb_bytes, (unsigned long long)g_fw_last.tex_up_gt4mb_bytes,
                    (unsigned long long)g_fw_last.tex_up_max_bytes, (unsigned long long)g_fw_last.tex_image_creates,
                    g_fw_last.tex_image_create_ns / 1e6, (unsigned long long)g_fw_last.tex_image_inits,
                    g_fw_last.tex_image_init_ns / 1e6, g_fw_last.pso_pre_ns / 1e6,
                    (unsigned long long)g_fw_last.pso_pre_jobs, (unsigned long long)g_fw_last.pso_pre_calls,
                    (unsigned long long)g_fw_last.pso_pre_scanned, g_fw_last.draw_phase_ns[0] / 1e6,
                    g_fw_last.draw_phase_ns[1] / 1e6, g_fw_last.draw_phase_ns[2] / 1e6,
                    g_fw_last.draw_phase_ns[3] / 1e6, g_fw_last.draw_phase_ns[4] / 1e6,
                    g_fw_last.draw_phase_ns[5] / 1e6,
                    (unsigned long long)g_fw_last.bindtex_calls, g_fw_last.bindtex_ns / 1e6,
                    g_fw_last.bindtex_pool_ns / 1e6, g_fw_last.bindtex_get_ns / 1e6,
                    g_fw_last.bindtex_flush_ns / 1e6, g_fw_last.bindtex_init_ns / 1e6,
                    g_fw_last.bindtex_view_ns / 1e6, g_fw_last.bindtex_write_ns / 1e6,
                    (unsigned long long)g_fw_last.sampleview_calls, (unsigned long long)g_fw_last.sampleview_creates,
                    g_fw_last.sampleview_create_ns / 1e6);
            fflush(fcsv);   // chaque image : pas de lignes perdues si le processus est tué (SIGTERM)
        }
        // Sonde tex_write (mesure seule, programme perf) : composition par site et part construction/pilote de
        // flush_tex_writes, dans le fichier compagnon <csv>.tw joint par numéro d'image. Remise à zéro par ligne.
        if (csv) {
            static FILE* ftw = nullptr;
            static bool tw_init = false;
            if (!tw_init) {
                tw_init = true;
                std::string twp = std::string(csv) + ".tw";
                ftw = fopen(twp.c_str(), "w");
                if (ftw) fprintf(ftw, "frame,tw_calls,flushes,flush_writes,build_ms,api_ms,site_type,site_mirror,site_sampler,site_storage,site_deadreset\n");
            }
            if (ftw) {
                fprintf(ftw, "%llu,%llu,%llu,%llu,%.4f,%.4f,%llu,%llu,%llu,%llu,%llu\n",
                        (unsigned long long)frame, (unsigned long long)tw_calls_frame, (unsigned long long)tw_flushes_frame,
                        (unsigned long long)tw_flushwrites_frame, tw_build_ms_frame, tw_api_ms_frame,
                        (unsigned long long)tw_site_type, (unsigned long long)tw_site_mirror, (unsigned long long)tw_site_sampler,
                        (unsigned long long)tw_site_storage, (unsigned long long)tw_site_deadreset);
                fflush(ftw);
            }
            tw_calls_frame = tw_flushes_frame = tw_flushwrites_frame = 0;
            tw_build_ms_frame = tw_api_ms_frame = 0;
            tw_site_type = tw_site_mirror = tw_site_sampler = tw_site_storage = tw_site_deadreset = 0;
        }
        if (csv) prev_pr = t_pr;
    }

    auto t_f = std::chrono::steady_clock::now();
    // soumissions asynchrones : pas d'attente, sauf pour relire l'état du GPU (profileur, tampon de débogage)
    if (!g.async || g.prof || g.dbgptr) wait_serial(serial, "presentation");
    prof_frame(frame, d_acq);   // RECOMP_GPU_PROFILE : bilan de l'image profilée, armement de la suivante
    if (g.dbgptr && g.dbgptr[1]) {   // RECOMP_DBG_SSBO : enregistrements (4 mots) rangés par le shader surveillé
        static int nd = 0;
        uint32_t n = std::min<uint32_t>(g.dbgptr[1], 4000);
        std::map<std::array<uint32_t, 4>, uint32_t> uniq;
        for (uint32_t k = 0; k < n; k++)
            uniq[{g.dbgptr[4 + 4 * k], g.dbgptr[5 + 4 * k], g.dbgptr[6 + 4 * k], g.dbgptr[7 + 4 * k]}]++;
        static std::string lastv;
        std::string key;
        for (auto& [v, cnt] : uniq) key += std::to_string(v[0]) + "," + std::to_string(v[1]) + ";";
        if (key != lastv && nd++ < 200) {
            lastv = key;
            std::string l;
            int c = 0;
            for (auto& [v, cnt] : uniq) {
                if (c++ >= 12) break;
                char b[96];
                snprintf(b, sizeof b, " [%08x %08x %08x %08x]×%u", v[0], v[1], v[2], v[3], cnt);
                l += b;
            }
            HLOG("dbg", "frame %llu: %u passes, %u recorded, %zu distinct values:%s", (unsigned long long)frame, g.dbgptr[0],
                 g.dbgptr[1], uniq.size(), l.c_str());
        }
        memset(g.dbgptr, 0, 16 + 16 * 4000);
    }
    double d_f = ms_since(t_f);
    if (perf) {
        auto now = std::chrono::steady_clock::now();
        double iv = g_perf.last.time_since_epoch().count() ? std::chrono::duration<double, std::milli>(now - g_perf.last).count() : 0;
        g_perf.last = now;
        double v[6] = {iv, t_lock, d_acq, d_sub, d_pr, d_f};
        for (int i = 0; i < 6; i++) g_perf.sum[i] += v[i], g_perf.mx[i] = std::max(g_perf.mx[i], v[i]);
        if (++g_perf.n == 120) {
            const char* nm[6] = {"interval", "lock", "acquire", "submission", "presentation", "GPU wait"};
            std::string o;
            for (int i = 0; i < 6; i++) {
                char b[96];
                snprintf(b, sizeof b, " %s %.2f/%.2f", nm[i], g_perf.sum[i] / 120, g_perf.mx[i]);
                o += b;
            }
            HLOG("perf", "ms avg/max:%s | %llu draws | flushes %.2f ms/frame (%llu) | GPU waits %.2f ms/frame, ring %.1f MB at most",
                 o.c_str(), (unsigned long long)g.frame_draws, g_flush_us.exchange(0) / 120e3, (unsigned long long)g_flush_n.exchange(0),
                 g_wait_us.exchange(0) / 120e3, g.ring_peak / 1048576.0);
            g.ring_peak = 0;
            // temps GPU réel des images dont le bilan est arrivé dans la fenêtre (en retard de quelques images)
            if (g_ft.n)
                HLOG("perf", "GPU time per frame: %.2f ms avg, %.2f ms max; %d of %d frames over %.2f ms",
                     g_ft.sum / g_ft.n, g_ft.mx, g_ft.slow, g_ft.n, frame_budget_ms());
            g_ft = FtAcc();
            HLOG("perf", "draw: %.1f calls/frame, ms/frame: prog %.3f textures %.3f pass %.3f pipeline %.3f descriptors %.3f end %.3f",
                 g_dn.exchange(0) / 120.0, g_dt[0].exchange(0) / 120e6, g_dt[1].exchange(0) / 120e6, g_dt[2].exchange(0) / 120e6,
                 g_dt[3].exchange(0) / 120e6, g_dt[4].exchange(0) / 120e6, g_dt[5].exchange(0) / 120e6);
            HLOG("perf", "bind cache: %.0f texture/sampler bindings avoided, %.0f done, %.0f whole stages skipped per frame",
                 g_lie_evites.exchange(0) / 120.0, g_lie_faits.exchange(0) / 120.0, g_lie_etages.exchange(0) / 120.0);
            HLOG("perf", "bank sets: %.0f reused, %.0f written per frame; partial submissions: %.2f per frame",
                 g.banques_repris / 120.0, g.banques_faits / 120.0, g.morceaux / 120.0);
            g.banques_repris = g.banques_faits = g.morceaux = 0;
            static uint64_t rendus_vu = 0;
            const uint64_t rendus_ns = g_rendus_ns - rendus_vu;
            rendus_vu = g_rendus_ns;
            if (const uint64_t nu = g_up_n.exchange(0))
                HLOG("perf", "texture uploads: %llu (%.1f MB), ms/frame: source %.3f buffer %.3f deswizzle %.3f copy %.3f "
                     "hash %.3f release %.3f, staging free %.3f gate %.3f; worst frame %.1f ms; staging pool: %llu reused, %llu "
                     "created, %.0f MB kept; deferred releases: %.3f ms/frame, %zu waiting (%.0f MB)",
                     (unsigned long long)nu, g_up_bytes.exchange(0) / 1048576.0, g_up_ns[0].exchange(0) / 120e6,
                     g_up_ns[1].exchange(0) / 120e6, g_up_ns[2].exchange(0) / 120e6, g_up_ns[3].exchange(0) / 120e6,
                     g_up_ns[4].exchange(0) / 120e6, g_up_ns[5].exchange(0) / 120e6, g_transit_libre_ns.exchange(0) / 120e6,
                     g_up_gate_ns.exchange(0) / 120e6, g_up_pire.exchange(0) / 1e6, (unsigned long long)g_transit_repris, (unsigned long long)g_transit_crees,
                     g_transit_reserve / 1048576.0, rendus_ns / 120e6, g_rendus.size(), g_rendus_octets / 1048576.0);
            g_perf = PerfAcc();
            g_perf.last = now;
        }
    }
    // RECOMP_VK_DEBUG=N ou N1,N2,… : journal détaillé de ces images (le moment d'une scène varie d'une partie à l'autre)
    static const char* dbg_env = getenv("RECOMP_VK_DEBUG");
    g.dbg = false;
    for (const char* q = dbg_env; q && *q;) {
        char* fin = nullptr;
        const uint64_t n = strtoull(q, &fin, 10);
        if (fin == q) break;
        if (n == frame + 1) g.dbg = true;
        if (*fin != ',') break;
        q = fin + 1;
    }
    static const long texdump_frame = getenv("RECOMP_TEX_DUMP") ? atol(getenv("RECOMP_TEX_DUMP")) : -1;
    if ((long)frame == texdump_frame) tex_dump();
    static const long taudit_every = getenv("RECOMP_TEX_AUDIT") ? atol(getenv("RECOMP_TEX_AUDIT")) : 0;
    static const long audit_from = getenv("RECOMP_TEX_AUDIT_FROM") ? atol(getenv("RECOMP_TEX_AUDIT_FROM")) : 0;
    if (taudit_every > 0 && (long)frame >= audit_from && frame % (uint64_t)taudit_every == 0) tex_audit(frame, (uint64_t)taudit_every);
    static const long tex3d_frame = getenv("RECOMP_TEX3D_DUMP") ? atol(getenv("RECOMP_TEX3D_DUMP")) : -1;
    if ((long)frame == tex3d_frame) tex3d_dump(frame);
    static const long nan_every = getenv("RECOMP_NAN_SCAN") ? atol(getenv("RECOMP_NAN_SCAN")) : 0;
    if (nan_every > 0 && frame % (uint64_t)nan_every == 0) nan_scan(frame);
    // RECOMP_SNAPSHOT_CAMPAIGN=pas[,début[,fin]] (diagnostic) : un instantané tous les `pas` secondes comptées depuis
    // le début de campagne (2e écriture de la sauvegarde), de `début` à `fin`. Deux parties d'essai se comparent alors
    // au même endroit à une image près ; les numéros d'image, eux, ne s'alignent pas d'une partie à l'autre.
    {
        static double pas = 0, debut = 0, fin = 1e9;
        static const bool camp = [] {
            const char* e = getenv("RECOMP_SNAPSHOT_CAMPAIGN");
            return e && sscanf(e, "%lf,%lf,%lf", &pas, &debut, &fin) >= 1 && pas > 0;
        }();
        static long k = 0;
        const uint64_t t0 = camp ? g_campagne_ns.load() : 0;
        if (t0 && src) {
            const double t = ((uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch()).count() - t0) / 1e9;
            if (t >= debut + k * pas && t <= fin) {
                while (t >= debut + (k + 1) * pas) k++;   // instants manqués (chargement) : un seul instantané
                HLOG("vk", "campaign snapshot %ld at +%.3f s (target +%.2f s): frame %llu", k, t, debut + k * pas,
                     (unsigned long long)frame);
                snapshot(*src, frame, crop);
                k++;
            }
        }
    }
    // RECOMP_SNAPSHOT_EVERY=n : un instantané toutes les n images (aperçu vidéo, voir RECOMP_SNAPSHOT_DIR)
    static const long snap_every = getenv("RECOMP_SNAPSHOT_EVERY") ? atol(getenv("RECOMP_SNAPSHOT_EVERY")) : 0;
    static const bool snap_diag = getenv("RECOMP_SNAPSHOT") || getenv("RECOMP_SNAPSHOT_EVERY");
    if (snap_diag && frame % 300 == 0) {
        static int sd = 0;
        if (sd++ < 4)
            HLOG("vk", "snapshot diag frame %llu: src %p fmt %d", (unsigned long long)frame, (void*)src, src ? (int)src->fmt : -1);
    }
    if (snap_every > 0 && src && frame % (uint64_t)snap_every == 0) snapshot(*src, frame, crop);
    if (src && !g_snap_coupes.empty() && g_snap_coupes.erase(frame)) snapshot(*src, frame, crop);
    static const char* snap_env = getenv("RECOMP_SNAPSHOT");
    if (snap_env && src) {
        for (const char* q = snap_env; *q;) {
            uint64_t n = strtoull(q, (char**)&q, 10);
            if (n == frame) snapshot(*src, frame, crop);
            if (*q == ',') q++;
            else break;
        }
    }
    // RECOMP_RECORD_DIR : extraits vidéo des cinématiques pour le launcher (record.cpp)
    if (src && rec::wanted(frame)) {
        uint32_t w2, h2;
        if (readback_half(*src, crop, w2, h2)) rec::frame(g_snap.ptr, w2, h2, frame);
    }
    // Images sans objet : gardées pour être reprises sans nouvel envoi (mesuré le 2026-11-11 sur la cinématique
    // d'ouverture : 1,3 Go de textures reprises en 100 s avec un plafond de 1,5 Go ; à 256 Mo, 14 % d'envois en plus
    // mais 1 Go de mémoire vidéo et de mémoire engagée en moins). Le plafond suit donc la mémoire du PC, relue une
    // fois par seconde : 1,5 Go tant qu'il y a de la marge ; 256 Mo sous 5 Go validables libres ou quand la mémoire
    // vidéo dépasse 85 % de son budget ; rien sous 3 Go, et les fenêtres d'import inutilisées depuis 2 s sont rendues.
    // memory_saver = false : plafond fixe, comme en 1.0.2.
    if (frame % 60 == 0) {
        int niveau = 0;
        bool vram_pleine = false;
        if (settings().memory_saver) {
            const double libre = memoire_validable_libre_go();
            uint64_t used = 0, budget = 0;
            const bool video_pleine = vram_usage(&used, &budget) && used > budget / 100 * 85;
            vram_pleine = video_pleine;
            niveau = libre < 3.0 ? 2 : libre < 5.0 || video_pleine ? 1 : 0;
            // rendus des textures en attente et réserve de tampons : réduits sous 5 Go, vidés sous 3 Go
            memoire_niveau_suivre(libre);
            static int niveau_vu = 0;
            if (niveau != niveau_vu) {
                HLOG("vk", "orphaned-image cache: %s (%.1f GB available commit, video memory %.0f / %.0f MB)",
                     niveau == 2 ? "emptied, unused import windows released" : niveau == 1 ? "capped at 256 MB" : "full size",
                     libre, used / 1048576.0, budget / 1048576.0);
                niveau_vu = niveau;
            }
        }
        evict_unreferenced(niveau == 2 ? 0 : niveau == 1 ? std::min<uint64_t>(UNREF_CAP, 256ull << 20) : UNREF_CAP);
        if (niveau == 2)
            while (evict_import(120)) {}
        if (g_memoire_niveau >= 2) vram_blocs_vides_rendre("less than 3 GB of commit free");
        else if (vram_pleine) vram_blocs_vides_rendre("video memory over 85 % of its budget");
    }
    // Windows a refusé de la mémoire au jeu (memory.cpp, mem_pression) : les images sans objet et les fenêtres d'import
    // qui ne servent pas à l'image en cours sont rendues tout de suite, pendant que le fil fautif réessaie.
    static int pression_vue = 0;
    if (const int pr = mem_pression(); pr != pression_vue) {
        const bool premier = !pression_vue;
        pression_vue = pr;
        const uint64_t avant = g.unref_bytes, imp = g.imported;
        evict_unreferenced(0);
        while (evict_import(2)) {}
        vram_blocs_vides_rendre("memory refused");
        if (premier)
            HLOG("vk", "memory pressure: %.0f MB of orphaned images and %.0f MB of import windows released",
                 (avant - g.unref_bytes) / 1048576.0, (imp - g.imported) / 1048576.0);
    }
    if (frame % 600 == 0) pcache_save_later();   // pipelines créés depuis la dernière sauvegarde (toutes les 10 min au plus)
    if (frame % 600 == 0) pso_manifest_write();   // manifeste persisté en jeu (petit, seulement si nouveaux pipelines)
    if (frame == 1 || frame % 600 == 0)
        HLOG("vk", "frame %llu: %llu draws, %llu skipped, %zu pipelines, %zu missing shaders, %llu textures uploaded (%.0f MB, of which %llu re-uploads), %zu images (%llu freed, %.0f MB orphaned, %llu orphans reused = %.0f MB)%s",
             (unsigned long long)frame, (unsigned long long)g.frame_draws, (unsigned long long)g.frame_skipped,
             g.pipelines.size(), g.missing.size(), (unsigned long long)g.tex_uploads, g.tex_upload_bytes / 1048576.0,
             (unsigned long long)g.tex_reuploads, g.images.size(), (unsigned long long)g.images_freed,
             g.unref_bytes / 1048576.0, (unsigned long long)g.unref_reuses, g.unref_reuse_bytes / 1048576.0,
             vram_text().c_str());
    if (frame == 1 || frame % 600 == 0) HLOG("vk", "frame %llu, memory: %s", (unsigned long long)frame, ram_text().c_str());
    tex_release_pending();   // sources des textures envoyées : rendues peu à peu (voir tex_release_later)
    transit_tailler();       // réserve des tampons de transit
    if (frame % 1800 == 0) tex_release_log(frame);
    if (g.libs_sur_demande && frame % 1800 == 0)
        HLOG("vk", "frame %llu, shader libraries created at first use so far: %llu", (unsigned long long)frame,
             (unsigned long long)g.libs_on_demand);
    // RECOMP_MEM_MAP=1 : carte de la mémoire engagée toutes les 600 images, et dès qu'elle a grossi de 512 Mo depuis la
    // dernière carte (les chargements de niveau prennent 2 Go en quelques secondes : c'est là qu'il faut regarder)
    static const bool carte = getenv("RECOMP_MEM_MAP") != nullptr;
    // RECOMP_MEM_MAP_FIN=n : en plus, le tas par défaut est relevé toutes les 30 images ; s'il a pris n Mo depuis le
    // relevé précédent, les piles d'appels et le contenu du tas sont écrits (petites compilations du pilote : pour
    // comparer deux lancements et savoir si son cache sur disque évite de recompiler).
    static const long fin_mo = getenv("RECOMP_MEM_MAP_FIN") ? atol(getenv("RECOMP_MEM_MAP_FIN")) : 0;
    if (carte && fin_mo > 0 && frame % 30 == 0) {
        static uint64_t avant = 0;
        const uint64_t d = tas_defaut_engage();
        HLOG("mem", "frame %llu, default heap: %.0f MB committed", (unsigned long long)frame, d / 1048576.0);
        if (avant && d > avant + ((uint64_t)fin_mo << 20)) tas_histogramme();
        avant = d;
    }
    if (carte && frame % 20 == 0) {
        static uint64_t vu = 0;
        PROCESS_MEMORY_COUNTERS pmc{};
        pmc.cb = sizeof pmc;
        K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc);
        if (frame % 600 == 0 || pmc.PagefileUsage > vu + (512ull << 20)) {
            vu = pmc.PagefileUsage;
            if (frame % 600) HLOG("vk", "frame %llu, memory: %s", (unsigned long long)frame, ram_text().c_str());
            if (frame % 600)
                HLOG("vk", "frame %llu: %llu textures uploaded (%.0f MB), %zu images (%llu freed, %.0f MB orphaned)%s",
                     (unsigned long long)frame, (unsigned long long)g.tex_uploads, g.tex_upload_bytes / 1048576.0,
                     g.images.size(), (unsigned long long)g.images_freed, g.unref_bytes / 1048576.0, vram_text().c_str());
            mem_map_log(frame);
        }
    }
    g.frame_draws = g.frame_skipped = 0;
    return true;
}

}  // namespace vkr

// Menu en jeu (menu.h) : la technique en service, dite sous les lignes de l'onglet Graphismes
std::string menu::hote::technique() {
    if (!dlss::pret()) return "";
    const char* d = dlss::description();
    return d && *d ? d : dlss::technique();
}

}  // namespace hos