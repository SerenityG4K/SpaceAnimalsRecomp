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
    hdr = os.path.join(RECOMP, "runtime", "os", "vk_retype.h")
    scan = os.path.join(RECOMP, "runtime", "os", "vk_spirv_scan.h")   # généré : la scrutation y est compilée
    if (os.path.exists(HARNESS_BIN)
            and os.path.getmtime(HARNESS_BIN) > os.path.getmtime(HARNESS_SRC)
            and os.path.getmtime(HARNESS_BIN) > os.path.getmtime(hdr)
            and os.path.getmtime(HARNESS_BIN) > os.path.getmtime(scan)):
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
        elif op == 3 and len(ops) >= 2:  # OpSource: language (0), version (1) — 2 would be the source-text ID
            out.append(("source", ops[1]))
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



def reassemble_spv(words, insns):
    """Rebuild a module from its 5 header words and (op, operands) instructions."""
    out = list(words[:5])
    for op, ops in insns:
        out.append((1 + len(ops)) << 16 | op)
        out.extend(ops)
    return struct.pack(f"<{len(out)}I", *out)


def input_vars_by_location(insns):
    """location -> variable id, for Input variables; plus the set of BuiltIn-decorated variable ids."""
    deco = {}
    for op, ops in insns:
        if op == 71 and len(ops) >= 3:   # OpDecorate
            deco.setdefault(ops[0], {})[ops[1]] = ops[2]
    locs, builtins = {}, set()
    types = {}
    for op, ops in insns:
        if op == 59 and len(ops) >= 3:   # OpVariable: type, id, storage [, initializer]
            types[ops[1]] = (ops[0], ops[2])
    for vid, (ty, storage) in types.items():
        if storage != 1:   # Input
            continue
        d = deco.get(vid, {})
        if 30 in d:        # Location
            locs[d[30]] = vid
    # BuiltIn variables carry no Location — collect them by decoration value directly
    for vid, dd in deco.items():
        if 11 in dd and vid in types and types[vid][1] == 1:
            builtins.add(vid)
    return locs, builtins, types


class RetypeInvariantTest(unittest.TestCase):
    """Invariants the F7 hardening must uphold, incl. negative (refusal) shapes."""

    @classmethod
    def setUpClass(cls):
        build_harness()

    def _synth_spv(self, tmp, body_extra=""):
        glslang = os.path.join(RECOMP, "outils", "glslang", "bin", "glslangValidator")
        if not os.path.exists(glslang):
            self.skipTest("glslang absent")
        src_txt = """#version 460
layout(location = 2) in vec4 vin2;
layout(location = 5) in vec4 vin5;
layout(location = 0) out vec4 vout;
void main() {
    vout = vin2 + vin5 + vec4(float(gl_VertexIndex));
    gl_Position = vin2;
%s
}
""" % body_extra
        srcf = os.path.join(tmp, "synth.vert")
        open(srcf, "w").write(src_txt)
        spv = os.path.join(tmp, "synth.spv")
        r = subprocess.run([glslang, "-V", "--target-env", "vulkan1.3", "-S", "vert", srcf, "-o", spv],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return open(spv, "rb").read()

    def test_builtin_vertexid_never_retyped(self):
        """gl_VertexIndex is an input BuiltIn without a Location: whatever locations are requested,
        its OpVariable type must be bit-identical after surgery."""
        with tempfile.TemporaryDirectory() as tmp:
            data = self._synth_spv(tmp)
            w0, avant = parse_spv(data)
            _, builtins, types_avant = input_vars_by_location(avant)
            self.assertTrue(builtins, "synthetic shader has no input BuiltIn — test is vacuous")
            ty_avant = {v: types_avant[v][0] for v in builtins}
            out, err = run_retype(data, [0, 2, 5], [], tmp)
            self.assertTrue(out, err)
            _, apres = parse_spv(out)
            _, _, types_apres = input_vars_by_location(apres)
            for v, ty in ty_avant.items():
                self.assertEqual(types_apres[v][0], ty, f"BuiltIn variable %{v} type changed")

    def test_retyped_pointee_is_vec4_of_int(self):
        """A retyped input variable's pointer must point at ivec4 (signed list) or uvec4."""
        with tempfile.TemporaryDirectory() as tmp:
            data = self._synth_spv(tmp)
            out, err = run_retype(data, [2], [5], tmp)
            self.assertTrue(out, err)
            _, apres = parse_spv(out)
            locs, _, types = input_vars_by_location(apres)
            ptr = {ops[0]: ops[2] for op, ops in apres if op == 32 and len(ops) >= 3}   # ptr id -> pointee
            vec = {}
            for op, ops in apres:
                if op == 23 and len(ops) >= 3:   # OpTypeVector: id, elem, count
                    vec[ops[0]] = (ops[1], ops[2])
            intsign = {}
            for op, ops in apres:
                if op == 21 and len(ops) >= 3:   # OpTypeInt: id, width, sign
                    intsign[ops[0]] = (ops[1], ops[2])
            self.assertIn(2, locs)
            self.assertIn(5, locs)
            for loc, sign in ((2, 0), (5, 1)):
                vid = locs[loc]
                pty = types[vid][0]
                pointee = ptr[pty]
                self.assertIn(pointee, vec, f"loc {loc}: pointee is not a vector")
                elem, count = vec[pointee]
                self.assertEqual(count, 4, f"loc {loc}: pointee is not vec4")
                self.assertIn(elem, intsign, f"loc {loc}: vector element is not an int type")
                width, sgn = intsign[elem]
                self.assertEqual(width, 32, f"loc {loc}: element is not 32 bits")
                self.assertEqual(sgn, sign, f"loc {loc}: wrong signness")

    def test_refuses_signed_unsigned_overlap(self):
        """The same location in both lists must be refused, not silently resolved."""
        with tempfile.TemporaryDirectory() as tmp:
            data = self._synth_spv(tmp)
            out, err = run_retype(data, [5], [5], tmp)
            self.assertIsNone(out, "overlap was not refused")

    def test_refuses_component_decoration(self):
        """A Component decoration on the target means the shader reads individual channels —
        scalarizing the loads would lose the other channels: surgery must refuse."""
        with tempfile.TemporaryDirectory() as tmp:
            data = self._synth_spv(tmp)
            w0, insns = parse_spv(data)
            locs, _, _ = input_vars_by_location(insns)
            target = locs[2]
            # inject OpDecorate %target Component 0 right after its Location decoration
            mut = []
            for op, ops in insns:
                mut.append((op, ops))
                if op == 71 and len(ops) >= 3 and ops[0] == target and ops[1] == 30:
                    mut.append((71, [target, 31, 0]))   # Component 0
            mutated = reassemble_spv(w0, mut)
            out, err = run_retype(mutated, [2], [], tmp)
            self.assertIsNone(out, "Component-decorated target was not refused")

    def test_refuses_foreign_reference(self):
        """An OpCopyObject of the target variable (any op outside load/chain/decorate) must refuse."""
        with tempfile.TemporaryDirectory() as tmp:
            data = self._synth_spv(tmp)
            w0, insns = parse_spv(data)
            locs, _, types = input_vars_by_location(insns)
            target = locs[2]
            borne = w0[3]
            # insert OpCopyObject %ptrty %fresh %target just before the first OpFunctionEnd (op 56)
            mut = []
            done = False
            for op, ops in insns:
                if op == 56 and not done:
                    pty = types[target][0]
                    mut.append((83, [pty, borne, target]))   # OpCopyObject referencing the input variable
                    done = True
                mut.append((op, ops))
            self.assertTrue(done, "no OpFunctionEnd found — mutation vacuous")
            mutated = reassemble_spv(w0, mut)
            # bump the header bound so the fresh id is legal
            wd = list(struct.unpack(f"<{len(mutated) // 4}I", mutated))
            wd[3] = borne + 1
            mutated = struct.pack(f"<{len(wd)}I", *wd)
            out, err = run_retype(mutated, [2], [], tmp)
            self.assertIsNone(out, "foreign reference to target was not refused")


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



def synth_module(extra_insns, cible=100):
    """Hand-assembled minimal module: float32/vec4 types, one Location-5 input variable (id 100),
    one load of it, plus caller-supplied instructions. Ids are small and controlled so numeric
    collisions between literals and the target id can be arranged exactly."""
    insns = [
        (17, [1]),                          # OpCapability Shader
        (14, [0, 1]),                       # OpMemoryModel Logical GLSL450
        (15, [0, 20, 0x6e69616d, cible]),   # OpEntryPoint Vertex %20 "main" — interface %cible
        (71, [cible, 30, 5]),               # OpDecorate %cible Location 5
        (22, [10, 32]),                     # OpTypeFloat %10 32
        (23, [11, 10, 4]),                  # OpTypeVector %11 %10 4
        (32, [12, 1, 11]),                  # OpTypePointer %12 Input %11
        (43, [10, 50, 0x3F800000]),         # OpConstant %10 %50 1.0
        (59, [12, cible, 1]),               # OpVariable %12 %cible Input
        (61, [11, 60, cible]),              # OpLoad %11 %60 %cible
    ]
    insns.extend(extra_insns)
    words = [0x07230203, 0x00010600, 0, 200, 0]
    return reassemble_spv(words, insns)


class RetypeScanGrammarTest(unittest.TestCase):
    """The operand scan must follow the SPIR-V grammar (vk_spirv_scan.h, generated): literal
    positions never count as references (no false refusals), and instructions without a result
    type/id pair are scanned from their first operand (no missed foreign references)."""

    @classmethod
    def setUpClass(cls):
        build_harness()

    def _run(self, spv, tmp):
        return run_retype(spv, [5], [], tmp)

    def test_composite_extract_literal_index_is_not_a_reference(self):
        """OpCompositeExtract indexes are literals: an index numerically equal to the target
        variable id must NOT refuse the surgery (previously a false positive)."""
        spv = synth_module([
            (81, [10, 61, 60, 100, 0]),   # extract scalar from load — literal indexes 100, 0
        ])
        with tempfile.TemporaryDirectory() as tmp:
            out, err = self._run(spv, tmp)
        self.assertTrue(out, "surgery refused on a literal collision: " + err)

    def test_vector_shuffle_components_are_not_references(self):
        spv = synth_module([
            (79, [11, 62, 60, 60, 100, 1, 2, 3]),   # shuffle components include literal 100
        ])
        with tempfile.TemporaryDirectory() as tmp:
            out, err = self._run(spv, tmp)
        self.assertTrue(out, "surgery refused on shuffle-component collision: " + err)

    def test_branch_weights_are_not_references(self):
        spv = synth_module([
            (250, [60, 70, 71, 100, 200]),   # OpBranchConditional with literal weights 100, 200
        ])
        with tempfile.TemporaryDirectory() as tmp:
            out, err = self._run(spv, tmp)
        self.assertTrue(out, "surgery refused on branch-weight collision: " + err)

    def test_switch_case_literals_are_not_references(self):
        spv = synth_module([
            (21, [8, 32, 0]),                 # OpTypeInt %8 32 0
            (43, [8, 55, 2]),                 # OpConstant %8 %55 2
            (251, [55, 70, 100, 71, 2, 72]),  # OpSwitch — literal 100, labels 70/71/72
        ])
        with tempfile.TemporaryDirectory() as tmp:
            out, err = self._run(spv, tmp)
        self.assertTrue(out, "surgery refused on switch-literal collision: " + err)

    def test_switch_64_bit_case_words_are_not_references(self):
        for case_words in ([1, 100, 71], [1, 0, 71, 100, 0, 72]):
            with self.subTest(case_words=case_words), tempfile.TemporaryDirectory() as tmp:
                spv = synth_module([
                    (21, [8, 64, 0]), (43, [8, 55, 1, 0]),
                    (251, [55, 70, *case_words]),
                ])
                out, err = self._run(spv, tmp)
                self.assertTrue(out, "surgery refused on a 64-bit switch case word: " + err)
                self.assertIn((251, [55, 70, *case_words]), parse_spv(out)[1])

    def test_switch_64_bit_case_word_matching_retyped_chain_is_not_a_reference(self):
        spv = synth_module([
            (21, [8, 64, 0]), (43, [8, 55, 1, 0]),
            (21, [9, 32, 0]), (43, [9, 56, 0]), (32, [13, 1, 10]),
            (65, [13, 101, 100, 56]), (61, [10, 62, 101]),
            (251, [55, 70, 1, 0, 71, 101, 0, 72]),
        ])
        with tempfile.TemporaryDirectory() as tmp:
            out, err = self._run(spv, tmp)
        self.assertTrue(out, "surgery refused on a 64-bit switch case word matching a chain: " + err)

    def test_switch_unknown_selector_width_fails_closed(self):
        spv = synth_module([(251, [55, 70, 1, 71])])
        with tempfile.TemporaryDirectory() as tmp:
            out, _ = self._run(spv, tmp)
        self.assertFalse(out, "surgery guessed the operand width for an unknown selector")

    def test_duplicate_optypeint_result_id_fails_closed(self):
        # Malformed SPIR-V: SSA result ids are unique. Overwriting the first width
        # with the second silently re-parsed 64-bit switch pairs at 32-bit stride.
        spv = synth_module([
            (21, [8, 64, 0]), (21, [8, 32, 0]), (43, [8, 55, 1, 0]),
            (21, [9, 32, 0]), (43, [9, 56, 0]), (32, [13, 1, 10]),
            (65, [13, 101, 100, 56]), (61, [10, 62, 101]),
            (251, [55, 70, 1, 71, 100, 72]),
        ])
        with tempfile.TemporaryDirectory() as tmp:
            out, _ = self._run(spv, tmp)
        self.assertFalse(out, "surgery accepted a module with duplicate OpTypeInt result ids")

    def test_operand_walker_context_dependent_and_enum_cases(self):
        cases = [
            (43, 1, [8, 50, 0, 100], []),                        # OpConstant 64-bit
            (50, 1, [8, 51, 1, 100], []),                        # OpSpecConstant 64-bit
            (52, 1, [8, 51, 79, 55, 56, 100, 101], [55, 56]),    # SpecConstantOp VectorShuffle
            (52, 1, [8, 51, 81, 100, 101], [100]),                # CompositeExtract: real ID vs literal
            (52, 1, [8, 51, 82, 54, 55, 100], [54, 55]),          # CompositeInsert
            (52, 1, [8, 51, 0x10051, 100, 101], [100, 101]),     # invalid embedded opcode: conservative
            (246, 1, [70, 71, 0x9, 100], [70, 71]),              # Unroll | DependencyLength
            (62, 1, [50, 51, 0x3, 100], [50, 51]),               # Volatile | Aligned
            (63, 1, [50, 51, 0x3, 100, 0x1], [50, 51]),          # two memory-access operands
            (75, 1, [19, 100, 0, 90, 100], [19, 100, 90]),       # group member targets vs indexes
            (71, 1, [50, 41, 0x64636261, 0x00656766, 0], [50]),   # LinkageAttributes "abcdefg"
            (71, 1, [50, 5635, 0x64636261, 0], [50]),            # UserSemantic "abcd"
            (251, 2, [60, 70, 1, 100, 71, 100, 0, 72], [60, 70, 71, 72]),
        ]
        for opcode, width, operands, expected in cases:
            with self.subTest(opcode=opcode, operands=operands):
                output = subprocess.check_output(
                    [HARNESS_BIN, "--scan", *map(str, (opcode, width, *operands))], text=True)
                self.assertEqual([int(i) for i in output.split()], expected)

    def test_returnvalue_referencing_target_refuses(self):
        """OpReturnValue has no result type/id: its FIRST operand is the reference. The fixed
        offset scan missed it entirely — a foreign use went through and types were corrupted."""
        spv = synth_module([
            (254, [100]),   # OpReturnValue %cible — foreign use of the retyped variable
        ])
        with tempfile.TemporaryDirectory() as tmp:
            out, err = self._run(spv, tmp)
        self.assertFalse(out, "surgery accepted a module whose cible is returned — type corruption")

    def test_copymemorysized_targeting_cible_refuses(self):
        """OpCopyMemorySized (64) is not OpCopyMemory (63): the old debut rule scanned from operand
        2 and missed target/source at operands 0/1."""
        spv = synth_module([
            (64, [100, 60, 55]),   # copy into the cible — foreign write, must refuse
        ])
        with tempfile.TemporaryDirectory() as tmp:
            out, err = self._run(spv, tmp)
        self.assertFalse(out, "surgery accepted a foreign OpCopyMemorySized into the cible")

    def test_phi_referencing_cible_still_refuses(self):
        """Positive control: genuine foreign references must keep refusing."""
        spv = synth_module([
            (245, [11, 63, 100, 70]),   # OpPhi input pair references the cible
        ])
        with tempfile.TemporaryDirectory() as tmp:
            out, err = self._run(spv, tmp)
        self.assertFalse(out, "surgery accepted a phi consuming the cible")

    def test_extinst_instruction_number_is_not_a_reference(self):
        """OpExtInst operand 3 is the literal instruction number — collision must not refuse.
        (This one was already exempted by hand; the grammar table keeps it exact.)"""
        spv = synth_module([
            (11, [90, 0x474c534c]),       # OpExtInstImport %90 "GLSL" (loose bytes — scan only)
            (12, [10, 64, 90, 100, 50]),  # OpExtInst — instruction number 100, operand %50
        ])
        with tempfile.TemporaryDirectory() as tmp:
            out, err = self._run(spv, tmp)
        self.assertTrue(out, "surgery refused on extinst-number collision: " + err)

    def test_execution_mode_literal_params_are_not_references(self):
        """OpExecutionMode trailing params are literals determined by the mode — a param word
        numerically equal to the cible must not refuse. Mode 33 (OutputLineWidth) takes one
        literal."""
        spv = synth_module([
            (16, [20, 26, 100]),   # OpExecutionMode %20 OutputVertices 100 — literal param
        ])
        with tempfile.TemporaryDirectory() as tmp:
            out, err = self._run(spv, tmp)
        self.assertTrue(out, "surgery refused on execution-mode param collision: " + err)


if __name__ == "__main__":
    unittest.main()
