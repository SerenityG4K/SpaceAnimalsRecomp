#!/usr/bin/env python3
"""Exercise the production Vulkan preflight with a locally linked arm64 binary.

Set RECOMP_VK_TEST_EXE to the absolute path to recomp_main. The windowless
precompile worker does not need a game image, display, or existing shader cache.
"""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest


EXE = os.environ.get("RECOMP_VK_TEST_EXE")


@unittest.skipUnless(sys.platform == "darwin" and EXE, "requires RECOMP_VK_TEST_EXE on Darwin")
class DarwinVulkanPreflightTest(unittest.TestCase):
    def test_windowless_worker_reports_the_actual_device_contract(self):
        exe = Path(EXE)
        self.assertTrue(exe.is_absolute() and exe.is_file(), exe)
        # The runtime looks for settings and shader caches beside its executable.
        # Keep the test isolated even on devices which pass the preflight.
        with tempfile.TemporaryDirectory(prefix="recomp-vk-preflight-", dir=exe.parent) as work:
            isolated_exe = Path(work) / exe.name
            os.link(exe.resolve(), isolated_exe)
            log = Path(work) / "precompile.log"
            env = dict(os.environ, RECOMP_PRECOMPILE_ENFANT="1", MVK_CONFIG_LOG_LEVEL="1")
            proc = subprocess.run([isolated_exe, "--precompile", "--log", log], cwd=work, env=env,
                                  text=True, capture_output=True, timeout=10)
            text = log.read_text(encoding="utf-8", errors="replace")
        records = [json.loads(line.split("] ", 2)[-1]) for line in text.splitlines()
                   if re.search(r"\[vkcap\s*\] \{", line)]
        self.assertTrue(records, text + proc.stderr)
        results = [r for r in records if r["kind"] == "result"]
        self.assertEqual(len(results), 1)
        kinds = {r["kind"] for r in records}
        self.assertTrue({"device", "extension", "feature", "limit", "format"} <= kinds)
        features = {r["name"]: r for r in records if r["kind"] == "feature"}
        self.assertEqual(features["shaderBufferInt64Atomics"]["need"], 0)
        self.assertEqual(features["shaderInt64"]["need"], 1)
        self.assertEqual(features["bufferDeviceAddress"]["need"], 1)
        # Coherent buffer-reference LDG/STG/ATOMG output declares VulkanMemoryModel.
        self.assertIn("vulkanMemoryModel", features)
        self.assertEqual(features["vulkanMemoryModel"]["need"], 1)
        self.assertEqual(features["nullDescriptor"]["need"], 0)
        # robustness2 is no longer required: constant-bank out-of-range reads are bounded
        # shader-side (glsl.py guard on the pushed bank sizes), never beyond the descriptor.
        self.assertEqual(features["robustBufferAccess2"]["need"], 0)
        # robustBufferAccess2 stays unrequested (covered shader-side), but
        # robustImageAccess2 is available on MoltenVK and requested again: image
        # accesses outside the bound image are then defined instead of unguarded.
        self.assertEqual(features["robustImageAccess2"]["need"], 1)
        self.assertTrue(any(r["kind"] == "limit" and r["name"] == "samplersPerStage"
                            for r in records))
        failures = [r for r in records if r.get("status") == "FAIL" and r["kind"] != "result"]
        self.assertEqual(results[0]["failures"], len(failures))
        for row in (r for r in records if r["kind"] == "limit"):
            self.assertEqual(row["status"] == "FAIL", row["need"] > row["have"], row)
        limits = {r["name"]: r for r in records if r["kind"] == "limit"}
        # The vertex and fragment layouts each retain all 31 NVN constant banks,
        # but must not charge both layouts to the same stage.
        self.assertEqual(limits["bankUniformBuffersPerStage"]["need"], 31)
        self.assertEqual(limits["bankUniformBuffersPerPipeline"]["need"], 62)
        if failures:
            self.assertEqual(results[0]["status"], "FAIL")
            self.assertEqual(proc.returncode, 1)
            self.assertNotIn("vkCreateDevice", text + proc.stderr)
        else:
            self.assertIn(results[0]["status"], {"REQUIRED_PASS", "DEGRADED"})
        self.assertNotIn("SDL Vulkan surface created", text)


if __name__ == "__main__":
    unittest.main()
