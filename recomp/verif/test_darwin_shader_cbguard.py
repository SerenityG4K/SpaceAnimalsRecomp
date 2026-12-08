#!/usr/bin/env python3
"""Constant-bank out-of-range reads must yield zero without robustBufferAccess2.

MoltenVK exposes no VK_EXT_robustness2, and maxPerStageDescriptorUniformBuffers is
exactly the 31 slots the NVN bank layout already consumes, so the per-bank bound size
reaches the shader through push constants and every read is clamped and zero-selected
in the emitted GLSL:

  (off < cbsz<BANK> ? cb<S>_<BANK>.d[min(off, cbszm<BANK>)] : 0u)

OpSelect evaluates both sides, so the clamp — not the select — is what keeps the load
inside the descriptor range; a zero size loads element 0 of the always-written default
descriptor and selects 0. The fake-stage unit tests need no private data; the
integration test translates and compiles a real dumped shader when the private dump is
present.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_shader_cbguard.py
"""
import os
import re
import subprocess
import sys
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


def emitter(kind="vert", cb1=b""):
    st = FakeStage()
    st.kind = kind
    st.cb1 = cb1
    e = glsl.Emitter(st)
    e.brx_cibles = {}
    return e


def assemble(e):
    return e.assemble(["    case 0u: R0 = 0u;"], False)


PUSH_BLOCK = ("layout(push_constant, scalar) uniform CBS { layout(offset = 0) uint vsz[31];"
              " layout(offset = 128) uint fsz[31]; } cbs;")


class ConstantBankGuardEmissionTest(unittest.TestCase):
    def test_immediate_read_is_clamped_and_zero_selected(self):
        e = emitter()
        self.assertEqual(e.cb(5, "12u"), "((12u) < cbsz5 ? cb0_5.d[min((12u), cbszm5)] : 0u)")

    def test_dynamic_read_is_clamped_and_zero_selected(self):
        e = emitter()
        self.assertEqual(e.cb(24, "((UR4 + 256u) >> 2)"),
                         "((((UR4 + 256u) >> 2)) < cbsz24 ? cb0_24.d[min((((UR4 + 256u) >> 2)), cbszm24)] : 0u)")

    def test_fragment_reads_the_fragment_sizes(self):
        e = emitter("frag")
        self.assertEqual(e.cb(7, "8u"), "((8u) < cbsz7 ? cb1_7.d[min((8u), cbszm7)] : 0u)")

    def test_embedded_bank1_constants_stay_unguarded(self):
        e = emitter(cb1=b"\x01\x02\x03\x04" * 4)
        self.assertEqual(e.cb(1, "3u"), "CB1C[min(uint(3u), 3u)]")

    def test_push_constant_block_declared_once_with_explicit_offsets(self):
        e = emitter()
        e.cb(5, "12u")
        src = assemble(e)
        self.assertEqual(src.count(PUSH_BLOCK), 1, src[:1200])

    def test_per_bank_size_prologue_uses_the_stage_half(self):
        e = emitter()
        e.cb(5, "12u")
        e.cb(24, "3u")
        src = assemble(e)
        self.assertIn("uint cbsz5 = cbs.vsz[5], cbszm5 = max(cbsz5, 1u) - 1u;", src)
        self.assertIn("uint cbsz24 = cbs.vsz[24], cbszm24 = max(cbsz24, 1u) - 1u;", src)
        self.assertNotIn("cbs.fsz", src)

    def test_fragment_prologue_reads_the_fragment_half(self):
        e = emitter("frag")
        e.cb(7, "8u")
        src = assemble(e)
        self.assertIn("uint cbsz7 = cbs.fsz[7], cbszm7 = max(cbsz7, 1u) - 1u;", src)
        self.assertNotIn("cbs.vsz", src)

    def test_compute_prologue_reads_the_shared_half(self):
        e = emitter("comp")
        e.cb(0, "4u")
        src = assemble(e)
        self.assertIn("uint cbsz0 = cbs.vsz[0], cbszm0 = max(cbsz0, 1u) - 1u;", src)

    def test_no_bank_use_means_no_push_constant_block(self):
        e = emitter()
        src = assemble(e)
        self.assertNotIn("push_constant", src)

    def test_no_unguarded_bank_read_remains(self):
        e = emitter()
        e.cb(5, "12u")
        src = assemble(e)
        for m in re.finditer(r"cb0_\d+\.d\[([^\]]*)\]", src):
            self.assertTrue(m.group(1).startswith("min("), m.group(0))


def spv_scan(path):
    """SPIR-V facts the runtime contract depends on: uniform/push-constant variable presence
    and the byte offsets of the push constant struct members."""
    data = open(path, "rb").read()
    assert len(data) % 4 == 0 and len(data) > 20
    words = [int.from_bytes(data[i:i + 4], "little") for i in range(0, len(data), 4)]
    assert words[0] == 0x07230203
    uni = pc = False
    pc_var_type = pc_struct = None
    member_offsets = {}
    i = 5
    while i < len(words):
        first, wc = words[i], words[i] >> 16
        assert wc and wc <= len(words) - i
        op = first & 0xFFFF
        if op == 59 and wc >= 4:   # OpVariable
            uni |= words[i + 3] == 2
            if words[i + 3] == 9:
                pc = True
                pc_var_type = words[i + 1]
        elif op == 72 and wc >= 5 and words[i + 3] == 35:   # OpMemberDecorate Offset
            member_offsets[(words[i + 1], words[i + 2])] = words[i + 4]
        i += wc
    if pc_var_type is not None:
        i = 5
        while i < len(words):
            first, wc = words[i], words[i] >> 16
            if (first & 0xFFFF) == 32 and words[i + 1] == pc_var_type:   # OpTypePointer
                pc_struct = words[i + 3]
                break
            i += wc
    offsets = {m: o for (t, m), o in member_offsets.items() if t == pc_struct} if pc_struct else {}
    return uni, pc, offsets


@unittest.skipUnless(os.path.isdir(DUMP) and os.path.exists(GLSLANG), "requires the private shader dump and glslang")
class RealShaderGuardTest(unittest.TestCase):
    def test_translated_shader_compiles_with_guarded_reads_and_push_constants(self):
        stages = nvshader.load_dump(DUMP)
        e = None
        for st in stages:
            if st.kind not in ("vert", "frag", "comp"):
                continue
            cand = glsl.Emitter(st)
            cand.brx_cibles = {}
            # Pick a shader that really reads constant banks: translate fully, then check.
            try:
                src, em = glsl.translate(st)
            except glsl.Unsupported:
                continue
            if em.banks:
                e = (st, src, em)
                break
        self.assertIsNotNone(e, "no dumped shader with constant-bank reads")
        st, src, em = e
        self.assertIn(PUSH_BLOCK, src)
        for line in src.splitlines():
            for m in re.finditer(r"cb\d+_(\d+)\.d\[([^\]]*)\]", line):
                self.assertTrue(m.group(2).startswith("min("), m.group(0))
        import tempfile
        with tempfile.TemporaryDirectory(prefix="cbguard-") as work:
            ext = {"vert": "vert", "frag": "frag", "comp": "comp"}[st.kind]
            gl = os.path.join(work, "s." + ext + ".glsl")
            spv = os.path.join(work, "s.spv")
            with open(gl, "w", encoding="utf-8", newline="\n") as f:
                f.write(src)
            r = subprocess.run([GLSLANG, "-V", "--target-env", "vulkan1.3", "-S", ext, gl, "-o", spv],
                               capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, (r.stdout + r.stderr)[-2000:])
            uni, pc, offsets = spv_scan(spv)
        self.assertTrue(uni, "bank-reading shader must keep its uniform buffers")
        self.assertTrue(pc, "bank-reading shader must read bank sizes from push constants")
        # The runtime pushes fragment sizes at byte 128 of the push constant block.
        self.assertEqual(offsets.get(0), 0, offsets)
        self.assertEqual(offsets.get(1), 128, offsets)


if __name__ == "__main__":
    unittest.main()
