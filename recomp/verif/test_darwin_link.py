#!/usr/bin/env python3
"""Darwin/ARM64 host-runtime link regression tests.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_link.py

These tests exercise link.py's real control flow with a narrow fake runtime/object
tree. Compilation and process execution are intercepted at the module boundary so
the wiring regression is fast and does not require a built SDK module. The assertions
are about the Darwin contract: Apple Silicon compile/link target flags, translated
guest-memory defines, no Windows resource/linker inputs, and SDL3 discovery.
"""

import os
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
RECOMP = os.path.dirname(HERE)
sys.path.insert(0, RECOMP)

import link  # noqa: E402


@unittest.skipUnless(sys.platform == "darwin", "Darwin-only host-runtime link")
class DarwinLinkTest(unittest.TestCase):
    def run_fake_link(self, td):
        root = Path(td)
        runtime = root / "runtime"
        osdir = runtime / "os"
        osdir.mkdir(parents=True)
        (runtime / "runtime.cpp").write_text("// fake runtime\n", encoding="utf-8")
        (runtime / "fp.cpp").write_text("// fake fp\n", encoding="utf-8")
        for name in ("host_main.cpp", "memory.cpp", "kernel.cpp", "vk_render.cpp"):
            (osdir / name).write_text("// fake os runtime\n", encoding="utf-8")

        full = root / "full"
        sdk = full / "sdk"
        (osdir / "menu_imconfig.h").write_text("// fake imgui config\n", encoding="utf-8")
        sdk.mkdir(parents=True)
        sdk_obj = sdk / "f_fake-sdk.o"
        sdk_obj.write_bytes(b"fake sdk object")
        (sdk / "objs.txt").write_text(str(sdk_obj) + "\n", encoding="utf-8")

        fake_cxx = root / "fake-clang++"
        fake_cxx.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
        fake_cxx.chmod(0o755)
        out = full / "recomp_main"

        compiles = []
        commands = []

        def fake_compile(cxx, src, obj, flags):
            compiles.append({"cxx": cxx, "src": src, "obj": obj, "flags": list(flags)})
            Path(obj).parent.mkdir(parents=True, exist_ok=True)
            Path(obj).write_bytes(b"fake object")
            return obj, None

        def fake_run(cmd, *args, **kwargs):
            cmd = [str(x) for x in cmd]
            commands.append(cmd)
            if "-o" in cmd:
                output = Path(cmd[cmd.index("-o") + 1])
                output.parent.mkdir(parents=True, exist_ok=True)
                output.write_bytes(b"fake linked output")
            return SimpleNamespace(returncode=0, stdout="", stderr="")

        env = {
            "RECOMP_CXX": str(fake_cxx),
            "RECOMP_MACOS_SDK": "/tmp/MacOSX.sdk",
            "RECOMP_MACOS_DEPLOYMENT": "14.0",
        }
        argv = ["link.py", "--modules", "sdk", "--out", str(out)]
        with mock.patch.multiple(link, FULL=str(full), IMGUI_SOURCES=[]), \
             mock.patch.object(link.build, "RUNTIME", str(runtime)), \
             mock.patch.object(link.build, "compile_one", side_effect=fake_compile), \
             mock.patch.object(link.subprocess, "run", side_effect=fake_run), \
             mock.patch.object(sys, "argv", argv), \
             mock.patch.dict(os.environ, env, clear=False):
            link.main()

        link_commands = [cmd for cmd in commands if cmd and cmd[0] == str(fake_cxx)]
        return {
            "compiles": compiles,
            "commands": commands,
            "link_commands": link_commands,
            "out": out,
            "full": full,
            "sdk_obj": sdk_obj,
            "fake_cxx": str(fake_cxx),
        }

    def test_runtime_compilation_uses_darwin_clang_and_apple_silicon_target(self):
        with tempfile.TemporaryDirectory() as td:
            result = self.run_fake_link(td)
        self.assertGreaterEqual(len(result["compiles"]), 6, "runtime.cpp, fp.cpp and os/*.cpp must be compiled")
        for item in result["compiles"]:
            with self.subTest(src=item["src"]):
                self.assertEqual(result["fake_cxx"], item["cxx"])
                flags = item["flags"]
                joined = " ".join(flags)
                self.assertIn("-arch", flags)
                self.assertIn("arm64", flags)
                self.assertIn("-mcpu=apple-m2", flags)
                self.assertTrue(any(f.startswith("-mmacosx-version-min=") for f in flags), flags)
                self.assertIn("-isysroot", flags)
                self.assertIn("-DRECOMP_MEM_OFFSET=0x1000000000", flags)
                self.assertNotIn("-D_WIN32_WINNT=0x0A00", flags)
                self.assertNotIn("-DWINVER=0x0A00", flags)
                self.assertNotIn("-Wa,-muse-unaligned-vector-move", flags)
                self.assertNotIn("-march=x86-64", joined)
                self.assertNotIn("-mcx16", joined)

    def test_link_command_targets_macho_arm64_and_not_windows(self):
        with tempfile.TemporaryDirectory() as td:
            result = self.run_fake_link(td)
        self.assertTrue(result["link_commands"], "no link command used the Darwin compiler")
        cmd = result["link_commands"][-1]
        joined = " ".join(cmd)
        self.assertIn("-arch", cmd)
        self.assertIn("arm64", cmd)
        self.assertIn("-mcpu=apple-m2", cmd)
        self.assertTrue(any(x.startswith("-mmacosx-version-min=") for x in cmd), cmd)
        for forbidden in (
            "-static",
            "-static-libgcc",
            "-static-libstdc++",
            "-lwinmm",
            "-lgdi32",
            "-luser32",
            "-lole32",
            "-lmfplat",
            "-lmfreadwrite",
            "-lmfuuid",
            "-Wl,--disable-high-entropy-va",
        ):
            self.assertNotIn(forbidden, cmd)
        self.assertNotIn(".exe", os.path.basename(joined))

    def test_link_does_not_invoke_windows_resource_compiler_on_darwin(self):
        with tempfile.TemporaryDirectory() as td:
            result = self.run_fake_link(td)
        windres = [cmd for cmd in result["commands"] if cmd and os.path.basename(cmd[0]) == "windres"]
        self.assertEqual([], windres, "Darwin Mach-O output must not embed a Windows VERSIONINFO/icon resource")

    def test_link_discovers_sdl3_for_the_host_runtime(self):
        with tempfile.TemporaryDirectory() as td:
            result = self.run_fake_link(td)
        self.assertTrue(result["link_commands"], "no link command used the Darwin compiler")
        cmd = result["link_commands"][-1]
        self.assertTrue(
            "-lSDL3" in cmd or any(x.endswith("libSDL3.dylib") for x in cmd),
            "runtime os objects use SDL3; the Darwin link must discover and link it explicitly: " + " ".join(cmd),
        )

    def test_module_and_runtime_objects_reach_the_linker(self):
        with tempfile.TemporaryDirectory() as td:
            result = self.run_fake_link(td)
            rsp = result["full"] / "link.rsp"
            self.assertTrue(rsp.exists(), "link.rsp was not written")
            entries = rsp.read_text(encoding="utf-8")
            self.assertIn(str(result["sdk_obj"]), entries)
            self.assertIn("host_main.o", entries)
            self.assertIn("memory.o", entries)
            self.assertIn("kernel.o", entries)
            self.assertIn("vk_render.o", entries)
            self.assertTrue(result["out"].exists(), "fake link output was not moved into place")


if __name__ == "__main__":
    unittest.main()
