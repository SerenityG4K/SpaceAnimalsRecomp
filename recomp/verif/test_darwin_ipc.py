#!/usr/bin/env python3
"""Darwin IPC guest-memory regression tests.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_ipc.py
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

IPC_PROBE = r'''
#include "ipc.h"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <sys/mman.h>

namespace hos {
int g_verbose = 0;
bool g_trace_nvn = false;
void logf(const char*, const char*, ...) {}
[[noreturn]] void panic(const char* fmt, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    std::fprintf(stderr, "PANIC %s\n", b);
    std::exit(42);
}

// Projection POSIX minimale de la mémoire invitée : les adresses canoniques restent la seule
// identité invitée, mais les octets sont accessibles côté hôte à l'adresse translatée.
struct MemRange { uint64_t addr, size; };
static std::vector<MemRange> g_ranges;
std::vector<std::pair<uint64_t, uint64_t>> g_ensure_calls;

static bool range_covered(uint64_t addr, uint64_t size) {
    const uint64_t end = addr + size;
    for (const MemRange& r : g_ranges)
        if (addr >= r.addr && end <= r.addr + r.size) return true;
    return false;
}

bool mem_commit(uint64_t addr, uint64_t size) {
    void* want = guest_ptr<void>(addr);
    void* p = mmap(want, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != want) return false;
    g_ranges.push_back({addr, size});
    return true;
}

bool mem_ensure(uint64_t addr, uint64_t size) {
    g_ensure_calls.push_back({addr, size});
    if (!size) return true;
    if (range_covered(addr, size)) return true;
    const uint64_t first = addr & ~0xfffull;
    const uint64_t end = (addr + size + 0xfffull) & ~0xfffull;
    return mem_commit(first, end - first);
}

void mem_set(uint64_t, uint64_t, uint32_t, uint32_t, uint32_t) {}

// Handles noyau minimaux pour les sessions IPC.
static std::map<uint32_t, std::shared_ptr<KObject>> g_handles;
static uint32_t g_next_handle = 1;
uint32_t kernel_new_handle(std::shared_ptr<KObject> o) {
    const uint32_t h = g_next_handle++;
    g_handles[h] = std::move(o);
    return h;
}
KObject* kernel_get(uint32_t h) {
    auto it = g_handles.find(h);
    return it == g_handles.end() ? nullptr : it->second.get();
}
void kernel_close(uint32_t h) { g_handles.erase(h); }
}  // namespace hos

using namespace hos;

static constexpr uint32_t PROBE_SFCI = 0x49434653;
static constexpr uint32_t PROBE_SFCO = 0x4f434653;
static constexpr uint64_t BUF = HEAP_BASE + 0x10000;
static constexpr uint64_t INPUT = 0x5354415246495348ull;   // "STARFISH"
static constexpr uint64_t OUTPUT = 0x4f4b4f4b4f4b4f4bull;  // "OKOKOKOK"

static int check(bool ok, const char* nom) {
    if (!ok) std::fprintf(stderr, "FAIL %s\n", nom);
    return ok ? 0 : 1;
}

static void reset_message() {
    std::memset(guest_ptr<void>(BUF), 0, 0x1000);
}

static void write_a_descriptor(uint64_t q, uint64_t addr, uint64_t size, uint32_t mode) {
    const uint32_t s = (uint32_t)(size & 0xffffffffu);
    const uint32_t lo = (uint32_t)(addr & 0xffffffffu);
    const uint32_t c = (mode & 3u) | ((uint32_t)((addr >> 36) & 7u) << 2) |
                       ((uint32_t)((size >> 32) & 0xfu) << 24) |
                       ((uint32_t)((addr >> 32) & 0xfu) << 28);
    wr32(q, s);
    wr32(q + 4, lo);
    wr32(q + 8, c);
}

struct ProbeService : Service {
    ProbeService() { name = "probe"; }
    void handle(Request& r) override {
        calls++;
        cmd = r.cmd;
        pid = r.pid;
        in_size = r.in_size;
        input = r.arg<uint64_t>(0);
        in_objects = r.in_objects;
        a = r.a;
        r.out.resize(8);
        std::memcpy(r.out.data(), &OUTPUT, 8);
    }
    static inline int calls = 0;
    static inline uint32_t cmd = 0xffffffffu;
    static inline uint64_t pid = 0;
    static inline size_t in_size = 0;
    static inline uint64_t input = 0;
    static inline std::vector<uint32_t> in_objects;
    static inline std::vector<Request::Buf> a;
};

static void reset_probe_service() {
    ProbeService::calls = 0;
    ProbeService::cmd = 0xffffffffu;
    ProbeService::pid = 0;
    ProbeService::in_size = 0;
    ProbeService::input = 0;
    ProbeService::in_objects.clear();
    ProbeService::a.clear();
    g_ensure_calls.clear();
}

static int setup(uint32_t* handle) {
    reset_probe_service();
    if (!mem_commit(BUF, 0x1000)) {
        std::fprintf(stderr, "FAIL commit ipc buffer\n");
        return 1;
    }
    *handle = ipc_new_session(std::make_shared<ProbeService>());
    return *handle ? 0 : 1;
}

static int test_cmif_with_a_descriptor() {
    uint32_t h = 0;
    if (setup(&h)) return 1;
    reset_message();
    const uint64_t payload = BUF + 0x200;
    const uint64_t payload_size = 16;
    wr64(payload, INPUT);

    // Un descripteur A précède les données : il force le décodage des en-têtes, la transmission
    // d'une adresse canonique au service et mem_ensure avant l'appel.
    wr32(BUF, 4u | (1u << 20));       // type CMIF 4, na = 1
    wr32(BUF + 4, 9);                 // 9 mots de données (en-tête/padding + entrée de 8 octets)
    write_a_descriptor(BUF + 8, payload, payload_size, 1);
    // Sans en-tête spécial, q vaut BUF+20 après le descripteur ; l'en-tête CMIF aligné est à +32.
    wr32(BUF + 32, PROBE_SFCI);
    wr32(BUF + 40, 7);                // commande probe
    wr64(BUF + 48, INPUT);            // entrée brute de la commande

    int erreurs = 0;
    erreurs += check(ipc_send_sync_request(nullptr, h, BUF, 0x100) == 0, "cmif request accepted");
    erreurs += check(ProbeService::calls == 1, "cmif service called once");
    erreurs += check(ProbeService::cmd == 7, "cmif command decoded");
    erreurs += check(ProbeService::in_size == 8, "cmif input size decoded");
    erreurs += check(ProbeService::input == INPUT, "cmif input read from translated guest memory");
    erreurs += check(ProbeService::a.size() == 1, "one A descriptor decoded");
    if (ProbeService::a.size() == 1) {
        erreurs += check(ProbeService::a[0].addr == payload, "A descriptor keeps canonical address");
        erreurs += check(ProbeService::a[0].size == payload_size, "A descriptor size decoded");
        erreurs += check(ProbeService::a[0].mode == 1, "A descriptor mode decoded");
    }
    erreurs += check(g_ensure_calls.size() == 1 && g_ensure_calls[0].first == payload &&
                     g_ensure_calls[0].second == payload_size,
                     "A descriptor ensured at canonical address");
    erreurs += check(rd32(BUF + 16) == PROBE_SFCO, "cmif response magic written to translated memory");
    erreurs += check(rd32(BUF + 24) == 0, "cmif response result written to translated memory");
    erreurs += check(rd64(BUF + 32) == OUTPUT, "cmif response payload written to translated memory");
    return erreurs ? 1 : 0;
}

static int test_cmif_pid_copy() {
    uint32_t h = 0;
    if (setup(&h)) return 1;
    reset_message();
    const uint64_t sent_pid = 0x1122334455667788ull;

    wr32(BUF, 4);                              // type CMIF 4
    wr32(BUF + 4, 9u | 0x80000000u);           // données + en-tête spécial
    wr32(BUF + 8, 1);                          // pid présent, aucun handle copié/déplacé
    wr64(BUF + 12, sent_pid);
    // q vaut BUF+20 après le pid ; l'en-tête CMIF aligné est à +32.
    wr32(BUF + 32, PROBE_SFCI);
    wr32(BUF + 40, 7);
    wr64(BUF + 48, INPUT);

    int erreurs = 0;
    erreurs += check(ipc_send_sync_request(nullptr, h, BUF, 0x100) == 0, "cmif pid request accepted");
    erreurs += check(ProbeService::calls == 1, "cmif pid service called once");
    erreurs += check(ProbeService::pid == sent_pid, "pid copied from translated guest memory");
    erreurs += check(ProbeService::input == INPUT, "cmif pid input read from translated memory");
    return erreurs ? 1 : 0;
}

static int test_tipc() {
    uint32_t h = 0;
    if (setup(&h)) return 1;
    reset_message();

    wr32(BUF, 16 + 7);       // type TIPC = commande + 16
    wr32(BUF + 4, 2);        // 8 octets d'entrée directement au début des données
    wr64(BUF + 8, INPUT);

    int erreurs = 0;
    erreurs += check(ipc_send_sync_request(nullptr, h, BUF, 0x100) == 0, "tipc request accepted");
    erreurs += check(ProbeService::calls == 1, "tipc service called once");
    erreurs += check(ProbeService::cmd == 7, "tipc command decoded");
    erreurs += check(ProbeService::in_size == 8, "tipc input size decoded");
    erreurs += check(ProbeService::input == INPUT, "tipc input read from translated guest memory");
    erreurs += check(rd32(BUF + 8) == 0, "tipc result written to translated memory");
    erreurs += check(rd64(BUF + 12) == OUTPUT, "tipc response payload written to translated memory");
    return erreurs ? 1 : 0;
}

static int convert_to_domain(uint32_t h, uint32_t* object_id) {
    reset_message();
    wr32(BUF, 5);                    // commande de contrôle CMIF
    wr32(BUF + 4, 6);                // en-tête/padding seulement : aucune entrée
    wr32(BUF + 16, PROBE_SFCI);
    wr32(BUF + 24, 0);               // ConvertCurrentObjectToDomain
    if (ipc_send_sync_request(nullptr, h, BUF, 0x100) != 0) return 0;
    if (rd32(BUF + 16) != PROBE_SFCO || rd32(BUF + 24) != 0) return 0;
    *object_id = rd32(BUF + 32);
    return *object_id ? 1 : 0;
}

static int test_domain() {
    uint32_t h = 0;
    if (setup(&h)) return 1;
    int erreurs = 0;
    uint32_t object_id = 0;
    erreurs += check(convert_to_domain(h, &object_id) == 1, "session converted to domain");
    if (erreurs) return 1;
    reset_probe_service();
    reset_message();
    const uint32_t input_object = 0x11223344u;

    wr32(BUF, 4);                    // requête de domaine CMIF
    wr32(BUF + 4, 13);               // données : en-tête de domaine + CMIF + id d'objet d'entrée
    wr8(BUF + 16, 1);                // SendMessage dans le domaine
    wr8(BUF + 17, 1);                // un id d'objet d'entrée
    wr8(BUF + 18, 24);               // dom_size = en-tête CMIF (16) + entrée (8)
    wr8(BUF + 19, 0);
    wr32(BUF + 20, object_id);
    wr32(BUF + 32, PROBE_SFCI);
    wr32(BUF + 40, 7);
    wr64(BUF + 48, INPUT);
    wr32(BUF + 56, input_object);    // après hdr + dom_size

    erreurs += check(ipc_send_sync_request(nullptr, h, BUF, 0x100) == 0, "domain request accepted");
    erreurs += check(ProbeService::calls == 1, "domain service called once");
    erreurs += check(ProbeService::cmd == 7, "domain command decoded");
    erreurs += check(ProbeService::in_size == 8, "domain input size decoded");
    erreurs += check(ProbeService::input == INPUT, "domain input read from translated memory");
    erreurs += check(ProbeService::in_objects.size() == 1 &&
                     ProbeService::in_objects[0] == input_object,
                     "domain input object id read from translated memory");
    erreurs += check(rd32(BUF + 16) == 0, "domain response object count written to translated memory");
    erreurs += check(rd32(BUF + 32) == PROBE_SFCO, "domain response magic written to translated memory");
    erreurs += check(rd64(BUF + 48) == OUTPUT, "domain response payload written to translated memory");
    return erreurs ? 1 : 0;
}

int main(int argc, char** argv) {
    if (argc != 2) return 64;
    const std::string mode = argv[1];
    if (mode == "cmif-a") return test_cmif_with_a_descriptor();
    if (mode == "cmif-pid") return test_cmif_pid_copy();
    if (mode == "tipc") return test_tipc();
    if (mode == "domain") return test_domain();
    return 64;
}
'''


@unittest.skipUnless(sys.platform == "darwin", "Darwin-only IPC runtime")
class DarwinIpcTest(unittest.TestCase):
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
        probe_cpp = os.path.join(td, "ipc_probe.cpp")
        with open(probe_cpp, "w", encoding="utf-8") as f:
            f.write(IPC_PROBE)
        objs = []
        for nom_obj, src in [
            ("ipc", os.path.join(build.RUNTIME, "os", "ipc.cpp")),
            ("probe", probe_cpp),
        ]:
            obj = os.path.join(td, nom_obj + ".o")
            r = subprocess.run([cxx, *common, "-c", src, "-o", obj], capture_output=True, text=True)
            if r.returncode:
                raise RuntimeError(f"compile {nom_obj} failed:\n{r.stderr}")
            objs.append(obj)
        exe = os.path.join(td, "ipc_probe")
        r = subprocess.run([cxx, *target, "-pthread", "-o", exe, *objs], capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError(f"link ipc probe failed:\n{r.stderr}")
        return exe

    def run_probe(self, mode):
        r = subprocess.run([self.probe_exe, mode], capture_output=True, text=True, timeout=8)
        self.assertEqual(0, r.returncode,
                         f"{mode} exited {r.returncode}\nstdout:\n{r.stdout}\nstderr:\n{r.stderr}")

    def test_cmif_descriptors_input_and_reply_use_translated_guest_memory(self):
        self.run_probe("cmif-a")

    def test_cmif_special_header_pid_uses_translated_guest_memory(self):
        self.run_probe("cmif-pid")

    def test_tipc_input_and_reply_use_translated_guest_memory(self):
        self.run_probe("tipc")

    def test_domain_header_input_objects_and_reply_use_translated_guest_memory(self):
        self.run_probe("domain")


if __name__ == "__main__":
    unittest.main()
