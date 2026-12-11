#!/usr/bin/env python3
"""Darwin wide virtual-display regression tests.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_wide_display.py

The probe compiles the production hle_gfx.cpp directly (pattern: test_darwin_hle_os.py)
and drives its internal wide_display()/vi_max_resolution() in one fresh process per case,
so the production launch-time caches still behave exactly as they do in the game.  Pure
Python source scans pin the ListDisplays and nvnWindowInitialize wiring.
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

# hle_gfx.cpp is included directly so the probe can drive wide_display() and
# vi_max_resolution() (anonymous namespace).  The process is spawned once per scenario:
# display_mode() and wide_display cache their launch-time value by design, so no test hook
# or reset changes production behavior.  Host-only dependencies are narrow stubs.
WIDE_DISPLAY_PROBE = r'''
#include "hle_gfx.cpp"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>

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

static int run_case(int resolution, int ax, int ay, int screen_w, int screen_h) {
    Settings& s = const_cast<Settings&>(settings());
    s.resolution = resolution;
    s.aspect_x = ax;
    s.aspect_y = ay;
    g_screen_w = screen_w;
    g_screen_h = screen_h;

    int w = 0, h = 0;
    const bool wide = wide_display(&w, &h);
    int vw = 0, vh = 0;
    const bool exported = gfx_virtual_display(&vw, &vh);

    CPUState ctx{};
    vi_max_resolution(&ctx);

    std::printf("wide=%d w=%d h=%d exported=%d vw=%d vh=%d vmax=0x%llx open=%d,%dx%d\n",
                wide ? 1 : 0, w, h, exported ? 1 : 0, vw, vh,
                (unsigned long long)ctx.x[0], g_open_calls, g_open_w, g_open_h);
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
    r"vmax=0x([0-9a-fA-F]+) open=(\d+),(\d+)x(\d+)"
)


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
        wide, w, h, exported, vw, vh, vmax, _open_calls, _open_w, _open_h = m.groups()
        return {
            "wide": int(wide), "w": int(w), "h": int(h),
            "exported": int(exported), "vw": int(vw), "vh": int(vh),
            "vmax": int(vmax, 16),
        }

    def assert_case(self, got, wide, w, h, vmax):
        self.assertEqual(wide, got["wide"], "wide_display boolean")
        self.assertEqual((w, h), (got["w"], got["h"]), "wide_display size")
        self.assertEqual(wide, got["exported"], "gfx_virtual_display boolean matches")
        self.assertEqual((w, h), (got["vw"], got["vh"]), "gfx_virtual_display size matches")
        self.assertEqual(vmax, got["vmax"], "vi_max_resolution result")

    def test_16_9_keeps_the_mode_display_and_vi_max_resolution_succeeds(self):
        got = self.run_probe(1440, 16, 9, 2560, 1440)
        self.assert_case(got, 0, 2560, 1440, 0)

    def test_21_9_at_1440p_widens_to_3360_and_disables_vi_max_resolution(self):
        got = self.run_probe(1440, 21, 9, 2560, 1440)
        self.assert_case(got, 1, 3360, 1440, 0xC72)

    def test_auto_aspect_uses_the_host_screen_ratio(self):
        got = self.run_probe(1440, 0, 0, 3440, 1440)
        self.assert_case(got, 1, 3440, 1440, 0xC72)

    def test_width_is_rounded_to_an_even_pixel_count(self):
        # 1080 * (17/8) / 2 = 1147.5: lround must choose 1148, then double it.
        got = self.run_probe(1080, 17, 8, 1920, 1080)
        self.assert_case(got, 1, 2296, 1080, 0xC72)
        self.assertEqual(0, got["w"] % 2, "virtual display width stays even")

    def test_narrower_aspect_does_not_shrink_the_16_9_engine_display(self):
        got = self.run_probe(1440, 4, 3, 2560, 1440)
        self.assert_case(got, 0, 2560, 1440, 0)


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
    """Static guards: the exported declaration and the two call-site wirings must not drift."""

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

    def test_nvn_window_initialize_opens_the_wide_host_window(self):
        body = function_body(self.cpp, "NVN(nvnWindowInitialize)")
        self.assertTrue(body, "nvnWindowInitialize body not found")
        self.assertRegex(body, r"wide_display\s*\(\s*&vw\s*,\s*&vh\s*\)",
                         "nvnWindowInitialize must query wide_display")
        self.assertRegex(body, r"gfx_open_window\s*\(\s*vw\s*,\s*vh\s*\)",
                         "nvnWindowInitialize must open the host window at the virtual size")

    def test_vi_max_resolution_gates_the_16_9_maximum_when_wide(self):
        body = function_body(self.cpp, "void vi_max_resolution")
        self.assertTrue(body, "vi_max_resolution body not found")
        self.assertIn("wide_display(nullptr, nullptr)", body,
                      "vi_max_resolution must test wide_display")
        self.assertIn("0xC72", body, "vi_max_resolution must fail with 0xC72 when wide")


if __name__ == "__main__":
    unittest.main()
