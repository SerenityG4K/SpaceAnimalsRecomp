#!/usr/bin/env python3
"""Darwin wide virtual-display regression tests.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_wide_display.py

The probe compiles the production hle_gfx.cpp directly (pattern: test_darwin_hle_os.py)
and drives its internal wide_display()/vi_max_resolution() in one fresh process per case,
so the production launch-time caches still behave exactly as they do in the game.  It maps
one scratch guest page and also executes vi_list_displays, vi_max_resolution with a real
out-pointer, and nvnWindowInitialize.  Pure Python source scans pin the exact wiring shape.
"""
import os
import re
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
RECOMP = os.path.dirname(HERE)
sys.path.insert(0, RECOMP)

import build  # noqa: E402
import plateforme  # noqa: E402

HLE_GFX_CPP = os.path.join(build.RUNTIME, "os", "hle_gfx.cpp")
GFX_H = os.path.join(build.RUNTIME, "os", "gfx.h")

# hle_gfx.cpp is included directly so the probe can drive wide_display(),
# vi_list_displays(), vi_max_resolution() and nvnWindowInitialize() (anonymous namespace).
# The process is spawned once per scenario: display_mode() and wide_display cache their
# launch-time value by design, so no test hook or reset changes production behavior.
WIDE_DISPLAY_PROBE = r'''
#include "hle_gfx.cpp"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/mman.h>

uint64_t rt_cntvct() { return 0; }
uint64_t rt_cntfrq() { return 31250000; }

namespace hos {
int g_verbose = 0;
bool g_trace_nvn = false;
std::atomic<bool> g_svc_timing{false};

void logf(const char*, const char*, ...) {}
[[noreturn]] void panic(const char* fmt, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    std::fprintf(stderr, "PANIC %s\n", b);
    std::exit(42);
}

std::string symbolize(uint64_t a) {
    char b[32];
    std::snprintf(b, sizeof b, "0x%llx", (unsigned long long)a);
    return b;
}
uint64_t register_native(const char*, RecompFn) { return 0; }
void rename_native(uint64_t, const std::string&) {}
bool override_export(const char*, RecompFn) { return false; }
uint64_t current_thread_id() { return 0; }
std::shared_ptr<KObject> hle_make_system_event(CPUState*, uint64_t) { return nullptr; }

static Settings g_probe_settings;
const Settings& settings() { return g_probe_settings; }

static int g_screen_w = 2560, g_screen_h = 1440;
void gfx_screen_size(int* w, int* h) {
    if (w) *w = g_screen_w;
    if (h) *h = g_screen_h;
}

static int g_open_calls = 0, g_open_w = 0, g_open_h = 0;
void gfx_open_window(int width, int height) {
    g_open_calls++;
    g_open_w = width;
    g_open_h = height;
}

namespace nvn {
void gpu_finish() {}
void gpu_fence(uint64_t) {}
void gpu_wait_sync(uint64_t) {}
void gpu_present(uint64_t, uint64_t, const int32_t*, const float*) {}
void gpu_pool_released(uint64_t, uint64_t) {}
void gpu_texture_released(uint64_t) {}
void gpu_acquire_wait() {}
void sync_reset(uint64_t) {}
void sync_signal_now(uint64_t) {}
int sync_wait(uint64_t, int64_t) { return 0; }
}  // namespace nvn

namespace vkr {
void pool_flushed(uint64_t, uint64_t) {}
void probe_tex_init(uint64_t) {}
}  // namespace vkr

static bool map_guest(uint64_t addr, uint64_t size) {
    void* want = guest_ptr<void>(addr);
    return mmap(want, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == want;
}

static constexpr uint64_t BASE = STACK_BASE + 0x10000;
static constexpr uint64_t WINDOW_OBJ = BASE;
static constexpr uint64_t BUILDER_OBJ = BASE + 0x40;
static constexpr uint64_t TEXTURE_OBJ = BASE + 0x80;
static constexpr uint64_t OUT_RESOLUTION = BASE + 0xc0;
static constexpr uint64_t DISPLAY_INFO = BASE + 0x100;
static constexpr uint32_t OUT_SENTINEL = 0xdeadbeefu;

static int run_case(int resolution, int ax, int ay, int screen_w, int screen_h) {
    g_probe_settings.resolution = resolution;
    g_probe_settings.aspect_x = ax;
    g_probe_settings.aspect_y = ay;
    g_screen_w = screen_w;
    g_screen_h = screen_h;

    if (!map_guest(BASE, 0x1000)) {
        std::fprintf(stderr, "FAIL map guest scratch page\n");
        return 1;
    }

    // One builder with one 1280x720 texture: distinct from every virtual 1440p/1080p size,
    // so the nvnWindowInitialize branch actually taken is visible in gfx_open_window.
    g_winb.map[BUILDER_OBJ].tex.push_back(TEXTURE_OBJ);
    g_winb.map[BUILDER_OBJ].interval = 1;
    g_tex.map[TEXTURE_OBJ].b.w = 1280;
    g_tex.map[TEXTURE_OBJ].b.h = 720;

    int w = 0, h = 0;
    const bool wide = wide_display(&w, &h);
    int vw = 0, vh = 0;
    const bool exported = gfx_virtual_display(&vw, &vh);

    CPUState list_ctx{};
    list_ctx.x[0] = DISPLAY_INFO;
    list_ctx.x[1] = 1;
    vi_list_displays(&list_ctx);
    const uint64_t list_w = rd64(DISPLAY_INFO + 0x50);
    const uint64_t list_h = rd64(DISPLAY_INFO + 0x58);

    wr32(OUT_RESOLUTION, OUT_SENTINEL);
    CPUState max_ctx{};
    max_ctx.x[0] = OUT_RESOLUTION;
    vi_max_resolution(&max_ctx);
    const uint32_t out_resolution = rd32(OUT_RESOLUTION);

    CPUState win_ctx{};
    win_ctx.x[0] = WINDOW_OBJ;
    win_ctx.x[1] = BUILDER_OBJ;
    nvnWindowInitialize(&win_ctx);

    std::printf("wide=%d w=%d h=%d exported=%d vw=%d vh=%d vmax=0x%llx vout=%x "
                "open=%d,%dx%d list=%llux%llu winret=%llu\n",
                wide ? 1 : 0, w, h, exported ? 1 : 0, vw, vh,
                (unsigned long long)max_ctx.x[0], out_resolution,
                g_open_calls, g_open_w, g_open_h,
                (unsigned long long)list_w, (unsigned long long)list_h,
                (unsigned long long)win_ctx.x[0]);
    return 0;
}
}  // namespace hos

int main(int argc, char** argv) {
    if (argc != 6) return 64;
    return hos::run_case(std::atoi(argv[1]), std::atoi(argv[2]), std::atoi(argv[3]),
                         std::atoi(argv[4]), std::atoi(argv[5]));
}
'''

PROBE_RE = re.compile(
    r"wide=(\d+) w=(\d+) h=(\d+) exported=(\d+) vw=(\d+) vh=(\d+) "
    r"vmax=0x([0-9a-fA-F]+) vout=([0-9a-fA-F]+) open=(\d+),(\d+)x(\d+) "
    r"list=(\d+)x(\d+) winret=(\d+)"
)
OUT_SENTINEL = 0xDEADBEEF
PROBE_TEXTURE_SIZE = (1280, 720)


@unittest.skipUnless(sys.platform == "darwin", "Darwin-only hle_gfx probe")
class DarwinWideDisplayProbeTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._td = tempfile.TemporaryDirectory()
        cls.probe_exe = cls._compile_probe(cls._td.name)

    @classmethod
    def tearDownClass(cls):
        cls._td.cleanup()

    @classmethod
    def _compile_probe(cls, td):
        cxx, nom, _ = build.compilateur_genere()
        if nom != "clang":
            raise RuntimeError(f"expected clang, got {nom}")
        target = plateforme.cible_darwin(cxx)
        common = build.BASE_FLAGS + ["-O1", "-w", "-I" + os.path.join(build.RUNTIME, "os")] + target
        probe_cpp = os.path.join(td, "wide_display_probe.cpp")
        with open(probe_cpp, "w", encoding="utf-8") as f:
            f.write(WIDE_DISPLAY_PROBE)
        obj = os.path.join(td, "wide_display_probe.o")
        r = subprocess.run([cxx, *common, "-c", probe_cpp, "-o", obj], capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError(f"compile wide_display probe failed:\n{r.stderr}")
        exe = os.path.join(td, "wide_display_probe")
        r = subprocess.run([cxx, *target, "-pthread", "-o", exe, obj], capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError(f"link wide_display probe failed:\n{r.stderr}")
        return exe

    def run_probe(self, resolution, aspect_x, aspect_y, screen_w, screen_h):
        args = [str(v) for v in (resolution, aspect_x, aspect_y, screen_w, screen_h)]
        r = subprocess.run([self.probe_exe, *args], capture_output=True, text=True, timeout=8)
        self.assertEqual(0, r.returncode,
                         f"probe exited {r.returncode}\nstdout:\n{r.stdout}\nstderr:\n{r.stderr}")
        m = PROBE_RE.fullmatch(r.stdout.strip())
        self.assertIsNotNone(m, f"unexpected probe output: {r.stdout!r}")
        (wide, w, h, exported, vw, vh, vmax, vout,
         open_calls, open_w, open_h, list_w, list_h, winret) = m.groups()
        return {
            "wide": int(wide), "w": int(w), "h": int(h),
            "exported": int(exported), "vw": int(vw), "vh": int(vh),
            "vmax": int(vmax, 16), "vout": int(vout, 16),
            "open_calls": int(open_calls), "open_w": int(open_w), "open_h": int(open_h),
            "list_w": int(list_w), "list_h": int(list_h), "winret": int(winret),
        }

    def assert_case(self, got, wide, w, h, vmax, mode=None):
        self.assertEqual(wide, got["wide"], "wide_display boolean")
        self.assertEqual((w, h), (got["w"], got["h"]), "wide_display size")
        self.assertEqual(wide, got["exported"], "gfx_virtual_display boolean matches")
        self.assertEqual((w, h), (got["vw"], got["vh"]), "gfx_virtual_display size matches")
        self.assertEqual(vmax, got["vmax"], "vi_max_resolution result")
        self.assertEqual((w, h), (got["list_w"], got["list_h"]),
                         "vi_list_displays reports the virtual display size")
        self.assertEqual(1, got["winret"], "nvnWindowInitialize succeeds")
        self.assertEqual(1, got["open_calls"], "nvnWindowInitialize opens one host window")
        if wide:
            self.assertEqual((w, h), (got["open_w"], got["open_h"]),
                             "wide path opens the virtual display size")
            self.assertEqual(OUT_SENTINEL, got["vout"],
                             "wide vi_max_resolution leaves the output slot unmodified")
        else:
            self.assertEqual(PROBE_TEXTURE_SIZE, (got["open_w"], got["open_h"]),
                             "16:9 path preserves the original texture-size window open")
            self.assertIsNotNone(mode, "narrow cases must declare their expected display mode")
            self.assertEqual(mode, got["vout"], "narrow vi_max_resolution writes the display mode")

    def test_16_9_keeps_the_mode_display_and_vi_max_resolution_succeeds(self):
        got = self.run_probe(1440, 16, 9, 2560, 1440)
        self.assert_case(got, 0, 2560, 1440, 0, mode=2)

    def test_21_9_at_1440p_widens_to_3360_and_disables_vi_max_resolution(self):
        got = self.run_probe(1440, 21, 9, 2560, 1440)
        self.assert_case(got, 1, 3360, 1440, 0xC72)

    def test_32_9_at_1440p_widens_to_5120(self):
        got = self.run_probe(1440, 32, 9, 2560, 1440)
        self.assert_case(got, 1, 5120, 1440, 0xC72)

    def test_auto_aspect_uses_the_host_screen_ratio(self):
        got = self.run_probe(1440, 0, 0, 3440, 1440)
        self.assert_case(got, 1, 3440, 1440, 0xC72)

    def test_auto_aspect_scales_the_host_ratio_across_heights(self):
        # 3440/1440 = 43/18; at 1080p the width must be recomputed as 1080*43/18,
        # not copied from the host width or from a same-height coincidence.
        got = self.run_probe(1080, 0, 0, 3440, 1440)
        self.assert_case(got, 1, 2580, 1080, 0xC72)

    def test_auto_resolution_and_auto_aspect_together_use_a_wide_host_screen(self):
        got = self.run_probe(0, 0, 0, 3440, 1440)
        self.assert_case(got, 1, 3440, 1440, 0xC72)

    def test_auto_resolution_and_auto_aspect_together_keep_a_16_9_host_screen_narrow(self):
        got = self.run_probe(0, 0, 0, 2560, 1440)
        self.assert_case(got, 0, 2560, 1440, 0, mode=2)

    def test_auto_aspect_zero_host_dimensions_fall_back_to_16_9(self):
        got = self.run_probe(1440, 0, 0, 0, 0)
        self.assert_case(got, 0, 2560, 1440, 0, mode=2)

    def test_auto_aspect_negative_host_dimensions_fall_back_to_16_9(self):
        got = self.run_probe(1440, 0, 0, -3440, 1440)
        self.assert_case(got, 0, 2560, 1440, 0, mode=2)

    def test_auto_aspect_ratio_is_clamped_to_four_to_one(self):
        # 5760/1080 = 5.333: auto must be capped at the same 4:1 ceiling as explicit ratios.
        got = self.run_probe(1080, 0, 0, 5760, 1080)
        self.assert_case(got, 1, 4320, 1080, 0xC72)

    def test_width_is_rounded_to_an_even_pixel_count(self):
        # 1080 * (17/8) / 2 = 1147.5: lround must choose 1148, then double it.
        got = self.run_probe(1080, 17, 8, 1920, 1080)
        self.assert_case(got, 1, 2296, 1080, 0xC72)
        self.assertEqual(0, got["w"] % 2, "virtual display width stays even")

    def test_narrower_aspect_does_not_shrink_the_16_9_engine_display(self):
        got = self.run_probe(1440, 4, 3, 2560, 1440)
        self.assert_case(got, 0, 2560, 1440, 0, mode=2)

    def test_threshold_lower_side_stays_at_the_mode_size(self):
        # 1366/768 = 1.7786, below the 16/9 + 0.01 hysteresis threshold.
        got = self.run_probe(1080, 1366, 768, 1920, 1080)
        self.assert_case(got, 0, 1920, 1080, 0, mode=1)

    def test_threshold_upper_side_widens(self):
        # 179/100 = 1.79, above the threshold: 1080*1.79/2 = 966.6 -> 967*2.
        got = self.run_probe(1080, 179, 100, 1920, 1080)
        self.assert_case(got, 1, 1934, 1080, 0xC72)


def function_body(source, name):
    start = source.find(name)
    if start < 0:
        return ""
    brace = source.find("{", start)
    if brace < 0:
        return ""
    depth = 0
    for i in range(brace, len(source)):
        if source[i] == "{":
            depth += 1
        elif source[i] == "}":
            depth -= 1
            if depth == 0:
                return source[brace:i + 1]
    return ""


class DarwinWideDisplaySourceScanTest(unittest.TestCase):
    """Static guards: the exported declaration and the three call-site wirings must not drift."""

    @classmethod
    def setUpClass(cls):
        with open(HLE_GFX_CPP, encoding="utf-8") as f:
            cls.cpp = f.read()
        with open(GFX_H, encoding="utf-8") as f:
            cls.h = f.read()

    def test_gfx_h_declares_virtual_display(self):
        self.assertRegex(self.h, r"bool\s+gfx_virtual_display\s*\(\s*int\*\s*w\s*,\s*int\*\s*h\s*\)",
                         "gfx.h must export gfx_virtual_display(int*, int*)")

    def test_vi_list_displays_reports_the_wide_virtual_size(self):
        body = function_body(self.cpp, "vi_list_displays")
        self.assertTrue(body, "vi_list_displays body not found")
        self.assertRegex(body, r"wide_display\s*\(\s*&w\s*,\s*&h\s*\)",
                         "vi_list_displays must query wide_display")
        self.assertRegex(body, r"\*\s*\(\s*int64_t\s*\*\s*\)\s*\(\s*d\s*\+\s*0x50\s*\)\s*=\s*w\s*;",
                         "DisplayInfo width word 0x50 must come from wide_display")
        self.assertRegex(body, r"\*\s*\(\s*int64_t\s*\*\s*\)\s*\(\s*d\s*\+\s*0x58\s*\)\s*=\s*h\s*;",
                         "DisplayInfo height word 0x58 must come from wide_display")

    def test_nvn_window_initialize_opens_wide_but_preserves_the_16_9_else_branch(self):
        body = function_body(self.cpp, "NVN(nvnWindowInitialize)")
        self.assertTrue(body, "nvnWindowInitialize body not found")
        self.assertRegex(
            body,
            r"if\s*\(\s*wide_display\s*\(\s*&vw\s*,\s*&vh\s*\)\s*\)\s*"
            r"gfx_open_window\s*\(\s*vw\s*,\s*vh\s*\)\s*;[\s\S]{0,160}?"
            r"else\s+gfx_open_window\s*\(\s*t\.b\.w\s*>\s*1\s*\?\s*t\.b\.w\s*:\s*1280\s*,\s*"
            r"t\.b\.h\s*>\s*1\s*\?\s*t\.b\.h\s*:\s*720\s*\)",
            "nvnWindowInitialize must open vw/vh only in the wide branch and keep the original texture-size else")

    def test_vi_max_resolution_gates_the_16_9_maximum_when_wide(self):
        body = function_body(self.cpp, "void vi_max_resolution")
        self.assertTrue(body, "vi_max_resolution body not found")
        self.assertIn("wide_display(nullptr, nullptr)", body,
                      "vi_max_resolution must test wide_display")
        self.assertIn("0xC72", body, "vi_max_resolution must fail with 0xC72 when wide")

    def test_auto_host_screen_ratio_is_capped_at_four_to_one(self):
        body = function_body(self.cpp, "bool wide_display")
        self.assertTrue(body, "wide_display body not found")
        self.assertRegex(body, r"if\s*\(\s*r\s*>\s*4\.0\s*\)\s*r\s*=\s*4\.0\s*;",
                         "auto host-screen ratio must be clamped before computing the width")


if __name__ == "__main__":
    unittest.main()
