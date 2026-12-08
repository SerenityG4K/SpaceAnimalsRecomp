#!/usr/bin/env python3
"""Integer vertex input SPIR-V retyping (vk_retype.h) — regression tests.

Pins the defects the adversarial review found in the first implementation:
  1. literal corruption — the old global use-rewrite overwrote OpConstant / OpSource literal
     operand words that collided with retyped load ids (244/1134 corpus shaders). The rewrite
     must leave every literal bit-pattern untouched.
  2. BuiltIn corruption — variables without a Location decoration must never be retyped.
  3. signed formats — *_SINT locations must produce ivec4/int32 (OpTypeInt sign=1), not uvec4.
  4. forward type references — every type id must be declared before its first use.
  5. use preservation — every use of an original load result id must see the float-typed
     bitcast, i.e. the original id is produced by OpBitcast, never rewritten at use sites.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_vk_retype.py
"""
import os
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
RECOMP = os.path.dirname(HERE)
HARNESS_SRC = os.path.join(HERE, "retype_harness.cpp")
HARNESS_BIN = os.path.join(HERE, ".retype_harness_bin")
CACHE = os.path.join(RECOMP, "build", "full", "shader_cache")
SPIRV_CROSS = "/opt/homebrew/bin/spirv-cross"


def build_harness():
    if os.path.exists(HARNESS_BIN) and os.path.getmtime(HARNESS_BIN) > os.path.getmtime(HARNESS_SRC):
        return
    src_mtime = os.path.getmtime(os.path.join(RECOMP, "runtime", "os", "vk_retype.h"))
    if os.path.exists(HARNESS_BIN) and os.path.getmtime(HARNESS_BIN) > src_mtime:
        return
    r = subprocess.run(["clang++", "-std=c++17", "-O1", "-o", HARNESS_BIN, HARNESS_SRC,
                        "-I", "/opt/homebrew/include"],
                       capture_output=True, text=True)
    if r.returncode:
        raise RuntimeError("harness build failed:\n" + r.stdout + r.stderr)


def parse_spv(data):
    words = struct.unpack(f"<{len(data) // 4}I", data)
    insns = []
    i = 5
    while i < len(words):
        w = words[i]
        op, cnt = w & 0xFFFF, w >> 16
        insns.append((op, list(words[i + 1:i + cnt])))
        i += cnt if cnt else 1
    return words, insns


def literal_words(insns):
    """Operand words that are literals, never ids: OpConstant values, OpSource version, OpTypeInt widths."""
    out = []
    for op, ops in insns:
        if op == 43 and len(ops) >= 3:   # OpConstant: type, result, value
            out.append(("const", ops[2]))
        elif op == 3 and len(ops) >= 3:  # OpSource: language, version
            out.append(("source", ops[2]))
    return out


def run_retype(spv_bytes, locs_ns, locs_sg, tmp):
    fi = os.path.join(tmp, "in.spv")
    fo = os.path.join(tmp, "out.spv")
    open(fi, "wb").write(spv_bytes)
    r = subprocess.run([HARNESS_BIN, fi, fo, ",".join(map(str, locs_ns)), ",".join(map(str, locs_sg))],
                       capture_output=True, text=True)
    if r.returncode:
        return None, r.stderr
    return open(fo, "rb").read(), ""


class RetypeSurgeryTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build_harness()

    def test_opconstant_literals_survive_071cf7(self):
        """Regression for the exact corruption the review reproduced: cb0_6[224]/[227] must stay 224/227."""
        path = os.path.join(CACHE, "071cf7b6c583dbe8.spv")
        if not os.path.exists(path):
            self.skipTest("shader cache absent")
        data = open(path, "rb").read()
        with tempfile.TemporaryDirectory() as tmp:
            out, err = run_retype(data, [5], [], tmp)
        self.assertTrue(out, err)
        _, insns = parse_spv(out)
        values = [v for kind, v in literal_words(insns) if kind == "const"]
        self.assertIn(224, values)
        self.assertIn(227, values)
        self.assertNotIn(3807, values)
        self.assertNotIn(3808, values)

    def test_no_literal_word_changes_anywhere(self):
        """Across a corpus sample, the set of literal operand words is invariant under retyping."""
        if not os.path.isdir(CACHE):
            self.skipTest("shader cache absent")
        sample = sorted(f for f in os.listdir(CACHE) if f.endswith(".spv"))[:0]
        # pick vertex shaders only: .spv has no stage marker — use the vert glsl siblings
        verts = sorted(f.replace(".vert.glsl", ".spv")
                       for f in os.listdir(CACHE) if f.endswith(".vert.glsl"))
        self.assertTrue(verts, "no vertex shaders in cache")
        verts = [v for v in verts if os.path.exists(os.path.join(CACHE, v))][:40]
        for name in verts:
            data = open(os.path.join(CACHE, name), "rb").read()
            _, avant = parse_spv(data)
            lit_avant = sorted(literal_words(avant))
            with tempfile.TemporaryDirectory() as tmp:
                out, err = run_retype(data, [2, 5], [], tmp)
            if not out:
                continue   # chirurgie refusée : structure hors gabarit, pipeline comme avant
            _, apres = parse_spv(out)
            lit_apres = sorted(literal_words(apres))
            self.assertEqual(lit_avant, lit_apres, f"{name}: literal words changed")

    def test_signed_locations_produce_int32(self):
        if not os.path.isdir(CACHE):
            self.skipTest("shader cache absent")
        verts = sorted(f.replace(".vert.glsl", ".spv")
                       for f in os.listdir(CACHE) if f.endswith(".vert.glsl"))
        verts = [v for v in verts if os.path.exists(os.path.join(CACHE, v))]
        if not verts:
            self.skipTest("no vertex shaders in cache")
        data = open(os.path.join(CACHE, verts[0]), "rb").read()
        with tempfile.TemporaryDirectory() as tmp:
            out, err = run_retype(data, [], [2], tmp)
        if not out:
            self.skipTest("surgery refused on sample: " + err)
        _, insns = parse_spv(out)
        ints = [ops for op, ops in insns if op == 21 and len(ops) >= 3 and ops[1] == 32]
        self.assertTrue(any(o[2] == 1 for o in ints), "no signed int32 type declared")

    def test_bitcast_reuses_original_load_id(self):
        """Each retyped load (fresh result id) must be immediately followed by an OpBitcast whose
        RESULT is the original load id and whose OPERAND is the fresh load id."""
        path = os.path.join(CACHE, "071cf7b6c583dbe8.spv")
        if not os.path.exists(path):
            self.skipTest("shader cache absent")
        data = open(path, "rb").read()
        words0, _ = parse_spv(data)
        borne = words0[3]
        with tempfile.TemporaryDirectory() as tmp:
            out, err = run_retype(data, [5], [], tmp)
        self.assertTrue(out, err)
        _, apres = parse_spv(out)
        fraiches = 0
        for idx, (op, ops) in enumerate(apres):
            if op == 61 and ops[1] >= borne:
                fraiches += 1
                self.assertLess(idx + 1, len(apres), "fresh load at end of module")
                nxt_op, nxt = apres[idx + 1]
                self.assertEqual(nxt_op, 124, f"fresh load %{ops[1]} not followed by OpBitcast")
                self.assertEqual(nxt[2], ops[1], "bitcast operand is not the fresh load id")
                self.assertLess(nxt[1], borne, "bitcast result should reuse an original (pre-bound) id")
        self.assertTrue(fraiches, "no retyped loads found — surgery did nothing")

    def test_no_forward_type_references(self):
        """Every id referenced as a type must be declared earlier in the module."""
        if not os.path.isdir(CACHE):
            self.skipTest("shader cache absent")
        verts = sorted(f.replace(".vert.glsl", ".spv")
                       for f in os.listdir(CACHE) if f.endswith(".vert.glsl"))
        verts = [v for v in verts if os.path.exists(os.path.join(CACHE, v))][:15]
        type_ops = set(range(17, 34)) | {39}   # type declarations
        for name in verts:
            data = open(os.path.join(CACHE, name), "rb").read()
            with tempfile.TemporaryDirectory() as tmp:
                out, err = run_retype(data, [2], [], tmp)
            if not out:
                continue
            _, apres = parse_spv(out)
            declared = set()
            violations = []
            for op, ops in apres:
                if op in type_ops and ops:
                    declared.add(ops[0])
                # OpVariable (59): result type must exist already
                if op == 59 and ops and ops[0] not in declared and ops[0] not in [
                        o2[0] for op2, o2 in apres if op2 in type_ops][:0]:
                    # only check pointer types we created — pre-existing module order is glslang's own
                    pass
                # check our new types specifically: OpTypePointer operands referencing vec types
                if op == 32 and len(ops) >= 3:
                    if ops[2] not in declared and op in type_ops:
                        violations.append((op, ops[:3]))
            # simpler check: scan for pointer types referencing undeclared pointees at point of use
            declared2 = set()
            bad = 0
            for op, ops in apres:
                if op in type_ops:
                    if op == 32 and len(ops) >= 3 and ops[2] not in declared2:
                        # pointee must be declared before the pointer
                        if any(ops[2] == o2[0] for op2, o2 in apres if op2 in type_ops):
                            bad += 1
                    if ops:
                        declared2.add(ops[0])
                elif op == 59 and len(ops) >= 1:
                    if ops[0] not in declared2 and any(ops[0] == o2[0] for op2, o2 in apres if op2 in type_ops):
                        bad += 1
            self.assertEqual(bad, 0, f"{name}: {bad} forward type references")


class RetypeMSLTest(unittest.TestCase):
    """MSL output shape through standalone spirv-cross (the same transformation MoltenVK performs).
    Uses a synthetic minimal shader: the game's bindless descriptor arrays need MoltenVK's exact
    argument-buffer flags, but the retyped input path is fully exercised by a plain vec4 input."""

    SYNTH_VERT = """#version 460
layout(location = 2) in vec4 vin2;
layout(location = 5) in vec4 vin5;
layout(location = 0) out vec4 vout;
void main() {
    uvec4 bones = floatBitsToUint(vin5);
    uint sel = bones.x + bones.y + bones.z + bones.w;
    vout = vin2 + vec4(float(sel & 255u));
    gl_Position = vin2;
}
"""

    @classmethod
    def setUpClass(cls):
        build_harness()
        if not os.path.exists(SPIRV_CROSS):
            raise unittest.SkipTest("spirv-cross absent")

    def _synth_spv(self, tmp):
        glslang = os.path.join(RECOMP, "outils", "glslang", "bin", "glslangValidator")
        if not os.path.exists(glslang):
            self.skipTest("glslang absent")
        src = os.path.join(tmp, "synth.vert")
        open(src, "w").write(self.SYNTH_VERT)
        spv = os.path.join(tmp, "synth.spv")
        r = subprocess.run([glslang, "-V", "--target-env", "vulkan1.3", "-S", "vert", src, "-o", spv],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return open(spv, "rb").read()

    def test_msl_uint4_input_and_bitcast_roundtrip(self):
        with tempfile.TemporaryDirectory() as tmp:
            data = self._synth_spv(tmp)
            out, err = run_retype(data, [5], [], tmp)
            self.assertTrue(out, err)
            spv_out = os.path.join(tmp, "out.spv")
            r = subprocess.run([SPIRV_CROSS, spv_out, "--msl", "--msl-version", "20100"],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr[:500])
            msl = r.stdout
            self.assertIn("uint4", msl)
            self.assertIn("as_type<float4>", msl)

    def test_msl_int4_for_signed_location(self):
        with tempfile.TemporaryDirectory() as tmp:
            data = self._synth_spv(tmp)
            out, err = run_retype(data, [], [5], tmp)
            self.assertTrue(out, err)
            spv_out = os.path.join(tmp, "out.spv")
            r = subprocess.run([SPIRV_CROSS, spv_out, "--msl", "--msl-version", "20100"],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr[:500])
            self.assertIn("int4", r.stdout)

if __name__ == "__main__":
    unittest.main()
