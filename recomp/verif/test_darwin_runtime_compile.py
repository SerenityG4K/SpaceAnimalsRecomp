#!/usr/bin/env python3
"""Compile production host-runtime translation units on Darwin.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_runtime_compile.py

Unlike the behavioral probes, these tests compile the real files with the same
Apple Silicon target shape used by link.py. Objects go under recomp/build/, so
compile_one's content-keyed cache keeps repeat runs fast while the first run
remains a real compiler check.
"""
import os
import subprocess
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
RECOMP = os.path.dirname(HERE)
sys.path.insert(0, RECOMP)

import build  # noqa: E402
import link  # noqa: E402
import plateforme  # noqa: E402


def darwin_runtime_compile_flags():
    cxx = plateforme.clang_cxx_darwin()
    inc, _ = plateforme.sdl3()
    flags = build.BASE_FLAGS + ["-O1", "-g1", "-Wall", "-Wno-unused-function",
                                "-I" + os.path.join(build.RUNTIME, "third_party"),
                                *plateforme.cible_darwin(cxx)] + link.IMGUI_FLAGS
    if inc:
        flags.append("-I" + inc)
    return cxx, flags


@unittest.skipUnless(sys.platform == "darwin", "Darwin-only host-runtime compile")
class DarwinRuntimeCompileTest(unittest.TestCase):
    def compile_os_file(self, basename):
        cxx, flags = darwin_runtime_compile_flags()
        src = os.path.join(build.RUNTIME, "os", basename)
        objdir = os.path.join(RECOMP, "build", "verif-rt")
        os.makedirs(objdir, exist_ok=True)
        obj = os.path.join(objdir, os.path.splitext(basename)[0] + ".o")
        out, err = build.compile_one(cxx, src, obj, flags)
        self.assertEqual(obj, out)
        self.assertIsNone(err, err)

    def test_vk_render_compiles_for_darwin_arm64(self):
        self.compile_os_file("vk_render.cpp")

    def test_host_main_compiles_for_darwin_arm64(self):
        self.compile_os_file("host_main.cpp")


    def test_svc_fs_compiles_for_darwin_arm64(self):
        self.compile_os_file("svc_fs.cpp")

    def test_memcmp_compiles_for_darwin_arm64(self):
        self.compile_os_file("memcmp_linux.cpp")

    def test_input_compiles_for_darwin_arm64(self):
        self.compile_os_file("input.cpp")

    def test_memcmp_override_is_excluded_on_darwin(self):
        # MACOS-PORT-PLAN gate 2: use the system memcmp on Darwin until profiling proves otherwise.
        self.compile_os_file("memcmp_linux.cpp")
        obj = os.path.join(RECOMP, "build", "verif-rt", "memcmp_linux.o")
        r = subprocess.run(["nm", "-g", obj], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        symbols = {line.split()[-1] for line in r.stdout.splitlines() if line.split()}
        self.assertNotIn("_memcmp", symbols)
        self.assertNotIn("_bcmp", symbols)


if __name__ == "__main__":
    unittest.main()
