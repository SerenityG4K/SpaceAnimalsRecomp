#!/usr/bin/env python3
"""Darwin loader guest-memory regression tests.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_loader.py
"""
import os
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
RECOMP = os.path.dirname(HERE)
sys.path.insert(0, RECOMP)

import build  # noqa: E402
import plateforme  # noqa: E402

LOADER_PROBE = r'''
#include "hos.h"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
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
std::string native_name(uint64_t) { return "probe"; }
uint64_t register_native(const char*, RecompFn) { return NATIVE_BASE; }

// Chargeur seul : la mémoire invitée est ici une projection POSIX minimale à l'adresse hôte
// translatée. Le chargeur en test doit la toucher par son adresse canonique.
bool mem_commit(uint64_t addr, uint64_t size) {
    void* want = guest_ptr<void>(addr);
    void* p = mmap(want, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == want;
}
void mem_set(uint64_t, uint64_t, uint32_t, uint32_t, uint32_t) {}
}  // namespace hos

using namespace hos;

static int check(bool ok, const char* nom) {
    if (!ok) std::fprintf(stderr, "FAIL %s\n", nom);
    return ok ? 0 : 1;
}

int main(int argc, char** argv) {
    if (argc != 2) return 64;
    load_modules(argv[1]);
    constexpr uint64_t base = 0x7100000000ull;
    int erreurs = 0;
    erreurs += check(g_modules.size() == 1, "one module loaded");
    if (!erreurs) {
        const Module& m = g_modules[0];
        erreurs += check(m.base == base, "module base remains canonical");
        erreurs += check(find_export("probe_export") == base + 0x20, "export scanned through guest memory");
        erreurs += check(*guest_ptr<uint64_t>(base + 0x200) == base + 0x30,
                         "R_RELATIVE relocation written through guest memory");
        bool bss_zero = true;
        for (uint64_t a = base + 0x300; a < base + 0x310; a++)
            bss_zero &= *guest_ptr<uint8_t>(a) == 0;
        erreurs += check(bss_zero, "BSS cleared through guest memory");
        erreurs += check(std::memcmp(guest_ptr<void>(base + 0x100), "MOD0", 4) == 0,
                         "module image copied into translated guest memory");
    }
    return erreurs ? 1 : 0;
}
'''


def make_module(path):
    data = bytearray(0x400)
    # L'en-tête factice pointe vers MOD0 à 0x100. Les sections factices sont disjointes :
    # symtab 0x40..0xa0, strtab 0xa0..0xc0, RELA 0xc0..0xd8, dynamic 0x180..0x1e0.
    struct.pack_into("<I", data, 0x04, 0x100)

    def sym(name, info, other, shndx, value, size):
        return struct.pack("<IBBHQQ", name, info, other, shndx, value, size)

    symtab = (
        sym(0, 0, 0, 0, 0, 0) +
        sym(1, 0x12, 0, 1, 0x20, 0) +  # probe_export, global, défini à +0x20
        sym(0, 0, 0, 0, 0, 0) +
        sym(0, 0, 0, 0, 0, 0)
    )
    data[0x40:0x40 + len(symtab)] = symtab
    strings = b"\0probe_export\0"
    data[0xA0:0xA0 + len(strings)] = strings
    # Une relocation relative écrit base+0x30 à l'offset invité 0x200.
    data[0xC0:0xC0 + 24] = struct.pack("<QQq", 0x200, 1027, 0x30)

    data[0x100:0x104] = b"MOD0"
    struct.pack_into("<i", data, 0x104, 0x80)    # dynamic = mod0 + 0x80 = 0x180
    struct.pack_into("<i", data, 0x108, 0x200)   # bss_off = mod0 + 0x200 = 0x300
    struct.pack_into("<i", data, 0x10c, 0x210)   # bss_end = mod0 + 0x210 = 0x310

    DT_STRTAB, DT_SYMTAB, DT_RELA, DT_RELASZ, DT_STRSZ, DT_SYMENT, DT_NULL = 5, 6, 7, 8, 10, 11, 0
    entries = [
        (DT_SYMTAB, 0x40),
        (DT_STRTAB, 0xA0),
        (DT_SYMENT, 24),
        (DT_STRSZ, len(strings)),
        (DT_RELA, 0xC0),
        (DT_RELASZ, 24),
        (DT_NULL, 0),
    ]
    for i, (tag, val) in enumerate(entries):
        struct.pack_into("<qQ", data, 0x180 + i * 16, tag, val)

    data[0x300:0x310] = b"\x5a" * 0x10
    with open(path, "wb") as f:
        f.write(data)


@unittest.skipUnless(sys.platform == "darwin", "Darwin-only loader runtime")
class DarwinLoaderTest(unittest.TestCase):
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
        probe_cpp = os.path.join(td, "loader_probe.cpp")
        with open(probe_cpp, "w", encoding="utf-8") as f:
            f.write(LOADER_PROBE)
        objs = []
        for nom_obj, src in [
            ("loader", os.path.join(build.RUNTIME, "os", "loader.cpp")),
            ("probe", probe_cpp),
        ]:
            obj = os.path.join(td, nom_obj + ".o")
            r = subprocess.run([cxx, *common, "-c", src, "-o", obj], capture_output=True, text=True)
            if r.returncode:
                raise RuntimeError(f"compile {nom_obj} failed:\n{r.stderr}")
            objs.append(obj)
        exe = os.path.join(td, "loader_probe")
        r = subprocess.run([cxx, *target, "-o", exe, *objs], capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError(f"link loader probe failed:\n{r.stderr}")
        return exe

    def test_load_modules_copies_scans_zeroes_and_relocates_translated_guest_memory(self):
        with tempfile.TemporaryDirectory() as td:
            image = os.path.join(td, "probe_module.bin")
            manifest = os.path.join(td, "manifest.txt")
            make_module(image)
            with open(manifest, "w", encoding="utf-8") as f:
                f.write(f"probe 0x7100000000 0x1000 0x1000 0x1000 {image}\n")
            r = subprocess.run([self.probe_exe, manifest], capture_output=True, text=True, timeout=8)
            self.assertEqual(0, r.returncode,
                             f"loader probe exited {r.returncode}\nstdout:\n{r.stdout}\nstderr:\n{r.stderr}")


if __name__ == "__main__":
    unittest.main()
