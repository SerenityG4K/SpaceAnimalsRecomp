#!/usr/bin/env python3
"""Guard the live bank-7 binding and run its real C++ math offline."""
import os
import re
import subprocess
import sys
from pathlib import Path

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
RECOMP = os.path.dirname(HERE)
sys.path.insert(0, RECOMP)

import build  # noqa: E402
import plateforme  # noqa: E402

RENDERER = Path(build.RUNTIME) / "os" / "vk_render.cpp"


def _fov_block(source):
    # Match the block inside the vertex/fragment UBO loop, not an unrelated helper.
    ubo = source.index("auto& u = s.ubo[nvst][bank - 3];")
    end = source.index("if (bank < BANK_UBOS)", ubo)
    body = re.sub(r"//[^\n]*", "", source[ubo:end])
    match = re.search(r"^ {16}(if \(ubo_ok && bank == 7\b.*?^ {16}\})", body, re.M | re.S)
    assert match, "bank 7 needs a live FOV intercept inside the per-stage guest UBO bind loop"
    return match[1]


def _fov_latch(source):
    match = re.search(
        r"^void begin_frame\(\) \{\n\s*if \(g\.recording\) return;\n"
        r"(?: +//[^\n]*\n)*\s*(if \(g\.fov_frame != g\.cur_frame\) \{.*?^ {4}\})",
        source, re.M | re.S,
    )
    assert match, "FOV must be captured at the frame boundary"
    return match[1]


def _patch_helper(source):
    match = re.search(r"^void patch_fov_bank\([^\n]+\) \{.*?^\}", source, re.M | re.S)
    assert match, "missing production bank-7 ring patch"
    return match[0]


def test_fov_intercept_is_live_in_both_stages_and_patches_the_ring():
    source = RENDERER.read_text(encoding="utf-8")
    block = _fov_block(source)
    assert not re.search(r"\b(?:nvst|si)\b", block), "both vertex and fragment bank 7 must participate"
    draw = source[source.index("void draw_verrouille(const DrawCall& d, DrawTimer& dtm) {"):]
    assert re.search(r"const int fov\s*=\s*g\.fov;\s*for \(int si", draw)
    assert re.search(r"g\.fov\s*=\s*std::clamp\(settings\(\)\.fov,\s*50,\s*200\)", _fov_latch(source))
    assert "settings().fov" not in block
    assert re.search(r"\bfov\s*!=\s*100\b", block), "native FOV must not copy or modify the UBO"
    assert re.search(r"mem_valid\(u\.addr,\s*bi\.range\)", block)
    assert re.search(r"patch_fov_bank\(u\.addr,\s*fov,\s*bi\);", block)
    patch = _patch_helper(source)
    assert re.search(r"\.off\s*=\s*ring_take\(bi\.range\);", patch)
    assert re.search(r"memcpy\(words,\s*c\.raw\.data\(\),\s*bi\.range\);", patch)
    assert re.search(r"\bbi\s*=\s*\{g\.ring,\s*c\.off,\s*bi\.range\};", patch)
    writes = re.findall(r"for\s*\(int i\s*:\s*\{([\d, ]+)\}\)\s*words\[i\]\s*\*=\s*(\w+);", patch)
    rows = [(sorted(int(i) for i in row.split(",")), factor) for row, factor in writes]
    assert rows == [([17, 21, 25, 29, 33, 37, 41, 45], "factor"),
                    ([97, 101, 105, 109], "prev_factor")]


PROBE = r'''
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <vector>

struct Range { uint64_t addr, size; };
struct VkDescriptorBufferInfo { int buffer; uint64_t offset, range; };
struct Settings { int fov; } live{100};
Settings& settings() { return live; }
Settings& settings_vivants() { return live; }

alignas(float) uint8_t ring[4096];
struct {
    uint8_t* ringptr;
    int ring;
    uint64_t ringsize, ringoff = 256;
    uint64_t cur_frame = 0, fov_frame = ~0ull;
    int fov = 100;
} g{ring, 2, sizeof(ring)};
uint64_t g_banques_gen = 1;
bool guest_readable = true;
bool mem_valid(uint64_t, uint64_t) { return guest_readable; }
int allocations = 0;
uint64_t ring_take(uint64_t bytes) {
    const uint64_t off = (g.ringoff + 255) & ~255ull;
    assert(off + bytes <= sizeof(ring));
    g.ringoff = off + bytes;
    ++allocations;
    return off;
}
const void* GPTR(uint64_t addr) {
    assert(guest_readable && "must validate the entire bank before touching guest memory");
    return reinterpret_cast<const void*>(addr);
}

@FACTOR@
@PATCH_HELPER@

void start_recording() {
    @LATCH@
}

VkDescriptorBufferInfo bind_fov(const Range& u, uint64_t bound_bytes) {
    bool ubo_ok = true;
    int bank = 7;
    VkDescriptorBufferInfo bi{1, 0, bound_bytes};
    const int fov = g.fov;
    @INTERCEPT@
    return bi;
}

int main(int argc, char** argv) {
    assert(argc == 2);
    float words[113] = {};
    words[13] = 19.0f; // View y translation must not change in the two-stage path.
    words[17] = 6.0f;
    words[21] = -3.0f;
    words[25] = 9.0f;
    words[29] = 12.0f;
    words[33] = 1.0f;
    words[37] = -1.0f;
    words[41] = 1.0f;
    words[43] = 1.0f; // |w.xyz|=1, |y.xyz|=sqrt(3): native FOV is 60 degrees.
    words[45] = -12.0f;
    words[97] = 2.0f;
    words[101] = -4.0f;
    words[105] = 4.0f;
    words[107] = 3.0f; // Previous |w.xyz|=3, |y.xyz|=6: factor is exactly 3/8 at 200%.
    words[109] = 15.0f;
    words[111] = 42.0f; // Non-Y sentinel at end of previous VP.
    float before[113];
    std::memcpy(before, words, sizeof(words));
    const Range u{reinterpret_cast<uint64_t>(words), sizeof(words)};
    assert(fov_vp_factor(words + 32, 100) == 1.0);
    assert(fov_vp_factor(words + 32, 50) > 1.0);
    start_recording();
    assert(bind_fov(u, sizeof(words)).buffer == 1);
    assert(allocations == 0 && std::memcmp(before, words, sizeof(words)) == 0);

    if (!std::strcmp(argv[1], "memory")) {
        live.fov = 200;
        ++g.cur_frame;
        start_recording();
        guest_readable = false;
        assert(bind_fov(u, sizeof(words)).buffer == 1);
        assert(allocations == 0);
        return 0;
    }
    if (!std::strcmp(argv[1], "cache")) {
        live.fov = 200;
        ++g.cur_frame;
        start_recording();
        auto first = bind_fov(u, sizeof(words));
        assert(first.buffer == g.ring && first.offset == 256 && allocations == 1);
        for (int i = 0; i < 5000; ++i) {
            assert(bind_fov(u, sizeof(words)).offset == first.offset && allocations == 1);
        }
        // Distinct stage addresses can also repeat without evicting each other on every draw.
        const Range other{reinterpret_cast<uint64_t>(before), sizeof(before)};
        auto second = bind_fov(other, sizeof(before));
        assert(second.offset != first.offset && allocations == 2);
        assert(bind_fov(u, sizeof(words)).offset == first.offset);
        assert(bind_fov(other, sizeof(before)).offset == second.offset && allocations == 2);
        words[111] = 54.0f; // Update outside the transformed rows at the same address.
        auto changed = bind_fov(u, sizeof(words));
        assert(changed.offset != first.offset && allocations == 3);
        float orig_tail, changed_tail;
        std::memcpy(&orig_tail, ring + first.offset + 111 * sizeof(float), sizeof(float));
        std::memcpy(&changed_tail, ring + changed.offset + 111 * sizeof(float), sizeof(float));
        assert(orig_tail == 42.0f && changed_tail == 54.0f);
        // The same guest address and bytes with a different range must not reuse an old descriptor.
        auto shorter = bind_fov(u, sizeof(words) - 4);
        assert(shorter.offset != changed.offset && shorter.range == sizeof(words) - 4 && allocations == 4);
        ++g_banques_gen;
        auto next = bind_fov(u, sizeof(words));
        assert(next.offset != changed.offset && allocations == 5);
        g.ringoff = g.ringsize;
        assert(bind_fov(u, sizeof(words)).offset == next.offset && allocations == 5);
        ++g_banques_gen;
        assert(bind_fov(u, sizeof(words)).buffer == 1 && allocations == 5);
        return 0;
    }
    if (!std::strcmp(argv[1], "frame")) {
        live.fov = 200;
        start_recording(); // A new submission in the same presented frame.
        assert(bind_fov(u, sizeof(words)).buffer == 1 && allocations == 0);
        ++g.cur_frame;
        start_recording();
        const auto wide = bind_fov(u, sizeof(words));
        assert(g.fov == 200 && wide.buffer == g.ring && allocations == 1);
        live.fov = 50;
        start_recording();
        assert(bind_fov(u, sizeof(words)).offset == wide.offset && allocations == 1);
        ++g.cur_frame;
        start_recording();
        assert(g.fov == 50 && bind_fov(u, sizeof(words)).offset != wide.offset && allocations == 2);
        return 0;
    }

    live.fov = 200;
    ++g.cur_frame;
    start_recording();
    const auto first = bind_fov(u, sizeof(words));
    assert(first.buffer == g.ring && first.offset == 256);
    assert(allocations == 1 && std::memcmp(before, words, sizeof(words)) == 0);
    float patched[113];
    std::memcpy(patched, ring + first.offset, sizeof(patched));
    assert(patched[13] == 19.0f);
    assert(std::abs(patched[17] - 2.0f) < 1e-6f);
    assert(std::abs(patched[21] + 1.0f) < 1e-6f);
    assert(std::abs(patched[25] - 3.0f) < 1e-6f);
    assert(std::abs(patched[29] - 4.0f) < 1e-6f);
    assert(std::abs(patched[33] - 1.0f/3) < 1e-6f);
    assert(std::abs(patched[37] + 1.0f/3) < 1e-6f);
    assert(std::abs(patched[41] - 1.0f/3) < 1e-6f);
    assert(std::abs(patched[45] + 4.0f) < 1e-6f);
    assert(std::abs(patched[97] - 0.75f) < 1e-6f);
    assert(std::abs(patched[101] + 1.5f) < 1e-6f);
    assert(std::abs(patched[105] - 1.5f) < 1e-6f);
    assert(std::abs(patched[109] - 5.625f) < 1e-6f);
    assert(patched[43] == 1.0f && patched[111] == 42.0f);

    assert(bind_fov(u, sizeof(words) - 8).buffer == 1); // Bound range lacks a full pair.
    words[43] = 0.0f; // Orthographic.
    assert(bind_fov(u, sizeof(words)).buffer == 1);
    words[43] = std::numeric_limits<float>::infinity();
    assert(bind_fov(u, sizeof(words)).buffer == 1);
    words[43] = 2.0f; // Native FOV >90°, doubling would cross the tan pole.
    assert(bind_fov(u, sizeof(words)).buffer == 1);
    assert(allocations == 1);

    words[43] = 1.0f;
    words[107] = 12.0f; // Only the previous camera crosses the pole; it must remain untouched.
    const auto cross = bind_fov(u, sizeof(words));
    assert(cross.buffer == g.ring);
    std::memcpy(patched, ring + cross.offset, sizeof(patched));
    assert(std::abs(patched[33] - 1.0f/3) < 1e-6f && patched[97] == 2.0f && patched[109] == 15.0f);
}
'''


@pytest.fixture(scope="module")
def compiled_probe(tmp_path_factory):
    source = RENDERER.read_text(encoding="utf-8")
    block = _fov_block(source)
    factor = re.search(r"^double fov_vp_factor\([^\n]+\) \{.*?^\}", source, re.M | re.S)
    assert factor, "missing production VP factor helper"
    cxx, nom, _ = build.compilateur_genere()
    if nom != "clang":
        raise RuntimeError(f"expected clang, got {nom}")
    target = plateforme.cible_darwin(cxx)
    probe = (PROBE.replace("@FACTOR@", factor[0]).replace("@INTERCEPT@", block)
             .replace("@PATCH_HELPER@", _patch_helper(source)).replace("@LATCH@", _fov_latch(source)))
    exe = tmp_path_factory.mktemp("fov") / "fov_probe"
    compile_run = subprocess.run(
        [cxx, *build.BASE_FLAGS, "-O1", "-w", *target, "-x", "c++", "-o", str(exe), "-"],
        input=probe, capture_output=True, text=True, timeout=30)
    assert compile_run.returncode == 0, compile_run.stderr
    return exe


@pytest.mark.skipif(sys.platform != "darwin", reason="Darwin-only FOV patch probe")
@pytest.mark.parametrize("mode", ["math", "memory", "cache", "frame"])
def test_compiled_fov_guards(compiled_probe, mode):
    run = subprocess.run([str(compiled_probe), mode], capture_output=True, text=True, timeout=10)
    assert run.returncode == 0, run.stderr
