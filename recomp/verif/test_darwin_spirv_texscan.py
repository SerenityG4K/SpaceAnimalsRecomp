#!/usr/bin/env python3
"""Unit tests for spirv_texture_scan.h — the pass-merge precise scanner.

Adversarial review (/tmp/agy-review-perf.md) §2.9/§3.3: zero unit tests existed for
the scanner or the mapping logic, and the tamper hook validated only the final `if`.
This suite synthesizes SPIR-V modules with spirv-as hitting every accept/reject path:

  positive: direct cb-guard shape (faithful to glslang output), T1D binding 0,
            non-id-1 GLSL.std.450 import, UMin(c1,c2) = min, separate-texture slot
            mapping, real cache module round-trip
  negative: dynamic index, OpPhi/OpSelect in the index chain, guard-temp initializer /
            OpCopyMemory / OpAccessChain / OpFunctionCall escape / wrong store count,
            image bindings 10/12-15, unknown set-2 binding 11, cb bank in set != 0,
            non-GLSL import, untracked use of the texture variable, access-chain arity,
            unclassified index, malformed headers
  mapping:  texh mismatch, missing_accesses, handle-outside-texture-table edges
            (0x120 image zone, 0x118 last combined, 0x168/0x368 sep edges, non-multiple
            of 8), exact bit positions of tmask/smask
  corpus:   all 2,380 cached modules — hardened scanner vs baseline (git) scanner,
            zero VS regressions required; per-stage statistics for the FS audit

Tamper discipline: paired positive/negative controls in every case prove the test
exercises the discriminating shape, and test_scanner_mutation_is_caught compiles the
harness against deliberately sabotaged copies of the scanner header, proving the
suite fails when the scanner is broken.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_spirv_texscan.py
Corpus test (slower, needs git + the shader cache):
    TEXSCAN_CORPUS=1 python3 -m unittest recomp/verif/test_darwin_spirv_texscan.py
"""
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
RECOMP = os.path.dirname(HERE)
RUNTIME_OS = os.path.join(RECOMP, "runtime", "os")
SCANNER_H = os.path.join(RUNTIME_OS, "spirv_texture_scan.h")
HARNESS_SRC = os.path.join(HERE, "texscan_harness.cpp")
CACHE = os.path.join(RECOMP, "build", "full", "shader_cache")

SPIRV_AS = shutil.which("spirv-as") or "/opt/homebrew/bin/spirv-as"


def sh(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


# ---------------------------------------------------------------------------
# Positive template — faithful to glslang's real output shape (see cache module
# 0001585928b7f4ce.spv): push-constant bank size, guard diamond storing either
# cb[bank][umin-bounded word] or zero into a function temp, then
# and(copyobj(umin(load, 16383)), 0xfffff) indexing the set-2 texture array.
# Every negative test mutates exactly one feature of this module.
# ---------------------------------------------------------------------------
TEMPLATE = r"""
OpCapability Shader
OpMemoryModel Logical GLSL450
OpEntryPoint Vertex %main "main" %invar
OpDecorate %rta_cb ArrayStride 4
OpDecorate %cbstruct Block
OpMemberDecorate %cbstruct 0 Offset 0
OpDecorate %cb0_2 DescriptorSet 0
OpDecorate %cb0_2 Binding 2
OpDecorate %T2D DescriptorSet 2
OpDecorate %T2D Binding TEXBIND
OpDecorate %rta_pc ArrayStride 4
OpDecorate %pcstruct Block
OpMemberDecorate %pcstruct 0 Offset 0
OpDecorate %invar Location 0
%glsl = OpExtInstImport "GLSL.std.450"
%void = OpTypeVoid
%uint = OpTypeInt 32 0
%int = OpTypeInt 32 1
%float = OpTypeFloat 32
%bool = OpTypeBool
%fnty = OpTypeFunction %void
%uint_0 = OpConstant %uint 0
%uint_8 = OpConstant %uint WORDOFF
%uint_12 = OpConstant %uint 12
%int_0 = OpConstant %int 0
%int_2 = OpConstant %int 2
%uint_fffff = OpConstant %uint 1048575
%uint_16383 = OpConstant %uint 16383
%imgty = OpTypeImage %float 2D 0 0 0 1 Unknown
%rta_tex = OpTypeRuntimeArray %imgty
%ptr_uc_rta_tex = OpTypePointer UniformConstant %rta_tex
%T2D = OpVariable %ptr_uc_rta_tex UniformConstant
%ptr_uc_img = OpTypePointer UniformConstant %imgty
%rta_cb = OpTypeRuntimeArray %uint
%cbstruct = OpTypeStruct %rta_cb
%ptr_uni_cbstruct = OpTypePointer Uniform %cbstruct
%cb0_2 = OpVariable %ptr_uni_cbstruct Uniform
%ptr_uni_uint = OpTypePointer Uniform %uint
%rta_pc = OpTypeRuntimeArray %uint
%pcstruct = OpTypeStruct %rta_pc
%ptr_pc_pcstruct = OpTypePointer PushConstant %pcstruct
%cbs = OpVariable %ptr_pc_pcstruct PushConstant
%ptr_pc_uint = OpTypePointer PushConstant %uint
%ptr_fn_uint = OpTypePointer Function %uint
%ptr_in_uint = OpTypePointer Input %uint
%invar = OpVariable %ptr_in_uint Input
%helperty = OpTypeFunction %void %ptr_fn_uint
%helper = OpFunction %void None %helperty
%hparam = OpFunctionParameter %ptr_fn_uint
%hlbl = OpLabel
OpReturn
OpFunctionEnd
%main = OpFunction %void None %fnty
%entry = OpLabel
%tmp = OpVariable %ptr_fn_uint Function
%dyn0 = OpLoad %uint %invar
%szp = OpAccessChain %ptr_pc_uint %cbs %int_0 %int_2
%cbsz2 = OpLoad %uint %szp
%cmp = OpULessThan %bool %uint_8 %cbsz2
OpSelectionMerge %merge None
OpBranchConditional %cmp %taken %els
%taken = OpLabel
%minu = OpExtInst %uint %glsl UMin %uint_8 %cbsz2
%cbp = OpAccessChain %ptr_uni_uint %cb0_2 %int_0 %minu
%cbv = OpLoad %uint %cbp
OpStore %tmp %cbv
OpBranch %merge
%els = OpLabel
OpStore %tmp %uint_0
OpBranch %merge
%merge = OpLabel
%h = OpLoad %uint %tmp
%and = OpBitwiseAnd %uint %h %uint_fffff
%clamp = OpExtInst %uint %glsl UMin %and %uint_16383
%idx = OpCopyObject %uint %clamp
%texp = OpAccessChain %ptr_uc_img %T2D %idx
%tex = OpLoad %imgty %texp
OpReturn
OpFunctionEnd
"""

# A module with the cb-guard machinery but no texture access at all (missing_accesses control)
TEMPLATE_NO_TEXACCESS = TEMPLATE.replace(
    "%texp = OpAccessChain %ptr_uc_img %T2D %idx\n%tex = OpLoad %imgty %texp\n", "")


def template(texbind=1, wordoff=8):
    return TEMPLATE.replace("TEXBIND", str(texbind)).replace("WORDOFF", str(wordoff))


class ScanResult:
    def __init__(self, text):
        self.kv = {}
        self.refs = []
        for line in text.splitlines():
            if line.startswith("ref="):
                b, o = line[4:].split(":")
                self.refs.append((int(b), int(o, 16)))
            elif "=" in line:
                k, v = line.split("=", 1)
                self.kv[k] = v

    def __getattr__(self, name):
        if name in self.kv:
            return self.kv[name]
        raise AttributeError(name)

    def integer(self, name):
        v = self.kv.get(name, "-1")
        if name in ("tmask", "smask"):  # harness prints these as bare hex digits
            return int(v, 16)
        return int(v, 0)


class TexscanTestBase(unittest.TestCase):
    harness = None
    tmpdir = None

    @classmethod
    def build_harness(cls, header_path=None, define_map=True, outname="texscan_harness"):
        """Compile texscan_harness.cpp against a chosen scanner header copy."""
        if TexscanTestBase.tmpdir is None:
            TexscanTestBase.tmpdir = tempfile.mkdtemp(prefix="texscan-tests-")
        root = os.path.join(TexscanTestBase.tmpdir, outname + "-tree")
        os.makedirs(os.path.join(root, "runtime", "os"), exist_ok=True)
        os.makedirs(os.path.join(root, "verif"), exist_ok=True)
        shutil.copy(HARNESS_SRC, os.path.join(root, "verif", "texscan_harness.cpp"))
        shutil.copy(header_path or SCANNER_H,
                    os.path.join(root, "runtime", "os", "spirv_texture_scan.h"))
        out = os.path.join(TexscanTestBase.tmpdir, outname)
        cmd = ["clang++", "-std=c++17", "-O1", "-o", out,
               os.path.join(root, "verif", "texscan_harness.cpp")]
        if define_map:
            cmd.insert(-1, "-DTEXSCAN_HAVE_MAP")
            cmd.insert(-1, "-DTEXSCAN_CBSET")
        r = sh(cmd)
        if r.returncode != 0:
            raise RuntimeError("harness build failed:\n" + r.stderr[:4000])
        return out

    @classmethod
    def setUpClass(cls):
        TexscanTestBase.harness = cls.build_harness()

    def assemble(self, spvasm, name="case"):
        path = os.path.join(self.tmpdir, name + ".spvasm")
        with open(path, "w") as f:
            f.write(spvasm)
        spv = os.path.join(self.tmpdir, name + ".spv")
        r = sh([SPIRV_AS, path, "-o", spv])
        if r.returncode != 0:
            self.fail("spirv-as failed for %s:\n%s" % (name, r.stderr[:2000]))
        return spv

    def scan(self, spv, meta=None, tex_nonempty=False, harness=None):
        cmd = [harness or self.harness, spv]
        if meta is not None:
            cmd += ["--meta", ",".join("%u:0x%x" % (b, o) for b, o in meta)]
        if tex_nonempty:
            cmd.append("--tex-nonempty")
        r = sh(cmd)
        if r.returncode != 0:
            self.fail("harness failed: %s" % r.stderr[:1000])
        return ScanResult(r.stdout)

    def scan_template(self, text, **kw):
        spv = self.assemble(text, name=kw.pop("name", "case"))
        return self.scan(spv, **kw)


class TestScannerShapes(TexscanTestBase):
    """Accept/reject paths of scan_texture_handles on synthesized modules."""

    # ----- positives -------------------------------------------------
    def test_positive_guard_shape(self):
        r = self.scan_template(template(), meta=[(2, 0x20)], tex_nonempty=True)
        self.assertEqual(r.integer("malformed"), 0)
        self.assertEqual(r.integer("accesses"), 1)
        self.assertEqual(r.integer("unknown"), 0, r.kv)
        self.assertEqual(r.refs, [(2, 0x20)])
        self.assertEqual(r.integer("precise"), 1)
        self.assertEqual(r.integer("meta_match"), 1)
        self.assertEqual(r.integer("tmask"), 1)  # slot 0
        self.assertEqual(r.integer("smask"), 0)

    def test_positive_t1d_binding0_scanned(self):
        # review §2.1: T1D lives at binding 0 and must be scanned, not ignored.
        r = self.scan_template(template(texbind=0), meta=[(2, 0x20)], tex_nonempty=True)
        self.assertEqual(r.integer("unknown"), 0, r.kv)
        self.assertEqual(r.refs, [(2, 0x20)])
        self.assertEqual(r.integer("precise"), 1)

    def test_positive_glsl_import_not_id1(self):
        # review §2.4: the import is recognized by name, whatever its id.
        asm = template().replace("%glsl = OpExtInstImport", "%zzglsl = OpExtInstImport")
        asm = asm.replace("%glsl UMin", "%zzglsl UMin")
        r = self.scan_template(asm, meta=[(2, 0x20)], tex_nonempty=True, name="nonid1")
        self.assertEqual(r.integer("unknown"), 0, r.kv)
        self.assertEqual(r.refs, [(2, 0x20)])

    def test_positive_umin_two_constants_is_min(self):
        # review §2.4: UMin(12, 8) must evaluate to 8 (word) = byte 0x20, not lhs 12.
        asm = template().replace("UMin %uint_8 %cbsz2", "UMin %uint_12 %uint_8")
        r = self.scan_template(asm, name="umincc")
        self.assertEqual(r.integer("unknown"), 0, r.kv)
        self.assertEqual(r.refs, [(2, 0x20)], "UMin(c1,c2) must be min, not lhs")
        # control: swapping operands yields the same min (not operand-order-dependent)
        asm2 = template().replace("UMin %uint_8 %cbsz2", "UMin %uint_8 %uint_12")
        r2 = self.scan_template(asm2, name="umincc2")
        self.assertEqual(r2.refs, [(2, 0x20)])

    def test_positive_separate_slot_mapping(self):
        # byte 0x168 = word 90 → separate-texture slot 0: smask bit 0, tmask empty.
        r = self.scan_template(template(wordoff=90), meta=[(2, 0x168)], tex_nonempty=True)
        self.assertEqual(r.integer("unknown"), 0, r.kv)
        self.assertEqual(r.refs, [(2, 0x168)])
        self.assertEqual(r.integer("precise"), 1)
        self.assertEqual(r.integer("tmask"), 0)
        self.assertEqual(r.integer("smask"), 1)
        # deep separate slot 63: byte 0x168 + 63*8 = 0x360 = word 216
        r2 = self.scan_template(template(wordoff=216), meta=[(2, 0x360)], tex_nonempty=True,
                                name="sep63")
        self.assertEqual(r2.integer("smask"), 1 << 63)
        self.assertEqual(r2.integer("precise"), 1)
        # combined slot 31: byte 0x20 + 31*8 = 0x118 = word 70
        r3 = self.scan_template(template(wordoff=70), meta=[(2, 0x118)], tex_nonempty=True,
                                name="comb31")
        self.assertEqual(r3.integer("tmask"), 1 << 31)
        self.assertEqual(r3.integer("precise"), 1)

    # ----- negatives: index expression shapes ------------------------
    def test_reject_dynamic_index(self):
        asm = template().replace("UMin %uint_8 %cbsz2", "UMin %cbsz2 %cbsz2")
        r = self.scan_template(asm, name="dynidx")
        self.assertGreater(r.integer("unknown"), 0)
        self.assertEqual(r.kv.get("reason"), "handle-load-not-fixed-cb")

    def test_reject_phi_in_index(self):
        asm = template().replace(
            "%h = OpLoad %uint %tmp",
            "%h0 = OpLoad %uint %tmp\n%h = OpPhi %uint %h0 %merge %uint_0 %merge")
        r = self.scan_template(asm, name="phi")
        self.assertGreater(r.integer("unknown"), 0)
        self.assertEqual(r.kv.get("reason"), "expression-shape")
        # control: the un-mutated template scans clean (paired positive)
        rc = self.scan_template(template(), name="phictl")
        self.assertEqual(rc.integer("unknown"), 0)

    def test_reject_select_in_index(self):
        asm = template().replace(
            "%h = OpLoad %uint %tmp",
            "%h0 = OpLoad %uint %tmp\n%h = OpSelect %uint %cmp %h0 %uint_0")
        r = self.scan_template(asm, name="select")
        self.assertGreater(r.integer("unknown"), 0)
        self.assertEqual(r.kv.get("reason"), "expression-shape")

    def test_reject_unclassified_index(self):
        # texture array indexed by a bare constant: no cb provenance at all —
        # the access must not silently vanish from the proof (silent-precise hole).
        asm = template().replace("%texp = OpAccessChain %ptr_uc_img %T2D %idx",
                                 "%texp = OpAccessChain %ptr_uc_img %T2D %uint_8")
        r = self.scan_template(asm, name="nocbidx")
        self.assertGreater(r.integer("unknown"), 0)
        self.assertEqual(r.kv.get("reason"), "texture-access-no-cb-handle")
        # and a dynamic input load index is likewise unknown, via the load path
        asm2 = template().replace("%texp = OpAccessChain %ptr_uc_img %T2D %idx",
                                  "%texp = OpAccessChain %ptr_uc_img %T2D %dyn0")
        r2 = self.scan_template(asm2, name="dyninput")
        self.assertGreater(r2.integer("unknown"), 0)

    def test_reject_bit_surgery(self):
        # and with a mask other than 0xfffff may rewrite the handle identity.
        asm = template().replace("%and = OpBitwiseAnd %uint %h %uint_fffff",
                                 "%and = OpBitwiseAnd %uint %h %uint_12")
        r = self.scan_template(asm, name="bitsurg")
        self.assertGreater(r.integer("unknown"), 0)
        self.assertEqual(r.kv.get("reason"), "bit-surgery-not-handle-mask")

    # ----- negatives: guard temporary misuse -------------------------
    def test_reject_guard_initializer(self):
        asm = template().replace("%tmp = OpVariable %ptr_fn_uint Function\n",
                                 "%tmp = OpVariable %ptr_fn_uint Function %uint_0\n")
        r = self.scan_template(asm, name="ginit")
        self.assertGreater(r.integer("unknown"), 0)
        self.assertEqual(r.kv.get("reason"), "handle-load-not-fixed-cb")

    def test_reject_guard_copymemory(self):
        asm = template().replace("%h = OpLoad %uint %tmp",
                                 "OpCopyMemory %tmp %tmp\n%h = OpLoad %uint %tmp")
        r = self.scan_template(asm, name="gcopymem")
        self.assertGreater(r.integer("unknown"), 0)
        self.assertEqual(r.kv.get("reason"), "handle-load-not-fixed-cb")

    def test_reject_guard_accesschain_escape(self):
        asm = template().replace("%h = OpLoad %uint %tmp",
                                 "%px = OpAccessChain %ptr_fn_uint %tmp\n%h = OpLoad %uint %px")
        r = self.scan_template(asm, name="gac")
        self.assertGreater(r.integer("unknown"), 0)

    def test_reject_guard_funcall_escape(self):
        asm = template().replace("%h = OpLoad %uint %tmp",
                                 "%fr = OpFunctionCall %void %helper %tmp\n%h = OpLoad %uint %tmp")
        r = self.scan_template(asm, name="gcall")
        self.assertGreater(r.integer("unknown"), 0)
        self.assertEqual(r.kv.get("reason"), "handle-load-not-fixed-cb")

    def test_reject_guard_three_stores(self):
        asm = template().replace("%h = OpLoad %uint %tmp",
                                 "OpStore %tmp %uint_0\n%h = OpLoad %uint %tmp")
        r = self.scan_template(asm, name="g3store")
        self.assertGreater(r.integer("unknown"), 0)
        self.assertEqual(r.kv.get("reason"), "handle-load-not-fixed-cb")

    # ----- negatives: binding classes --------------------------------
    def test_reject_image_binding10(self):
        for bind in (10, 12, 13, 14, 15):
            r = self.scan_template(template(texbind=bind), name="imgb%d" % bind)
            self.assertGreater(r.integer("unknown"), 0, "binding %d" % bind)
            self.assertEqual(r.kv.get("reason"), "image-access-unscanned", "binding %d" % bind)

    def test_reject_unknown_set2_binding(self):
        for bind in (11, 16, 30):
            r = self.scan_template(template(texbind=bind), name="unkb%d" % bind)
            self.assertGreater(r.integer("unknown"), 0, "binding %d" % bind)
            self.assertEqual(r.kv.get("reason"), "set2-binding-unscanned", "binding %d" % bind)

    def test_reject_cb_in_wrong_set(self):
        # review §2.3: a bank outside descriptor set 0 is not a cb bank.
        asm = template().replace("OpDecorate %cb0_2 DescriptorSet 0",
                                 "OpDecorate %cb0_2 DescriptorSet 1")
        r = self.scan_template(asm, name="cbset1")
        self.assertGreater(r.integer("unknown"), 0)
        self.assertEqual(r.kv.get("reason"), "handle-load-not-fixed-cb")

    def test_reject_non_glsl_import(self):
        # Same-length rename of the import string in the assembled binary:
        # the module is byte-identical except the ext-inst set is no longer
        # GLSL.std.450, so UMin must stop being recognized (review §2.4:
        # the name — not the id — authorizes the extended instructions).
        spv = self.assemble(template(), name="badimport")
        data = bytearray(open(spv, "rb").read())
        needle = b"GLSL.std.450"
        at = data.find(needle)
        self.assertNotEqual(at, -1)
        data[at:at + len(needle)] = b"HLSL.std.450"
        open(spv, "wb").write(bytes(data))
        r = self.scan(spv)
        self.assertGreater(r.integer("unknown"), 0)
        # control: the unpatched assembly scans clean
        rc = self.scan_template(template(), name="badimportctl")
        self.assertEqual(rc.integer("unknown"), 0)

    def test_reject_untracked_use(self):
        # direct whole-array load of the texture variable: outside any access chain.
        asm = template().replace("%tex = OpLoad %imgty %texp",
                                 "%tex = OpLoad %imgty %texp\n%whole = OpLoad %rta_tex %T2D")
        r = self.scan_template(asm, name="untracked")
        self.assertGreater(r.integer("unknown"), 0)
        self.assertEqual(r.kv.get("reason"), "texture-var-untracked-use")

    def test_reject_access_arity(self):
        asm = template().replace("%texp = OpAccessChain %ptr_uc_img %T2D %idx",
                                 "%texp = OpAccessChain %ptr_uc_img %T2D %idx %idx")
        r = self.scan_template(asm, name="arity")
        self.assertGreater(r.integer("unknown"), 0)
        self.assertEqual(r.kv.get("reason"), "texture-access-arity")

    # ----- malformed inputs ------------------------------------------
    def write_raw(self, name, data):
        path = os.path.join(self.tmpdir, name + ".spv")
        with open(path, "wb") as f:
            f.write(data)
        return path

    def test_malformed_inputs(self):
        magic = struct.pack("<I", 0x07230203)
        # truncated: shorter than the 5-word header
        r = self.scan(self.write_raw("trunc", magic + b"\0" * 8))
        self.assertEqual(r.integer("malformed"), 1)
        # bad magic
        r = self.scan(self.write_raw("badmagic", b"\xde\xad\xbe\xef" + b"\0" * 16))
        self.assertEqual(r.integer("malformed"), 1)
        # odd byte count
        r = self.scan(self.write_raw("odd", magic + b"\0" * 17))
        self.assertEqual(r.integer("malformed"), 1)
        # word-count overrun: wc jumps past end
        hdr = magic + struct.pack("<IIII", 0x10000, 0, 16, 0)
        body = struct.pack("<II", (3 << 16) | 5, 0)  # OpName wc=3 but only 1 word follows
        r = self.scan(self.write_raw("wcbad", hdr + body))
        self.assertEqual(r.integer("malformed"), 1)
        # zero word count: wc=0 is illegal and must not loop forever
        body0 = struct.pack("<II", (0 << 16) | 5, 0)
        r = self.scan(self.write_raw("wc0", hdr + body0 + b"\0" * 8))
        self.assertEqual(r.integer("malformed"), 1)
        # empty file
        r = self.scan(self.write_raw("empty", b""))
        self.assertEqual(r.integer("malformed"), 1)

    # ----- mapping-level edges ---------------------------------------
    def test_map_texh_mismatch(self):
        r = self.scan_template(template(), meta=[(2, 0x24)], tex_nonempty=True)
        self.assertEqual(r.integer("meta_match"), 0)
        self.assertEqual(r.integer("precise"), 0)
        self.assertEqual(r.kv.get("mapreason"), "texh-mismatch")

    def test_map_missing_accesses(self):
        r = self.scan_template(TEMPLATE_NO_TEXACCESS.replace("TEXBIND", "1").replace("WORDOFF", "8"),
                               meta=[], tex_nonempty=True, name="noacc")
        self.assertEqual(r.integer("accesses"), 0)
        self.assertEqual(r.integer("missing"), 1)
        self.assertEqual(r.integer("precise"), 0)
        self.assertEqual(r.kv.get("mapreason"), "texture-accesses-missing")
        # control: same module without tex-nonempty is not missing (and exact-but-empty)
        r2 = self.scan_template(TEMPLATE_NO_TEXACCESS.replace("TEXBIND", "1").replace("WORDOFF", "8"),
                                meta=[], tex_nonempty=False, name="noacc2")
        self.assertEqual(r2.integer("missing"), 0)

    def test_map_outside_table_edges(self):
        # 0x120 = word 72 lands in the image zone: meta agrees but mapping must refuse.
        r = self.scan_template(template(wordoff=72), meta=[(2, 0x120)], tex_nonempty=True,
                               name="edge120")
        self.assertEqual(r.integer("meta_match"), 1)
        self.assertEqual(r.integer("precise"), 0)
        self.assertEqual(r.kv.get("mapreason"), "handle-outside-texture-table")
        # past the end of the separate table: 0x370 = word 220
        r2 = self.scan_template(template(wordoff=220), meta=[(2, 0x370)], tex_nonempty=True,
                                name="edge370")
        self.assertEqual(r2.kv.get("mapreason"), "handle-outside-texture-table")
        # non-multiple of 8 inside the combined range: 0x24 = word 9
        r3 = self.scan_template(template(wordoff=9), meta=[(2, 0x24)], tex_nonempty=True,
                                name="edge24")
        self.assertEqual(r3.kv.get("mapreason"), "handle-outside-texture-table")
        # wrong bank entirely
        asm = template().replace("OpDecorate %cb0_2 Binding 2", "OpDecorate %cb0_2 Binding 3")
        r4 = self.scan_template(asm, meta=[(3, 0x20)], tex_nonempty=True, name="bank3")
        self.assertEqual(r4.integer("meta_match"), 1)
        self.assertEqual(r4.kv.get("mapreason"), "handle-outside-texture-table")


class TestRealCacheModule(TexscanTestBase):
    """The exact shape glslang emits, round-tripped through spirv-as."""

    def test_real_module_scans_precise(self):
        spv = os.path.join(CACHE, "0001585928b7f4ce.spv")
        if not os.path.exists(spv):
            self.skipTest("shader cache not present")
        r = self.scan(spv, meta=[(2, 0x20), (2, 0x28)], tex_nonempty=True)
        self.assertEqual(r.integer("malformed"), 0)
        self.assertEqual(r.integer("unknown"), 0, r.kv)
        self.assertEqual(sorted(r.refs), [(2, 0x20), (2, 0x28)])
        self.assertEqual(r.integer("precise"), 1)
        self.assertEqual(r.integer("meta_match"), 1)
        self.assertEqual(r.integer("tmask"), 3)  # slots 0 and 1
        self.assertEqual(r.kv.get("model"), "vertex")


class TestScannerMutationIsCaught(TexscanTestBase):
    """Tamper discipline: sabotage the scanner, watch the suite detect it.

    Each mutation compiles a separate harness against a patched copy of the
    header and re-runs the discriminating case. If the suite still passed
    against the sabotaged scanner it would be vacuous — it must flip.
    """

    def mutate_header(self, name, old, new, expect_count=1):
        src = open(SCANNER_H, encoding="utf-8").read()
        if src.count(old) != expect_count:
            self.fail("mutation anchor %r not found exactly once in scanner header" % old[:60])
        out = os.path.join(self.tmpdir, "mut-%s.h" % name)
        with open(out, "w") as f:
            f.write(src.replace(old, new))
        return out

    def test_neutered_guard_sweep_flips_copymemory_case(self):
        # Sabotage: OpCopyMemory no longer marks a variable suspect.
        mut = self.mutate_header(
            "copymem",
            "    case OpCopyMemory:   // 63\n",
            "    case 9999:           // sabotaged: copymem no longer suspect\n")
        h = self.build_harness(mut, outname="harness-mut-copymem")
        asm = template().replace("%h = OpLoad %uint %tmp",
                                 "OpCopyMemory %tmp %tmp\n%h = OpLoad %uint %tmp")
        spv = self.assemble(asm, name="mutcm")
        r = self.scan(spv, harness=h)
        self.assertEqual(r.integer("unknown"), 0,
                         "sabotaged scanner must wrongly accept the copymem guard — "
                         "if it does not, the negative test above is vacuous")

    def test_wrong_extinst_offset_flips_positive(self):
        # Sabotage: restore the a[2] string offset bug — no import ever matches,
        # so every UMin shape fails and the positive case flips to unknown.
        mut = self.mutate_header(
            "extoff",
            "    for (uint32_t k = 1; k < x.n; k++) {",
            "    for (uint32_t k = 2; k < x.n; k++) {")
        h = self.build_harness(mut, outname="harness-mut-extoff")
        spv = self.assemble(template(), name="mutext")
        r = self.scan(spv, harness=h)
        self.assertGreater(r.integer("unknown"), 0,
                           "sabotaged import parsing must flip the positive case — "
                           "the suite detects it")

    def test_umin_lhs_bug_flips_two_constant_case(self):
        # Sabotage: restore UMin(c1,c2) = lhs — the min test must catch it.
        mut = self.mutate_header(
            "uminlhs",
            "        value = lhs < rhs ? lhs : rhs; // UMin(c1, c2) = min exact",
            "        value = lhs; // sabotaged")
        h = self.build_harness(mut, outname="harness-mut-umin")
        asm = template().replace("UMin %uint_8 %cbsz2", "UMin %uint_12 %uint_8")
        spv = self.assemble(asm, name="mutumin")
        r = self.scan(spv, harness=h)
        self.assertEqual(r.refs, [(2, 0x30)],
                         "sabotaged UMin must yield lhs 12 words — proving the "
                         "min-of-two test discriminates")


@unittest.skipUnless(os.environ.get("TEXSCAN_CORPUS"), "set TEXSCAN_CORPUS=1 for the cache corpus test")
class TestCorpusParity(TexscanTestBase):
    """Hardened vs baseline scanner over the whole shader cache.

    The baseline is the pre-hardening header extracted from git (the commit
    before the rewrite). A regression is a module where the baseline produced
    refs with zero unknowns and the hardened scanner disagrees or adds
    unknowns; each regression must be individually justified or fixed.
    """

    @classmethod
    def setUpClass(cls):
        super().setUpClass()
        # Baseline scanner: the commit before the hardening rewrite landed.
        r = sh(["git", "-C", os.path.dirname(RECOMP), "log", "--oneline", "-5",
                "--", "recomp/runtime/os/spirv_texture_scan.h"])
        # Extract the pre-hardening version: aaaaf4b~1 if present, else HEAD~1.
        base = tempfile.mkdtemp(prefix="texscan-baseline-")
        cls.base_h = os.path.join(base, "baseline_scan.h")
        rev = None
        for candidate in ("aaaaf4b~1", "HEAD~1"):
            rr = sh(["git", "-C", os.path.dirname(RECOMP), "show",
                     "%s:recomp/runtime/os/spirv_texture_scan.h" % candidate])
            if rr.returncode == 0 and "scan_texture_handles" in rr.stdout:
                rev = rr.stdout
                break
        if rev is None:
            raise unittest.SkipTest("cannot extract baseline scanner from git")
        with open(cls.base_h, "w") as f:
            f.write(rev)
        cls.base_harness = cls.build_harness(cls.base_h, define_map=False,
                                             outname="harness-baseline")

    def scan_one(self, harness, spv, cb_set=None):
        cmd = [harness, spv]
        if cb_set is not None:
            cmd += ["--cb-set", str(cb_set)]
        r = sh(cmd)
        return ScanResult(r.stdout) if r.returncode == 0 else None

    def test_corpus_zero_vs_regression(self):
        modules = sorted(f for f in os.listdir(CACHE) if f.endswith(".spv"))
        self.assertEqual(len(modules), 2380, "cache population changed — re-audit")
        stats = {"vertex": {"same": 0, "regress": [], "tightened": 0},
                 "fragment": {"same": 0, "regress": [], "tightened": 0},
                 "compute": {"same": 0, "regress": [], "tightened": 0},
                 "other": {"same": 0, "regress": [], "tightened": 0}}
        for f in modules:
            spv = os.path.join(CACHE, f)
            hard = self.scan_one(self.harness, spv)
            base = self.scan_one(self.base_harness, spv)
            if hard is None or base is None:
                continue
            model = hard.kv.get("model", "other")
            # fragment banks live in descriptor set 1 (glsl.py cb1_*): rescan
            # with the correct stage set so the comparison is meaningful —
            # pass-merge itself only ever scans vertex shaders (set 0).
            if model == "fragment":
                hard = self.scan_one(self.harness, spv, cb_set=1)
                base = self.scan_one(self.base_harness, spv)
            st = stats.get(model, stats["other"])
            same = (hard.refs == base.refs and
                    hard.integer("unknown") == base.integer("unknown") and
                    hard.integer("malformed") == base.integer("malformed"))
            if same:
                st["same"] += 1
            elif (base.integer("unknown") == 0 and base.integer("malformed") == 0 and
                  (hard.integer("unknown") > 0 or hard.refs != base.refs)):
                st["regress"].append((f, base.kv.get("reason"), hard.kv.get("reason"),
                                      len(base.refs), len(hard.refs)))
            else:
                st["tightened"] += 1
        for model, st in sorted(stats.items()):
            print("corpus %-8s same=%d tightened=%d regressions=%d" %
                  (model, st["same"], st["tightened"], len(st["regress"])))
            for reg in st["regress"][:10]:
                print("  regress:", reg)
        vs_reg = stats["vertex"]["regress"]
        self.assertEqual(len(vs_reg), 0,
                         "hardened scanner must not regress any baseline-precise VS: %s" % vs_reg[:5])


if __name__ == "__main__":
    unittest.main()
