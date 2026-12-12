#!/usr/bin/env python3
"""Guest sampler ids must translate through the compact table, never index SMP directly.

Metal argument buffers expose at most ~996 samplers per stage, fewer than the 4096
guest ids (12 bits). The runtime assigns compact slots once per deduplicated VkSampler
object and writes the translation table smt (binding 7); shaders read it per sample.
These tests pin the emission: every sampler index goes through smt[...], the table
and array declarations appear together, and the chained indexing compiles through
glslang for a real translated game shader.
"""
import os
import re
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
RECOMP = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(RECOMP, "shaders"))

import glsl  # noqa: E402
import nvshader  # noqa: E402

DUMP = os.path.join(RECOMP, "build", "full", "shaders")
GLSLANG = os.path.join(RECOMP, "outils", "glslang", "bin", "glslangValidator")


class FakeStage:
    kind = "vert"
    cb1 = b""
    sph = b"\0" * 0x80
    insns_bytes = b""
    local_size = (1, 1, 1)
    name = "fake"


def emitter(kind="vert"):
    st = FakeStage()
    st.kind = kind
    e = glsl.Emitter(st)
    e.brx_cibles = {}
    return e


class SamplerRemapEmissionTest(unittest.TestCase):
    def test_bindless_form_indexes_through_the_table(self):
        e = emitter()
        tid, samp = e.tex_ids({}, "2D", "0x12345678u")
        self.assertEqual(samp, "SMP[nonuniformEXT(smt[0x12345678u >> 20])]")
        self.assertNotIn("0xfffffu", samp)

    def test_uniform_register_form_indexes_through_the_table(self):
        e = emitter()
        tid, samp = e.tex_ids({"ur": 5}, "2D", 0)
        self.assertEqual(samp, "SMP[nonuniformEXT(smt[UR6 & 0xfffu])]")

    def test_table_and_array_declared_together(self):
        e = emitter()
        e.uses.add("tex_2d")
        src = e.assemble(["    case 0u: R0 = 0u;"], False)
        self.assertIn("uniform sampler SMP[];", src)
        self.assertIn("readonly buffer SMTB { uint smt[]; };", src)
        self.assertIn("binding = 7", src)
        self.assertIn("binding = 8", src)

    def test_no_direct_guest_indexing_remains(self):
        e = emitter()
        for m, h in (({}, "0xdeadbeefu"), ({"ur": 0}, 0), ({"ur": 62}, 0)):
            for ty in ("1D", "2D", "3D", "Cube"):
                tid, samp = e.tex_ids(m, ty, h)
                inner = samp[len("SMP[nonuniformEXT("):-2]
                self.assertTrue(inner.startswith("smt["), samp)

    def test_texture_index_unchanged(self):
        # the remap must not touch texture indexing, only the sampler side
        e = emitter()
        tid, samp = e.tex_ids({}, "2D", "0x12345678u")
        self.assertEqual(tid, "T2D[nonuniformEXT(min(0x12345678u & 0xfffffu, 16383u))]")


@unittest.skipUnless(os.path.isdir(DUMP) and os.path.exists(GLSLANG), "requires the private shader dump and glslang")
class RealShaderRemapTest(unittest.TestCase):
    def test_translated_texture_shader_compiles_with_chained_indexing(self):
        stages = nvshader.load_dump(DUMP)
        picked = None
        for st in stages:
            if st.kind not in ("vert", "frag", "comp"):
                continue
            try:
                src, em = glsl.translate(st)
            except glsl.Unsupported:
                continue
            if "SMP[" in src:
                picked = (st, src)
                break
        self.assertIsNotNone(picked, "no dumped shader sampling through SMP")
        st, src = picked
        # every sampler index goes through the translation table; none indexes SMP directly
        direct = re.findall(r"SMP\[nonuniformEXT\((?!smt\[)", src)
        self.assertFalse(direct, "sampler indexed by a guest id directly, bypassing the table")
        chained = re.findall(r"SMP\[nonuniformEXT\(smt\[", src)
        self.assertTrue(chained, "expected chained sampler indexing through smt")
        self.assertIn("readonly buffer SMTB { uint smt[]; };", src)
        with tempfile.TemporaryDirectory(prefix="smpremap-") as work:
            ext = {"vert": "vert", "frag": "frag", "comp": "comp"}[st.kind]
            gl = os.path.join(work, "s." + ext + ".glsl")
            spv = os.path.join(work, "s.spv")
            with open(gl, "w", encoding="utf-8", newline="\n") as f:
                f.write(src)
            r = subprocess.run([GLSLANG, "-V", "--target-env", "vulkan1.3", "-S", ext, gl, "-o", spv],
                               capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, (r.stdout + r.stderr)[-2000:])


if __name__ == "__main__":
    unittest.main()
