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
    # The probe is Darwin-only. These two Linux register reads are in a crash-signal path that
    # the probe never executes; replacing them is a compile compatibility shim for the copied
    # translation unit, not a change to the guest-memory behavior under test. When host_main
    # gains its real Darwin signal adaptation, these replacements simply stop matching.
    host = host.replace("uc->uc_mcontext.gregs[REG_RIP]", "0")
    host = host.replace("uc->uc_mcontext.gregs[REG_ERR]", "0")
    rtld_block = extract_rtld_block(host)
    return r'''
#include <string>
#include <cstdio>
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
bool mem_valid(uint64_t, uint64_t) { return true; }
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
    if (!map_guest(DUMP_BASE, 0x1000)) {
        std::fprintf(stderr, "FAIL map crash-dump memory\n");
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
        # macOS has no Linux sysinfo or userspace x86 CPUID interface. These shims satisfy
        # host_main's diagnostic includes; the probe never executes that diagnostic path.
        os.makedirs(os.path.join(td, "sys"), exist_ok=True)
        with open(os.path.join(td, "cpuid.h"), "w", encoding="utf-8") as f:
            f.write("#pragma once\n"
                    "inline int __get_cpuid_count(unsigned,unsigned,unsigned*a,unsigned*b,unsigned*c,unsigned*d)"
                    "{*a=*b=*c=*d=0;return 0;}\n")
        with open(os.path.join(td, "sys", "sysinfo.h"), "w", encoding="utf-8") as f:
            f.write("#pragma once\n"
                    "struct sysinfo { unsigned long totalram; unsigned long mem_unit; };\n"
                    "inline int sysinfo(struct sysinfo* s){s->totalram=0;s->mem_unit=1;return 0;}\n")
        with open(os.path.join(td, "malloc.h"), "w", encoding="utf-8") as f:
            f.write("#pragma once\n#include <malloc/malloc.h>\n")

    @classmethod
    def _compile_probe(cls, td):
        cls.write_shims(td)
        cxx, nom, _ = build.compilateur_genere()
        if nom != "clang":
            raise RuntimeError(f"expected clang, got {nom}")
        target = plateforme.cible_darwin(cxx)
        common = (build.BASE_FLAGS + ["-O1", "-w", "-ffunction-sections", "-fdata-sections",
                                      "-I" + td, "-I" + os.path.join(build.RUNTIME, "os")] + target)
        probe_cpp = os.path.join(td, "host_main_probe.cpp")
        with open(probe_cpp, "w", encoding="utf-8") as f:
            f.write(make_probe_source())
        obj = os.path.join(td, "host_main_probe.o")
        r = subprocess.run([cxx, *common, "-c", probe_cpp, "-o", obj], capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError(f"compile host_main probe failed:\n{r.stderr}")
        exe = os.path.join(td, "host_main_probe")
        r = subprocess.run([cxx, *target, "-Wl,-dead_strip", "-o", exe, obj], capture_output=True, text=True)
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


if __name__ == "__main__":
    unittest.main()
