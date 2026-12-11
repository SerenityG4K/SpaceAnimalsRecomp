"""Guard the live bank-7 binding and run its real C++ math offline."""
import re
import shutil
import subprocess
from pathlib import Path

import pytest

RENDERER = Path(__file__).resolve().parents[1] / "runtime/os/vk_render.cpp"


def _fov_block(source):
    # Match the block inside the vertex/fragment UBO loop, not an unrelated helper.
    ubo = source.index("auto& u = s.ubo[nvst][bank - 3];")
    end = source.index("if (bank < BANK_UBOS)", ubo)
    body = re.sub(r"//[^\n]*", "", source[ubo:end])
    match = re.search(r"^ {16}(if \(ubo_ok && bank == 7\b.*?^ {16}\})", body, re.M | re.S)
    assert match, "bank 7 needs a live FOV intercept inside the per-stage guest UBO bind loop"
    return match[1]


def test_fov_intercept_is_live_in_both_stages_and_patches_the_ring():
    source = RENDERER.read_text(encoding="utf-8")
    block = _fov_block(source)
    assert "nvst" not in block, "both vertex and fragment bank 7 must participate"
    assert re.search(r"(?:settings|settings_vivants)\(\)\.fov\b", block)
    assert re.search(r"\bfov\s*!=\s*100\b", block), "native FOV must not copy or modify the UBO"
    assert re.search(r"\boff\s*=\s*ring_take\(bi\.range\);", block)
    assert re.search(r"memcpy\((?:g\.ringptr\s*\+\s*off|words),\s*guest,\s*bi\.range\);", block)
    assert re.search(r"\bbi\s*=\s*\{g\.ring,\s*off,\s*bi\.range\};", block)
    writes = re.search(r"for\s*\(int i\s*:\s*\{([\d, ]+)\}\)\s*words\[i\]\s*\*=\s*factor;", block)
    assert writes, "the ring copy must scale Y by the same factor for both VPs"
    indices = [int(i) for i in writes[1].split(",")]
    assert sorted(indices) == [17, 21, 25, 29, 33, 37, 41, 45, 97, 101, 105, 109]


PROBE = r'''
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <limits>

struct Range { uint64_t addr, size; };
struct VkDescriptorBufferInfo { int buffer; uint64_t offset, range; };
struct Settings { int fov; } live{100};
Settings& settings() { return live; }
Settings& settings_vivants() { return live; }

alignas(float) uint8_t ring[4096];
struct { uint8_t* ringptr; int ring; uint64_t ringsize; } g{ring, 2, sizeof(ring)};
int allocations = 0;
uint64_t ring_take(uint64_t bytes) {
    assert(bytes <= sizeof(ring));
    ++allocations;
    return 0;
}
const void* GPTR(uint64_t addr) { return reinterpret_cast<const void*>(addr); }

@FACTOR@

VkDescriptorBufferInfo bind_fov(const Range& u, uint64_t bound_bytes) {
    bool ubo_ok = true;
    int bank = 7;
    VkDescriptorBufferInfo bi{1, 0, bound_bytes};
    @INTERCEPT@
    return bi;
}

int main() {
    float words[112] = {};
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
    words[97] = 3.0f;
    words[101] = -6.0f;
    words[105] = 9.0f;
    words[109] = 15.0f;
    words[111] = 42.0f; // Non-Y sentinel at end of previous VP.
    float before[112];
    std::memcpy(before, words, sizeof(words));
    const Range u{reinterpret_cast<uint64_t>(words), sizeof(words)};
    assert(fov_vp_factor(words + 32, 100) == 1.0);
    assert(fov_vp_factor(words + 32, 50) > 1.0);
    assert(bind_fov(u, sizeof(words)).buffer == 1);
    assert(allocations == 0 && std::memcmp(before, words, sizeof(words)) == 0);

    live.fov = 200;
    assert(bind_fov(u, sizeof(words)).buffer == g.ring);
    assert(allocations == 1 && std::memcmp(before, words, sizeof(words)) == 0);
    float patched[112];
    std::memcpy(patched, ring, sizeof(patched));
    assert(patched[13] == 19.0f);
    assert(std::abs(patched[17] - 2.0f) < 1e-6f);
    assert(std::abs(patched[21] + 1.0f) < 1e-6f);
    assert(std::abs(patched[25] - 3.0f) < 1e-6f);
    assert(std::abs(patched[29] - 4.0f) < 1e-6f);
    assert(std::abs(patched[33] - 1.0f/3) < 1e-6f);
    assert(std::abs(patched[37] + 1.0f/3) < 1e-6f);
    assert(std::abs(patched[41] - 1.0f/3) < 1e-6f);
    assert(std::abs(patched[45] + 4.0f) < 1e-6f);
    assert(std::abs(patched[97] - 1.0f) < 1e-6f);
    assert(std::abs(patched[101] + 2.0f) < 1e-6f);
    assert(std::abs(patched[105] - 3.0f) < 1e-6f);
    assert(std::abs(patched[109] - 5.0f) < 1e-6f);
    assert(patched[43] == 1.0f && patched[111] == 42.0f);

    assert(bind_fov(u, sizeof(words) - 4).buffer == 1); // Bound range lacks a full pair.
    words[43] = 0.0f; // Orthographic.
    assert(bind_fov(u, sizeof(words)).buffer == 1);
    words[43] = std::numeric_limits<float>::infinity();
    assert(bind_fov(u, sizeof(words)).buffer == 1);
    words[43] = 2.0f; // Native FOV >90°, doubling would cross the tan pole.
    assert(bind_fov(u, sizeof(words)).buffer == 1);
    assert(allocations == 1);
}
'''


def test_compiled_fov_math_and_ubo_snapshot(tmp_path):
    source = RENDERER.read_text(encoding="utf-8")
    block = _fov_block(source)
    factor = re.search(r"^double fov_vp_factor\([^\n]+\) \{.*?^\}", source, re.M | re.S)
    assert factor, "missing production VP factor helper"
    cxx = shutil.which("c++")
    if not cxx:
        pytest.skip("C++ compiler unavailable for the FOV probe")
    probe = PROBE.replace("@FACTOR@", factor[0]).replace("@INTERCEPT@", block)
    exe = tmp_path / "fov_probe"
    build = subprocess.run([cxx, "-std=c++17", "-x", "c++", "-o", str(exe), "-"],
                           input=probe, capture_output=True, text=True, timeout=30)
    assert build.returncode == 0, build.stderr
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
    assert run.returncode == 0, run.stderr
