"""Contrat Darwin du banc différentiel : mémoire fixe POSIX, extension Mach-O et reprise de faute."""
import ctypes
import os
import subprocess
import sys
import tempfile
import textwrap
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, ".."))
BENCH = os.path.join(ROOT, "bench")
sys.path.insert(0, ROOT)
sys.path.insert(0, BENCH)

import build  # noqa: E402
import plateforme  # noqa: E402


BAD_FUNCTION = r'''
#include "cpu.h"
#include <cstdint>

static void bad(CPUState* ctx) {
    volatile uint8_t* p = (volatile uint8_t*)(uintptr_t)1;
    *p = 1;
    ctx->x[0] = 1;
}

static void good(CPUState* ctx) {
    ctx->x[0] = 42;
}

static const uint64_t addrs[] = {0x1000, 0x2000};
static const RecompFn fns[] = {bad, good};
struct Enregistrement {
    Enregistrement() { rt_register_functions(addrs, fns, 2); }
} enregistrement;
'''


@unittest.skipUnless(sys.platform == "darwin", "Darwin-only native bench")
class DarwinBenchTest(unittest.TestCase):
    def test_hostmem_maps_fixed_guest_memory(self):
        from guest import HostMem, SCRATCH_BASE

        h = HostMem()
        h.map(SCRATCH_BASE, 0x1000)
        h.write(SCRATCH_BASE, b"abcd")
        self.assertEqual(b"abcd", h.read(SCRATCH_BASE, 4))

    def test_bench_library_uses_dylib_extension(self):
        import harness

        self.assertTrue(harness.bench_library_path("rtld").endswith("_bench.dylib"))
        self.assertTrue(harness.fuzz_library_path("rtld").endswith("fuzz_rtld.dylib"))

    def test_tiny_bench_dylib_inspects_as_arm64_macho(self):
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "bad.cpp")
            dll = os.path.join(td, "bad.dylib")
            with open(src, "w", encoding="utf-8") as f:
                f.write(BAD_FUNCTION)
            build.build([src], dll, os.path.join(td, "obj"), opt="-O1", defs=build.BENCH_DEFS,
                        log=lambda *_: None)

            file_out = subprocess.check_output(["file", dll], text=True)
            archs = subprocess.check_output(["xcrun", "lipo", "-archs", dll], text=True).strip()
            otool_out = subprocess.check_output(["otool", "-hv", dll], text=True)

        self.assertIn("Mach-O 64-bit", file_out)
        self.assertIn("arm64", file_out)
        self.assertEqual("arm64", archs)
        self.assertIn("ARM64", otool_out)
        self.assertIn("DYLIB", otool_out)

    def test_sigsegv_inside_guest_call_returns_fault_and_process_survives(self):
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "bad.cpp")
            dll = os.path.join(td, "bad.dylib")
            with open(src, "w", encoding="utf-8") as f:
                f.write(BAD_FUNCTION)
            build.build([src], dll, os.path.join(td, "obj"), opt="-O1", defs=build.BENCH_DEFS,
                        log=lambda *_: None)
            child = textwrap.dedent(
                """
                import ctypes, sys
                d = ctypes.CDLL(sys.argv[1])
                d.recomp_call.restype = ctypes.c_int
                d.recomp_call.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
                d.recomp_last_error.restype = ctypes.c_char_p
                state = ctypes.create_string_buffer(864)
                st_bad = d.recomp_call(state, 0x1000)
                msg = d.recomp_last_error().decode('utf-8', 'replace')
                st_good = d.recomp_call(state, 0x2000)
                print(f"{st_bad}|{st_good}|{msg}")
                """
            )
            r = subprocess.run([sys.executable, "-c", child, dll], capture_output=True, text=True)
            self.assertEqual(0, r.returncode, r.stderr)
            first = r.stdout.strip().split("|")
            self.assertEqual("7", first[0], r.stdout)   # ST_FAULT
            self.assertEqual("0", first[1], r.stdout)   # une faute n'empoisonne pas les appels suivants
            self.assertIn("0x1", first[2], r.stdout)


if __name__ == "__main__":
    unittest.main()
