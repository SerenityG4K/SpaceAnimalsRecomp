#!/usr/bin/env python3
"""Darwin guest-memory layout regression tests.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_memory.py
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

MEMORY_PROBE = r'''
#include "hos.h"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif
namespace hos {
int g_verbose = 0;
bool g_trace_nvn = false;
std::atomic<bool> g_svc_timing{false};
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
}  // namespace hos

using namespace hos;

static int check(bool ok, const char* nom) {
    if (!ok) std::fprintf(stderr, "FAIL %s\n", nom);
    return ok ? 0 : 1;
}

static int regions() {
    int erreurs = 0;
    erreurs += check((uint64_t)GPTR(AS_BASE) == 0x8000000000ull, "translated AS base");
    mem_init();
    erreurs += check(mem_check(AS_BASE, AS_END - AS_BASE, MS_FREE), "guest map initially free");
    struct Region { uint64_t base; const char* nom; };
    const Region regs[] = {
        {CODE_BASE, "code"}, {HEAP_BASE, "heap"}, {ALIAS_BASE, "alias"},
        {EXTRA_BASE, "extra"}, {STACK_BASE, "stack"}, {KMISC_BASE, "kmisc"},
    };
    for (const Region& r : regs) {
        erreurs += check(mem_commit(r.base, 0x1000), r.nom);
        volatile uint64_t* p = (volatile uint64_t*)guest_ptr<uint64_t>(r.base);
        const uint64_t marker = 0x5a00000000000000ull ^ r.base;
        *p = marker;
        erreurs += check(*p == marker, r.nom);
        erreurs += check(mem_valid(r.base, 0x1000), r.nom);
    }
    return erreurs ? 1 : 0;
}

static int zero_recommit() {
    int erreurs = 0;
    mem_init();
    const uint64_t a = HEAP_BASE + 0x1000;
    erreurs += check(mem_commit(a, 0x1000), "commit zero-recommit range");
    volatile uint64_t* p = (volatile uint64_t*)guest_ptr<uint64_t>(a);
    *p = 0x1122334455667788ull;
    mem_decommit(a, 0x1000);
    erreurs += check(!mem_valid(a, 0x1000), "decommitted range invalid");
    erreurs += check(mem_commit(a, 0x1000), "recommit zeroed range");
    erreurs += check(*p == 0, "recommitted memory zeroed");
    return erreurs ? 1 : 0;
}

static int adjacent_host_page() {
    int erreurs = 0;
    mem_init();
    const uint64_t a = HEAP_BASE + 0x1000;
    const uint64_t b = a + 0x1000;
    erreurs += check(mem_commit(a, 0x2000), "commit adjacent guest pages");
    volatile uint64_t* pa = (volatile uint64_t*)guest_ptr<uint64_t>(a);
    volatile uint64_t* pb = (volatile uint64_t*)guest_ptr<uint64_t>(b);
    *pa = 0xaaaaaaaa55555555ull;
    *pb = 0xbbbbbbbb66666666ull;
    mem_decommit(a, 0x1000);
    erreurs += check(!mem_valid(a, 0x1000), "first guest page invalid");
    erreurs += check(mem_valid(b, 0x1000), "adjacent guest page valid");
    erreurs += check(*pb == 0xbbbbbbbb66666666ull, "adjacent guest page preserved");
    erreurs += check(mem_commit(a, 0x1000), "recommit first guest page");
    erreurs += check(*pa == 0, "first guest page zeroed");
    erreurs += check(*pb == 0xbbbbbbbb66666666ull, "adjacent guest page still preserved");
    return erreurs ? 1 : 0;
}

static int pinned_decommit() {
    int erreurs = 0;
    mem_init();
    const uint64_t a = HEAP_BASE + 0x8000;
    erreurs += check(mem_commit(a, 0x1000), "commit pinned range");
    volatile uint64_t* p = (volatile uint64_t*)guest_ptr<uint64_t>(a);
    *p = 0x777788889999aaaaull;
    mem_epingler(a, 0x1000);
    mem_decommit(a, 0x1000);
    erreurs += check(!mem_valid(a, 0x1000), "pinned decommit invalid in guest metadata");
    erreurs += check(*p == 0, "pinned decommit zeroed in place");
    *p = 0x1111222233334444ull;
    erreurs += check(*p == 0x1111222233334444ull, "pinned decommit remains writable");
    mem_desepingler(a, 0x1000);
    return erreurs ? 1 : 0;
}

static int host_page_span() {
    int erreurs = 0;
    mem_init();
    const uint64_t a = HEAP_BASE + 0x1000;
    erreurs += check(mem_commit(a, 0x5000), "commit host-page span");
    for (uint64_t i = 0; i < 5; i++)
        *(volatile uint64_t*)GPTR(a + i * 0x1000) = 0xabc0000000000000ull + i;
    const uint64_t d = a + 0x1000;
    mem_decommit(d, 0x3000);
    erreurs += check(mem_valid(a, 0x1000), "leading partial host page remains valid");
    erreurs += check(!mem_valid(d, 0x3000), "middle span invalid");
    erreurs += check(mem_valid(a + 0x4000, 0x1000), "trailing partial host page remains valid");
    erreurs += check(*(volatile uint64_t*)GPTR(a) == 0xabc0000000000000ull, "leading page data preserved");
    erreurs += check(*(volatile uint64_t*)GPTR(a + 0x4000) == 0xabc0000000000004ull,
                     "trailing page data preserved");
    erreurs += check(mem_commit(d, 0x3000), "recommit middle span");
    for (uint64_t i = 1; i < 4; i++)
        erreurs += check(*(volatile uint64_t*)GPTR(a + i * 0x1000) == 0, "middle span zeroed");
    erreurs += check(*(volatile uint64_t*)GPTR(a) == 0xabc0000000000000ull, "leading page still preserved");
    erreurs += check(*(volatile uint64_t*)GPTR(a + 0x4000) == 0xabc0000000000004ull,
                     "trailing page still preserved");
    return erreurs ? 1 : 0;
}

static int conflict() {
#ifdef __APPLE__
    mach_vm_address_t p = (mach_vm_address_t)(uintptr_t)GPTR(AS_BASE);
    const kern_return_t kr = mach_vm_map(mach_task_self(), &p, 0x4000, 0, VM_FLAGS_FIXED,
                                         MEMORY_OBJECT_NULL, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
                                         VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) {
        std::fprintf(stderr, "SETUP conflict mapping failed: %d\n", (int)kr);
        return 65;
    }
    mem_init();   // doit paniquer : la première page de la fenêtre hôte est déjà occupée
    return 0;
#else
    return 64;
#endif
}

int main(int argc, char** argv) {
    if (argc != 2) return 64;
    const std::string mode = argv[1];
    if (mode == "regions") return regions();
    if (mode == "zero-recommit") return zero_recommit();
    if (mode == "adjacent-host-page") return adjacent_host_page();
    if (mode == "pinned-decommit") return pinned_decommit();
    if (mode == "host-page-span") return host_page_span();
    if (mode == "conflict") return conflict();
    return 64;
}
'''


@unittest.skipUnless(sys.platform == "darwin", "Darwin-only guest-memory layout")
class DarwinMemoryTest(unittest.TestCase):
    def compile_probe(self, td):
        cxx, nom, propres = build.compilateur_genere()
        self.assertEqual("clang", nom)
        probe_cpp = os.path.join(td, "memory_probe.cpp")
        probe_o = os.path.join(td, "memory_probe.o")
        memory_o = os.path.join(td, "memory.o")
        exe = os.path.join(td, "memory_probe")
        with open(probe_cpp, "w", encoding="utf-8") as f:
            f.write(MEMORY_PROBE)
        common = build.BASE_FLAGS + ["-O1", "-w", "-I" + os.path.join(build.RUNTIME, "os")] + plateforme.cible_darwin(cxx) + propres
        for src, obj in ((os.path.join(build.RUNTIME, "os", "memory.cpp"), memory_o), (probe_cpp, probe_o)):
            r = subprocess.run([cxx, *common, "-c", src, "-o", obj], capture_output=True, text=True)
            self.assertEqual(0, r.returncode, r.stderr)
        r = subprocess.run([cxx, *plateforme.cible_darwin(cxx), "-pthread", "-o", exe, memory_o, probe_o],
                           capture_output=True, text=True)
        self.assertEqual(0, r.returncode, r.stderr)
        return exe

    def test_darwin_target_defines_translated_guest_memory_offset(self):
        cxx, _, _ = build.compilateur_genere()
        flags = plateforme.cible_darwin(cxx)
        self.assertIn("-DRECOMP_MEM_OFFSET=0x1000000000", flags)

    def test_translated_reservation_commits_all_real_guest_regions(self):
        with tempfile.TemporaryDirectory() as td:
            exe = self.compile_probe(td)
            r = subprocess.run([exe, "regions"], capture_output=True, text=True)
            self.assertEqual(0, r.returncode, r.stderr)

    def test_decommitted_memory_recommits_zeroed(self):
        with tempfile.TemporaryDirectory() as td:
            exe = self.compile_probe(td)
            r = subprocess.run([exe, "zero-recommit"], capture_output=True, text=True)
            self.assertEqual(0, r.returncode, r.stderr)

    def test_decommit_preserves_adjacent_live_guest_page_in_host_page(self):
        with tempfile.TemporaryDirectory() as td:
            exe = self.compile_probe(td)
            r = subprocess.run([exe, "adjacent-host-page"], capture_output=True, text=True)
            self.assertEqual(0, r.returncode, r.stderr)

    def test_pinned_memory_is_zeroed_but_remains_accessible_on_decommit(self):
        with tempfile.TemporaryDirectory() as td:
            exe = self.compile_probe(td)
            r = subprocess.run([exe, "pinned-decommit"], capture_output=True, text=True)
            self.assertEqual(0, r.returncode, r.stderr)

    def test_decommit_span_preserves_partial_host_page_edges(self):
        with tempfile.TemporaryDirectory() as td:
            exe = self.compile_probe(td)
            r = subprocess.run([exe, "host-page-span"], capture_output=True, text=True)
            self.assertEqual(0, r.returncode, r.stderr)

    def test_reservation_refuses_to_replace_occupied_host_memory(self):
        with tempfile.TemporaryDirectory() as td:
            exe = self.compile_probe(td)
            r = subprocess.run([exe, "conflict"], capture_output=True, text=True)
            self.assertEqual(42, r.returncode, r.stderr)
            self.assertIn("cannot reserve the guest address space", r.stderr)

    def test_translated_reservation_survives_ten_cold_launches(self):
        with tempfile.TemporaryDirectory() as td:
            exe = self.compile_probe(td)
            for i in range(10):
                r = subprocess.run([exe, "regions"], capture_output=True, text=True)
                self.assertEqual(0, r.returncode, f"launch {i}: {r.stderr}")


if __name__ == "__main__":
    unittest.main()
