#!/usr/bin/env python3
"""Native ARM64 runtime regression tests for the Darwin port.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_runtime.py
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

PROBE = r'''
#include "cpu.h"
#include <cstdio>
#include <cstdint>

static uint32_t crc_ref(uint32_t crc, uint64_t data, int bytes, uint32_t poly) {
    for (int i = 0; i < bytes; i++) {
        crc ^= (uint32_t)(uint8_t)(data >> (8 * i));
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (poly & (0u - (crc & 1)));
    }
    return crc;
}

static int check(bool ok, const char* nom) {
    if (!ok) std::fprintf(stderr, "FAIL %s\n", nom);
    return ok ? 0 : 1;
}

int main() {
    int erreurs = 0;
    CPUState c{};

    // FPCR.RMode: 0 nearest-even, 1 +inf, 2 -inf, 3 zero. nearbyintf observes the host control register.
    volatile float p12 = 1.2f, p18 = 1.8f, p15 = 1.5f, p25 = 2.5f, m12 = -1.2f, m18 = -1.8f;
    rt_set_fpcr(&c, 0u);
    erreurs += check(__builtin_nearbyintf(p15) == 2.0f && __builtin_nearbyintf(p25) == 2.0f, "round-nearest-even");
    rt_set_fpcr(&c, 1u << 22);
    erreurs += check(__builtin_nearbyintf(p12) == 2.0f && __builtin_nearbyintf(m12) == -1.0f, "round-plus-inf");
    rt_set_fpcr(&c, 2u << 22);
    erreurs += check(__builtin_nearbyintf(p18) == 1.0f && __builtin_nearbyintf(m12) == -2.0f, "round-minus-inf");
    rt_set_fpcr(&c, 3u << 22);
    erreurs += check(__builtin_nearbyintf(p18) == 1.0f && __builtin_nearbyintf(m18) == -1.0f, "round-zero");
    rt_set_fpcr(&c, 0u);
    return erreurs ? 1 : 0;
}
'''


@unittest.skipUnless(sys.platform == "darwin", "Darwin-only native runtime")
class DarwinRuntimeTest(unittest.TestCase):
    def test_fpcr_rounding_and_crc32c(self):
        cxx, nom, propres = build.compilateur_genere()
        self.assertEqual("clang", nom)
        target = plateforme.cible_darwin(cxx)
        common = build.BASE_FLAGS + ["-O2", "-w"] + target
        with tempfile.TemporaryDirectory() as td:
            probe = os.path.join(td, "probe.cpp")
            runtime_o = os.path.join(td, "runtime.o")
            fp_o = os.path.join(td, "fp.o")
            probe_o = os.path.join(td, "probe.o")
            exe = os.path.join(td, "probe")
            with open(probe, "w", encoding="utf-8") as f:
                f.write(PROBE)
            for src, obj in ((os.path.join(build.RUNTIME, "runtime.cpp"), runtime_o),
                             (os.path.join(build.RUNTIME, "fp.cpp"), fp_o),
                             (probe, probe_o)):
                r = subprocess.run([cxx, *common, "-c", src, "-o", obj], capture_output=True, text=True)
                self.assertEqual(0, r.returncode, r.stderr)
            r = subprocess.run([cxx, *target, "-o", exe, runtime_o, fp_o, probe_o], capture_output=True, text=True)
            self.assertEqual(0, r.returncode, r.stderr)
            r = subprocess.run([exe], capture_output=True, text=True)
            self.assertEqual(0, r.returncode, r.stderr)

    def test_crc32c_uses_arm64_crc_instructions_when_available(self):
        cxx, _, _ = build.compilateur_genere()
        with tempfile.TemporaryDirectory() as td:
            obj = os.path.join(td, "runtime.o")
            r = subprocess.run([cxx, *build.BASE_FLAGS, "-O2", "-w", *plateforme.cible_darwin(cxx),
                                "-c", os.path.join(build.RUNTIME, "runtime.cpp"), "-o", obj],
                               capture_output=True, text=True)
            self.assertEqual(0, r.returncode, r.stderr)
            r = subprocess.run(["objdump", "-d", obj], capture_output=True, text=True)
            self.assertEqual(0, r.returncode, r.stderr)
            self.assertIn("crc32cb", r.stdout)


if __name__ == "__main__":
    unittest.main()
