#!/usr/bin/env python3
"""Darwin nn::os coroutine guest-memory regression tests.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_hle_os.py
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

# hle_os.cpp is included directly so the probe can drive its internal coroutine-frame helpers.
# This is still the production implementation, compiled with the same Darwin memory offset;
# the test merely chooses narrow entry points instead of booting the whole runtime.
HLE_OS_PROBE = r'''
#include "hle_os.cpp"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/mman.h>
RecompFn rt_lookup(uint64_t) { return [](CPUState*) {}; }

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

std::vector<Module> g_modules;
std::string symbolize(uint64_t a) {
    char b[32];
    std::snprintf(b, sizeof b, "0x%llx", (unsigned long long)a);
    return b;
}
std::string demangle(const char* name) { return name ? name : ""; }
uint64_t find_export(const std::string&) { return 0; }
bool override_export(const char*, RecompFn) { return false; }
void kernel_set_running_ctx(CPUState*) {}
void call_guest(CPUState*, uint64_t) {}
bool mem_valid(uint64_t, uint64_t) { return true; }

static int check(bool ok, const char* nom) {
    if (!ok) std::fprintf(stderr, "FAIL %s\n", nom);
    return ok ? 0 : 1;
}

static bool map_guest(uint64_t addr, uint64_t size) {
    void* want = guest_ptr<void>(addr);
    return mmap(want, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == want;
}

static constexpr uint64_t BASE = STACK_BASE + 0x10000;
static constexpr uint64_t FRAME = BASE + 0x100;
static constexpr uint64_t SAVE_SLOT = BASE + 0x800;
static constexpr uint64_t TARGET_SLOT = BASE + 0x808;

static void fill_context(CPUState& c) {
    c.x[29] = 0x2929292929292929ull;
    c.x[30] = 0x3030303030303030ull;
    for (int i = 0; i < 8; i++) c.v[8 + i].u64[0] = 0xd800000000000000ull + i;
    for (int i = 0; i < 10; i++) c.x[19 + i] = 0x1900000000000000ull + i;
}

static int check_frame_memory(const CPUState& c) {
    int erreurs = 0;
    erreurs += check(rd64(FRAME + 0x00) == c.x[29], "frame stores x29 through translated memory");
    erreurs += check(rd64(FRAME + 0x08) == c.x[30], "frame stores x30 through translated memory");
    for (int i = 0; i < 8; i++)
        erreurs += check(rd64(FRAME + 0x10 + 8 * i) == c.v[15 - i].u64[0],
                         "frame stores d15..d8 through translated memory");
    for (int i = 0; i < 10; i++)
        erreurs += check(rd64(FRAME + 0x50 + 8 * i) == c.x[28 - i],
                         "frame stores x28..x19 through translated memory");
    return erreurs;
}

static int test_write_frame_and_slots() {
    if (!map_guest(BASE, 0x1000)) {
        std::fprintf(stderr, "FAIL map coroutine memory\n");
        return 1;
    }
    CPUState c{};
    fill_context(c);
    c.sp = FRAME + 0xa0;
    c.x[0] = SAVE_SLOT;
    c.x[1] = TARGET_SLOT;
    wr64(TARGET_SLOT, FRAME);   // cible == empreinte courante : jump retourne sans changer de fibre

    eng_jump(&c);

    int erreurs = 0;
    erreurs += check(c.x[0] == 0, "same-fiber engine jump returns zero");
    erreurs += check(rd64(SAVE_SLOT) == FRAME, "save slot written through translated memory");
    erreurs += check_frame_memory(c);
    return erreurs ? 1 : 0;
}

static int test_read_frame() {
    if (!map_guest(BASE, 0x1000)) {
        std::fprintf(stderr, "FAIL map coroutine memory\n");
        return 1;
    }
    CPUState want{};
    fill_context(want);
    wr64(FRAME + 0x00, want.x[29]);
    wr64(FRAME + 0x08, want.x[30]);
    for (int i = 0; i < 8; i++) wr64(FRAME + 0x10 + 8 * i, want.v[15 - i].u64[0]);
    for (int i = 0; i < 10; i++) wr64(FRAME + 0x50 + 8 * i, want.x[28 - i]);

    CPUState got{};
    read_frame(&got, FRAME);

    int erreurs = 0;
    erreurs += check(got.x[29] == want.x[29], "frame x29 read through translated memory");
    erreurs += check(got.x[30] == want.x[30], "frame x30 read through translated memory");
    bool vecteurs = true, entiers = true;
    for (int i = 0; i < 8; i++) vecteurs &= got.v[8 + i].u64[0] == want.v[8 + i].u64[0];
    for (int i = 0; i < 10; i++) entiers &= got.x[19 + i] == want.x[19 + i];
    erreurs += check(vecteurs, "frame d8..d15 read through translated memory");
    erreurs += check(entiers, "frame x19..x28 read through translated memory");
    erreurs += check(got.sp == FRAME + 0xa0, "frame stack pointer restored");
    erreurs += check(got.x[0] == 0, "frame return value zeroed");
    return erreurs ? 1 : 0;
}
}  // namespace hos

void rt_register_functions(const uint64_t*, const RecompFn*, size_t) {}

int main(int argc, char** argv) {
    if (argc != 2) return 64;
    const std::string mode = argv[1];
    if (mode == "write-frame-slots") return hos::test_write_frame_and_slots();
    if (mode == "read-frame") return hos::test_read_frame();
    return 64;
}
'''


@unittest.skipUnless(sys.platform == "darwin", "Darwin-only nn::os runtime")
class DarwinHleOsTest(unittest.TestCase):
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
        probe_cpp = os.path.join(td, "hle_os_probe.cpp")
        with open(probe_cpp, "w", encoding="utf-8") as f:
            f.write(HLE_OS_PROBE)
        obj = os.path.join(td, "hle_os_probe.o")
        r = subprocess.run([cxx, *common, "-c", probe_cpp, "-o", obj], capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError(f"compile hle_os probe failed:\n{r.stderr}")
        exe = os.path.join(td, "hle_os_probe")
        r = subprocess.run([cxx, *target, "-pthread", "-o", exe, obj], capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError(f"link hle_os probe failed:\n{r.stderr}")
        return exe

    def run_probe(self, mode):
        r = subprocess.run([self.probe_exe, mode], capture_output=True, text=True, timeout=8)
        self.assertEqual(0, r.returncode,
                         f"{mode} exited {r.returncode}\nstdout:\n{r.stdout}\nstderr:\n{r.stderr}")

    def test_engine_jump_writes_frame_and_slots_in_translated_guest_memory(self):
        self.run_probe("write-frame-slots")

    def test_coroutine_frame_is_read_from_translated_guest_memory(self):
        self.run_probe("read-frame")


if __name__ == "__main__":
    unittest.main()
