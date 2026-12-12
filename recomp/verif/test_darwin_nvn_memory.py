#!/usr/bin/env python3
"""Exercise NVN's guest-memory boundary with only translated memory mapped."""

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

RECOMP = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(RECOMP))
import build  # noqa: E402
import plateforme  # noqa: E402

PROBE = r'''
#include "nvn.h"
#include <cstdio>
#include <sys/mman.h>

namespace hos::nvn { std::atomic<uint32_t> g_obj_id{7}; }

int main(int argc, char** argv) {
    using namespace hos::nvn;
    static_assert(RECOMP_MEM_OFFSET != 0);
    constexpr uint64_t guest = hos::STACK_BASE + 0x10000;
    auto* backing = reinterpret_cast<uint8_t*>(guest + RECOMP_MEM_OFFSET);
    if (mmap(backing, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) != backing) {
        std::fputs("unable to map translated guest page\n", stderr);
        return 1;
    }
    if (argc != 2) return 2;
    const std::string mode = argv[1];
    if (mode == "pointer") {
        if (P<uint8_t>(0) != nullptr || P<uint8_t>(guest + 0x60) != backing + 0x60) return 3;
        *P<uint8_t>(guest + 0x60) = 42;
        return backing[0x60] == 42 ? 0 : 4;
    }
    if (mode == "string") {
        std::memcpy(backing + 0x40, "NVN", 4);
        if (S(guest + 0x40) != reinterpret_cast<char*>(backing + 0x40)) return 5;
        return std::strcmp(S(guest + 0x40), "NVN") == 0 && std::strcmp(S(0), "(null)") == 0 ? 0 : 6;
    }
    if (mode == "object-read") {
        const uint64_t tag = 0x4e56483100000017ull;
        std::memcpy(backing, &tag, sizeof tag);
        return obj_key(guest) == 0x8000000000000017ull && obj_key(guest + 8) == guest + 8
            && obj_key(0) == 0 ? 0 : 7;
    }
    if (mode == "object-write") {
        const uint64_t key = obj_new(guest);
        uint64_t tag;
        std::memcpy(&tag, backing, sizeof tag);
        return key == 0x8000000000000007ull && tag == 0x4e56483100000007ull ? 0 : 8;
    }
    return 2;
}
'''


@unittest.skipUnless(sys.platform == "darwin", "Darwin NVN guest-memory offset")
class DarwinNvnMemoryTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        td = tempfile.TemporaryDirectory()
        cls.addClassCleanup(td.cleanup)
        cls.probe = str(Path(td.name) / "nvn_memory_probe")
        cxx = plateforme.clang_cxx_darwin()
        cmd = [cxx, *build.BASE_FLAGS, *plateforme.cible_darwin(cxx), "-O1",
               "-I" + str(RECOMP / "runtime" / "os"), "-x", "c++", "-", "-o", cls.probe]
        result = subprocess.run(cmd, input=PROBE, text=True, capture_output=True, timeout=30)
        if result.returncode:
            raise RuntimeError(f"unable to compile NVN probe:\n{result.stderr}")

    def run_probe(self, mode):
        result = subprocess.run([self.probe, mode], text=True, capture_output=True, timeout=8)
        self.assertEqual(result.returncode, 0, f"{mode}: {result.stderr}")

    def test_guest_pointer_write_reaches_translated_backing(self):
        self.run_probe("pointer")

    def test_guest_string_read_reaches_translated_backing(self):
        self.run_probe("string")

    def test_object_lookup_preserves_tagged_key_and_canonical_fallback(self):
        self.run_probe("object-read")

    def test_object_initialization_writes_tag_to_translated_backing(self):
        self.run_probe("object-write")


if __name__ == "__main__":
    unittest.main()
