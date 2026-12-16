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
PRESENT_CPP = os.path.join(build.RUNTIME, "os", "present.cpp")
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
static float g_screen_density = 1.0f;
void gfx_screen_size(int* w, int* h) {
    // points, backing pixels divided by density (uniform scaling: the aspect ratio is identical,
    // so a correct implementation is unaffected, but any code path that caps or exact-fits
    // against points instead of backing pixels produces wrong sizes and fails here).
    if (w) *w = (int)(g_screen_w / g_screen_density);
    if (h) *h = (int)(g_screen_h / g_screen_density);
}
// exact-resolution cap (2026-12-11): the reference grid is the backing-pixel size,
// snapshotted in production by present.cpp; the probe drives it with the same argv values.
void gfx_screen_pixels(int* w, int* h) {
    if (w) *w = g_screen_w;
    if (h) *h = g_screen_h;
}
// density of the primary display (1.0 plain, 2.0 Retina): gates the auto+auto exact-fit
// (owner decision 2026-12-11). hle_gfx must never derive it by dividing the two sizes.
float gfx_screen_density() { return g_screen_density; }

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

static int run_case(int resolution, int ax, int ay, int screen_w, int screen_h, int resolution_w, int oversample,
                    float density) {
    g_probe_settings.resolution = resolution;
    g_probe_settings.aspect_x = ax;
    g_probe_settings.aspect_y = ay;
    g_probe_settings.resolution_w = resolution_w;
    g_probe_settings.resolution_oversample = oversample != 0;
    g_screen_w = screen_w;
    g_screen_h = screen_h;
    g_screen_density = density > 0.0f ? density : 1.0f;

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
    if (argc != 9) return 64;
    return hos::run_case(std::atoi(argv[1]), std::atoi(argv[2]), std::atoi(argv[3]),
                         std::atoi(argv[4]), std::atoi(argv[5]), std::atoi(argv[6]), std::atoi(argv[7]),
                         (float)std::atof(argv[8]));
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

    def run_probe(self, resolution, aspect_x, aspect_y, screen_w, screen_h, resolution_w=0, oversample=0,
                  density=1.0):
        args = [str(v) for v in (resolution, aspect_x, aspect_y, screen_w, screen_h, resolution_w, oversample,
                                 density)]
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
        # 2026-12-11: the host window always opens at the final virtual display size,
        # never at the engine's initial texture size.
        self.assertEqual((w, h), (got["open_w"], got["open_h"]),
                         "nvnWindowInitialize opens the virtual display size in all cases")
        if vmax == 0:
            # exact-resolution cap: vi_max_resolution only succeeds on an exact table match,
            # answering with the mode of THAT size (never the uncapped display_mode()).
            self.assertIsNotNone(mode, "table-exact cases must declare their expected mode")
            self.assertEqual(mode, got["vout"], "vi_max_resolution writes the matching table mode")
        else:
            self.assertEqual(OUT_SENTINEL, got["vout"],
                             "non-table vi_max_resolution leaves the output slot unmodified")

    def test_16_9_keeps_the_mode_display_and_vi_max_resolution_succeeds(self):
        got = self.run_probe(1440, 16, 9, 2560, 1440)
        self.assert_case(got, 0, 2560, 1440, 0, mode=2)

    def test_21_9_at_1440p_widens_to_3360_and_disables_vi_max_resolution(self):
        # Screen wider than the selected 3360: the native cap does not interfere with the widening itself.
        got = self.run_probe(1440, 21, 9, 5120, 1440)
        self.assert_case(got, 1, 3360, 1440, 0xC72)

    def test_32_9_at_1440p_widens_to_5120(self):
        # Screen wider than the selected 5120: same isolation as the 21:9 case.
        got = self.run_probe(1440, 32, 9, 5760, 1440)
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

    def test_width_is_aligned_down_to_a_multiple_of_four(self):
        # 1080 * (17/8) = 2295 raw: floor-to-multiple-of-4 gives 2292, never above the raw fit
        # (the pre-review nearest-even rule could round past odd panels; half-res passes stay even).
        # The 3440-wide screen keeps the cap out of the alignment check.
        got = self.run_probe(1080, 17, 8, 3440, 1440)
        self.assert_case(got, 1, 2292, 1080, 0xC72)
        self.assertEqual(0, got["w"] % 4, "virtual display width is a multiple of 4")

    def test_narrower_aspect_does_not_shrink_the_16_9_engine_display(self):
        got = self.run_probe(1440, 4, 3, 2560, 1440)
        self.assert_case(got, 0, 2560, 1440, 0, mode=2)

    def test_threshold_lower_side_stays_at_the_mode_size(self):
        # 1366/768 = 1.7786, below the 16/9 + 0.01 hysteresis threshold.
        got = self.run_probe(1080, 1366, 768, 1920, 1080)
        self.assert_case(got, 0, 1920, 1080, 0, mode=1)

    def test_threshold_upper_side_widens(self):
        # 179/100 = 1.79, above the threshold: 1080*1.79 = 1933.2, floor-4 aligned to 1932.
        # The 2560-wide screen keeps the cap out of the threshold check.
        got = self.run_probe(1080, 179, 100, 2560, 1440)
        self.assert_case(got, 1, 1932, 1080, 0xC72)

    # ---- exact-resolution cap (2026-12-11): the virtual display never exceeds the native grid ----

    def test_uhd_pick_on_a_1440p_ultrawide_renders_at_the_panel_size(self):
        # 2160p + auto aspect selects 5160x2160; the cap fits it inside 3440x1440 exactly.
        got = self.run_probe(2160, 0, 0, 3440, 1440)
        self.assert_case(got, 1, 3440, 1440, 0xC72)

    def test_uhd_pick_with_16_9_aspect_fits_a_16_9_shape(self):
        # 3840x2160 fit inside 3440x1440 at scale 2/3: 2560x1440, narrow shape. That IS table mode 2,
        # so vi_max_resolution answers 2 (the matching mode, never the uncapped display_mode 3).
        got = self.run_probe(2160, 16, 9, 3440, 1440)
        self.assert_case(got, 0, 2560, 1440, 0, mode=2)

    def test_uhd_pick_on_a_4k_screen_is_exact(self):
        got = self.run_probe(2160, 16, 9, 3840, 2160)
        self.assert_case(got, 0, 3840, 2160, 0, mode=3)

    def test_auto_auto_on_a_4k_screen_uses_the_exact_native_grid(self):
        got = self.run_probe(0, 0, 0, 3840, 2160)
        self.assert_case(got, 0, 3840, 2160, 0, mode=3)

    def test_auto_auto_on_a_1080p_screen_is_exact_and_narrow(self):
        got = self.run_probe(0, 0, 0, 1920, 1080)
        self.assert_case(got, 0, 1920, 1080, 0, mode=1)

    def test_auto_auto_on_a_non_table_ultrawide_uses_the_exact_native_grid(self):
        # 3840x1600 is not a height-table size: auto must render exactly there, not a 1440 snap.
        got = self.run_probe(0, 0, 0, 3840, 1600)
        self.assert_case(got, 1, 3840, 1600, 0xC72)


    def test_auto_auto_on_a_16_10_panel_lands_on_the_table_by_fit_not_by_snap(self):
        # 2560x1600: the full-width frame is floor4(2560*9/16 = 1440) = 2560x1440, which happens to
        # be table mode 2 exactly: vi_max_resolution answers 2. Same size as the old snap, new reason.
        got = self.run_probe(0, 0, 0, 2560, 1600)
        self.assert_case(got, 0, 2560, 1440, 0, mode=2)

    def test_wide_aspect_fit_on_a_narrower_screen_preserves_the_shape(self):
        # 32:9 at 1440p selects 5120x1440; fit inside 2560x1440 at scale 1/2: 2560x720, still 32:9.
        got = self.run_probe(1440, 32, 9, 2560, 1440)
        self.assert_case(got, 1, 2560, 720, 0xC72)

    def test_21_9_fit_on_a_16_9_screen_letterboxes_exactly(self):
        # 3360x1440 fit inside 2560x1440: scale 0.7619, height 1097.1 floor-4 aligned to 1096.
        got = self.run_probe(1440, 21, 9, 2560, 1440)
        self.assert_case(got, 1, 2560, 1096, 0xC72)

    def test_smaller_pick_is_not_upscaled(self):
        # 720p + auto aspect selects 1720x720, below the panel: the cap never scales up.
        got = self.run_probe(720, 0, 0, 3440, 1440)
        self.assert_case(got, 1, 1720, 720, 0xC72)

    def test_exact_wxh_renders_exactly(self):
        got = self.run_probe(1440, 0, 0, 3440, 1440, resolution_w=3440)
        self.assert_case(got, 1, 3440, 1440, 0xC72)

    def test_exact_wxh_above_the_panel_is_fit_capped(self):
        # 3840x2160 written exactly, capped to 2560x1440 like the 16:9 UHD pick: table mode 2.
        got = self.run_probe(2160, 0, 0, 3440, 1440, resolution_w=3840)
        self.assert_case(got, 0, 2560, 1440, 0, mode=2)

    def test_oversample_hatch_disables_the_cap(self):
        got = self.run_probe(1440, 32, 9, 2560, 1440, oversample=1)
        self.assert_case(got, 1, 5120, 1440, 0xC72)

    def test_invalid_host_dimensions_skip_the_cap_and_exact_fit(self):
        # Defensive only: present.cpp guarantees a valid backing-pixel size (1920x1080 fallback) in
        # production. If a degenerate 0x0 ever reaches hle_gfx, the cap and exact-fit must no-op
        # rather than scale the virtual display to zero, and auto+auto falls back to the legacy
        # table path (720p pick, 16:9 fallback ratio).
        got = self.run_probe(1440, 32, 9, 0, 0)
        self.assert_case(got, 1, 5120, 1440, 0xC72)

    def test_auto_auto_invalid_screen_falls_back_to_the_legacy_table_path(self):
        got = self.run_probe(0, 0, 0, 0, 0)
        self.assert_case(got, 0, 1280, 720, 0, mode=0)

    def test_auto_auto_on_a_1366x768_backing_grid_renders_exactly(self):
        # 1366/768 = 1.7786 >= 16:9: exact native fit, floor-4 aligned to 1364x768. Not a table
        # size, so vi_max_resolution declines and the engine keeps the display size.
        got = self.run_probe(0, 0, 0, 1366, 768)
        self.assert_case(got, 0, 1364, 768, 0xC72)

    def test_auto_auto_on_a_spanned_triple_monitor_grid_fits_the_4_1_clamped_shape(self):
        # 5760x1080 (5.33:1): the auto ratio clamps at 4:1 (like every auto ratio), so the
        # widened pick is 4320x1080 already; the exact-fit never sees a beyond-4:1 native grid.
        got = self.run_probe(0, 0, 0, 5760, 1080)
        self.assert_case(got, 1, 4320, 1080, 0xC72)

    def test_exact_wxh_is_floor4_aligned_and_can_land_on_the_table(self):
        # Odd hand-written dims 1921x1081 align down to exactly 1920x1080: table mode 1.
        got = self.run_probe(1081, 0, 0, 3840, 2160, resolution_w=1921)
        self.assert_case(got, 0, 1920, 1080, 0, mode=1)

    def test_auto_resolution_pick_stays_measured_in_points(self):
        # resolution auto + explicit 21:9 on a 2x display (points 1720x720): the height class
        # must be picked from POINTS (720p, not the 1440p the backing grid suggests), then
        # widened to 1680x720 (v2 measured it in backing pixels, a 4x-7x out-of-box GPU jump
        # on Retina laptops; owner decision 2026-12-11).
        got = self.run_probe(0, 21, 9, 3440, 1440, density=2.0)
        self.assert_case(got, 1, 1680, 720, 0xC72)

    def test_auto_auto_on_a_retina_density_display_keeps_the_conservative_table_pick(self):
        # Owner decision 2026-12-11: exact-fit auto only where the backing grid IS the physical
        # panel (density 1x). At density 2 (Retina/scaled modes) auto+auto keeps the documented
        # points-based default: 3024x1964 backing is 1512x982 points -> 720p table, 16:9 camera,
        # no exact fit, no cvar injection.
        got = self.run_probe(0, 0, 0, 3024, 1964, density=2.0)
        self.assert_case(got, 0, 1280, 720, 0, mode=0)

    def test_auto_auto_on_a_taller_panel_at_density_1x_fits_the_exact_frame(self):
        # Same 16:10 shape as the Retina case above, but density 1x: the exact full-width 16:9
        # frame applies (3024 x floor4(1701) = 3024x1700).
        got = self.run_probe(0, 0, 0, 3024, 1964, density=1.0)
        self.assert_case(got, 0, 3024, 1700, 0xC72)

    # ---- round 4: behavioral probes for the round-3 hle_gfx fixes (scans alone were brittle) ----

    def test_portrait_panel_fits_the_exact_16_9_frame_and_reads_just_wide(self):
        # The documented accepted edge: 1080x1920 portrait, floor-4 frame 1080x604 reads
        # 1.78808, just over the 1.78778 wide threshold, so the camera cvars engage. Still
        # pixel-perfect and letterboxed; design doc Size selection step 2.
        got = self.run_probe(0, 0, 0, 1080, 1920)
        self.assert_case(got, 1, 1080, 604, 0xC72)

    def test_ratio_merely_touching_16_9_at_1440p_does_not_widen(self):
        # 1366:768 explicit at 1440p: aw (2561) beats dw (2560) by ONE pixel, but the ratio is
        # inside the 16:9 + 0.01 hysteresis band, so no widening: the mode size stays and the
        # table match survives. The pre-fix code widened to 2561 and floor-4 shaved the HEIGHT.
        got = self.run_probe(1440, 1366, 768, 3440, 1440)
        self.assert_case(got, 0, 2560, 1440, 0, mode=2)

    def test_ratio_just_under_the_threshold_at_1080p_does_not_widen(self):
        # 1787:1000 = 1.787, just under 1.7878: the old `aw > dw` widened to 1929 -> floor-4
        # 1928x1080 (non-table, camera off). The hysteresis gate keeps the exact 1920x1080 mode.
        got = self.run_probe(1080, 1787, 1000, 2560, 1440)
        self.assert_case(got, 0, 1920, 1080, 0, mode=1)

    def test_tiny_degenerate_grid_is_not_a_cap_reference(self):
        # A 7x4 grid must not be a cap/exact-fit reference: the pre-fix floor (valide >= 4) let
        # it through, the cap scaled 5120x1440 down to 7x1 and floor-4 produced a 4x0 window.
        got = self.run_probe(1440, 32, 9, 7, 4)
        self.assert_case(got, 1, 5120, 1440, 0xC72)

    def test_density_150_percent_windows_shape_keeps_the_conservative_pick(self):
        # The Windows 150% shape (density 1.5 via the Win32 getter): auto+auto takes the table
        # path from points (2293x960 -> 720p), widened by the pixel ratio to 1720x720 — exactly
        # what the RECOMP_DPI=144 boot log showed live.
        got = self.run_probe(0, 0, 0, 3440, 1440, density=1.5)
        self.assert_case(got, 1, 1720, 720, 0xC72)

    def test_oversample_hatch_drops_the_cap_on_an_oversized_exact_pick(self):
        # 5160x2160 on a 3440x1440 screen: capped without the hatch, S0 unchanged with it.
        # (The previous "1921x1081 on 2560x1440" case never engaged the cap: hollow.)
        got = self.run_probe(2160, 0, 0, 3440, 1440, resolution_w=5160, oversample=1)
        self.assert_case(got, 1, 5160, 2160, 0xC72)

    def test_fit_cap_is_exact_on_axis_multiples_no_float_ulp_loss(self):
        # 3360x1440 fit inside 2240x960: both axes bind exactly (3360*960 == 1440*2240).
        # A double-precision implementation computes s = 960/1440, w = 3360*s =
        # 2239.999...8 and floor-4s to 2236; int64 cross-multiplication gives the exact 2240.
        got = self.run_probe(1440, 21, 9, 2240, 960)
        self.assert_case(got, 1, 2240, 960, 0xC72)

    def test_aspect_widening_is_exact_no_float_ulp_loss(self):
        # 1440p widened by 230:100 = 1440 * 230 / 100 = 3312 exactly; a double multiply
        # gives 3311.999...5 -> floor4 3308 (review round 2).
        got = self.run_probe(1440, 230, 100, 5120, 1440)
        self.assert_case(got, 1, 3312, 1440, 0xC72)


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

    def test_gfx_h_declares_pixels_and_density(self):
        self.assertRegex(self.h, r"void\s+gfx_screen_pixels\s*\(\s*int\*\s*w\s*,\s*int\*\s*h\s*\)",
                         "gfx.h must export gfx_screen_pixels (review round 2)")
        self.assertRegex(self.h, r"float\s+gfx_screen_density\s*\(\s*\)",
                         "gfx.h must export gfx_screen_density()")

    def test_present_defines_pixels_and_density_for_both_platforms(self):
        with open(PRESENT_CPP, encoding="utf-8") as f:
            src = f.read()
        self.assertIn("gfx_screen_pixels", src, "present.cpp defines gfx_screen_pixels")
        self.assertIn("gfx_screen_density", src, "present.cpp defines gfx_screen_density")
        self.assertIn("#ifdef _WIN32", src, "both platform branches exist in present.cpp")
        # round 4: split FIRST, then scan each half's own definitions (round 3's content-scale
        # check ran function_body against the file, which resolves to the Win32 definition only).
        ifd = src.find("#ifdef _WIN32")
        els = src.find("#else", ifd)
        self.assertGreater(ifd, -1, "Win32 branch present")
        self.assertGreater(els, ifd, "#else split found")
        win32, sdl3 = src[ifd:els], src[els:]
        for half, nom in ((win32, "Win32"), (sdl3, "SDL3")):
            self.assertIn("void gfx_screen_pixels", half, f"the {nom} half defines gfx_screen_pixels")
            self.assertIn("gfx_screen_density", half, f"the {nom} half defines the density getter")
        self.assertNotIn("SDL_GetDisplayContentScale", function_body(sdl3, "void gfx_screen_pixels") or "",
                         "the SDL3 pixels getter must not divide by content scale (the grid is measured in mesurer_ecran)")
        self.assertNotIn("SDL_", win32, "the Win32 getters never call SDL")
        self.assertIn("return (float)echelle_ecran();", win32,
                      "Win32 density is the DPI-aware scale (RECOMP_DPI-overridable), not 1.0")

    def test_present_snapshots_on_the_main_thread(self):
        # round 3 (review #9): the scan only grepped a global name. The real contract is ORDER:
        # the measurement completes and is published BEFORE the lock/notify that wakes the
        # guest-thread readers — measuring after the wake let a reader cache the 1920x1080
        # fallback forever. Both must sit inside the main-thread loop body.
        with open(PRESENT_CPP, encoding="utf-8") as f:
            src = f.read()
        self.assertRegex(src, r"g_pixels_w|g_ecran_px|g_snap",
                         "present.cpp keeps a snapshot global for the display grid")
        body = function_body(src, "void gfx_boucle_principale")
        self.assertTrue(body, "gfx_boucle_principale body not found")
        mesure = body.find("mesurer_ecran()")
        publish = body.find("g_video = ok")
        self.assertGreater(mesure, -1, "the main thread measures the display")
        self.assertGreater(publish, -1, "the video-ready publish is in the same body")
        self.assertLess(mesure, publish,
                        "the snapshot is taken BEFORE the g_video publish wakes the readers")

    def test_present_dpi_guard(self):
        # RECOMP_DPI must never produce a zero or absurd divisor. Round 4: BOTH RECOMP_DPI
        # blocks are pinned — the Win32 env parse is clamped (a negative atoi cast to UINT
        # used to become 4294967295) and the SDL3 block keeps its 0.5 floor.
        with open(PRESENT_CPP, encoding="utf-8") as f:
            src = f.read()
        blocs = re.findall(r"if\s*\(const char\* e = getenv\(\"RECOMP_DPI\"\)\)\s*\{([^}]+)\}", src)
        self.assertTrue(blocs, "RECOMP_DPI handling found in present.cpp")
        joined = "\n".join(blocs)
        self.assertRegex(joined, r"v\s*>=\s*48\s*&&\s*v\s*<=\s*9600",
                         "the Win32 env parse is clamped (negative or absurd DPI keeps the real system scale)")
        self.assertRegex(joined, r"dpi\s*>=\s*0\.5f",
                         "the SDL3 points calculation keeps its floor (no zero divisor)")

    def test_vi_list_displays_reports_the_wide_virtual_size(self):
        body = function_body(self.cpp, "vi_list_displays")
        self.assertTrue(body, "vi_list_displays body not found")
        self.assertRegex(body, r"wide_display\s*\(\s*&w\s*,\s*&h\s*\)",
                         "vi_list_displays must query wide_display")
        self.assertRegex(body, r"\*\s*\(\s*int64_t\s*\*\s*\)\s*\(\s*d\s*\+\s*0x50\s*\)\s*=\s*w\s*;",
                         "DisplayInfo width word 0x50 must come from wide_display")
        self.assertRegex(body, r"\*\s*\(\s*int64_t\s*\*\s*\)\s*\(\s*d\s*\+\s*0x58\s*\)\s*=\s*h\s*;",
                         "DisplayInfo height word 0x58 must come from wide_display")

    def test_nvn_window_initialize_always_opens_the_virtual_size(self):
        body = function_body(self.cpp, "NVN(nvnWindowInitialize)")
        self.assertTrue(body, "nvnWindowInitialize body not found")
        self.assertRegex(
            body,
            r"wide_display\s*\(\s*&vw\s*,\s*&vh\s*\)\s*;[\s\S]{0,200}?"
            r"gfx_open_window\s*\(\s*vw\s*>\s*1\s*\?\s*vw\s*:\s*1280\s*,\s*vh\s*>\s*1\s*\?\s*vh\s*:\s*720\s*\)",
            "nvnWindowInitialize must open the host window at the final virtual display size "
            "with the degenerate-size guard kept (review round 2; round 3 widened the gap to 200 "
            "so the scan survives comment growth between the two calls)")
        self.assertNotIn("t.b.w > 1 ? t.b.w : 1280", body,
                         "the engine texture-size window-open branch must be gone")

    def test_vi_max_resolution_only_answers_exact_table_matches(self):
        body = function_body(self.cpp, "void vi_max_resolution")
        self.assertTrue(body, "vi_max_resolution body not found")
        self.assertIn("0xC72", body, "vi_max_resolution must decline non-table sizes with 0xC72")
        self.assertRegex(body, r"kDisplayW\s*\[", 
                         "vi_max_resolution must scan the display table for an exact size match")
        self.assertRegex(body, r"kDisplayH\s*\[",
                         "the match must test the height too, not only the width (review round 2)")
        self.assertNotIn("display_mode()", body,
                         "vi_max_resolution must never answer the uncapped display_mode()")

    def test_auto_host_screen_ratio_stays_clamped_at_four_to_one(self):
        # round 3: the old scan asserted a lone "4" anywhere in the body (a comment would pass).
        # The clamp is real code and the exact-fit gate bounds the native shape too.
        body = function_body(self.cpp, "bool wide_display")
        self.assertTrue(body, "wide_display body not found")
        self.assertIn("if (ax > 4 * ay) ax = 4 * ay;", body,
                      "the auto/explicit ratio is clamped at 4:1 in the table path (code)")
        self.assertIn("(int64_t)n.w <= (int64_t)4 * n.h", body,
                      "the auto+auto exact-fit only takes native shapes already within 4:1")

    def test_widening_uses_the_hysteresis_threshold_in_int64(self):
        # round 3 (review #1): the old `aw > dw` widened at ratios that merely touch 16:9 —
        # 1366:768 at 1440p widened by one pixel, the cap floored the height, four black rows.
        # The gate is depasse_16_9: 900*ax > 1609*ay, the camera's own 0.01 band.
        depasse = function_body(self.cpp, "static bool depasse_16_9")
        self.assertTrue(depasse, "depasse_16_9 body not found")
        self.assertIn("ax * 900 > ay * 1609", depasse,
                      "the widen threshold is the 16:9 + 0.01 hysteresis in int64")
        body = function_body(self.cpp, "bool wide_display")
        self.assertIn("depasse_16_9(ax, ay) && aw > dw", body,
                      "widening is gated on the hysteresis predicate, not a bare width compare")
        self.assertIn("ax = n.w;", body,
                      "the auto aspect ratio is read from the pixel grid, not the rounded points")

    def test_grille_floor_is_sixteen(self):
        # round 3 (review #2): the old n.valide >= 4 let a 7x4 grid through; floor-4 alignment
        # then produced a zero column and the widen divide blew up. The floor is 16 on both axes.
        grille = function_body(self.cpp, "TailleEcran grille_presentation")
        self.assertTrue(grille, "grille_presentation body not found")
        self.assertIn("n.w >= 16 && n.h >= 16", grille,
                      "degenerate grids below 16px are not cap/exact-fit references")

    def test_wide_display_reads_the_oversample_hatch(self):
        body = function_body(self.cpp, "bool wide_display")
        self.assertTrue(body, "wide_display body not found")
        self.assertIn("resolution_oversample", body,
                      "wide_display must consult settings().resolution_oversample before capping")

    def test_wide_display_reads_the_exact_width(self):
        body = function_body(self.cpp, "bool wide_display")
        self.assertTrue(body, "wide_display body not found")
        self.assertIn("resolution_w", body,
                      "wide_display must honor an exact WxH pick through settings().resolution_w")

    def test_wide_display_uses_the_backing_pixel_grid_for_the_cap(self):
        # the grid flows through grille_presentation(), which is the only pixels reader
        grille = function_body(self.cpp, "TailleEcran grille_presentation")
        self.assertTrue(grille, "grille_presentation body not found")
        self.assertIn("gfx_screen_pixels", grille,
                      "the presentation grid (used for the cap and exact-fit) is measured in backing "
                      "pixels, not points")

    def test_wide_display_gates_the_auto_exact_fit_on_density(self):
        body = function_body(self.cpp, "bool wide_display")
        self.assertTrue(body, "wide_display body not found")
        self.assertIn("gfx_screen_density", body,
                      "auto+auto exact-fit must be gated on gfx_screen_density() (owner decision "
                      "2026-12-11: density > 1 keeps the conservative table pick)")

    def test_auto_height_class_pick_reads_points_not_pixels(self):
        body = function_body(self.cpp, "int display_mode")
        self.assertTrue(body, "display_mode body not found")
        self.assertIn("gfx_screen_size", body,
                      "the auto height-class pick stays points-based (DEV-NOTES 2026-11-12, "
                      "review round 2: backing-pixel picks were a 4x-7x laptop regression)")

    def test_size_math_is_integer_no_double_scaling(self):
        body = function_body(self.cpp, "bool wide_display")
        self.assertTrue(body, "wide_display body not found")
        self.assertNotIn("lround", body,
                         "no float rounding in the size path (review round 2: ULP drops lose 4px)")
        self.assertIn("int64_t", body,
                       "fit/widen math must cross-multiply in int64")

    def test_wide_predicate_is_shape_based_not_table_width(self):
        body = function_body(self.cpp, "bool wide_display")
        self.assertTrue(body, "wide_display body not found")
        self.assertNotIn("wh.first != (int)kDisplayW[display_mode()]",
                         body,
                         "wide must come from the final shape (a fit-capped 16:9 no longer matches "
                         "the mode's table width) ")


if __name__ == "__main__":
    unittest.main()
