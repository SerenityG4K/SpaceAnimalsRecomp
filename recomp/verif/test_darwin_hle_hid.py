#!/usr/bin/env python3
"""Check that native HID handlers read the guest rumble ABI without using a device."""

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
#include "svc_hid.cpp"
#include <cstdio>
#include <sys/mman.h>

namespace hos {
void register_service(const std::string&, ServiceFactory) {}
static int calls = 0, seen_side = -1;
static float seen_values[4] = {};
void host_set_vibration(int side, float a, float b, float c, float d) {
    ++calls;
    seen_side = side;
    seen_values[0] = a; seen_values[1] = b; seen_values[2] = c; seen_values[3] = d;
}
}

int main(int argc, char** argv) {
    using namespace hos;
    static_assert(RECOMP_MEM_OFFSET != 0);
    constexpr uint64_t guest = STACK_BASE + 0x10000;
    auto* bytes = reinterpret_cast<uint8_t*>(guest + RECOMP_MEM_OFFSET);
    if (mmap(bytes, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) != bytes) {
        std::fputs("unable to map HID guest backing\n", stderr);
        return 1;
    }
    if (argc != 2) return 2;
    const std::string mode = argv[1];
    CPUState cpu{};
    cpu.x[0] = guest;
    cpu.x[1] = guest + 0x40;
    if (mode == "null") {
        cpu.x[0] = 0;
        send_vibration_value(&cpu);
        cpu.x[0] = guest;
        cpu.x[1] = 0;
        send_vibration_value(&cpu);
        return calls == 0 ? 0 : 3;
    }
    if (mode != "mapped") return 2;
    const float values[] = {0.25f, 120.0f, 0.5f, 350.0f};
    memcpy(bytes + 0x40, values, sizeof values);
    for (int side = 0; side < 2; ++side) {
        bytes[2] = static_cast<uint8_t>(side);
        send_vibration_value(&cpu);
        if (calls != side + 1 || seen_side != side || memcmp(values, seen_values, sizeof values)) return 4;
    }
    return 0;
}
'''


@unittest.skipUnless(sys.platform == "darwin", "Darwin HID guest-memory offset")
class DarwinHleHidTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        td = tempfile.TemporaryDirectory()
        cls.addClassCleanup(td.cleanup)
        cls.probe = str(Path(td.name) / "hle_hid_probe")
        cxx = plateforme.clang_cxx_darwin()
        cmd = [cxx, *build.BASE_FLAGS, *plateforme.cible_darwin(cxx), "-O2", "-Wl,-dead_strip",
               "-I" + str(RECOMP / "runtime" / "os"), "-x", "c++", "-", "-o", cls.probe]
        result = subprocess.run(cmd, input=PROBE, text=True, capture_output=True, timeout=30)
        if result.returncode:
            raise RuntimeError(f"unable to compile HID probe:\n{result.stderr}")

    def run_probe(self, mode):
        result = subprocess.run([self.probe, mode], text=True, capture_output=True, timeout=8)
        self.assertEqual(0, result.returncode, f"{mode}: {result.stderr}")

    def test_guest_rumble_reaches_the_host_with_side_and_frequency_values(self):
        self.run_probe("mapped")

    def test_null_guest_handle_or_value_does_not_reach_the_host(self):
        self.run_probe("null")


if __name__ == "__main__":
    unittest.main()
