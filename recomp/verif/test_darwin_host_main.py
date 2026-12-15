#!/usr/bin/env python3
"""Darwin host_main guest-memory regression tests.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_host_main.py
"""
import os
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
RECOMP = os.path.dirname(HERE)
sys.path.insert(0, RECOMP)

import build  # noqa: E402
import plateforme  # noqa: E402

HOST_MAIN = os.path.join(build.RUNTIME, "os", "host_main.cpp")
RTLD_NEEDLE = 'if (uint64_t p = find_export("_ZN2nn2ro6detail36g_pLookupGlobalManualFunctionPointerE"))'


def production_host_main():
    with open(HOST_MAIN, encoding="utf-8") as f:
        return f.read()


def extract_rtld_block(source):
    """Extract the exact rtld-slot block from host_main.cpp by brace matching.

    The block is one straight-line guest-memory write embedded in host main's boot sequence.
    Compiling the extracted production block lets the probe exercise that write without booting
    the game or weakening the assertion to a source-text grep.
    """
    start = source.index(RTLD_NEEDLE)
    brace = source.index("{", start)
    depth = 0
    for pos in range(brace, len(source)):
        if source[pos] == "{":
            depth += 1
        elif source[pos] == "}":
            depth -= 1
            if depth == 0:
                return source[start:pos + 1]
    raise AssertionError("unterminated rtld block in host_main.cpp")


def make_probe_source():
    host = production_host_main()
    # Aucune retouche du texte de production : la sonde compile host_main.cpp tel quel.
    rtld_block = extract_rtld_block(host)
    return r'''
#include <string>
#include <atomic>
#include <cstdio>
#include <pthread.h>
#include <sys/mman.h>
#include "hos.h"

namespace hos {
static CPUState* probe_ctx = nullptr;
static uint64_t probe_guard = 0;
static uint64_t probe_rtld_slot = 0;
CPUState* current_ctx() { return probe_ctx; }
std::string symbolize(uint64_t) { return "probe"; }
uint64_t find_export(const std::string& name) {
    if (name == "__stack_chk_guard") return probe_guard;
    if (name == "_ZN2nn2ro6detail36g_pLookupGlobalManualFunctionPointerE") return probe_rtld_slot;
    return 0;
}
// memory.cpp est compilé dans la sonde (vrai mem_init/mem_query/mem_valid/mem_fault) ; kernel.cpp et
// hle_kbm.cpp restent hors d'elle. Leurs bouchons ne décident rien : identifiant de fil réel pour le
// rapport, aucun curseur à relâcher, mémoire du PC abondante (chemins empruntés seulement par panic).
uint64_t current_thread_id() {
    uint64_t t = 0;
    pthread_threadid_np(nullptr, &t);
    return t;
}
void kbm_release() {}
double memoire_validable_libre_go() { return 42.0; }
std::atomic<bool> g_manque_memoire{false};
}

#define main host_main_original
''' + host + r'''
#undef main

namespace hos {
static int check(bool ok, const char* nom) {
    if (!ok) std::fprintf(stderr, "FAIL %s\n", nom);
    return ok ? 0 : 1;
}

static bool map_guest(uint64_t addr, uint64_t size) {
    void* want = guest_ptr<void>(addr);
    return mmap(want, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == want;
}

static constexpr uint64_t DUMP_BASE = STACK_BASE + 0x20000;
static constexpr uint64_t FRAME = DUMP_BASE + 0x100;
static constexpr uint64_t DUMP_FIRST = (FRAME & ~7ull) - 0x20;
static constexpr uint64_t GUARD = DUMP_BASE + 0x380;
static constexpr uint64_t DUMP_SENTINEL = 0xcafef00d12345678ull;
static constexpr uint64_t GUARD_SENTINEL = 0x0badf00ddeadbeefull;

static int test_crash_dump() {
    mem_init();   // réservation réelle de la fenêtre invitée, comme main() avant installer_signaux()
    if (!mem_commit(DUMP_BASE, 0x1000)) {
        std::fprintf(stderr, "FAIL commit crash-dump memory\n");
        return 1;
    }
    CPUState c{};
    c.x[29] = FRAME;
    c.sp = FRAME;
    for (int i = 0; i < 12; i++) wr64(DUMP_FIRST + 8 * i, 0x1000 + i);
    wr64(DUMP_FIRST, DUMP_SENTINEL);
    wr64(GUARD, GUARD_SENTINEL);
    probe_guard = GUARD;
    probe_ctx = &c;
    print_guest_state();
    return 0;
}

// Faute de bout en bout par le vrai gestionnaire de production : installer_signaux() puis accès à une
// page invitée jamais engagée (la fenêtre réservée est sans accès). Distinct du harnais RECOMP_BENCH
// (runtime.cpp, fault_handler du banc) : ici, le contrat du processus joueur — rapport puis _exit(3).
static constexpr uint64_t FAULT_ADDR = HEAP_BASE + 0x4000000;   // canonique 0x7204000000, jamais engagée
static constexpr uint32_t FAULT_STATE = MS_NORMAL, FAULT_PERM = MP_R;
static constexpr uint64_t FAULT_X0 = 0xfa01fa01fa01fa01ull;
static constexpr uint64_t FAULT_FRAME = 0xfa017fa017fa017full;

static int fault_setup() {
    mem_init();   // même ordre que main() : réserver d'abord, armer les signaux ensuite
    // métadonnées distinctives de la page fautive : le rapport [guest state, perm] doit les reprendre
    mem_set(FAULT_ADDR, 0x1000, FAULT_STATE, FAULT_PERM);
    if (!mem_commit(DUMP_BASE, 0x1000)) {
        std::fprintf(stderr, "FAIL commit fault-frame memory\n");
        return 1;
    }
    mem_set(DUMP_BASE, 0x1000, MS_STACK, MP_RW);
    static CPUState c{};
    c.x[0] = FAULT_X0;
    c.x[29] = FRAME;
    c.sp = FRAME;
    for (int i = 0; i < 12; i++) wr64(DUMP_FIRST + 8 * i, 0x2000 + i);
    wr64(DUMP_FIRST, FAULT_FRAME);
    probe_ctx = &c;
    installer_signaux();   // le gestionnaire de production, inchangé
    return 0;
}

static int test_fault_write() {
    if (fault_setup()) return 1;
    wr64(FAULT_ADDR, 1);   // la traduction GPTR vise la fenêtre réservée sans accès : SIGSEGV attendu
    std::fprintf(stderr, "FAIL fault-write survived the uncommitted write\n");
    return 1;
}

static int test_fault_read() {
    if (fault_setup()) return 1;
    volatile uint64_t lu = rd64(FAULT_ADDR);   // lecture de la même page sans accès : SIGSEGV attendu
    (void)lu;
    std::fprintf(stderr, "FAIL fault-read survived the uncommitted read\n");
    return 1;
}

static void rtld_write_probe() {
__RTLD_BLOCK__
}

static constexpr uint64_t RTLD_SLOT_MEMORY = HEAP_BASE + 0x30000;
static int test_rtld_write() {
    if (!map_guest(RTLD_SLOT_MEMORY, 0x1000)) {
        std::fprintf(stderr, "FAIL map rtld export memory\n");
        return 1;
    }
    probe_rtld_slot = RTLD_SLOT_MEMORY;
    rtld_write_probe();
    int erreurs = 0;
    erreurs += check(rd64(RTLD_SLOT_MEMORY) == RTLD_DATA,
                     "rtld lookup slot written through translated guest memory");
    return erreurs ? 1 : 0;
}
}  // namespace hos

int main(int argc, char** argv) {
    if (argc != 2) return 64;
    const std::string mode = argv[1];
    if (mode == "crash-dump") return hos::test_crash_dump();
    if (mode == "rtld-write") return hos::test_rtld_write();
    if (mode == "fault-write") return hos::test_fault_write();
    if (mode == "fault-read") return hos::test_fault_read();
    return 64;
}
'''.replace("__RTLD_BLOCK__", rtld_block)


@unittest.skipUnless(sys.platform == "darwin", "Darwin-only host runtime")
class DarwinHostMainTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._td = tempfile.TemporaryDirectory()
        cls.probe_exe = cls._compile_probe(cls._td.name)

    @classmethod
    def tearDownClass(cls):
        cls._td.cleanup()

    @staticmethod
    def write_shims(td):
        # Aucun shim d'en-tête : cette sonde doit compiler host_main.cpp exactement comme le fait link.py.
        # Elle existait pour masquer les interfaces Linux (cpuid/sysinfo/malloc.h) avant le portage Darwin.
        return None

    @classmethod
    def _compile_probe(cls, td):
        cls.write_shims(td)
        cxx, nom, _ = build.compilateur_genere()
        if nom != "clang":
            raise RuntimeError(f"expected clang, got {nom}")
        target = plateforme.cible_darwin(cxx)
        common = (build.BASE_FLAGS + ["-O1", "-w", "-ffunction-sections", "-fdata-sections",
                                      "-I" + os.path.join(build.RUNTIME, "os")] + target)
        probe_cpp = os.path.join(td, "host_main_probe.cpp")
        with open(probe_cpp, "w", encoding="utf-8") as f:
            f.write(make_probe_source())
        obj = os.path.join(td, "host_main_probe.o")
        memory_obj = os.path.join(td, "memory.o")
        for src, dst in ((probe_cpp, obj), (os.path.join(build.RUNTIME, "os", "memory.cpp"), memory_obj)):
            r = subprocess.run([cxx, *common, "-c", src, "-o", dst], capture_output=True, text=True)
            if r.returncode:
                raise RuntimeError(f"compile {os.path.basename(src)} failed:\n{r.stderr}")
        exe = os.path.join(td, "host_main_probe")
        r = subprocess.run([cxx, *target, "-Wl,-dead_strip", "-o", exe, obj, memory_obj],
                           capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError(f"link host_main probe failed:\n{r.stderr}")
        return exe

    def run_probe(self, mode):
        return subprocess.run([self.probe_exe, mode], capture_output=True, text=True, timeout=8)

    def test_crash_dump_reads_stack_and_guard_from_translated_guest_memory(self):
        r = self.run_probe("crash-dump")
        self.assertEqual(0, r.returncode,
                         f"crash-dump exited {r.returncode}\nstdout:\n{r.stdout}\nstderr:\n{r.stderr}")
        self.assertIn("cafef00d12345678", r.stderr)
        self.assertIn("0badf00ddeadbeef", r.stderr)

    def test_rtld_lookup_slot_write_uses_translated_guest_memory(self):
        r = self.run_probe("rtld-write")
        self.assertEqual(0, r.returncode,
                         f"rtld-write exited {r.returncode}\nstdout:\n{r.stdout}\nstderr:\n{r.stderr}")

    def run_fault_probe(self, mode):
        # Un fils qui ne sort pas par _exit(3) peut être mort d'un signal brut (returncode négatif) ou
        # pendu dans la garde de récursion du gestionnaire : les deux sont des défauts, pas des délais.
        try:
            return subprocess.run([self.probe_exe, mode], capture_output=True, text=True, timeout=8)
        except subprocess.TimeoutExpired as e:
            self.fail(f"{mode}: child hung instead of exiting through the production handler\n"
                      f"stdout:\n{e.stdout}\nstderr:\n{e.stderr}")

    def assert_fault_contract(self, r, kind):
        # Contrat du gestionnaire de production (host_main.cpp, sig_crash) : rapport complet puis
        # _exit(3). Une mort par SIGSEGV/SIGBUS non intercepté donnerait un returncode négatif.
        self.assertEqual(3, r.returncode,
                         f"fault-{kind} exited {r.returncode} (negative means killed by a raw signal)\n"
                         f"stdout:\n{r.stdout}\nstderr:\n{r.stderr}")
        self.assertIn(f"access violation ({kind}) at", r.stderr)
        # l'adresse canonique invitée de la page fautive, pas son adresse hôte translatée (0x8204000000)
        self.assertIn("at 0x7204000000", r.stderr)
        # état/permissions réels de la page fautive (mem_set avant la faute : MS_NORMAL 0x5, MP_R 1) ;
        # la réponse bouchée « inaccessible » 0x10/0 prouverait que mem_query a reçu l'adresse hôte
        self.assertIn("[guest state 0x5, perm 1]", r.stderr)
        # état invité promis par print_guest_state : registres (x0 sentinel) et mémoire du cadre
        self.assertIn("guest registers", r.stderr)
        self.assertIn("fa01fa01fa01fa01", r.stderr)
        self.assertIn("fa017fa017fa017f", r.stderr)

    def test_fault_write_exits_3_through_production_signal_handler(self):
        self.assert_fault_contract(self.run_fault_probe("fault-write"), "write")

    def test_fault_read_exits_3_through_production_signal_handler(self):
        self.assert_fault_contract(self.run_fault_probe("fault-read"), "read")


if __name__ == "__main__":
    unittest.main()
