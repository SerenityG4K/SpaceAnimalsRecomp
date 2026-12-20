// Runtime minimal du code recompilé : dispatch des sauts indirects, services (svc, sysregs),
// erreurs, et — en mode banc (RECOMP_BENCH) — trace et API C pour le banc différentiel Python.
#include "cpu.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>
#if defined(RECOMP_BENCH) && !defined(_WIN32)
#include <signal.h>
#include <setjmp.h>
#include <unistd.h>
#endif
#if defined(__x86_64__) || defined(_M_X64)
#include <xmmintrin.h>
#ifdef __SSE4_2__
#include <nmmintrin.h>   // crc32 (crc32_update)
#endif
#endif
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>   // crc32c matériel AArch64 (crc32_update)
#endif

namespace {

struct Dispatch {
    std::vector<std::pair<uint64_t, RecompFn>> tab;
    bool sorted = true;
};
Dispatch& dispatch() {
    static Dispatch d;
    return d;
}

#ifdef RECOMP_BENCH
// Arrêt contrôlé de l'exécution (le banc récupère le code et le message).
struct RecompStop {
    int code;
    uint64_t pc;
    std::string msg;
};
enum { ST_OK = 0, ST_TRAP = 1, ST_UNIMPL = 2, ST_LIMIT = 3, ST_BADTARGET = 4, ST_BADRET = 5,
       ST_UNDEF = 6, ST_FAULT = 7 };
std::string g_last_error;

#ifndef _WIN32
// ctypes ne convertit les violations d'accès en OSError que par SEH sous Windows. Sous Darwin/Linux,
// un SIGSEGV/SIGBUS dans le code invité tuerait le processus Python : le banc arme donc une reprise
// POSIX limitée à l'appel recompilé, avec pile de signal séparée (la pile hôte peut être valide mais
// le déroutement doit rester indépendant de l'état du code interrompu).
sigjmp_buf g_fault_env;
volatile sig_atomic_t g_fault_armed = 0;
volatile sig_atomic_t g_fault_signo = 0;
volatile uintptr_t g_fault_addr = 0;
alignas(16) unsigned char g_fault_stack[SIGSTKSZ];

void fault_handler(int sig, siginfo_t* info, void*) {
    if (g_fault_armed) {
        g_fault_signo = sig;
        g_fault_addr = (uintptr_t)(info ? info->si_addr : nullptr);
        g_fault_armed = 0;
        siglongjmp(g_fault_env, 1);
    }
    _exit(128 + sig);   // faute hors du banc : conserver un arrêt immédiat, sans récursion
}

bool fault_gate_available() {
    static bool init = false;
    static bool ok = false;
    if (init) return ok;
    init = true;
    stack_t ss{};
    ss.ss_sp = g_fault_stack;
    ss.ss_size = sizeof g_fault_stack;
    if (sigaltstack(&ss, nullptr) != 0) return false;
    struct sigaction sa{};
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = fault_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    ok = sigaction(SIGSEGV, &sa, nullptr) == 0 && sigaction(SIGBUS, &sa, nullptr) == 0;
    return ok;
}
#endif
#endif

}  // namespace

// Crochets de la couche hôte (runtime/os) ; nuls dans le banc et les builds autonomes.
void (*rt_svc_handler)(CPUState* ctx, uint32_t imm, uint64_t pc) = nullptr;
void (*rt_fatal_hook)(const char* msg, uint64_t pc) = nullptr;
void (*rt_call_hook)(CPUState* ctx, uint64_t target) = nullptr;   // traçage des appels indirects

namespace {
[[noreturn]] void fatal(int code, uint64_t pc, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
[[noreturn]] void fatal(int code, uint64_t pc, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
#ifdef RECOMP_BENCH
    throw RecompStop{code, pc, buf};
#else
    (void)code;
    if (rt_fatal_hook) rt_fatal_hook(buf, pc);   // ne revient pas normalement
    fprintf(stderr, "[recomp] fatal: %s\n", buf);
    fflush(stderr);
    abort();
#endif
}
}  // namespace

// Cache des appels indirects (soir du 2026-11-12). Chaque appel indirect du jeu (méthode virtuelle, pointeur de
// fonction, saut de table) cherchait sa cible par dichotomie dans la table de toutes les fonctions (≈ 300 000 entrées,
// 18 comparaisons dispersées en mémoire : ≈ 3,5 % du temps des fils du jeu dans le profil d'une mission). Les cibles
// sont peu nombreuses : un cache à accès direct de 16 384 entrées répond d'abord. Chaque entrée porte un compteur de
// version (pair : stable, impair : en cours d'écriture) ; un lecteur qui voit la version changer ou impaire passe par
// la recherche complète, un écrivain qui ne prend pas l'entrée du premier coup renonce. Vidé à chaque inscription de
// fonction (une fonction native peut remplacer une cible déjà mise en cache). RECOMP_NO_CALL_CACHE=1 : sans cache.
namespace {
struct alignas(128) CibleCache {   // 128 o : granule de cohérence du M2 Pro (évite le faux partage)
    std::atomic<uint64_t> version{0};
    std::atomic<uint64_t> addr{0};
    std::atomic<RecompFn> fn{nullptr};
};
constexpr size_t CIBLES_N = 1 << 14;
CibleCache g_cibles[CIBLES_N];
inline size_t cible_case(uint64_t addr) { return (size_t)((addr >> 2) ^ (addr >> 16)) & (CIBLES_N - 1); }
void cibles_ecrire(CibleCache& c, uint64_t addr, RecompFn fn) {
    uint64_t v = c.version.load(std::memory_order_relaxed);
    if ((v & 1) || !c.version.compare_exchange_strong(v, v + 1,
            std::memory_order_acquire, std::memory_order_relaxed)) return;
    // Barrière release : la version impaire (v+1) doit être visible avant les écritures de payload,
    // sinon un lecteur ARM64 peut voir fn neuf mais version encore paire (lecture déchirée).
    std::atomic_thread_fence(std::memory_order_release);
    c.addr.store(addr, std::memory_order_relaxed);
    c.fn.store(fn, std::memory_order_relaxed);
    c.version.store(v + 2, std::memory_order_release);
}
void cibles_vider() {
    for (CibleCache& c : g_cibles) {
        for (int essai = 0; essai < 1000; essai++) {   // une écriture en cours finit en quelques nanosecondes
            uint64_t v = c.version.load(std::memory_order_relaxed);
            if (!(v & 1) && c.version.compare_exchange_strong(v, v + 1,
                    std::memory_order_acquire, std::memory_order_relaxed)) {
                std::atomic_thread_fence(std::memory_order_release);
                c.addr.store(0, std::memory_order_relaxed);
                c.fn.store(nullptr, std::memory_order_relaxed);
                c.version.store(v + 2, std::memory_order_release);
                break;
            }
        }
    }
}
}  // namespace

void rt_register_functions(const uint64_t* addrs, const RecompFn* fns, size_t n) {
    auto& d = dispatch();
    d.tab.reserve(d.tab.size() + n);
    for (size_t i = 0; i < n; i++) d.tab.emplace_back(addrs[i], fns[i]);
    d.sorted = false;
    cibles_vider();
}

// Tri définitif de la table (à appeler avant de lancer des threads invités). En cas de
// doublon, la dernière inscription l'emporte : les fonctions natives (HLE), inscrites après
// les tables des modules, remplacent le code recompilé.
void rt_dispatch_finalize() {
    auto& d = dispatch();
    std::stable_sort(d.tab.begin(), d.tab.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<std::pair<uint64_t, RecompFn>> out;
    out.reserve(d.tab.size());
    for (size_t i = 0; i < d.tab.size(); i++) {
        if (i + 1 < d.tab.size() && d.tab[i + 1].first == d.tab[i].first) continue;
        out.push_back(d.tab[i]);
    }
    d.tab.swap(out);
    d.sorted = true;
    cibles_vider();
}

const std::vector<std::pair<uint64_t, RecompFn>>& rt_dispatch_table() { return dispatch().tab; }
RECOMP_EXPORT uint64_t recomp_cible_case(uint64_t addr) { return cible_case(addr); }

RecompFn rt_lookup(uint64_t addr) {
    static const bool sans_cache = [] { const char* e = getenv("RECOMP_NO_CALL_CACHE"); return e && *e && !(e[0] == '0' && e[1] == '\0'); }();
    CibleCache& c = g_cibles[cible_case(addr)];
    if (!sans_cache) {
        const uint64_t v1 = c.version.load(std::memory_order_acquire);
        if (!(v1 & 1)) {
            const uint64_t a = c.addr.load(std::memory_order_relaxed);
            const RecompFn f = c.fn.load(std::memory_order_relaxed);
            if (a == addr && f) {
                // Barrière acquire : les lectures de payload doivent précéder la relecture de version.
                // Sans elle, sur ARM64 faiblement ordonné, addr/fn peuvent glisser après le contrôle et
                // rendre addr d'une époque + fn d'une autre (la mauvaise fonction hôte = crash Gate-4).
                std::atomic_thread_fence(std::memory_order_acquire);
                if (c.version.load(std::memory_order_relaxed) == v1) return f;
            }
        }
    }
    auto& d = dispatch();
    if (!d.sorted) {
        std::sort(d.tab.begin(), d.tab.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        d.sorted = true;
    }
    auto it = std::lower_bound(d.tab.begin(), d.tab.end(), addr,
                               [](const auto& e, uint64_t a) { return e.first < a; });
    if (it != d.tab.end() && it->first == addr) {
        if (!sans_cache) cibles_ecrire(c, addr, it->second);
        return it->second;
    }
    return nullptr;
}

void rt_call(CPUState* ctx, uint64_t target) {
#ifndef RECOMP_BENCH
    if (rt_call_hook) rt_call_hook(ctx, target);
#endif
    RecompFn fn = rt_lookup(target);
    if (!fn) fatal(4, target, "appel indirect vers 0x%llx inconnu (lr=0x%llx)",
                   (unsigned long long)target, (unsigned long long)ctx->x[30]);
    fn(ctx);
}

void rt_tailcall(CPUState* ctx, uint64_t target) {
#ifndef RECOMP_BENCH
    if (rt_call_hook) rt_call_hook(ctx, target);
#endif
    RecompFn fn = rt_lookup(target);
    if (!fn) fatal(4, target, "saut indirect vers 0x%llx inconnu (lr=0x%llx)",
                   (unsigned long long)target, (unsigned long long)ctx->x[30]);
#if defined(__clang__)
    // runtime compilé par clang (Linux) : le code généré, compilé par clang lui aussi, passe par rt_tailjump
    // (clang_compat.h) et n'appelle jamais rt_tailcall ; clang refuse l'appel terminal garanti de signature différente
    return fn(ctx);
#else
    MUSTTAIL return fn(ctx);
#endif
}

// Saut indirect du code généré compilé par clang (clang_compat.h) : la cible est dans ctx->pad. Même corps que
// rt_tailcall (clang refuse un appel terminal garanti vers une fonction de signature différente).
void rt_tailjump(CPUState* ctx) {
    const uint64_t target = ctx->pad;
#ifndef RECOMP_BENCH
    if (rt_call_hook) rt_call_hook(ctx, target);
#endif
    RecompFn fn = rt_lookup(target);
    if (!fn) fatal(4, target, "saut indirect vers 0x%llx inconnu (lr=0x%llx)",
                   (unsigned long long)target, (unsigned long long)ctx->x[30]);
    MUSTTAIL return fn(ctx);
}

void rt_svc(CPUState* ctx, uint32_t imm, uint64_t pc) {
#ifdef RECOMP_BENCH
    (void)imm;
    (void)pc;
    ctx->x[0] = 0;  // comportement figé identique au hook Unicorn du banc
    ctx->x[1] = 0;
#else
    if (rt_svc_handler) return rt_svc_handler(ctx, imm, pc);
    fatal(1, pc, "unsupported svc 0x%x (pc=0x%llx)", imm, (unsigned long long)pc);
#endif
}

void rt_trap(CPUState* ctx, uint64_t pc, uint32_t word) {
    (void)ctx;
    fatal(1, pc, "trap (brk/udf) 0x%08x at 0x%llx", word, (unsigned long long)pc);
}

void rt_undefined(CPUState* ctx, uint64_t pc, uint32_t word) {
    (void)ctx;
    fatal(6, pc, "unallocated instruction 0x%08x at 0x%llx", word, (unsigned long long)pc);
}

void rt_unimpl(CPUState* ctx, uint64_t pc, uint32_t word) {
    (void)ctx;
    fatal(2, pc, "unimplemented instruction 0x%08x at 0x%llx", word, (unsigned long long)pc);
}

uint64_t rt_mrs(CPUState* ctx, uint32_t enc, uint64_t pc) {
    (void)ctx;
    switch (enc) {   // (op0<<14)|(op1<<11)|(CRn<<7)|(CRm<<3)|op2
    case 0xD801: return 0x8444C004;   // CTR_EL0 : lignes I/D de 64 octets (valeur Cortex-A7x)
    }
    fatal(2, pc, "unsupported mrs system register 0x%x at 0x%llx", enc, (unsigned long long)pc);
}

void rt_msr(CPUState* ctx, uint32_t enc, uint64_t val, uint64_t pc) {
    (void)ctx;
    (void)val;
    fatal(2, pc, "unsupported msr system register 0x%x at 0x%llx", enc, (unsigned long long)pc);
}

void rt_set_fpcr(CPUState* ctx, uint32_t v) {
    ctx->fpcr = v;
#if defined(__x86_64__) || defined(_M_X64)
    // RMode (FPCR[23:22]) → MXCSR.RC ; FZ (FPCR[24]) → FTZ + DAZ
    static const unsigned rc[4] = {0u << 13, 2u << 13, 1u << 13, 3u << 13};
    unsigned m = _mm_getcsr() & ~((3u << 13) | (1u << 15) | (1u << 6));
    m |= rc[(v >> 22) & 3];
    if (v & (1u << 24)) m |= (1u << 15) | (1u << 6);
    _mm_setcsr(m);
#elif defined(__aarch64__)
    // Invité et hôte sont AArch64 : recopier les bits de contrôle sans passer par une traduction x86. Les bits 0-21
    // (exceptions, compteurs, champs obsolètes) restent à l'état du fil hôte ; AHP (26) n'est pas recopié, comme simd.h.
    constexpr uint64_t controles = (3ull << 22) | (1ull << 24) | (1ull << 25);   // RMode, FZ, DN
    uint64_t m;
    __asm__ volatile("mrs %0, fpcr" : "=r"(m));
    m = (m & ~controles) | ((uint64_t)v & controles);
    __asm__ volatile("msr fpcr, %0" :: "r"(m) : "memory");
#endif
}

// Compteur système de la Switch 2 : 31,25 MHz (19,2 MHz sur la Switch 1). Le SDK convertit les ticks en
// temps avec 31,25 MHz : avec un compteur à 19,2 MHz, le jeu ne voyait passer que 61 % du temps réel
// (cinématique d'ouverture 1,63 fois plus lente que dans Lichii, qui annonce « Guest counter frequency:
// 31250000 Hz »). RECOMP_CNTFRQ=f force une autre fréquence (diagnostic : 19200000 = ancien comportement).
static uint64_t cntfrq_init() {
    const char* e = getenv("RECOMP_CNTFRQ");
    const unsigned long long f = e ? strtoull(e, nullptr, 10) : 0;
    return f >= 1000000 && f <= 1000000000 ? (uint64_t)f : 31250000ull;
}
uint64_t rt_cntfrq() {
    static const uint64_t f = cntfrq_init();
    return f;
}

// Pause du compteur pendant un long blocage du côté hôte. Le moteur du jeu a un chien de garde (vwatchdog.c) : si sa
// simulation ne donne plus signe de vie pendant environ 74 s d'après ce compteur, il arrête le jeu (« System vgame_sim
// appears dead: last reported in 74282 ms ago », puis Abort ; issue n° 13 : RX 6800 XT, les shaders préparés au
// démarrage par le pilote AMD ont pris plus longtemps que ce délai, écran noir puis arrêt). Sur la console, rien ne
// bloque aussi longtemps. Entre rt_stall_begin et rt_stall_end (création de pipelines par le pilote, vk_render.cpp),
// le compteur avance normalement tant qu'il reste du crédit (STALL_GRACE, 5 s : une saccade ordinaire ne change donc
// rien), puis s'arrête ; à la fin du blocage il reprend d'où il s'était arrêté.
// Le crédit est CUMULÉ depuis le 2026-11-14 (issue n° 26 : RX 580, pilote sans bibliothèques de pipelines). Jusque-là
// chaque blocage avait ses 5 s : des dizaines de pipelines compilés en entier au premier dessin, 1 à 4 s chacun, au
// lancement de la cinématique de fin de Corneria, ne mettaient jamais le compteur en pause, et le chien de garde
// arrêtait le jeu (« last reported in 71899 ms ago »). Maintenant un blocage consomme le crédit, qui se recharge
// d'1 s par STALL_RECHARGE s passées hors blocage (5 s par minute) : pour le jeu, les blocages durent 5 s au plus par
// minute, quel que soit leur nombre.
// Lecture sans verrou (compteur de séquence) : rt_cntvct est appelé très souvent.
// RECOMP_NO_CLOCK_PAUSE=1 : pas de pause (pour reproduire l'arrêt par le chien de garde).
// RECOMP_STALL_PER_CALL=1 : ancien calcul, 5 s de grâce par blocage (pour reproduire l'arrêt de l'issue n° 26).
namespace {
constexpr int64_t STALL_GRACE = 5000000000ll;
constexpr int64_t STALL_RECHARGE = 12;    // 1 ns de crédit rendue par 12 ns hors blocage
std::mutex g_stall_mx;
int g_stall_niveau = 0;
std::atomic<uint64_t> g_stall_seq{0};
std::atomic<int64_t> g_stall_debut{0};    // ns du début du blocage en cours ; 0 : aucun
std::atomic<int64_t> g_stall_grace{STALL_GRACE};   // crédit du blocage en cours (lu par rt_cntvct)
std::atomic<int64_t> g_stall_retire{0};   // ns retirées au compteur par les blocages finis
int64_t g_stall_credit = STALL_GRACE;     // crédit restant (sous g_stall_mx)
int64_t g_stall_fin = 0;                  // fin du dernier blocage, pour la recharge (sous g_stall_mx)
int64_t host_ns() {
    using namespace std::chrono;
    static const auto t0 = steady_clock::now();
    return duration_cast<nanoseconds>(steady_clock::now() - t0).count();
}
bool stall_actif() {
    static const bool non = getenv("RECOMP_NO_CLOCK_PAUSE") != nullptr;
    return !non;
}
bool stall_par_appel() {
    static const bool oui = getenv("RECOMP_STALL_PER_CALL") != nullptr;
    return oui;
}
}  // namespace
void rt_stall_begin() {
    if (!stall_actif()) return;
    std::lock_guard<std::mutex> lk(g_stall_mx);
    if (g_stall_niveau++) return;
    const int64_t t = std::max<int64_t>(1, host_ns());
    if (stall_par_appel()) g_stall_credit = STALL_GRACE;
    else g_stall_credit = std::min<int64_t>(STALL_GRACE, g_stall_credit + (t - g_stall_fin) / STALL_RECHARGE);
    // Seqlock de Boehm (comme g_cibles) : version impaire visible avant le payload (barrière release),
    // sinon un lecteur ARM64 peut assembler un tuple (debut, grace, retire) déchiré.
    g_stall_seq.fetch_add(1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    g_stall_debut.store(t, std::memory_order_relaxed);
    g_stall_grace.store(g_stall_credit, std::memory_order_relaxed);
    g_stall_seq.fetch_add(1, std::memory_order_release);
}
void rt_stall_end() {
    if (!stall_actif()) return;
    std::lock_guard<std::mutex> lk(g_stall_mx);
    if (--g_stall_niveau) return;
    const int64_t t = host_ns();
    const int64_t duree = t - g_stall_debut.load(std::memory_order_relaxed);
    const int64_t visible = std::min(duree, g_stall_credit);   // ce que le jeu a vu passer
    g_stall_seq.fetch_add(1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    if (duree > visible) g_stall_retire.fetch_add(duree - visible, std::memory_order_relaxed);
    g_stall_debut.store(0, std::memory_order_relaxed);
    g_stall_seq.fetch_add(1, std::memory_order_release);
    g_stall_credit -= visible;
    g_stall_fin = t;
}
// ms de blocage cachées au jeu depuis le démarrage (journal du rendu)
uint64_t rt_stall_cache_ms() { return (uint64_t)(g_stall_retire.load(std::memory_order_relaxed) / 1000000); }
// Lecture unique du seqlock d'horloge (motif de Boehm partagé par rt_cntvct et la sonde de test, pour
// qu'une modification future du motif soit couverte par le test). Vrai si version paire et stable.
static bool stall_try_read(uint64_t* seq, int64_t* d, int64_t* g, int64_t* r) {
    const uint64_t c = g_stall_seq.load(std::memory_order_acquire);
    *d = g_stall_debut.load(std::memory_order_relaxed);
    *g = g_stall_grace.load(std::memory_order_relaxed);
    *r = g_stall_retire.load(std::memory_order_relaxed);
    // Barrière acquire : les lectures de payload doivent précéder la relecture de version (ARM64).
    std::atomic_thread_fence(std::memory_order_acquire);
    const uint64_t c2 = g_stall_seq.load(std::memory_order_relaxed);
    *seq = c;
    return c2 == c && !(c & 1);
}

// RECOMP_VIRTUAL_CLOCK_HZ=hz (oracle inter-vitesses — JAMAIS en jeu) : rt_cntvct cesse de lire
// l'horloge hôte et devient une fonction du nombre d'images présentées — base = images × (cntfrq/hz),
// plus un micro-pas monotone par lecture borné au budget de l'image. Le script du didacticiel, rythmé
// par ce compteur, se résout alors aux mêmes numéros d'image quelle que soit la vitesse d'exécution,
// SANS endormir le fil du jeu : le rendu garde son pipelinage asynchrone (3 images en vol),
// contrairement à RECOMP_FRAME_CAP_HZ qui dépipelinait tout en laissant fuiter la gigue de réancrage
// (revue agy 2026-12-20). Sous horloge virtuelle, l'écran virtuel devient instantané — pas de vblank
// à attendre : la présentation affiche aussitôt et la contre-pression ne vient plus que du nombre
// d'images en vol (nvn_gpu.cpp) — sinon les cibles de vblank, ordonnées dans le futur du compteur,
// ne seraient jamais atteintes puisque le temps n'avance qu'aux présentations (blocage complet).
// Les deux variables sont exclusives : la grille de la cap lirait une horloge qui n'avance plus
// en dormant ; quand l'horloge virtuelle est engagée, la cap est ignorée (hle_gfx.cpp).
namespace {
double vc_hz_init() {
    const char* e = getenv("RECOMP_VIRTUAL_CLOCK_HZ");
    if (!e || !*e) return 0.0;
    char* fin = nullptr;
    const double x = strtod(e, &fin);
    if (fin == e || *fin || !std::isfinite(x) || x <= 0.0 || x > 1000.0) {
        fprintf(stderr, "[recomp] RECOMP_VIRTUAL_CLOCK_HZ=%s ignored: use a finite positive rate in Hz (<= 1000)\n", e);
        return 0.0;
    }
    if (getenv("RECOMP_FRAME_CAP_HZ"))
        fprintf(stderr, "[recomp] WARNING: RECOMP_FRAME_CAP_HZ ignored — the virtual clock supersedes it "
                        "(the cap grid would read a clock that no longer advances by sleeping)\n");
    fprintf(stderr, "[recomp] virtual clock engaged: rt_cntvct advances one %.4g ms budget per presented frame\n", 1e3 / x);
    return x;
}
std::atomic<uint64_t> g_vc_frames{0};        // présentations passées (frontière dans nvnQueuePresentTexture)
std::atomic<uint64_t> g_vc_reads{0};         // lectures totales (micro-pas intra-image)
std::atomic<uint64_t> g_vc_epoch_reads{0};   // valeur de g_vc_reads à la dernière frontière
std::atomic<uint64_t> g_vc_highwater{0};     // plus grande valeur rendue — la lecture ne recule jamais
}  // namespace

// Non déclarées dans cpu.h (son empreinte recompile tout le jeu — même motif que rt_stall_begin) ;
// les consommateurs (hle_gfx.cpp, nvn_gpu.cpp) les déclarent localement.
double rt_vclock_hz() {
    static const double hz = vc_hz_init();
    return hz;
}

// Frontière d'image de l'horloge virtuelle — appelée au sein de nvnQueuePresentTexture, la frontière
// que le jeu observe réellement (le retour de la présentation, pas l'affichage à l'écran).
void rt_vclock_frame_boundary() {
    if (rt_vclock_hz() <= 0.0) return;
    g_vc_epoch_reads.store(g_vc_reads.load(std::memory_order_relaxed), std::memory_order_relaxed);
    g_vc_frames.fetch_add(1, std::memory_order_relaxed);
}

// Lecture brute du compteur d'images de l'horloge virtuelle — SANS consommer de micro-pas
// (contrairement à rt_cntvct, qui fait avancer g_vc_reads à chaque appel). Destinée aux boucles
// d'attente de l'oracle hors fil du jeu (disque virtuel de svc_fs.cpp) qui scrutent l'avancement
// des images à haute fréquence : passer par rt_cntvct y épuiserait le budget de micro-pas de
// l'image en cours et risquerait l'échappatoire anti-blocage (fuite de temps virtuel). 0 quand
// l'horloge virtuelle n'est pas engagée (g_vc_frames ne bouge alors jamais).
uint64_t rt_vclock_frames() {
    return g_vc_frames.load(std::memory_order_relaxed);
}

// Fil de présentation de l'horloge virtuelle — enregistré à chaque présentation (hle_gfx.cpp)
// pour que le disque virtuel (svc_fs.cpp) puisse reconnaître le fil qui produit les images :
// s'il lisait en attendant une échéance d'image, il s'attendrait lui-même (blocage jusqu'à
// l'échappatoire). Ses lectures — synchrones par construction — sautent donc l'attente, comme
// celles d'avant la première présentation.
std::atomic<uint64_t> g_vclock_present_tid{0};
void rt_vclock_note_present_thread(uint64_t tid) { g_vclock_present_tid.store(tid, std::memory_order_relaxed); }
uint64_t rt_vclock_present_tid() { return g_vclock_present_tid.load(std::memory_order_relaxed); }

static uint64_t rt_vclock_cntvct() {
    const double budget = (double)rt_cntfrq() / rt_vclock_hz();   // ticks du compteur invité par image
    const uint64_t fr = g_vc_frames.load(std::memory_order_relaxed);
    const uint64_t rd = g_vc_reads.fetch_add(1, std::memory_order_relaxed);
    const uint64_t ep = g_vc_epoch_reads.load(std::memory_order_relaxed);
    // Micro-pas monotone borné : les boucles d'attente du jeu qui scrutent le compteur progressent
    // d'un tick par lecture sans croiser le budget de l'image — la progression réelle reste portée
    // par les frontières de présentation. Échappatoire anti-blocage : une boucle qui attendrait plus
    // de quatre budgets dans une même image ne finirait jamais (la frontière ne tombe que sur la
    // présentation, produite par ce même fil) — au-delà de quatre budgets de lectures, le micro-pas
    // n'est plus borné. Cas dégénéré seulement : sans boucle de ce genre, jamais atteint.
    uint64_t sub = rd - ep;   // course frontière/lecture : le repli borne haut, sans conséquence pour un harnais
    const uint64_t cap = budget > 1.0 ? (uint64_t)budget - 1 : 0;
    // RECOMP_VCLOCK_PURE=1 (oracle de déterminisme) : pas de micro-pas — le compteur devient une
    // fonction PURE du numéro d'image, identique pour tous les fils et toutes les lectures d'une
    // même image. Le micro-pas partagé rendait chaque lecture dépendante du nombre de lectures
    // intercalées par les autres fils dans la même image — l'ordonnancement hôte fuyait dans
    // toutes les mesures de temps du jeu (divergence jumelle prouvée le 2026-12-20 : segments
    // sans aucune entrée divergeant à mean|d| 8-25). Seule l'échappatoire anti-blocage survit :
    // une boucle du fil de présentation qui attendrait l'avancement du compteur à l'intérieur
    // d'une même image ne finirait jamais (la frontière n'existe que par sa propre présentation).
    static const bool pure = getenv("RECOMP_VCLOCK_PURE") != nullptr;
    if (pure) {
        if (sub <= 4 * cap + 4) {
            sub = 0;
        } else {
            // échappatoire en mode pur : le micro-pas part alors — et le point-haut gonflé contamine
            // les images suivantes. Ne devrait jamais arriver hors boucle dégénérée : compter pour
            // que la preuve jumelle sache si la contamination était possible.
            static std::atomic<uint64_t> evasions{0};
            const uint64_t n = evasions.fetch_add(1, std::memory_order_relaxed);
            if (n < 20) fprintf(stderr, "[recomp] VCLOCK_PURE escape hatch fired (frame %llu, n %llu)\n",
                                (unsigned long long)fr, (unsigned long long)n);
        }
    } else if (sub > cap && sub <= 4 * cap + 4) sub = cap;
    uint64_t t = (uint64_t)((double)fr * budget) + sub;
    // Monotonie : même si l'échappatoire a gonflé le micro-pas au-delà de la base des images
    // suivantes, la valeur rendue ne recule jamais (les mesures de durée du jeu restent positives).
    uint64_t hw = g_vc_highwater.load(std::memory_order_relaxed);
    while (hw < t && !g_vc_highwater.compare_exchange_weak(hw, t, std::memory_order_relaxed, std::memory_order_relaxed)) {}
    return hw < t ? t : hw;
}

uint64_t rt_cntvct() {
#ifdef RECOMP_BENCH
    return 0x123456789ull;
#else
    if (rt_vclock_hz() > 0.0) return rt_vclock_cntvct();
    uint64_t seq; int64_t debut, grace, retire;
    while (!stall_try_read(&seq, &debut, &grace, &retire)) {}
    int64_t ns = host_ns();
    if (debut && ns > debut + grace) ns = debut + grace;   // blocage en cours, crédit épuisé : compteur arrêté
    ns -= retire;
    return (uint64_t)((unsigned __int128)ns * rt_cntfrq() / 1000000000ull);
#endif
}

// Sonde de test : une lecture du seqlock d'horloge (même motif que rt_cntvct). Rend 1 si la version
// est paire et stable ; le payload n'est alors garanti cohérent qu'avec les barrières de Boehm.
RECOMP_EXPORT int recomp_stall_snapshot(uint64_t* seq, int64_t* d, int64_t* g, int64_t* r) {
    return stall_try_read(seq, d, g, r) ? 1 : 0;
}

// CRC32 / CRC32C d'AArch64 (polynôme réfléchi, sans inversion avant ni après). Le profil d'une cinématique
// chargée (2026-11-17) y mettait ≈ 4,6 % du temps des threads de travail du jeu avec le calcul bit à bit
// (64 tours pour 8 octets). CRC32C : instruction crc32 de SSE4.2 (même définition que celle d'AArch64 ; déjà
// permise par -march=x86-64-v3). CRC32 : tables « slicing-by-8 » calculées à la compilation, en C pur.
// Résultat identique au bit près à l'ancien calcul (vérifié sur des millions de valeurs, chaque taille).
namespace {
struct CrcTables {
    uint32_t t[8][256];
};
constexpr CrcTables crc_tables(uint32_t poly) {
    CrcTables r{};
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (poly & (0u - (c & 1)));
        r.t[0][i] = c;
    }
    for (int s = 1; s < 8; s++)
        for (uint32_t i = 0; i < 256; i++) r.t[s][i] = (r.t[s - 1][i] >> 8) ^ r.t[0][r.t[s - 1][i] & 0xff];
    return r;
}
constexpr CrcTables kCrc32 = crc_tables(0xEDB88320u);
#if !defined(__SSE4_2__) && !(defined(__aarch64__) && defined(__ARM_FEATURE_CRC32))
constexpr CrcTables kCrc32c = crc_tables(0x82F63B78u);
#endif

inline uint32_t crc_tab(const CrcTables& T, uint32_t crc, uint64_t data, int bytes) {
    if (bytes == 8) {
        const uint32_t lo = crc ^ (uint32_t)data, hi = (uint32_t)(data >> 32);
        return T.t[7][lo & 0xff] ^ T.t[6][(lo >> 8) & 0xff] ^ T.t[5][(lo >> 16) & 0xff] ^ T.t[4][lo >> 24] ^
               T.t[3][hi & 0xff] ^ T.t[2][(hi >> 8) & 0xff] ^ T.t[1][(hi >> 16) & 0xff] ^ T.t[0][hi >> 24];
    }
    if (bytes == 4) {
        const uint32_t v = crc ^ (uint32_t)data;
        return T.t[3][v & 0xff] ^ T.t[2][(v >> 8) & 0xff] ^ T.t[1][(v >> 16) & 0xff] ^ T.t[0][v >> 24];
    }
    for (int i = 0; i < bytes; i++) crc = T.t[0][(crc ^ (uint8_t)(data >> (8 * i))) & 0xff] ^ (crc >> 8);
    return crc;
}
}  // namespace

uint32_t crc32_update(uint32_t crc, uint64_t data, int bytes, bool castagnoli) {
    if (!castagnoli) return crc_tab(kCrc32, crc, data, bytes);
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
    switch (bytes) {
    case 1: return __crc32cb(crc, (uint8_t)data);
    case 2: return __crc32ch(crc, (uint16_t)data);
    case 4: return __crc32cw(crc, (uint32_t)data);
    case 8: return __crc32cd(crc, data);
    default:
        for (int i = 0; i < bytes; i++) crc = __crc32cb(crc, (uint8_t)(data >> (8 * i)));
        return crc;
    }
#elif defined(__SSE4_2__)
    switch (bytes) {
    case 1: return _mm_crc32_u8(crc, (uint8_t)data);
    case 2: return _mm_crc32_u16(crc, (uint16_t)data);
    case 4: return _mm_crc32_u32(crc, (uint32_t)data);
    case 8: return (uint32_t)_mm_crc32_u64(crc, data);
    default:
        for (int i = 0; i < bytes; i++) crc = _mm_crc32_u8(crc, (uint8_t)(data >> (8 * i)));
        return crc;
    }
#else
    return crc_tab(kCrc32c, crc, data, bytes);
#endif
}

// ------------------------------------------------------------------------------------------
// Banc de validation : trace, pile d'ombre, API C exportée
// ------------------------------------------------------------------------------------------
#ifdef RECOMP_BENCH
namespace {
struct TraceEntry {
    uint64_t pc;
    uint64_t x[31];
    uint64_t sp;
    uint32_t nzcv;
    uint32_t pad;
    V128 v[32];
};
static_assert(sizeof(TraceEntry) == 784, "TraceEntry");
struct WriteEntry {
    uint64_t step;
    uint64_t addr;
    uint32_t size;
    uint32_t pad;
    uint8_t data[64];
};
std::vector<TraceEntry> g_trace;
std::vector<WriteEntry> g_writes;
uint64_t g_steps = 0, g_max_steps = 1000000;
bool g_trace_on = false, g_trace_v = true;
std::vector<uint64_t> g_shadow;

void stub_return_zero(CPUState* ctx) {
    ctx->x[0] = 0;
#ifdef RECOMP_CHECK_RET
    rt_check_ret(ctx, ctx->x[30], 0);
#endif
}
}  // namespace

#ifdef RECOMP_TRACE
void rt_trace(CPUState* ctx, uint64_t pc) {
    ctx->pc = pc;
    if (++g_steps > g_max_steps) fatal(3, pc, "step limit reached at 0x%llx", (unsigned long long)pc);
    if (!g_trace_on) return;
    g_trace.emplace_back();
    TraceEntry& e = g_trace.back();
    e.pc = pc;
    memcpy(e.x, ctx->x, sizeof e.x);
    e.sp = ctx->sp;
    e.nzcv = (uint32_t)rt_get_nzcv(ctx);
    e.pad = 0;
    if (g_trace_v) memcpy(e.v, ctx->v, sizeof e.v);
    else memset(e.v, 0, sizeof e.v);
}

void rt_trace_write(uint64_t addr, const void* data, uint32_t size) {
    if (!g_trace_on) return;
    const uint8_t* p = (const uint8_t*)data;
    while (size) {
        uint32_t n = size > 64 ? 64 : size;
        WriteEntry w{};
        w.step = g_steps ? g_steps - 1 : 0;
        w.addr = addr;
        w.size = n;
        memcpy(w.data, p, n);
        g_writes.push_back(w);
        addr += n; p += n; size -= n;
    }
}
#endif

#ifdef RECOMP_CHECK_RET
void rt_push_ret(uint64_t ret) { g_shadow.push_back(ret); }
void rt_check_ret(CPUState* ctx, uint64_t target, uint64_t pc) {
    (void)ctx;
    if (g_shadow.empty()) fatal(5, pc, "ret without call at 0x%llx", (unsigned long long)pc);
    uint64_t expect = g_shadow.back();
    g_shadow.pop_back();
    if (expect != target)
        fatal(5, pc, "ret vers 0x%llx au lieu de 0x%llx (pc=0x%llx)", (unsigned long long)target,
              (unsigned long long)expect, (unsigned long long)pc);
}
#endif

RECOMP_EXPORT int recomp_state_size() { return (int)sizeof(CPUState); }
RECOMP_EXPORT int recomp_trace_entry_size() { return (int)sizeof(TraceEntry); }
RECOMP_EXPORT int recomp_write_entry_size() { return (int)sizeof(WriteEntry); }

RECOMP_EXPORT void recomp_trace_config(int on, int with_v, uint64_t max_steps) {
    g_trace_on = on != 0;
    g_trace_v = with_v != 0;
    g_max_steps = max_steps;
}
RECOMP_EXPORT uint64_t recomp_trace_count() { return g_trace.size(); }
RECOMP_EXPORT const void* recomp_trace_data() { return g_trace.data(); }
RECOMP_EXPORT uint64_t recomp_writes_count() { return g_writes.size(); }
RECOMP_EXPORT const void* recomp_writes_data() { return g_writes.data(); }
RECOMP_EXPORT uint64_t recomp_steps() { return g_steps; }
RECOMP_EXPORT const char* recomp_last_error() { return g_last_error.c_str(); }
RECOMP_EXPORT int recomp_has_function(uint64_t addr) { return rt_lookup(addr) != nullptr; }
RECOMP_EXPORT uint64_t recomp_function_count() { return dispatch().tab.size(); }

RECOMP_EXPORT void recomp_register_stub(uint64_t addr) {
    static RecompFn f = stub_return_zero;
    rt_register_functions(&addr, &f, 1);
}

RECOMP_EXPORT int recomp_call(CPUState* ctx, uint64_t addr) {
    g_trace.clear();
    g_writes.clear();
    g_shadow.clear();
    g_steps = 0;
    g_last_error.clear();
    RecompFn fn = rt_lookup(addr);
    if (!fn) {
        g_last_error = "fonction inconnue";
        return ST_BADTARGET;
    }
#ifdef RECOMP_CHECK_RET
    g_shadow.push_back(ctx->x[30]);
#endif
#ifndef _WIN32
    if (!fault_gate_available()) {
        g_last_error = "porte de faute POSIX indisponible";
        return ST_FAULT;
    }
    g_fault_signo = 0;
    g_fault_addr = 0;
    g_fault_armed = 1;
    if (sigsetjmp(g_fault_env, 1) != 0) {
        char buf[160];
        snprintf(buf, sizeof buf, "fault signal %d at 0x%llx", (int)g_fault_signo,
                 (unsigned long long)g_fault_addr);
        g_last_error = buf;
        return ST_FAULT;
    }
#endif
    int result = ST_OK;
    try {
        fn(ctx);
    } catch (const RecompStop& s) {
        g_last_error = s.msg;
        ctx->pc = s.pc;
        result = s.code;
    }
#ifndef _WIN32
    g_fault_armed = 0;
#endif
    return result;
}
#endif  // RECOMP_BENCH
