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
import tempfile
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

    def test_spirv_admission_distinguishes_int64_arithmetic_and_atomics(self):
        cxx, flags = darwin_runtime_compile_flags()
        probe = r"""
#include "spirv_contract.h"
#include <cassert>
using hos::vkr::SpirvContract;
using hos::vkr::check_spirv_contract;
int main() {
    constexpr uint32_t cap = (2u << 16) | 17u;
    uint32_t words[] = {0x07230203, 0x00010600, 0, 8, 0, cap, 11, cap, 1};
    assert(check_spirv_contract(words, sizeof words, false) == SpirvContract::Compatible);
    words[8] = 12;
    assert(check_spirv_contract(words, sizeof words, false) == SpirvContract::NeedsInt64Atomics);
    assert(check_spirv_contract(words, sizeof words, true) == SpirvContract::Compatible);
    assert(check_spirv_contract(words, sizeof words - 1, true) == SpirvContract::Malformed);
    words[7] = (3u << 16) | 17u;
    assert(check_spirv_contract(words, sizeof words, true) == SpirvContract::Malformed);
    words[7] = 17;
    assert(check_spirv_contract(words, sizeof words, true) == SpirvContract::Malformed);
    words[0] ^= 0xff;
    assert(check_spirv_contract(words, sizeof words, true) == SpirvContract::Malformed);
}
"""
        with tempfile.TemporaryDirectory(prefix="recomp-spirv-contract-") as scratch:
            exe = os.path.join(scratch, "probe")
            cmd = [cxx, *flags, "-I" + os.path.join(build.RUNTIME, "os"), "-x", "c++", "-", "-o", exe]
            result = subprocess.run(cmd, input=probe, capture_output=True, text=True, timeout=20)
            self.assertEqual(result.returncode, 0, result.stderr)
            subprocess.run([exe], check=True, timeout=5)
    def test_spirv_admission_requires_push_constants_with_uniform_banks(self):
        # Constant-bank out-of-range zero-fill is shader-side (glsl.py cb()); a cached shader
        # translated before that contract reads its banks unguarded. Admission rule: any shader
        # declaring uniform-buffer variables (the constant banks) must also declare a push
        # constant variable (the bank sizes), else it is stale.
        cxx, flags = darwin_runtime_compile_flags()
        probe = r"""
#include "spirv_contract.h"
#include <cassert>
using hos::vkr::SpirvContract;
using hos::vkr::check_spirv_contract;
int main() {
    constexpr uint32_t var4 = (4u << 16) | 59u;   // OpVariable, 4 words
    // uniform buffer present, no push constant: stale pre-guard translation
    uint32_t stale[] = {0x07230203, 0x00010600, 0, 8, 0, var4, 10, 11, 2};
    assert(check_spirv_contract(stale, sizeof stale, false) == SpirvContract::MissingBankGuard);
    // uniform buffer plus push constant: the guarded contract
    uint32_t guarded[] = {0x07230203, 0x00010600, 0, 8, 0, var4, 10, 11, 2, var4, 12, 13, 9};
    assert(check_spirv_contract(guarded, sizeof guarded, false) == SpirvContract::Compatible);
    // no uniform banks at all: legitimately guard-free (never reads constant banks)
    uint32_t nobanks[] = {0x07230203, 0x00010600, 0, 8, 0, var4, 10, 11, 9};
    assert(check_spirv_contract(nobanks, sizeof nobanks, false) == SpirvContract::Compatible);
    // header-only streams are malformed; one filler instruction without variables is compatible
    uint32_t bare[] = {0x07230203, 0x00010600, 0, 8, 0, (1u << 16)};
    assert(check_spirv_contract(bare, sizeof bare, false) == SpirvContract::Compatible);
}
"""
        with tempfile.TemporaryDirectory(prefix="recomp-spirv-bankguard-") as scratch:
            exe = os.path.join(scratch, "probe")
            cmd = [cxx, *flags, "-I" + os.path.join(build.RUNTIME, "os"), "-x", "c++", "-", "-o", exe]
            result = subprocess.run(cmd, input=probe, capture_output=True, text=True, timeout=20)
            self.assertEqual(result.returncode, 0, result.stderr)
            subprocess.run([exe], check=True, timeout=5)

    def test_spirv_admission_depth_image_abi_binding_types(self):
        # StaleDepthImageAbi must follow the binding's own type chain (OpVariable -> OpTypePointer
        # -> OpTypeRuntimeArray/OpTypeArray -> OpTypeImage), not the mere presence of a depth=1
        # image: glslang always emits one for the shadow OpTypeSampledImage, even when binding 9
        # was never retargeted. Cases: correct mirror, unretargeted mirror, dual-depth corruption,
        # depth-2D image without mirror, and arrayed depth image (future shapes must pass).
        cxx, flags = darwin_runtime_compile_flags()
        probe = r"""
#include "spirv_contract.h"
#include <cassert>
#include <vector>
using hos::vkr::SpirvContract;
using hos::vkr::check_spirv_contract;
static void emit(std::vector<uint32_t>& w, uint32_t op, std::vector<uint32_t> ops) {
    w.push_back(((uint32_t)ops.size() + 1) << 16 | op);
    for (uint32_t x : ops) w.push_back(x);
}
// Layout mirrors the real corpus: variable -> pointer -> runtime array -> image.
// ids: image types 100 (depth per param), ptr 200, array 300, variable 400/401, extra image 500.
static std::vector<uint32_t> build(int b1depth, int b9depth, bool with_b9, bool extra_depth2d, bool extra_arrayed) {
    std::vector<uint32_t> w = {0x07230203, 0x00010600, 0, 0, 0};
    emit(w, 25, {100, 3, 1, (uint32_t)b1depth, 0, 0, 1, 0});   // OpTypeImage 2D depth=b1depth non-arrayed
    emit(w, 29, {300, 100});                                  // runtime array of it
    emit(w, 32, {200, 0, 300});                               // pointer (uniform storage class value irrelevant here)
    emit(w, 59, {200, 400, 0});                               // variable 400 (UniformConstant : les textures)
    emit(w, 71, {400, 34, 2});                                // set 2
    emit(w, 71, {400, 33, 1});                                // binding 1
    if (with_b9) {
        emit(w, 25, {101, 3, 1, (uint32_t)b9depth, 0, 0, 1, 0});
        emit(w, 29, {301, 101});
        emit(w, 32, {201, 0, 301});
        emit(w, 59, {201, 401, 0});
        emit(w, 71, {401, 34, 2});
        emit(w, 71, {401, 33, 9});
    }
    if (extra_depth2d)
        emit(w, 25, {500, 3, 1, 1, (uint32_t)extra_arrayed, 0, 1, 0});   // depth=1 image, arrayed per param
    return w;
}
int main() {
    {   // correct: binding1 depth=0, binding9 depth=1 — the retargeted mirror
        auto w = build(0, 1, true, false, false);
        assert(check_spirv_contract(w.data(), w.size() * 4, false) == SpirvContract::Compatible);
    }
    {   // unretargeted: binding9 still depth=0 (a depth=1 wrapper type exists regardless) — reject
        auto w = build(0, 0, true, true, false);
        assert(check_spirv_contract(w.data(), w.size() * 4, false) == SpirvContract::StaleDepthImageAbi);
    }
    {   // Depth = 2 (« no indication ») is not proof of depth either — the mirror is unretargeted
        auto w = build(0, 2, true, true, false);
        assert(check_spirv_contract(w.data(), w.size() * 4, false) == SpirvContract::StaleDepthImageAbi);
    }
    {   // dual-depth corruption: binding1 depth=1 — reject
        auto w = build(1, 1, true, false, false);
        assert(check_spirv_contract(w.data(), w.size() * 4, false) == SpirvContract::StaleDepthImageAbi);
    }
    {   // pre-mirror artifact: depth-2D simple image, no binding 9 at all — reject
        auto w = build(0, 0, false, true, false);
        assert(check_spirv_contract(w.data(), w.size() * 4, false) == SpirvContract::StaleDepthImageAbi);
    }
    {   // future shapes: arrayed depth image without binding 9 — not this contract's target
        auto w = build(0, 0, false, true, true);
        assert(check_spirv_contract(w.data(), w.size() * 4, false) == SpirvContract::Compatible);
    }
    {   // no shadow sampling at all: binding1 depth=0 alone — compatible
        auto w = build(0, 0, false, false, false);
        assert(check_spirv_contract(w.data(), w.size() * 4, false) == SpirvContract::Compatible);
    }
}
"""
        with tempfile.TemporaryDirectory(prefix="recomp-spirv-depth-") as scratch:
            exe = os.path.join(scratch, "probe")
            cmd = [cxx, *flags, "-I" + os.path.join(build.RUNTIME, "os"), "-x", "c++", "-", "-o", exe]
            result = subprocess.run(cmd, input=probe, capture_output=True, text=True, timeout=20)
            self.assertEqual(result.returncode, 0, result.stderr)
            subprocess.run([exe], check=True, timeout=5)

    def test_spirv_admission_sampler_abi(self):
        # StaleSamplerAbi: a shader indexing SMP (set 2 binding 8) without the smt translation
        # table (set 2 binding 7) reads outside the compact array — a pre-47b1e8c cache artifact.
        # The table must be in the SAME descriptor set: binding 7 elsewhere does not count.
        cxx, flags = darwin_runtime_compile_flags()
        probe = r"""
#include "spirv_contract.h"
#include <cassert>
#include <vector>
using hos::vkr::SpirvContract;
using hos::vkr::check_spirv_contract;
static void emit(std::vector<uint32_t>& w, uint32_t op, std::vector<uint32_t> ops) {
    w.push_back(((uint32_t)ops.size() + 1) << 16 | op);
    for (uint32_t x : ops) w.push_back(x);
}
// Minimal modules: the contract reads decorations only — set 2 bindings 7 (smt) and 8 (SMP).
static std::vector<uint32_t> build(bool smt, bool smp, uint32_t smt_set) {
    std::vector<uint32_t> w = {0x07230203, 0x00010600, 0, 0, 0};
    if (smt) {
        emit(w, 71, {400, 34, smt_set});   // set
        emit(w, 71, {400, 33, 7});         // binding 7
    }
    if (smp) {
        emit(w, 71, {401, 34, 2});
        emit(w, 71, {401, 33, 8});         // binding 8
    }
    return w;
}
int main() {
    {   // SMP without smt — stale artifact, reject
        auto w = build(false, true, 2);
        assert(check_spirv_contract(w.data(), w.size() * 4, false) == SpirvContract::StaleSamplerAbi);
    }
    {   // smt in another descriptor set does not count — reject
        auto w = build(true, true, 1);
        assert(check_spirv_contract(w.data(), w.size() * 4, false) == SpirvContract::StaleSamplerAbi);
    }
    {   // smt + SMP in set 2 — current ABI
        auto w = build(true, true, 2);
        assert(check_spirv_contract(w.data(), w.size() * 4, false) == SpirvContract::Compatible);
    }
    {   // smt alone, no SMP indexing — compatible
        auto w = build(true, false, 2);
        assert(check_spirv_contract(w.data(), w.size() * 4, false) == SpirvContract::Compatible);
    }
    {   // a bare header is not a cache artifact at all — framing rejects it before any ABI check
        std::vector<uint32_t> w = {0x07230203, 0x00010600, 0, 0, 0};
        assert(check_spirv_contract(w.data(), w.size() * 4, false) == SpirvContract::Malformed);
    }
}
"""
        with tempfile.TemporaryDirectory(prefix="recomp-spirv-sampabi-") as scratch:
            exe = os.path.join(scratch, "probe")
            cmd = [cxx, *flags, "-I" + os.path.join(build.RUNTIME, "os"), "-x", "c++", "-", "-o", exe]
            result = subprocess.run(cmd, input=probe, capture_output=True, text=True, timeout=20)
            self.assertEqual(result.returncode, 0, result.stderr)
            subprocess.run([exe], check=True, timeout=5)


if __name__ == "__main__":
    unittest.main()
