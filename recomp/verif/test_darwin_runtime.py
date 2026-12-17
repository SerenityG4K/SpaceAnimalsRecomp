#!/usr/bin/env python3
"""Native ARM64 runtime regression tests for the Darwin port.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_runtime.py
"""
import os
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
RECOMP = os.path.dirname(HERE)
sys.path.insert(0, RECOMP)

from a64.translate import translate  # noqa: E402
import build  # noqa: E402
import plateforme  # noqa: E402

PROBE = r'''
#include "cpu.h"
#include <cstdio>
#include <cstdint>
#include <cstring>
#if defined(__x86_64__) || defined(_M_X64)
#include <xmmintrin.h>
#endif

static uint32_t crc_ref(uint32_t crc, uint64_t data, int bytes, uint32_t poly) {
    for (int i = 0; i < bytes; i++) {
        crc ^= (uint32_t)(uint8_t)(data >> (8 * i));
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (poly & (0u - (crc & 1)));
    }
    return crc;
}

static int check(bool ok, const char* nom) {
    if (!ok) std::fprintf(stderr, "FAIL %s\n", nom);
    return ok ? 0 : 1;
}

static float f32_bits(uint32_t u) { float f; std::memcpy(&f, &u, sizeof f); return f; }
static double f64_bits(uint64_t u) { double d; std::memcpy(&d, &u, sizeof d); return d; }
static uint32_t bits_f32(float f) { uint32_t u; std::memcpy(&u, &f, sizeof u); return u; }
static uint64_t bits_f64(double d) { uint64_t u; std::memcpy(&u, &d, sizeof u); return u; }

static int check32(uint32_t want, uint32_t got, const char* nom) {
    if (want != got) std::fprintf(stderr, "FAIL %s: want 0x%08x got 0x%08x\n", nom, want, got);
    return want == got ? 0 : 1;
}
static int check64(uint64_t want, uint64_t got, const char* nom) {
    if (want != got) std::fprintf(stderr, "FAIL %s: want 0x%llx got 0x%llx\n", nom,
                                  (unsigned long long)want, (unsigned long long)got);
    return want == got ? 0 : 1;
}

// Instantané du registre de contrôle FP hôte (FPCR sur AArch64, MXCSR sur x86) pour
// restauration bit-exacte en fin de sonde.
#if defined(__aarch64__)
static uint64_t ctl_lire() { uint64_t m; __asm__ volatile("mrs %0, fpcr" : "=r"(m)); return m; }
static void ctl_ecrire(uint64_t m) { __asm__ volatile("msr fpcr, %0" :: "r"(m) : "memory"); }
#elif defined(__x86_64__) || defined(_M_X64)
static uint64_t ctl_lire() { return _mm_getcsr(); }
static void ctl_ecrire(uint64_t m) { _mm_setcsr((unsigned)m); }
#else
static uint64_t ctl_lire() { return 0; }
static void ctl_ecrire(uint64_t) {}
#endif

int main() {
    int erreurs = 0;
    CPUState c{};
    const uint64_t host_ctl = ctl_lire();

    // FPCR.RMode: 0 nearest-even, 1 +inf, 2 -inf, 3 zero. nearbyintf observes the host control register.
    volatile float p12 = 1.2f, p18 = 1.8f, p15 = 1.5f, p25 = 2.5f, m12 = -1.2f, m18 = -1.8f;
    rt_set_fpcr(&c, 0u);
    erreurs += check(__builtin_nearbyintf(p15) == 2.0f && __builtin_nearbyintf(p25) == 2.0f, "round-nearest-even");
    rt_set_fpcr(&c, 1u << 22);
    erreurs += check(__builtin_nearbyintf(p12) == 2.0f && __builtin_nearbyintf(m12) == -1.0f, "round-plus-inf");
    rt_set_fpcr(&c, 2u << 22);
    erreurs += check(__builtin_nearbyintf(p18) == 1.0f && __builtin_nearbyintf(m12) == -2.0f, "round-minus-inf");
    rt_set_fpcr(&c, 3u << 22);
    erreurs += check(__builtin_nearbyintf(p18) == 1.0f && __builtin_nearbyintf(m18) == -1.0f, "round-zero");
    rt_set_fpcr(&c, 0u);

    // ---------------------------------------------------------------------------------
    // FZ (FPCR[24]) — flush-to-zero. Comportement architectural vérifié ici : avec FZ=1,
    // un résultat arrondi dans l'intervalle sous-normal est remplacé par un zéro de même
    // signe (sorties), ET les entrées sous-normales sont traitées comme zéro avant
    // l'opération (entrées). Sur x86, rt_set_fpcr traduit FZ vers FTZ+DAZ du MXCSR, qui a
    // exactement ce double effet observable : le test reste valide sur les deux hôtes.
    // Opérandes volatiles : interdit le repli constant à la compilation — l'opération
    // s'exécute dans le matériel avec le registre de contrôle réellement programmé.
    // ---------------------------------------------------------------------------------
    volatile float fx = 1e-20f, fy = 1e-20f, fnx = -1e-20f;   // fx*fy ≈ 1e-40 : sous-normal float
    volatile double dx = 1e-155, dy = 1e-160;                  // dx*dy ≈ 1e-315 : sous-normal double
    volatile float un_f = 1.0f;
    volatile double un_d = 1.0;
    rt_set_fpcr(&c, 0u);
    uint32_t nf32 = bits_f32(fx * fy);
    uint64_t nf64 = bits_f64(dx * dy);
    // Sans FZ : sous-normal non nul (champ d'exposant nul, mantisse non nulle). L'arrondi
    // IEEE est déterministe : sur Apple Silicon, float 0x000116c2, double 0x000000000c1069cd.
    erreurs += check((nf32 & 0x7f800000u) == 0 && (nf32 & 0x007fffffu) != 0, "fz-off-float-subnormal-kept");
    erreurs += check((nf64 & 0x7ff0000000000000ull) == 0 && (nf64 & 0x000fffffffffffffull) != 0,
                     "fz-off-double-subnormal-kept");
    rt_set_fpcr(&c, 1u << 24);
    erreurs += check32(0x00000000u, bits_f32(fx * fy), "fz-on-float-flushes-plus-zero");
    erreurs += check32(0x80000000u, bits_f32(fnx * fy), "fz-on-float-flushes-minus-zero");
    erreurs += check64(0x0000000000000000ull, bits_f64(dx * dy), "fz-on-double-flushes-zero");

    // Entrées sous-normales : multiplication par exactement 1.0 — exacte en IEEE — donc
    // toute perte ne peut venir que du flush matériel de l'entrée avant l'opération.
    volatile uint32_t sub32 = 0x00400000u;               // 2^-127, sous-normal float
    volatile uint64_t sub64 = 0x0008000000000000ull;     // sous-normal double
    rt_set_fpcr(&c, 0u);
    erreurs += check32(0x00400000u, bits_f32(f32_bits(sub32) * un_f), "fz-off-input-subnormal-exact");
    erreurs += check64(0x0008000000000000ull, bits_f64(f64_bits(sub64) * un_d),
                       "fz-off-input-subnormal-exact-double");
    rt_set_fpcr(&c, 1u << 24);
    erreurs += check32(0x00000000u, bits_f32(f32_bits(sub32) * un_f), "fz-on-input-flushes-to-zero");
    erreurs += check64(0x0000000000000000ull, bits_f64(f64_bits(sub64) * un_d),
                       "fz-on-input-flushes-to-zero-double");

#if defined(__aarch64__)
    // ---------------------------------------------------------------------------------
    // DN (FPCR[25]) — NaN par défaut. x86 n'a aucun équivalent : ce pan est propre à
    // l'hôte AArch64. Comportement architectural ARM (FPProcessNaNs) vérifié ici :
    //   DN=0 — la charge utile de l'unique opérande NaN se propage inchangée dans le
    //          résultat ; un sNaN est de plus rendu silencieux (bit de quiet posé), sa
    //          charge étant conservée ;
    //   DN=1 — tout résultat NaN est remplacé par le NaN par défaut positif
    //          (0x7fc00000 en float, 0x7ff8000000000000 en double), charge perdue.
    // L'opération choisie (addition avec un non-NaN volatile) n'a qu'un seul opérande
    // NaN : la sélection de la charge ne dépend donc pas de l'ordre des opérandes.
    // ---------------------------------------------------------------------------------
    volatile uint32_t qnan32 = 0x7fc00001u;              // qNaN float, charge 1
    volatile uint32_t snan32 = 0x7f800001u;              // sNaN float, charge 1
    volatile uint64_t qnan64 = 0x7ff8000000000001ull;    // qNaN double, charge 1
    rt_set_fpcr(&c, 0u);
    erreurs += check32(0x7fc00001u, bits_f32(f32_bits(qnan32) + un_f), "dn-off-qnan-payload-propagates");
    erreurs += check32(0x7fc00001u, bits_f32(f32_bits(snan32) + un_f), "dn-off-snan-quieted-payload-kept");
    erreurs += check64(0x7ff8000000000001ull, bits_f64(f64_bits(qnan64) + un_d),
                       "dn-off-qnan-payload-propagates-double");
    rt_set_fpcr(&c, 1u << 25);
    erreurs += check32(0x7fc00000u, bits_f32(f32_bits(qnan32) + un_f), "dn-on-default-nan-float");
    erreurs += check32(0x7fc00000u, bits_f32(f32_bits(snan32) + un_f), "dn-on-snan-becomes-default-nan");
    erreurs += check64(0x7ff8000000000000ull, bits_f64(f64_bits(qnan64) + un_d), "dn-on-default-nan-double");
#endif

    // Restauration : rt_set_fpcr remet les champs de contrôle (RMode/FZ/DN) à zéro, puis
    // le registre hôte est restauré à son état exact d'entrée — ni les assertions qui
    // suivent ni le reste du processus ne doivent hériter des modes programmés ici.
    rt_set_fpcr(&c, 0u);
    ctl_ecrire(host_ctl);
    erreurs += check(ctl_lire() == host_ctl, "host-control-restored");
    erreurs += check(__builtin_nearbyintf(p15) == 2.0f && __builtin_nearbyintf(p25) == 2.0f,
                     "post-restore-round-nearest-even");
    uint32_t apres = bits_f32(fx * fy);
    erreurs += check((apres & 0x7f800000u) == 0 && (apres & 0x007fffffu) != 0, "post-restore-subnormal-alive");
    return erreurs ? 1 : 0;
}
'''

# Sonde de déchirure du cache d'appels indirects (g_cibles, seqlock). Deux cibles chaudes du jeu
# partagent la même case (cible_case(main+0xbae89d0) == cible_case(GetTlsValue) == 0x2dda) : sur
# ARM64 faiblement ordonné, un lecteur peut voir addr d'une époque et fn d'une autre et rendre la
# mauvaise fonction hôte. Des fils qui appellent chacun leur cible font ping-pong la case ; toute
# réponse croisée est une déchirure. Doit rendre 0 après le correctif de barrières.
SEQLOCK_PROBE = r'''
#include "cpu.h"
#include <atomic>
#include <cstdio>
#include <cstdint>
#include <thread>
#include <vector>

void rt_dispatch_finalize();
extern "C" uint64_t recomp_cible_case(uint64_t addr);

static void fn_a(CPUState*) {}
static void fn_b(CPUState*) {}
static void fn_c(CPUState*) {}

int main() {
    const uint64_t A = 0x710fae89d0ull;  // main+0xbae89d0
    const uint64_t B = 0x714016b730ull;  // sdk!nn::os::GetTlsValue
    // Utilise la vraie fonction de hachage du runtime (pas une copie) : si elle change et que A/B
    // ne collisionnent plus, le test échoue au lieu de devenir silencieusement vert.
    if (recomp_cible_case(A) != recomp_cible_case(B)) { std::fprintf(stderr, "FAIL no collision\n"); return 2; }
    const uint64_t addrs[2] = {A, B};
    const RecompFn fns[2] = {fn_a, fn_b};
    rt_register_functions(addrs, fns, 2);
    rt_dispatch_finalize();

    std::atomic<uint64_t> torn{0};
    const int kIters = 3000000;
    auto worker = [&](uint64_t addr, RecompFn want) {
        uint64_t local = 0;
        for (int i = 0; i < kIters; i++) {
            if (rt_lookup(addr) != want) local++;
        }
        torn.fetch_add(local, std::memory_order_relaxed);
    };
    std::vector<std::thread> ts;
    for (int k = 0; k < 2; k++) { ts.emplace_back(worker, A, fn_a); ts.emplace_back(worker, B, fn_b); }
    for (auto& t : ts) t.join();

    // Couverture de l'invalidation : remplacer A -> fn_c puis finaliser (vide le cache) ; lookup doit voir fn_c.
    const uint64_t a2 = A;
    const RecompFn f2 = fn_c;
    rt_register_functions(&a2, &f2, 1);
    rt_dispatch_finalize();
    const int invalidate_bad = (rt_lookup(A) != fn_c) ? 1 : 0;

    uint64_t n = torn.load();
    std::printf("TORN %llu INVALIDATE %d\n", (unsigned long long)n, invalidate_bad);
    return (n || invalidate_bad) ? 1 : 0;
}
'''

# Sonde de cohérence du seqlock d'horloge g_stall_seq : deux lectures stables de même version doivent
# rendre le même payload (debut, grace, retire). Une lecture déchirée (barrières manquantes sur ARM64)
# rend un payload mixte sous une version pourtant stable. Doit rendre 0 après le correctif.
STALL_PROBE = r'''
#include "cpu.h"
#include <atomic>
#include <cstdio>
#include <cstdint>
#include <thread>
#include <vector>
#include <unistd.h>

void rt_stall_begin();
void rt_stall_end();
extern "C" int recomp_stall_snapshot(uint64_t*, int64_t*, int64_t*, int64_t*);

int main() {
    // Épuise le crédit (5 s) pour que g_stall_retire devienne non nul et varie : une lecture déchirée
    // du tuple (debut, grace, retire) est alors observable, pas seulement debut/grace.
    for (int i = 0; i < 30000; i++) { rt_stall_begin(); usleep(200); rt_stall_end(); }
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> torn{0}, pairs{0};
    std::vector<std::thread> ws;
    for (int k = 0; k < 2; k++) ws.emplace_back([&] {
        while (!stop.load(std::memory_order_relaxed)) { rt_stall_begin(); rt_stall_end(); }
    });
    std::vector<std::thread> rs;
    for (int k = 0; k < 2; k++) rs.emplace_back([&] {
        uint64_t lt = 0, lp = 0;
        for (int i = 0; i < 3000000; i++) {
            uint64_t s1, s2; int64_t d1, g1, r1, d2, g2, r2;
            if (!recomp_stall_snapshot(&s1, &d1, &g1, &r1)) continue;
            if (!recomp_stall_snapshot(&s2, &d2, &g2, &r2)) continue;
            if (s1 == s2) { lp++; if (d1 != d2 || g1 != g2 || r1 != r2) lt++; }
        }
        torn.fetch_add(lt, std::memory_order_relaxed);
        pairs.fetch_add(lp, std::memory_order_relaxed);
    });
    for (auto& t : rs) t.join();
    stop.store(true);
    for (auto& t : ws) t.join();
    uint64_t n = torn.load(), p = pairs.load();
    std::printf("TORN %llu PAIRS %llu\n", (unsigned long long)n, (unsigned long long)p);
    return (n || !p) ? 1 : 0;   // !p : sonde vacue (aucune paire stable observée) = échec
}
'''


@unittest.skipUnless(sys.platform == "darwin", "Darwin-only native runtime")
class DarwinRuntimeTest(unittest.TestCase):
    def test_cfinv_changes_only_carry_and_adc_reads_it(self):
        cxx, _, _ = build.compilateur_genere()
        cfinv = translate(0xD500401F, 0x10000).code
        adc = translate(0x9A1F03E0, 0x10004).code  # ADC X0, XZR, XZR
        probe = f'''
#include "cpu.h"
#include <cstdio>

int main() {{
    for (uint64_t flags = 0; flags < 16; ++flags) {{
        CPUState state{{}};
        CPUState* ctx = &state;
        const uint64_t before = flags << 28;
        rt_set_nzcv(ctx, before);
        {cfinv}
        {adc}
        const uint64_t after = rt_get_nzcv(ctx);
        if (after != (before ^ 0x20000000u) || ctx->x[0] != ((flags & 2) == 0)) {{
            std::fprintf(stderr, "CFINV/ADC with NZCV=%llx: NZCV=%llx X0=%llu\\n",
                         (unsigned long long)before, (unsigned long long)after,
                         (unsigned long long)ctx->x[0]);
            return 1;
        }}
    }}
    return 0;
}}
'''
        with tempfile.TemporaryDirectory() as td:
            exe = os.path.join(td, "cfinv")
            r = subprocess.run([cxx, *build.BASE_FLAGS, *plateforme.cible_darwin(cxx),
                                "-O2", "-x", "c++", "-o", exe, "-"],
                               input=probe, capture_output=True, text=True)
            self.assertEqual(0, r.returncode, r.stderr)
            r = subprocess.run([exe], capture_output=True, text=True)
            self.assertEqual(0, r.returncode, r.stderr)

    def test_fpcr_rounding_and_crc32c(self):
        cxx, nom, propres = build.compilateur_genere()
        self.assertEqual("clang", nom)
        target = plateforme.cible_darwin(cxx)
        common = build.BASE_FLAGS + ["-O2", "-w"] + target
        with tempfile.TemporaryDirectory() as td:
            probe = os.path.join(td, "probe.cpp")
            runtime_o = os.path.join(td, "runtime.o")
            fp_o = os.path.join(td, "fp.o")
            probe_o = os.path.join(td, "probe.o")
            exe = os.path.join(td, "probe")
            with open(probe, "w", encoding="utf-8") as f:
                f.write(PROBE)
            for src, obj in ((os.path.join(build.RUNTIME, "runtime.cpp"), runtime_o),
                             (os.path.join(build.RUNTIME, "fp.cpp"), fp_o),
                             (probe, probe_o)):
                r = subprocess.run([cxx, *common, "-c", src, "-o", obj], capture_output=True, text=True)
                self.assertEqual(0, r.returncode, r.stderr)
            r = subprocess.run([cxx, *target, "-o", exe, runtime_o, fp_o, probe_o], capture_output=True, text=True)
            self.assertEqual(0, r.returncode, r.stderr)
            r = subprocess.run([exe], capture_output=True, text=True)
            self.assertEqual(0, r.returncode, r.stderr)

    def test_crc32c_uses_arm64_crc_instructions_when_available(self):
        cxx, _, _ = build.compilateur_genere()
        with tempfile.TemporaryDirectory() as td:
            obj = os.path.join(td, "runtime.o")
            r = subprocess.run([cxx, *build.BASE_FLAGS, "-O2", "-w", *plateforme.cible_darwin(cxx),
                                "-c", os.path.join(build.RUNTIME, "runtime.cpp"), "-o", obj],
                               capture_output=True, text=True)
            self.assertEqual(0, r.returncode, r.stderr)
            r = subprocess.run(["objdump", "-d", obj], capture_output=True, text=True)
            self.assertEqual(0, r.returncode, r.stderr)
            self.assertIn("crc32cb", r.stdout)

    def test_indirect_call_cache_seqlock_no_torn_read(self):
        # Régression du crash Gate-4 : lecture déchirée du seqlock g_cibles sur ARM64.
        cxx, _, _ = build.compilateur_genere()
        target = plateforme.cible_darwin(cxx)
        common = build.BASE_FLAGS + ["-O2", "-w"] + target
        with tempfile.TemporaryDirectory() as td:
            probe = os.path.join(td, "seqlock.cpp")
            runtime_o = os.path.join(td, "runtime.o")
            fp_o = os.path.join(td, "fp.o")
            probe_o = os.path.join(td, "seqlock.o")
            exe = os.path.join(td, "seqlock")
            with open(probe, "w", encoding="utf-8") as f:
                f.write(SEQLOCK_PROBE)
            for src, obj in ((os.path.join(build.RUNTIME, "runtime.cpp"), runtime_o),
                             (os.path.join(build.RUNTIME, "fp.cpp"), fp_o),
                             (probe, probe_o)):
                r = subprocess.run([cxx, *common, "-c", src, "-o", obj], capture_output=True, text=True)
                self.assertEqual(0, r.returncode, r.stderr)
            r = subprocess.run([cxx, *target, "-o", exe, runtime_o, fp_o, probe_o],
                               capture_output=True, text=True)
            self.assertEqual(0, r.returncode, r.stderr)
            clean = {k: v for k, v in os.environ.items()
                     if k not in ("RECOMP_NO_CALL_CACHE", "RECOMP_NO_CLOCK_PAUSE")}
            r = subprocess.run([exe], capture_output=True, text=True, env=clean)
            self.assertEqual(0, r.returncode, "torn seqlock reads: " + r.stdout + r.stderr)
            self.assertIn("TORN 0 INVALIDATE 0", r.stdout)

    def test_stall_clock_seqlock_consistent(self):
        # Régression du seqlock d'horloge g_stall_seq (mêmes barrières de Boehm que g_cibles).
        cxx, _, _ = build.compilateur_genere()
        target = plateforme.cible_darwin(cxx)
        common = build.BASE_FLAGS + ["-O2", "-w"] + target
        with tempfile.TemporaryDirectory() as td:
            probe = os.path.join(td, "stall.cpp")
            runtime_o = os.path.join(td, "runtime.o")
            fp_o = os.path.join(td, "fp.o")
            probe_o = os.path.join(td, "stall.o")
            exe = os.path.join(td, "stall")
            with open(probe, "w", encoding="utf-8") as f:
                f.write(STALL_PROBE)
            for src, obj in ((os.path.join(build.RUNTIME, "runtime.cpp"), runtime_o),
                             (os.path.join(build.RUNTIME, "fp.cpp"), fp_o),
                             (probe, probe_o)):
                r = subprocess.run([cxx, *common, "-c", src, "-o", obj], capture_output=True, text=True)
                self.assertEqual(0, r.returncode, r.stderr)
            r = subprocess.run([cxx, *target, "-o", exe, runtime_o, fp_o, probe_o],
                               capture_output=True, text=True)
            self.assertEqual(0, r.returncode, r.stderr)
            clean = {k: v for k, v in os.environ.items()
                     if k not in ("RECOMP_NO_CALL_CACHE", "RECOMP_NO_CLOCK_PAUSE")}
            r = subprocess.run([exe], capture_output=True, text=True, env=clean)
            self.assertEqual(0, r.returncode, "torn stall seqlock reads: " + r.stdout + r.stderr)
            self.assertIn("TORN 0", r.stdout)


if __name__ == "__main__":
    unittest.main()
