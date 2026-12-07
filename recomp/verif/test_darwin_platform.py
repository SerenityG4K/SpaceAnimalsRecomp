#!/usr/bin/env python3
"""Regression tests for the Darwin/ARM64 build platform.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_platform.py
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


@unittest.skipUnless(sys.platform == "darwin", "Darwin-only port layer")
class DarwinPlatformTest(unittest.TestCase):
    def test_platform_identity_and_executable_suffix(self):
        self.assertTrue(plateforme.DARWIN)
        self.assertFalse(plateforme.LINUX)
        self.assertEqual("", plateforme.EXE)

    def test_darwin_target_flags_are_apple_silicon_not_x86(self):
        flags = plateforme.cible_darwin(build.compilateur_genere()[0])
        self.assertIn("-arch", flags)
        self.assertIn("arm64", flags)
        self.assertIn("-mcpu=apple-m2", flags)
        self.assertTrue(any(f.startswith("-mmacosx-version-min=") for f in flags), flags)
        self.assertIn("-isysroot", flags)
        sdk = flags[flags.index("-isysroot") + 1]
        self.assertTrue(sdk.endswith(".sdk"), sdk)
        joined = " ".join(flags)
        self.assertNotIn("x86_64", joined)
        self.assertNotIn("-mcx16", joined)
        self.assertNotIn("-march=x86-64", joined)

    def test_generated_code_compiler_is_darwin_clang(self):
        cxx, nom, flags = build.compilateur_genere()
        self.assertEqual("clang", nom)
        self.assertTrue(os.path.exists(cxx), cxx)
        self.assertIn("clang++", os.path.basename(cxx))
        self.assertIn("-arch", flags)
        self.assertIn("arm64", flags)
        self.assertIn("-mcpu=apple-m2", flags)
        self.assertTrue(any(f.endswith("clang_compat.h") for f in flags), flags)

    def test_generated_base_flags_do_not_target_x86(self):
        joined = " ".join(build.BASE_FLAGS)
        self.assertNotIn("-mcx16", joined)
        self.assertNotIn("-march=x86-64", joined)

    def test_compiler_environment_is_part_of_object_cache_identity(self):
        cxx, _, flags = build.compilateur_genere()
        identite = build.environnement_compilation(cxx, flags)
        self.assertIsInstance(identite, bytes)
        self.assertGreater(len(identite), 32)
        self.assertEqual(identite, build.environnement_compilation(cxx, list(flags)))

    def test_memory_probe_reports_positive_ram(self):
        ram, validable = plateforme.memoire_libre()
        self.assertGreater(ram, 1.0)
        self.assertGreaterEqual(validable, ram)

    def test_apple_clang_compiles_a_mach_o_arm64_object(self):
        cxx, nom, propres = build.compilateur_genere()
        self.assertEqual("clang", nom)
        flags = build.BASE_FLAGS + ["-O2"] + propres
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "probe.cpp")
            obj = os.path.join(td, "probe.o")
            with open(src, "w", encoding="utf-8") as f:
                f.write("extern \"C\" int probe() { return 42; }\n")
            out, err = build.compile_one(cxx, src, obj, flags)
            self.assertIsNone(err, err)
            self.assertEqual(obj, out)
            description = subprocess.check_output(["file", obj], text=True)
            self.assertIn("Mach-O", description)
            self.assertIn("arm64", description)


if __name__ == "__main__":
    unittest.main()
