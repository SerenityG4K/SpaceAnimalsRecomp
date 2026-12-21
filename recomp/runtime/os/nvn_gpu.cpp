// File d'exécution « GPU » : les soumissions NVN (listes de commandes,
// présentations, signaux de syncs) sont exécutées dans l'ordre par un thread
// hôte dédié, comme le ferait le GPU de la console. Le thread du jeu qui soumet
// n'attend plus la traduction Vulkan (≈ 3 ms par image) : le régulateur de
// cadence du moteur, qui ne prévoit pas ce temps, visait sinon ≈ 20 ms par
// image.
//
// Syncs NVN : un objet est « en attente » entre sa soumission dans un FenceSync
// et la fin, sur le GPU, du travail Vulkan soumis avant ce FenceSync. Le thread
// GPU soumet sans attendre (vkr::flush_async) ; le fil de complétion de
// vk_render.cpp signale le sync quand le sémaphore chronologique atteint la
// soumission.
#ifdef _WIN32
#include <windows.h>
#else
#include "plat_linux.h"
#endif
#ifdef __APPLE__
#include <pthread.h> // pthread_set_qos_class_self_np (QoS du fil GPU, accordée aux ouvriers)
#endif

#include "gfx.h"
#include "hos.h"
#include "nvn_exec.h"
#include "settings.h"
#include "vk_render.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <thread>

// runtime.cpp : horloge virtuelle de l'oracle (RECOMP_VIRTUAL_CLOCK_HZ) —
// déclarée ici plutôt que dans cpu.h, dont l'empreinte recompile tout le jeu
// (même motif que rt_stall_begin, vk_render.cpp).
double rt_vclock_hz();

namespace hos {
extern std::atomic<const char *>
    g_gpu_phase; // ce que fait le fil du GPU (vk_render.cpp, surveillance des
                 // blocages)
namespace nvn {
extern std::atomic<uint64_t> g_exec_ns;
void perf_report_ops();
namespace {

struct SyncState {
  uint64_t want = 0, done = 0; // FenceSync soumis / exécutés
};
std::mutex g_sync_lk;
std::condition_variable g_sync_cv;
std::unordered_map<uint64_t, SyncState>
    g_syncs; // adresse de l'objet NVNsync → état

struct Item {
  enum Kind {
    Cmds,
    Present,
    Fence,
    Wait,
    Flush,
    PoolReleased,
    TextureReleased
  } k = Cmds;
  std::shared_ptr<std::vector<Op>> ops;
  uint64_t a = 0, b = 0, q = 0; // q : tick de mise en file (présentation)
  uint64_t seq =
      0; // numéro d'ordre de mise en file (pré-balayage Cmds, revue agy)
  int32_t crop[4] = {0, 0, 0, 0};
  float clear[4] = {0, 0, 0, 1};
  StateSample ss; // état invité échantillonné à la mise en file (présentations,
                  // oracle T5c)
};

// Configuration de l'échantillonnage d'état (oracle P1-T5c, contrat v4 §3.1) —
// lue une fois, partagée entre le fil du jeu (échantillonnage dans gpu_present)
// et le fil GPU (émission du journal dans run_item). RECOMP_STATE_LOG=chemin
// active le journal JSONL (« 1 » = state.log dans le dossier courant) ;
// RECOMP_STATE_VARS=adresse,adresse,... (hex ou décimal, 8 au plus) choisit les
// variables lues. Sans variable, le journal garde les bornes d'images et les
// temps.
struct StateCfg {
  bool on = false;
  std::string path;
  uint64_t addr[8] = {};
  int n = 0;
};
const StateCfg &state_cfg() {
  static const StateCfg c = [] {
    StateCfg c;
    const char *lp = getenv("RECOMP_STATE_LOG");
    if (!lp || !*lp)
      return c;
    c.path = !strcmp(lp, "1") ? "state.log" : lp;
    if (const char *vs = getenv("RECOMP_STATE_VARS")) {
      const char *p = vs;
      while (*p && c.n < 8) {
        char *fin = nullptr;
        const uint64_t a = strtoull(p, &fin, 0);
        if (fin == p)
          break;
        // Seules les adresses de l'espace invité sont acceptées : mem_valid y
        // contrôle la plage engagée dans l'arbre des engagements (correct sous
        // RECOMP_MEM_OFFSET non nul). Hors de l'espace, sa voie msync sonde
        // l'adresse brute alors que la lecture passe par GPTR — incohérent
        // sous macOS (sonde 0x1000, lit 0x1000001000 : crash mesuré au premier
        // essai de fumée). Les variables d'état vivent de toute façon dans la
        // mémoire invitée.
        if (a >= AS_BASE && a + 4 <= AS_END && a + 4 > a) {
          c.addr[c.n++] = a;
        } else {
          HLOG("state",
               "RECOMP_STATE_VARS: adresse %llx hors de l'espace invité — "
               "ignorée",
               (unsigned long long)a);
        }
        p = (*fin == ',') ? fin + 1 : fin;
        if (fin != p && !*p)
          break;
        if (*fin == '\0')
          break;
      }
    }
    c.on = true;
    return c;
  }();
  return c;
}
std::mutex g_q_lk;
std::condition_variable g_q_cv, g_idle_cv;
std::deque<Item> g_q;
bool g_busy = false;
int g_presents = 0;          // présentations en file, pas encore exécutées
std::deque<uint64_t> g_disp; // vblanks d'affichage prévus (images présentées,
                             // pas encore à l'écran)
uint64_t g_last_vb = 0;
std::once_flag g_started;
// RECOMP_PERF : temps cumulés (µs) depuis le dernier rapport
std::atomic<uint64_t> g_t_sync{0}, g_t_acq{0}, g_t_busy{0}, g_t_flush{0},
    g_n_sync{0}, g_n_flush{0};
inline uint64_t now_us() {
  return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
inline bool trace_on() { return g_svc_timing.load(std::memory_order_relaxed); }
inline uint64_t trace_tid() {
  uint64_t id = current_thread_id();
  if (id)
    return id;
  return 0x8000000000000000ull |
         (uint64_t)(std::hash<std::thread::id>{}(std::this_thread::get_id()) &
                    0xffffffffu);
}
inline const char *item_name(Item::Kind k) {
  static const char *n[] = {"Cmds",  "Present",      "Fence",          "Wait",
                            "Flush", "PoolReleased", "TextureReleased"};
  return k >= Item::Cmds && k <= Item::TextureReleased ? n[(int)k] : "?";
}

// 2 par défaut, sur toutes les plateformes. Les images une sur deux à deux
// périodes vues à 165 Hz (Meteo) venaient d'une image comptée deux fois pendant
// l'attente du vblank virtuel et la présentation (run_item, Present), pas d'un
// manque de place : corrigé là. Mesuré le 2026-12-01 (Meteo, 165 Hz,
// i5-13600KF, RX 9070 XT) : 2 images en vol avec ce correctif, 164,6 img/s et
// 0,3 % d'images en retard, contre 164,5 et 1,1 % avec 3 images en vol sans
// lui. Passer à 3 coûtait ≈ 10 % à 120 Hz chez un testeur de la PR n° 87 (Ryzen
// 7 5800X3D, memory_saver : 802 Mo d'imports en 26 fenêtres au lieu de 674 Mo
// en 22 ; selon lui, plus de mémoire importée à vérifier à chaque soumission,
// pas profilé). RECOMP_FRAMES_IN_FLIGHT change la valeur.
int max_in_flight() {
#ifdef __APPLE__
  // 3 sur macOS (mesuré le 2026-12-18, M2 Pro, mission en jeu, 720p60). La
  // chaîne est sérialisée : le fil GPU attend le vblank dans la présentation
  // puis enchaîne traduction + encodage MoltenVK/AGX + exécution GPU, dont la
  // somme (~17 ms) dépasse la période à 2 images en vol — la cadence ne
  // s'enclenche jamais et les présentations manquent leur vblank (6,2/120 en
  // moyenne, pointes de 33 à 89 ms). À 3 images en vol, la marge absorbe les
  // à-coups : 60 img/s exacts, pointes > 33 ms : 57 → 1 sur 4300 images,
  // vblanks manqués 6,2 → 0,2/120, pire présentation 33 → 9 ms. La régression
  // de ~10 % mesurée à 120 Hz sous Windows (PR n° 87) ne s'applique pas ici :
  // le goulot macOS est cette sérialisation, pas la vérification mémoire. Les
  // soumissions partielles (RECOMP_PARTIAL_SUBMIT) y perdent leur intérêt et
  // nuisent même (30 pointes contre 1) : le coût fixe de chaque envoi mange la
  // marge.
  constexpr int defaut = 3;
#else
  constexpr int defaut = 2;
#endif
  static const int n = [] {
    const char *e = getenv("RECOMP_FRAMES_IN_FLIGHT");
    int v = e ? atoi(e) : defaut;
    return v >= 1 && v <= 4 ? v : defaut;
  }();
  return n;
}

// Attente précise jusqu'à un tick (minuteur haute résolution, puis attente
// active < 0,3 ms).
void wait_until_tick(uint64_t tick) {
  // Horloge virtuelle : les deux voies appelantes sont déjà court-circuitées ;
  // garde contre un futur appelant — le temps invité n'avance qu'aux
  // présentations, aucune cible future n'est atteignable ici.
  if (rt_vclock_hz() > 0.0)
    return;
#ifdef _WIN32
  static thread_local HANDLE tm = CreateWaitableTimerExW(
      nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
      TIMER_ALL_ACCESS);
#endif
  const uint64_t f = rt_cntfrq();
  for (;;) {
    uint64_t now = rt_cntvct();
    if (now >= tick)
      return;
    int64_t ns = (int64_t)((tick - now) * 1000000000ull / f);
#ifdef _WIN32
    if (ns > 300000 && tm) {
      LARGE_INTEGER due;
      due.QuadPart = -((ns - 250000) / 100);
      if (SetWaitableTimer(tm, &due, 0, nullptr, nullptr, FALSE))
        WaitForSingleObject(tm, INFINITE);
    } else {
#else
    if (ns > 300000) {
      plat_sleep_ns(
          ns - 250000); // clock_nanosleep : précis à quelques dizaines de µs
    } else {
#endif
      YieldProcessor();
    }
  }
}

void signal_done(uint64_t sync, bool force) {
  std::lock_guard<std::mutex> lk(g_sync_lk);
  auto &s = g_syncs[sync];
  const uint64_t avant_want = s.want, avant_done = s.done;
  if (force)
    s.done = s.want;
  else if (s.done < s.want)
    s.done++;
  if (trace_on())
    HLOG("gsync",
         "signal sync %llx force %d want %llu done %llu -> %llu tid %llu",
         (unsigned long long)sync, force ? 1 : 0,
         (unsigned long long)avant_want, (unsigned long long)avant_done,
         (unsigned long long)s.done, (unsigned long long)trace_tid());
  g_sync_cv.notify_all();
}

// Présentations exécutées par le fil GPU, dans l'ordre de la file — base de
// l'attribution exacte des lots de commandes à leur image (voir run_item, cas
// Cmds). Fil GPU seul : pas d'atomique requis.
uint64_t g_exec_presents = 0;

// Journal d'état (oracle T5c, contrat v4 §3.1) — émis par le fil GPU à chaque
// présentation exécutée, une ligne JSON par image : bornes de production
// appariées (l'échantillon de la présentation précédente ouvre l'intervalle de
// construction de l'image, celui de la présentation courante le ferme), temps
// hôte, tick invité de mise en file et vblank virtuel cible. Valeurs brutes
// uniquement : la classification est entièrement du côté de l'analyseur. Le fil
// GPU est le seul écrivain et l'appariement est structurellement correct : les
// présentations sont exécutées dans l'ordre strict de la file, donc
// l'échantillon retenu est toujours celui de Present(N-1) quand la ligne de
// l'image N est émise.
void state_log_present(const Item &it, uint64_t vb) {
  const StateCfg &sc = state_cfg();
  if (!sc.on)
    return;
  static FILE *f = nullptr;
  static bool tried = false;
  static uint32_t pv[8] = {};
  static uint32_t pm = 0;
  static bool have_prev = false;
  if (!tried) {
    tried = true;
    f = fopen(sc.path.c_str(), "w");
    if (f) {
      fprintf(f, "{\"version\":1,\"n\":%d,\"vars\":[", sc.n);
      for (int i = 0; i < sc.n; i++)
        fprintf(f, "%s\"%llx\"", i ? "," : "", (unsigned long long)sc.addr[i]);
      fprintf(f, "]}\n");
      fflush(f);
      HLOG("state", "state log: %s (%d variables)", sc.path.c_str(), sc.n);
    } else {
      HLOG("state",
           "RECOMP_STATE_LOG=%s : ouverture impossible, journal d'état "
           "désactivé",
           sc.path.c_str());
    }
  }
  if (!f)
    return;
  fprintf(f,
          "{\"f\":%llu,\"us\":%llu,\"q\":%llu,\"vb\":%llu,\"em\":%u,\"ev\":[",
          (unsigned long long)it.b, (unsigned long long)now_us(),
          (unsigned long long)it.q, (unsigned long long)vb, it.ss.mask);
  for (int i = 0; i < sc.n; i++) {
    if (i)
      fputc(',', f);
    if (it.ss.mask & (1u << i))
      fprintf(f, "%u", (unsigned)it.ss.val[i]);
    else
      fputs("null", f);
  }
  if (have_prev) {
    fputs("],\"sm\":", f);
    fprintf(f, "%u,\"sv\":[", pm);
    for (int i = 0; i < sc.n; i++) {
      if (i)
        fputc(',', f);
      if (pm & (1u << i))
        fprintf(f, "%u", (unsigned)pv[i]);
      else
        fputs("null", f);
    }
  } else {
    fputs("],\"sm\":0,\"sv\":null}\n", f);
    fflush(f);
    memcpy(pv, it.ss.val, sizeof pv);
    pm = it.ss.mask;
    have_prev = true;
    return;
  }
  fputs("]}\n", f);
  fflush(f);
  memcpy(pv, it.ss.val, sizeof pv);
  pm = it.ss.mask;
  have_prev = true;
}

void run_item(Item &it) {
  switch (it.k) {
  case Item::Cmds:
    // Attribution exacte de l'image construite par ce lot (revue agy, oracle
    // T10) : le fil GPU exécute les éléments dans l'ordre de mise en file, et
    // le jeu ne soumet les commandes de l'image N qu'entre Present(N-1) et
    // Present(N) — le compteur de présentations EXÉCUTÉES sur ce fil donne donc
    // l'image courante sans lire g_frame, qui avance sur le fil du jeu pendant
    // la soumission (course mesurée : captures étiquetées d'une image plus tôt
    // ou plus tard selon l'avance du jeu, fuites d'une image à l'autre en cours
    // de lot).
    nvn_execute(*it.ops, g_exec_presents + 1);
    break;
  case Item::Fence: { // nvnQueueFenceSync : signalé quand tout le travail
                      // précédent est terminé (GPU compris)
    uint64_t t0 = now_us();
    const uint64_t v = vkr::flush_async();
    g_t_flush += now_us() - t0, g_n_flush++;
    const uint64_t sy = it.a;
    vkr::when_done(v, [sy] { signal_done(sy, false); });
    break;
  }
  case Item::Wait: { // nvnQueueWaitSync
    const char *avant = g_gpu_phase.exchange(
        "waiting for a sync of the game (nvnQueueWaitSync): the graphics card "
        "has not finished");
    sync_wait(it.a, 100000000);
    g_gpu_phase.store(avant);
    break;
  }
  case Item::Flush: // nvnQueueFinish : travail Vulkan enregistré soumis et
                    // terminé
    vkr::flush();
    break;
  case Item::PoolReleased: // nvnMemoryPoolFinalize : imports Vulkan de cette
                           // mémoire retirés (vk_render.cpp)
    vkr::pools_released(it.a, it.b);
    break;
  case Item::TextureReleased: // nvnTextureFinalize : l'image perd une référence
                              // (vk_render.cpp)
    vkr::texture_released(it.a);
    break;
  case Item::Present: {
    g_exec_presents++; // compteur d'attribution des lots (voir cas Cmds) — une
                       // fois par présentation exécutée
    // Écran virtuel (RECOMP_REFRESH, 60 Hz par défaut) : comme une file FIFO de
    // la console, l'image s'affiche au premier vblank libre ; l'historique
    // (nn::vi::ListFrameHistory) rapporte cet instant. Le GPU n'attend pas le
    // vblank : seul l'affichage y est calé. La contre-pression vient de
    // l'acquisition d'une texture de fenêtre (gpu_acquire_wait), comme sur la
    // console.
    uint64_t per = vi_vblank_period(), now = rt_cntvct();
    uint64_t vb = (now / per + 1) * per;
    bool a_l_heure; // l'image suit la précédente d'un seul vblank (ou c'est la
                    // première)
    {
      std::lock_guard<std::mutex> lk(g_q_lk);
      if (vb <= g_last_vb)
        vb = g_last_vb + per;
      a_l_heure = !g_last_vb || vb == g_last_vb + per;
      g_last_vb = vb;
      // Horloge virtuelle (oracle) : l'écran est instantané — rien n'est jamais
      // « en attente d'affichage », donc rien à compter ici (sinon la file
      // grossirait sans être jamais lue, la contre-pression vblank étant
      // court-circuitée dans gpu_acquire_wait).
      if (rt_vclock_hz() <= 0.0)
        g_disp.push_back(vb);
      // L'image est désormais comptée dans g_disp : elle quitte g_presents ici,
      // pas après run_item. Sinon, pendant l'attente du vblank virtuel
      // ci-dessous (jusqu'à une période), elle comptait deux fois dans
      // gpu_acquire_wait : avec 2 images en vol, le jeu ne pouvait plus
      // commencer la suivante avant ce vblank, et une image prête juste après
      // un vblank faisait durer la suivante deux périodes (Meteo à 165 Hz).
      g_presents--;
    }
    g_idle_cv.notify_all();
    {
      // Cadence régulière (recomp.ini : frame_pacing, issue n° 41). L'image
      // n'est montrée à l'écran réel qu'à l'instant de son vblank virtuel,
      // comme dans la file d'affichage de la console, au lieu de l'être dès
      // qu'elle est prête : le jeu la présentait avec 1 à 3 ms d'avance ou de
      // retard selon le travail de l'image, et sur un écran à fréquence fixe
      // une image durait alors un balayage de plus ou de moins que sa voisine.
      // Mesuré le 2026-11-19 (60 Hz, 1440p) : images décalées de plus de 1 ms
      // 39 % → 0,8 %, même débit ; à 120 Hz et sur 4 cœurs, pas de perte non
      // plus. Le fil du GPU attend ici au lieu de prendre de l'avance.
      // Seulement quand le PC tient la fréquence : après une demi-seconde
      // d'images à l'heure. Une image qui a manqué son vblank est montrée tout
      // de suite, et les suivantes aussi tant que le rythme n'est pas revenu.
      // Sur un PC qui ne tient pas la fréquence, attendre retire l'avance d'une
      // image qui lui évite de manquer le vblank suivant : un calage sans
      // condition coûtait 8 % d'images sur la carte AMD intégrée (35 img/s pour
      // 60 demandées). Essayé aussi : ne caler que si l'image est prête un
      // quart de période avant son vblank ; cela annulait le gain à 120 Hz sans
      // rien rendre à cette carte. Horloge virtuelle : pas de calage — la cible
      // de vblank est ordonnée dans le futur du compteur invité, qui n'avance
      // qu'aux présentations ; attendre ici bloquerait le fil.
      const bool cale =
          settings().frame_pacing &&
          rt_vclock_hz() <=
              0.0; // (lu à chaque image : le menu en jeu le change en direct)
      static int suite = 0; // images à l'heure de suite (fil du GPU seulement)
      suite = a_l_heure ? std::min(suite + 1, 100000) : 0;
      if (cale && suite > (int)(rt_cntfrq() / per) / 2) {
        const uint64_t marge =
            rt_cntfrq() * 3 / 10000; // 0,3 ms : préparation de la présentation
        const char *avant = g_gpu_phase.exchange(
            "waiting for the virtual vblank before showing the frame");
        if (vb > marge)
          wait_until_tick(vb - marge);
        g_gpu_phase.store(avant);
      }
    }
    // Journal d'état (oracle T5c) : émis à l'exécution de la présentation, dans
    // l'ordre de la file — l'ordinal est le même espace que les captures
    // (capture_swapchain reçoit le même it.b), la jointure est correcte par
    // construction. L'échantillon transporté descend aussi dans le moteur de
    // rendu pour le flux de métadonnées §8.3.
    state_log_present(it, vb);
    if (!vkr::present(it.a, it.b, it.crop, &it.ss))
      gfx_present(it.clear, it.b);
    else
      gfx_count_frame(it.b);
    vi_frame_displayed(it.b, it.q, vb);
    break;
  }
  }
}

void gpu_thread() {
#ifdef __APPLE__
  pthread_set_qos_class_self_np(
      QOS_CLASS_USER_INITIATED,
      0); // même QoS que les ouvriers : pas d'inversion sur les handoffs mutex
          // (revue agy)
  pthread_setname_np(
      "nvn-gpu"); // visible dans l'échantillonneur RECOMP_HITCH_PROFILE
#endif
  for (;;) {
    Item it;
    {
      std::unique_lock<std::mutex> lk(g_q_lk);
      g_gpu_phase.store("idle, waiting for graphics commands from the game "
                        "(the game itself is not sending any)");
      g_q_cv.wait(lk, [] { return !g_q.empty(); });
      it = std::move(g_q.front());
      g_q.pop_front();
      g_busy = true;
      g_gpu_phase.store("translating the game's graphics commands");
    }
    // Pré-balayage (revue agy) : compile en parallèle les pipelines manquants
    // de ce lot Cmds et des suivants consécutifs (jusqu'à 32), avant le premier
    // dessin qui les utilise. S'arrête à WaitSync (pas de spéculation au-delà
    // d'une sync jeu/GPU non signalée). prescanned_until évite de rebalayer les
    // lots déjà précompilés.
    static uint64_t prescanned_until = 0;
    if (it.k == Item::Cmds && it.ops && it.seq > prescanned_until) {
      std::vector<std::shared_ptr<std::vector<Op>>> keep;
      std::vector<const std::vector<Op> *> ptrs;
      std::vector<uint64_t> seqs;
      keep.push_back(it.ops);
      ptrs.push_back(it.ops.get());
      seqs.push_back(it.seq);
      {
        std::lock_guard<std::mutex> lk(g_q_lk);
        for (const Item &q : g_q) {
          if (q.k != Item::Cmds || !q.ops || keep.size() >= 32)
            break;
          keep.push_back(q.ops);
          ptrs.push_back(q.ops.get());
          seqs.push_back(q.seq);
        }
      }
      const size_t done_n = nvn_precompile_batch(ptrs);
      if (done_n > 0)
        prescanned_until = seqs[std::min(done_n, seqs.size()) - 1];
    }
    const bool tr_item = trace_on();
    if (tr_item)
      HLOG("gpuq", "begin %s seq %llu tid %llu", item_name(it.k),
           (unsigned long long)it.seq, (unsigned long long)trace_tid());
    uint64_t t0 = now_us();
    run_item(it);
    const uint64_t dt = now_us() - t0;
    if (tr_item)
      HLOG("gpuq", "end %s seq %llu after %.3f ms tid %llu", item_name(it.k),
           (unsigned long long)it.seq, dt / 1000.0,
           (unsigned long long)trace_tid());
    g_t_busy += dt;
    static std::atomic<uint64_t> par_type[7],
        nb_type[7]; // RECOMP_PERF : temps occupé par type d'élément
    if (it.k >= 0 && it.k < 7)
      par_type[it.k] += dt, nb_type[it.k]++;
    if (it.k == Item::Present && getenv("RECOMP_PERF") && it.b % 120 == 0) {
      HLOG("perf", "nvn_execute: %.2f ms/frame", g_exec_ns.exchange(0) / 120e6);
      HLOG("perf",
           "GPU thread items (ms/frame, count): commands %.2f (%llu) present "
           "%.2f (%llu) fence %.2f (%llu) "
           "wait %.2f (%llu) finish %.2f (%llu) pools %.2f textures %.2f",
           par_type[0].exchange(0) / 120e3,
           (unsigned long long)nb_type[0].exchange(0),
           par_type[1].exchange(0) / 120e3,
           (unsigned long long)nb_type[1].exchange(0),
           par_type[2].exchange(0) / 120e3,
           (unsigned long long)nb_type[2].exchange(0),
           par_type[3].exchange(0) / 120e3,
           (unsigned long long)nb_type[3].exchange(0),
           par_type[4].exchange(0) / 120e3,
           (unsigned long long)nb_type[4].exchange(0),
           par_type[5].exchange(0) / 120e3, par_type[6].exchange(0) / 120e3);
      nb_type[5] = nb_type[6] = 0;
      perf_report_ops();
      HLOG("perf",
           "GPU thread: busy %.2f ms/frame (including flushes %.2f, %llu), "
           "syncs awaited %.2f ms/frame (%llu), acquire %.2f ms/frame",
           g_t_busy.exchange(0) / 120e3, g_t_flush.exchange(0) / 120e3,
           (unsigned long long)g_n_flush.exchange(0),
           g_t_sync.exchange(0) / 120e3,
           (unsigned long long)g_n_sync.exchange(0),
           g_t_acq.exchange(0) / 120e3);
    }
    {
      std::lock_guard<std::mutex> lk(g_q_lk);
      g_busy =
          false; // (une présentation a déjà quitté g_presents dans run_item)
      g_idle_cv.notify_all();
    }
  }
}

void push(Item &&it) {
  std::call_once(g_started, [] {
    std::thread(gpu_thread).detach();
    HLOG("nvn", "GPU thread started (%d frames in flight at most)",
         max_in_flight());
  });
  std::lock_guard<std::mutex> lk(g_q_lk);
  if (it.k == Item::Present)
    g_presents++;
  static uint64_t g_next_seq = 1;
  it.seq = g_next_seq++;
  const Item::Kind kind = it.k;
  const uint64_t seq = it.seq;
  const bool tr = trace_on();
  g_q.push_back(std::move(it));
  if (tr)
    HLOG("gpuq", "enqueue %s seq %llu qdepth %zu presents %d tid %llu",
         item_name(kind), (unsigned long long)seq, g_q.size(), g_presents,
         (unsigned long long)trace_tid());
  g_q_cv.notify_one();
}

} // namespace

// ---------------------------------------------------------------- syncs
void sync_reset(uint64_t sync) {
  std::lock_guard<std::mutex> lk(g_sync_lk);
  g_syncs[sync] = SyncState{};
}
void sync_signal_now(uint64_t sync) { signal_done(sync, true); }
void sync_fence_executed(uint64_t sync) { signal_done(sync, false); }
int sync_wait(uint64_t sync, int64_t timeout_ns) { // NVNsyncWaitResult
  std::unique_lock<std::mutex> lk(g_sync_lk);
  auto ready = [&] {
    auto it = g_syncs.find(sync);
    return it == g_syncs.end() || it->second.done >= it->second.want;
  };
  if (ready())
    return 0; // ALREADY_SIGNALED
  if (timeout_ns == 0)
    return 2;
  uint64_t t0 = now_us();
  const bool tr = trace_on();
  if (tr) {
    auto it = g_syncs.find(sync);
    const uint64_t want = it == g_syncs.end() ? 0 : it->second.want;
    const uint64_t done = it == g_syncs.end() ? 0 : it->second.done;
    HLOG("hwait",
         "sync_wait enter sync %llx timeout %lld state %llu/%llu tid %llu",
         (unsigned long long)sync, (long long)timeout_ns,
         (unsigned long long)done, (unsigned long long)want,
         (unsigned long long)trace_tid());
  }
  struct Acc {
    uint64_t t0;
    ~Acc() { g_t_sync += now_us() - t0, g_n_sync++; }
  } acc{t0};
  int res;
  if (timeout_ns < 0 || (uint64_t)timeout_ns > 3600ull * 1000000000ull) {
    g_sync_cv.wait(lk, ready);
    res = 1; // CONDITION_SATISFIED
  } else {
    res = g_sync_cv.wait_for(lk, std::chrono::nanoseconds(timeout_ns), ready)
              ? 1
              : 2;
  }
  if (tr) {
    auto it = g_syncs.find(sync);
    const uint64_t want = it == g_syncs.end() ? 0 : it->second.want;
    const uint64_t done = it == g_syncs.end() ? 0 : it->second.done;
    HLOG("hwait",
         "sync_wait exit sync %llx res %d after %.3f ms state %llu/%llu tid "
         "%llu",
         (unsigned long long)sync, res, (now_us() - t0) / 1000.0,
         (unsigned long long)done, (unsigned long long)want,
         (unsigned long long)trace_tid());
  }
  return res;
}

// ---------------------------------------------------------------- file GPU
void gpu_submit(std::shared_ptr<std::vector<Op>> ops) {
  { // les FenceSync de la liste deviennent « en attente » dès la soumission
    std::lock_guard<std::mutex> lk(g_sync_lk);
    for (const Op &o : *ops)
      if (o.t == OpType::FenceSync && o.a[0])
        g_syncs[o.a[0]].want++;
  }
  Item it;
  it.k = Item::Cmds;
  it.ops = std::move(ops);
  push(std::move(it));
  // RECOMP_GPU_SYNC=1 (diagnostic) : le jeu attend que le fil GPU ait exécuté
  // la liste, comme avant le fil GPU. Un défaut d'image qui disparaît ainsi
  // vient d'une lecture de la mémoire du jeu faite trop tard par le fil GPU.
  static const bool synchrone = getenv("RECOMP_GPU_SYNC") != nullptr;
  if (synchrone) {
    std::unique_lock<std::mutex> lk(g_q_lk);
    g_idle_cv.wait(lk, [] { return g_q.empty() && !g_busy; });
  }
}
void gpu_fence(uint64_t sync) {
  {
    std::lock_guard<std::mutex> lk(g_sync_lk);
    g_syncs[sync].want++;
  }
  Item it;
  it.k = Item::Fence;
  it.a = sync;
  push(std::move(it));
}
void gpu_wait_sync(uint64_t sync) {
  Item it;
  it.k = Item::Wait;
  it.a = sync;
  push(std::move(it));
}
void gpu_present(uint64_t texkey, uint64_t frame, const int32_t *crop,
                 const float *clear) {
  Item it;
  it.k = Item::Present;
  it.a = texkey, it.b = frame, it.q = rt_cntvct();
  if (crop)
    memcpy(it.crop, crop, sizeof it.crop);
  if (clear)
    memcpy(it.clear, clear, sizeof it.clear);
  // Échantillonnage d'état (oracle T5c, contrat v4 §3.1) : sur le fil du jeu, à
  // la frontière de présentation — la valeur copiée dans l'élément voyage avec
  // lui jusqu'à l'émission du journal par le fil GPU. Une variable non engagée
  // est simplement absente du masque ; l'échantillonnage ne peut pas fauter
  // (mem_valid borne la lecture aux plages engagées).
  const StateCfg &sc = state_cfg();
  if (sc.on) {
    it.ss.n = (uint8_t)sc.n;
    for (int i = 0; i < sc.n; i++) {
      if (mem_valid(sc.addr[i], 4)) {
        it.ss.val[i] = *guest_ptr<const uint32_t>(sc.addr[i]);
        it.ss.mask |= 1u << i;
      }
    }
  }
  push(std::move(it));
}
// nvnQueueFinish : la file traduite ne suffit pas, le travail Vulkan enregistré
// attendait le vidage suivant (FenceSync ou présentation). Le jeu, le croyant
// fini, réutilisait sa mémoire de transfert : la copie des textures 1×1 par
// défaut lisait d'autres données (texte en pavés). Un élément Flush soumet et
// attend.
void gpu_finish() {
  static const bool old = getenv("RECOMP_FINISH_NO_FLUSH") !=
                          nullptr; // diagnostic : ancien comportement
  if (!old) {
    Item it;
    it.k = Item::Flush;
    push(std::move(it));
  }
  std::unique_lock<std::mutex> lk(g_q_lk);
  const bool tr = trace_on();
  const uint64_t t0 = tr ? now_us() : 0;
  if (tr)
    HLOG("hwait", "gpu_finish wait enter qdepth %zu busy %d tid %llu",
         g_q.size(), g_busy ? 1 : 0, (unsigned long long)trace_tid());
  g_idle_cv.wait(lk, [] { return g_q.empty() && !g_busy; });
  if (tr)
    HLOG("hwait", "gpu_finish wait exit after %.3f ms tid %llu",
         (now_us() - t0) / 1000.0, (unsigned long long)trace_tid());
}
// Pool libéré par le jeu : ses imports Vulkan sont retirés dans l'ordre de la
// file, après les commandes déjà soumises qui pouvaient encore le lire
// (vkr::pools_released).
void gpu_pool_released(uint64_t addr, uint64_t size) {
  Item it;
  it.k = Item::PoolReleased;
  it.a = addr, it.b = size;
  push(std::move(it));
}
void gpu_texture_released(uint64_t texkey) {
  Item it;
  it.k = Item::TextureReleased;
  it.a = texkey;
  push(std::move(it));
}
// Contre-pression de la fenêtre : au plus N présentations en file (sinon
// nvnWindowAcquireTexture attend). Une texture de fenêtre se libère quand
// l'image suivante s'affiche : au plus N images en attente d'affichage (en file
// GPU ou planifiées sur un vblank futur), sinon on attend le prochain vblank.
void gpu_acquire_wait() {
  static const bool vsync = !getenv("RECOMP_NO_VSYNC_EMU");
  uint64_t t0 = now_us();
  struct Acc {
    uint64_t t0;
    ~Acc() { g_t_acq += now_us() - t0; }
  } acc{t0};
  for (;;) {
    uint64_t wake = 0;
    const bool tr = trace_on();
    uint64_t bloque_ms_x1000 = 0;
    {
      std::unique_lock<std::mutex> lk(g_q_lk);
      const bool plein = !(g_presents < max_in_flight());
      const uint64_t t0 = tr && plein ? now_us() : 0;
      if (tr && plein)
        HLOG("hwait",
             "acquire backpressure enter presents %d max %d qdepth %zu busy %d "
             "tid %llu",
             g_presents, max_in_flight(), g_q.size(), g_busy ? 1 : 0,
             (unsigned long long)trace_tid());
      g_idle_cv.wait(lk, [] { return g_presents < max_in_flight(); });
      if (tr && plein)
        HLOG("hwait", "acquire backpressure exit after %.3f ms tid %llu",
             (now_us() - t0) / 1000.0, (unsigned long long)trace_tid());
      // Horloge virtuelle (oracle) : écran instantané — la contre-pression ne
      // vient plus que du nombre d'images en vol ci-dessus. La voie vblank est
      // court-circuitée : sa cible est ordonnée dans le futur du compteur
      // invité, qui n'avance qu'aux présentations — produites par ce même fil —
      // et l'attente ne finirait jamais (blocage complet, revue agy
      // 2026-12-20).
      if (!vsync || rt_vclock_hz() > 0.0)
        return;
      uint64_t now = rt_cntvct();
      while (!g_disp.empty() && g_disp.front() <= now)
        g_disp.pop_front();
      if ((int)g_disp.size() + g_presents < max_in_flight())
        return;
      wake = g_disp.front();
      bloque_ms_x1000 = wake > now ? (wake - now) * 1000000 / rt_cntfrq() : 0;
    }
    if (tr)
      HLOG("hwait", "acquire vblank enter in %.3f ms disp+presets tid %llu",
           bloque_ms_x1000 / 1000.0, (unsigned long long)trace_tid());
    const uint64_t tv0 = tr ? now_us() : 0;
    wait_until_tick(wake);
    if (tr)
      HLOG("hwait", "acquire vblank exit after %.3f ms tid %llu",
           (now_us() - tv0) / 1000.0, (unsigned long long)trace_tid());
  }
}

} // namespace nvn
} // namespace hos
