#!/usr/bin/env python3
"""Darwin kernel/synchronization regression tests.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_kernel.py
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

KERNEL_PROBE = r'''
#include "hos.h"
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <chrono>

namespace hos {
int g_verbose = 0;
bool g_trace_nvn = false;
std::atomic<const char*> g_gpu_phase{nullptr};
std::atomic<uint64_t> g_gpu_images{0};
static std::mutex g_probe_log_m;
static std::vector<std::string> g_probe_dump_lines;
void logf(const char* tag, const char* fmt, ...) {
    if (!tag || std::strcmp(tag, "dump") != 0) return;
    char b[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_probe_log_m);
    g_probe_dump_lines.emplace_back(b);
}
[[noreturn]] void panic(const char* fmt, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    std::fprintf(stderr, "PANIC %s\n", b);
    std::exit(42);
}
std::string symbolize(uint64_t a) {
    char b[32];
    std::snprintf(b, sizeof b, "0x%llx", (unsigned long long)a);
    return b;
}
uint64_t find_export(const std::string&) { return 0; }
void gfx_boucle_principale(bool (*)(void*), void*) {}
void kbm_release() {}
uint32_t ipc_connect_named_port(const std::string&) { return 0; }
uint32_t ipc_send_sync_request(CPUState*, uint32_t, uint64_t, uint64_t) { return 0; }
}  // namespace hos

using namespace hos;

static int check(bool ok, const char* nom) {
    if (!ok) std::fprintf(stderr, "FAIL %s\n", nom);
    return ok ? 0 : 1;
}

static void no_op_entry(CPUState*) {}

static bool wait_threads_empty(int timeout_ms = 1000) {
    for (int i = 0; i < timeout_ms; i++) {
        if (kernel_thread_list().empty()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return kernel_thread_list().empty();
}

static bool dump_contains(const char* needle) {
    {
        std::lock_guard<std::mutex> lk(g_probe_log_m);
        g_probe_dump_lines.clear();
    }
    kernel_dump_threads();
    std::lock_guard<std::mutex> lk(g_probe_log_m);
    for (const std::string& line : g_probe_dump_lines)
        if (line.find(needle) != std::string::npos) return true;
    return false;
}

static bool wait_for_dump_state(const char* needle, int timeout_ms = 1000) {
    for (int i = 0; i < timeout_ms; i++) {
        if (dump_contains(needle)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return dump_contains(needle);
}

static bool wait_atomic_at_least(const std::atomic<int>& v, int want, int timeout_ms = 1000) {
    for (int i = 0; i < timeout_ms; i++) {
        if (v.load() >= want) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return v.load() >= want;
}

static uint32_t start_probe_thread(RecompFn fn) {
    constexpr uint64_t bottom = STACK_BASE + 0x100000;
    constexpr uint64_t size = 0x10000;
    if (!mem_commit(bottom, size)) return 0;
    mem_set(bottom, size, MS_STACK, MP_RW);
    const uint64_t entry = register_native("probe entry", fn);
    CPUState c{};
    c.x[1] = entry;
    c.x[2] = 0;
    c.x[3] = bottom + size - 0x100;
    c.x[4] = 44;
    c.x[5] = 0;
    svc_dispatch(&c, 0x08, 0);   // CreateThread
    if ((uint32_t)c.x[0] != 0) return 0;
    const uint32_t h = (uint32_t)c.x[1];
    c = CPUState{};
    c.x[0] = h;
    svc_dispatch(&c, 0x09, 0);   // StartThread
    return (uint32_t)c.x[0] == 0 ? h : 0;
}

static int create_thread() {
    int erreurs = 0;
    mem_init();
    kernel_init();
    erreurs += check(start_probe_thread(no_op_entry) != 0, "create and start guest thread");
    erreurs += check(wait_threads_empty(), "guest thread exits");
    return erreurs ? 1 : 0;
}

static int map_memory() {
    int erreurs = 0;
    mem_init();
    kernel_init();
    const uint64_t src = HEAP_BASE + 0x20000;
    const uint64_t dst = ALIAS_BASE + 0x20000;
    erreurs += check(mem_commit(src, 0x1000), "commit MapMemory source");
    const uint64_t marker = 0x53544152464f5821ull;
    *guest_ptr<uint64_t>(src) = marker;
    CPUState c{};
    c.x[0] = dst;
    c.x[1] = src;
    c.x[2] = 0x1000;
    svc_dispatch(&c, 0x04, 0);   // MapMemory
    erreurs += check((uint32_t)c.x[0] == 0, "MapMemory result");
    erreurs += check(*guest_ptr<uint64_t>(dst) == marker, "MapMemory copied marker");
    c = CPUState{};
    c.x[0] = dst;
    c.x[1] = src;
    c.x[2] = 0x1000;
    svc_dispatch(&c, 0x05, 0);   // UnmapMemory
    erreurs += check((uint32_t)c.x[0] == 0, "UnmapMemory result");
    erreurs += check(*guest_ptr<uint64_t>(src) == marker, "UnmapMemory restored marker");
    return erreurs ? 1 : 0;
}

static std::atomic<int> g_wait_done{0};
static std::atomic<uint64_t> g_wait_result{1};
static std::atomic<uint64_t> g_wait_index{999};
static uint64_t g_wait_hp = 0;
static uint64_t g_wait_timeout = ~0ull;

static void wait_sync_once(uint64_t hp, uint64_t timeout,
                           std::atomic<uint64_t>& result, std::atomic<uint64_t>& index) {
    CPUState c{};
    c.x[1] = hp;
    c.x[2] = 1;
    c.x[3] = timeout;
    svc_dispatch(&c, 0x18, 0);   // WaitSynchronization
    result = c.x[0];
    index = c.x[1];
}

static void wait_entry(CPUState*) {
    wait_sync_once(g_wait_hp, g_wait_timeout, g_wait_result, g_wait_index);
    g_wait_done = 1;
}

static std::atomic<int> g_restart_stage{0};
static std::atomic<int> g_restart_go{0};
static std::atomic<uint64_t> g_restart_results[4];
static std::atomic<uint64_t> g_restart_indices[4];

static void spin_restart_gate(int want) {
    while (g_restart_go.load() < want) std::this_thread::yield();
}

static void restart_wait_entry(CPUState*) {
    wait_sync_once(g_wait_hp, 20000000ull, g_restart_results[0], g_restart_indices[0]);
    g_restart_stage.store(1);
    spin_restart_gate(1);

    wait_sync_once(g_wait_hp, ~0ull, g_restart_results[1], g_restart_indices[1]);
    g_restart_stage.store(2);
    spin_restart_gate(2);

    wait_sync_once(g_wait_hp, ~0ull, g_restart_results[2], g_restart_indices[2]);
    g_restart_stage.store(3);

    wait_sync_once(g_wait_hp, ~0ull, g_restart_results[3], g_restart_indices[3]);
    g_restart_stage.store(4);
}

static std::atomic<int> g_addr_done{0};
static std::atomic<uint64_t> g_addr_result{1};
static uint64_t g_addr = 0;

static void wait_address_entry(CPUState*) {
    CPUState c{};
    c.x[0] = g_addr;
    c.x[1] = 2;              // WaitIfEqual
    c.x[2] = 7;
    c.x[3] = 500000000ull;   // délai fini de repli ; le test signale bien avant
    svc_dispatch(&c, 0x34, 0);
    g_addr_result = c.x[0];
    g_addr_done = 1;
}

static int wait_event_mode(bool signal, uint64_t timeout, uint32_t expected_result,
                           uint64_t expected_index) {
    int erreurs = 0;
    mem_init();
    kernel_init();
    CPUState e{};
    svc_dispatch(&e, 0x45, 0);   // CreateEvent
    erreurs += check((uint32_t)e.x[0] == 0, "CreateEvent result");
    const uint32_t wr = (uint32_t)e.x[1];
    const uint32_t rd = (uint32_t)e.x[2];
    const uint64_t hp = HEAP_BASE + 0x30000;
    erreurs += check(mem_commit(hp, 0x1000), "commit synchronization handle array");
    *guest_ptr<uint32_t>(hp) = rd;
    g_wait_hp = hp;
    g_wait_timeout = timeout;
    g_wait_done = 0;
    g_wait_result = 1;
    g_wait_index = 999;
    erreurs += check(start_probe_thread(wait_entry) != 0, "start waiting thread");
    if (signal) {
        erreurs += check(wait_for_dump_state("[WaitSynchronization]"),
                         "waiting thread blocks in WaitSynchronization before signal");
        CPUState s{};
        s.x[0] = wr;
        svc_dispatch(&s, 0x11, 0);   // SignalEvent
        erreurs += check((uint32_t)s.x[0] == 0, "SignalEvent result");
    }
    erreurs += check(wait_threads_empty(2000), "waiting thread exits");
    erreurs += check(g_wait_done.load() == 1, "waiting thread recorded a result");
    erreurs += check(g_wait_result.load() == expected_result, "WaitSynchronization result");
    erreurs += check(g_wait_index.load() == expected_index, "WaitSynchronization index");
    return erreurs ? 1 : 0;
}

static int wait_event_signaled() { return wait_event_mode(true, ~0ull, 0, 0); }
static int wait_event_timeout() { return wait_event_mode(false, 20000000ull, kr::TimedOut, 0xffffffffull); }

static int wait_cancel() {
    int erreurs = 0;
    mem_init();
    kernel_init();
    CPUState e{};
    svc_dispatch(&e, 0x45, 0);   // CreateEvent
    erreurs += check((uint32_t)e.x[0] == 0, "CreateEvent result");
    const uint32_t rd = (uint32_t)e.x[2];
    const uint64_t hp = HEAP_BASE + 0x30000;
    erreurs += check(mem_commit(hp, 0x1000), "commit synchronization handle array");
    *guest_ptr<uint32_t>(hp) = rd;
    g_wait_hp = hp;
    g_wait_timeout = ~0ull;
    g_wait_done = 0;
    g_wait_result = 1;
    g_wait_index = 999;
    const uint32_t th = start_probe_thread(wait_entry);
    erreurs += check(th != 0, "start cancellable waiting thread");
    if (th) {
        erreurs += check(wait_for_dump_state("[WaitSynchronization]"),
                         "waiting thread blocks in WaitSynchronization before cancel");
        CPUState c{};
        c.x[0] = th;
        svc_dispatch(&c, 0x19, 0);   // CancelSynchronization
        erreurs += check((uint32_t)c.x[0] == 0, "CancelSynchronization result");
    }
    erreurs += check(wait_threads_empty(2000), "cancelled thread exits");
    erreurs += check(g_wait_done.load() == 1, "cancelled thread recorded a result");
    erreurs += check(g_wait_result.load() == kr::Cancelled, "WaitSynchronization cancellation result");
    erreurs += check(g_wait_index.load() == 0xffffffffull, "WaitSynchronization cancellation index");
    return erreurs ? 1 : 0;
}

static int wait_restart() {
    int erreurs = 0;
    mem_init();
    kernel_init();
    CPUState e{};
    svc_dispatch(&e, 0x45, 0);   // CreateEvent
    erreurs += check((uint32_t)e.x[0] == 0, "CreateEvent result");
    const uint32_t wr = (uint32_t)e.x[1];
    const uint32_t rd = (uint32_t)e.x[2];
    const uint64_t hp = HEAP_BASE + 0x30000;
    erreurs += check(mem_commit(hp, 0x1000), "commit synchronization handle array");
    *guest_ptr<uint32_t>(hp) = rd;
    g_wait_hp = hp;
    g_restart_stage = 0;
    g_restart_go = 0;
    for (int i = 0; i < 4; i++) {
        g_restart_results[i] = 1;
        g_restart_indices[i] = 999;
    }
    const uint32_t th = start_probe_thread(restart_wait_entry);
    erreurs += check(th != 0, "start restartable waiting thread");

    erreurs += check(wait_atomic_at_least(g_restart_stage, 1), "timeout wait completes and thread continues");
    erreurs += check(g_restart_results[0].load() == kr::TimedOut, "initial WaitSynchronization timeout result");
    erreurs += check(g_restart_indices[0].load() == 0xffffffffull, "initial WaitSynchronization timeout index");

    g_restart_go.store(1);
    erreurs += check(wait_for_dump_state("[WaitSynchronization]"),
                     "restart waiter blocks again before active cancellation");
    CPUState cancel{};
    cancel.x[0] = th;
    svc_dispatch(&cancel, 0x19, 0);   // CancelSynchronization of the blocked wait
    erreurs += check((uint32_t)cancel.x[0] == 0, "active CancelSynchronization result");
    erreurs += check(wait_atomic_at_least(g_restart_stage, 2), "actively cancelled wait completes");
    erreurs += check(g_restart_results[1].load() == kr::Cancelled, "active cancellation result");
    erreurs += check(g_restart_indices[1].load() == 0xffffffffull, "active cancellation index");

    // À ce stade le thread invité est dans son verrou de contrôle, hors de tout svc : cette
    // annulation doit être mise de côté puis consommée une seule fois par la prochaine attente.
    cancel = CPUState{};
    cancel.x[0] = th;
    svc_dispatch(&cancel, 0x19, 0);   // CancelSynchronization outside WaitSynchronization
    erreurs += check((uint32_t)cancel.x[0] == 0, "pending CancelSynchronization result");
    g_restart_go.store(2);
    erreurs += check(wait_atomic_at_least(g_restart_stage, 3), "pending cancellation is consumed");
    erreurs += check(g_restart_results[2].load() == kr::Cancelled, "pending cancellation result");
    erreurs += check(g_restart_indices[2].load() == 0xffffffffull, "pending cancellation index");

    // Le même thread peut attendre de nouveau : cancel_pending ne l'empoisonne pas et le
    // booléen woken laissé par l'annulation active est réinitialisé avant ce nouvel arrêt.
    erreurs += check(wait_for_dump_state("[WaitSynchronization]"),
                     "restart waiter blocks again after consumed cancellation");
    CPUState signal{};
    signal.x[0] = wr;
    svc_dispatch(&signal, 0x11, 0);   // SignalEvent
    erreurs += check((uint32_t)signal.x[0] == 0, "final SignalEvent result");
    erreurs += check(wait_threads_empty(2000), "restartable waiting thread exits");
    erreurs += check(g_restart_stage.load() == 4, "final wait completed");
    erreurs += check(g_restart_results[3].load() == 0, "final WaitSynchronization result");
    erreurs += check(g_restart_indices[3].load() == 0, "final WaitSynchronization index");
    return erreurs ? 1 : 0;
}

static int wait_for_address() {
    int erreurs = 0;
    mem_init();
    kernel_init();
    const uint64_t a = HEAP_BASE + 0x40000;
    erreurs += check(mem_commit(a, 0x1000), "commit address arbitration word");
    *guest_ptr<uint32_t>(a) = 7;
    CPUState c{};
    c.x[0] = a;
    c.x[1] = 2;   // WaitIfEqual
    c.x[2] = 7;
    c.x[3] = 0;   // pas d'attente : le chargement atomique suffit pour ce test
    svc_dispatch(&c, 0x34, 0);
    erreurs += check((uint32_t)c.x[0] == kr::TimedOut, "WaitIfEqual timeout after translated load");
    *guest_ptr<uint64_t>(a) = 0x1122334455667788ull;
    c = CPUState{};
    c.x[0] = a;
    c.x[1] = 3;   // WaitIfEqual64
    c.x[2] = 0x1122334455667788ull;
    c.x[3] = 0;
    svc_dispatch(&c, 0x34, 0);
    erreurs += check((uint32_t)c.x[0] == kr::TimedOut, "WaitIfEqual64 timeout after translated load");
    return erreurs ? 1 : 0;
}

static int wait_address_wake() {
    int erreurs = 0;
    mem_init();
    kernel_init();
    const uint64_t a = HEAP_BASE + 0x40000;
    erreurs += check(mem_commit(a, 0x1000), "commit blocking address arbitration word");
    __atomic_store_n(guest_ptr<uint32_t>(a), 7, __ATOMIC_SEQ_CST);
    g_addr = a;
    g_addr_done = 0;
    g_addr_result = 1;
    erreurs += check(start_probe_thread(wait_address_entry) != 0, "start WaitForAddress thread");
    erreurs += check(wait_for_dump_state("[WaitForAddress]"),
                     "thread blocks in WaitForAddress before signal");
    __atomic_store_n(guest_ptr<uint32_t>(a), 8, __ATOMIC_SEQ_CST);
    CPUState s{};
    s.x[0] = a;
    s.x[1] = 0;   // SignalWithoutModification
    s.x[2] = 0;
    s.x[3] = 1;   // un seul attendant
    svc_dispatch(&s, 0x35, 0);   // SignalToAddress
    erreurs += check((uint32_t)s.x[0] == 0, "SignalToAddress result");
    erreurs += check(wait_threads_empty(2000), "WaitForAddress thread exits");
    erreurs += check(g_addr_done.load() == 1, "WaitForAddress thread recorded a result");
    erreurs += check(g_addr_result.load() == 0, "WaitForAddress wake result");
    erreurs += check(__atomic_load_n(guest_ptr<uint32_t>(a), __ATOMIC_SEQ_CST) == 8,
                     "SignalWithoutModification leaves updated guest value intact");
    return erreurs ? 1 : 0;
}

static int memory_available() {
    int erreurs = 0;
    const double libre = memoire_validable_libre_go();
    std::fprintf(stdout, "available commit: %.3f GB\n", libre);
    erreurs += check(libre > 0.0, "Darwin reports nonzero available memory");
    erreurs += check(libre < 1024.0, "Darwin available memory remains physically plausible");
    return erreurs ? 1 : 0;
}

int main(int argc, char** argv) {
    if (argc != 2) return 64;
    setenv("RECOMP_SPIN_US", "0", 1);   // force la voie condition_variable Darwin, sans attente active
    const std::string mode = argv[1];
    if (mode == "create-thread") return create_thread();
    if (mode == "map-memory") return map_memory();
    if (mode == "wait-event-signaled") return wait_event_signaled();
    if (mode == "wait-event-timeout") return wait_event_timeout();
    if (mode == "wait-cancel") return wait_cancel();
    if (mode == "wait-restart") return wait_restart();
    if (mode == "wait-for-address") return wait_for_address();
    if (mode == "wait-address-wake") return wait_address_wake();
    if (mode == "memory-available") return memory_available();
    return 64;
}
'''


@unittest.skipUnless(sys.platform == "darwin", "Darwin-only kernel runtime")
class DarwinKernelTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._td = tempfile.TemporaryDirectory()
        cls.probe_exe = cls._compile_probe(cls._td.name)

    @classmethod
    def tearDownClass(cls):
        cls._td.cleanup()

    @classmethod
    def _compile_probe(cls, td):
        cxx, nom, _ = build.compilateur_genere()
        if nom != "clang":
            raise RuntimeError(f"expected clang, got {nom}")
        target = plateforme.cible_darwin(cxx)
        common = build.BASE_FLAGS + ["-O1", "-w", "-I" + os.path.join(build.RUNTIME, "os")] + target
        probe_cpp = os.path.join(td, "kernel_probe.cpp")
        with open(probe_cpp, "w", encoding="utf-8") as f:
            f.write(KERNEL_PROBE)
        sources = [
            ("kernel", os.path.join(build.RUNTIME, "os", "kernel.cpp")),
            ("memory", os.path.join(build.RUNTIME, "os", "memory.cpp")),
            ("runtime", os.path.join(build.RUNTIME, "runtime.cpp")),
            ("fp", os.path.join(build.RUNTIME, "fp.cpp")),
            ("probe", probe_cpp),
        ]
        objs = []
        for nom_obj, src in sources:
            obj = os.path.join(td, nom_obj + ".o")
            r = subprocess.run([cxx, *common, "-c", src, "-o", obj], capture_output=True, text=True)
            if r.returncode:
                raise RuntimeError(f"compile {nom_obj} failed:\n{r.stderr}")
            objs.append(obj)
        exe = os.path.join(td, "kernel_probe")
        r = subprocess.run([cxx, *target, "-pthread", "-o", exe, *objs], capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError(f"link kernel probe failed:\n{r.stderr}")
        return exe

    def run_probe(self, mode):
        r = subprocess.run([self.probe_exe, mode], capture_output=True, text=True, timeout=8)
        self.assertEqual(0, r.returncode,
                         f"{mode} exited {r.returncode}\nstdout:\n{r.stdout}\nstderr:\n{r.stderr}")

    def test_kernel_compiles_for_darwin_arm64(self):
        cxx, nom, propres = build.compilateur_genere()
        self.assertEqual("clang", nom)
        with tempfile.TemporaryDirectory() as td:
            obj = os.path.join(td, "kernel.o")
            cmd = [cxx, *build.BASE_FLAGS, "-O1", "-w", "-I" + os.path.join(build.RUNTIME, "os"),
                   *plateforme.cible_darwin(cxx), *propres,
                   "-c", os.path.join(build.RUNTIME, "os", "kernel.cpp"), "-o", obj]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(0, r.returncode, r.stderr)

    def test_guest_thread_creation_uses_translated_thread_local_memory(self):
        self.run_probe("create-thread")

    def test_map_and_unmap_memory_copy_translated_guest_ranges(self):
        self.run_probe("map-memory")

    def test_wait_synchronization_reads_translated_handles_and_wakes(self):
        self.run_probe("wait-event-signaled")

    def test_wait_synchronization_timeout_uses_darwin_condition_wait(self):
        self.run_probe("wait-event-timeout")

    def test_wait_for_address_uses_translated_guest_atomics(self):
        self.run_probe("wait-for-address")

    def test_wait_synchronization_cancel_wakes_blocked_thread(self):
        self.run_probe("wait-cancel")

    def test_wait_synchronization_restart_consumes_pending_cancel_once(self):
        self.run_probe("wait-restart")

    def test_wait_for_address_signal_to_address_wakes_blocked_thread(self):
        self.run_probe("wait-address-wake")

    def test_memory_available_uses_darwin_vm_statistics_not_proc_meminfo(self):
        self.run_probe("memory-available")


if __name__ == "__main__":
    unittest.main()
