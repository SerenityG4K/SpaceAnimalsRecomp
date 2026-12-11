#!/usr/bin/env python3
"""Darwin render.aspect_ratio cvar regression tests.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_aspect_cvars.py

The probe compiles the production svc_fs.cpp directly (pattern: test_darwin_hle_os.py)
and drives its internal recomp_cvars() with controlled gfx_virtual_display() results.
Only the service registration call is neutralized: svc_fs.cpp registers fsp-srv through a
process-wide static object, which would otherwise keep the whole filesystem service (and
its kernel/runtime dependencies) reachable in a probe that exercises one pure helper.
Pure-Python source scans pin the gfx.h/numeric includes and the exact gated wiring.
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

SVC_FS_CPP = os.path.join(build.RUNTIME, "os", "svc_fs.cpp")

# svc_fs.cpp is included directly so the probe can drive recomp_cvars() (anonymous
# namespace).  The register_service macro only neutralizes the static Registrar at the
# bottom of the file; recomp_cvars() itself is the untouched production implementation.
ASPECT_CVARS_PROBE = r'''
#include "svc_util.h"
#define register_service(name, f) ((void)0)
#include "svc_fs.cpp"
#undef register_service

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>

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

static Settings g_probe_settings;
const Settings& settings() { return g_probe_settings; }

namespace dlss {
double echelle_dlss() { return 0.0; }   // no DLSS override: render_scale alone controls the scale cvars
}

static bool g_wide = false;
static int g_virtual_w = 0, g_virtual_h = 0;
bool gfx_virtual_display(int* w, int* h) {
    if (w) *w = g_virtual_w;
    if (h) *h = g_virtual_h;
    return g_wide;
}

static int run_case(int wide, int vw, int vh) {
    g_wide = wide != 0;
    g_virtual_w = vw;
    g_virtual_h = vh;

    const auto cvars = recomp_cvars();
    std::string aspect_x = "absent", aspect_y = "absent";
    int nx = 0, ny = 0;
    bool scale = false, dynres = false, dlss_allowed = false, ndsr = false;
    for (const auto& kv : cvars) {
        if (kv.first == "render.aspect_ratio_x") { aspect_x = kv.second; nx++; }
        if (kv.first == "render.aspect_ratio_y") { aspect_y = kv.second; ny++; }
        if (kv.first == "render.resolution_scale" && kv.second == "1.0000") scale = true;
        if (kv.first == "render.dynres_enabled" && kv.second == "false") dynres = true;
        if (kv.first == "render.dlss_allowed" && kv.second == "false") dlss_allowed = true;
        if (kv.first == "render.ndsr_allowed" && kv.second == "false") ndsr = true;
    }
    std::printf("aspect_x=%s aspect_y=%s nx=%d ny=%d total=%zu base=%d%d%d%d\n",
                aspect_x.c_str(), aspect_y.c_str(), nx, ny, cvars.size(),
                scale ? 1 : 0, dynres ? 1 : 0, dlss_allowed ? 1 : 0, ndsr ? 1 : 0);
    return 0;
}
}  // namespace hos

int main(int argc, char** argv) {
    if (argc != 4) return 64;
    return hos::run_case(std::atoi(argv[1]), std::atoi(argv[2]), std::atoi(argv[3]));
}
'''

PROBE_RE = re.compile(
    r"aspect_x=(\S+) aspect_y=(\S+) nx=(\d+) ny=(\d+) total=(\d+) base=([01])([01])([01])([01])"
)


@unittest.skipUnless(sys.platform == "darwin", "Darwin-only svc_fs probe")
class DarwinAspectCvarsProbeTest(unittest.TestCase):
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
        common = build.BASE_FLAGS + [
            "-O1", "-w", "-ffunction-sections", "-fdata-sections",
            "-I" + os.path.join(build.RUNTIME, "os")
        ] + target
        probe_cpp = os.path.join(td, "aspect_cvars_probe.cpp")
        with open(probe_cpp, "w", encoding="utf-8") as f:
            f.write(ASPECT_CVARS_PROBE)
        obj = os.path.join(td, "aspect_cvars_probe.o")
        r = subprocess.run([cxx, *common, "-c", probe_cpp, "-o", obj], capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError(f"compile aspect cvars probe failed:\n{r.stderr}")
        exe = os.path.join(td, "aspect_cvars_probe")
        r = subprocess.run([cxx, *target, "-pthread", "-Wl,-dead_strip", "-o", exe, obj],
                           capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError(f"link aspect cvars probe failed:\n{r.stderr}")
        return exe

    def run_probe(self, wide, vw, vh):
        args = [str(v) for v in (wide, vw, vh)]
        r = subprocess.run([self.probe_exe, *args], capture_output=True, text=True, timeout=8)
        self.assertEqual(0, r.returncode,
                         f"probe exited {r.returncode}\nstdout:\n{r.stdout}\nstderr:\n{r.stderr}")
        m = PROBE_RE.fullmatch(r.stdout.strip())
        self.assertIsNotNone(m, f"unexpected probe output: {r.stdout!r}")
        aspect_x, aspect_y, nx, ny, total, scale, dynres, dlss_allowed, ndsr = m.groups()
        return {
            "x": aspect_x, "y": aspect_y,
            "nx": int(nx), "ny": int(ny), "total": int(total),
            "base": (int(scale), int(dynres), int(dlss_allowed), int(ndsr)),
        }

    def assert_base_cvars_intact(self, got):
        self.assertEqual((1, 1, 1, 1), got["base"],
                         "the pre-existing scale/dynres/DLSS/NDSR cvars must remain intact")

    def test_16_9_keeps_aspect_cvars_absent(self):
        got = self.run_probe(0, 2560, 1440)
        self.assert_base_cvars_intact(got)
        self.assertEqual(("absent", "absent"), (got["x"], got["y"]),
                         "16:9 must keep the engine's native camera: no aspect cvars")
        self.assertEqual((0, 0), (got["nx"], got["ny"]), "no duplicate aspect cvars at 16:9")

    def test_gate_is_the_boolean_not_the_virtual_dimensions(self):
        # Defensive regression: dimensions alone must never be enough; gfx_virtual_display
        # is the single source of truth for whether the display is wider than 16:9.
        got = self.run_probe(0, 3360, 1440)
        self.assertEqual(("absent", "absent"), (got["x"], got["y"]),
                         "even wide-looking dimensions are ignored when the gate is false")

    def test_21_9_wide_display_injects_the_gcd_reduced_ratio(self):
        # 21:9 at 1440p is virtualized as 3360x1440 by Task 2.  std::gcd reduces that
        # physical ratio fully to 7:3 (exactly the same aspect as the user's 21:9).
        got = self.run_probe(1, 3360, 1440)
        self.assert_base_cvars_intact(got)
        self.assertEqual(("7", "3"), (got["x"], got["y"]),
                         "3360x1440 must be gcd-reduced before injection")
        self.assertEqual((1, 1), (got["nx"], got["ny"]), "exactly one x and one y cvar")

    def test_auto_wide_host_screen_ratio_is_gcd_reduced(self):
        # A 3440x1440 ultrawide host (the documented auto case) reduces to 43:18.
        got = self.run_probe(1, 3440, 1440)
        self.assert_base_cvars_intact(got)
        self.assertEqual(("43", "18"), (got["x"], got["y"]),
                         "auto wide uses the virtual host-screen ratio, reduced by gcd")
        self.assertEqual((1, 1), (got["nx"], got["ny"]), "exactly one x and one y cvar")

    def test_32_9_wide_display_injects_32_9(self):
        got = self.run_probe(1, 5120, 1440)
        self.assert_base_cvars_intact(got)
        self.assertEqual(("32", "9"), (got["x"], got["y"]),
                         "5120x1440 reduces to 32:9")
        self.assertEqual((1, 1), (got["nx"], got["ny"]), "exactly one x and one y cvar")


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


class DarwinAspectCvarsSourceScanTest(unittest.TestCase):
    """Static guards: the production include and gated gcd wiring must not drift."""

    @classmethod
    def setUpClass(cls):
        with open(SVC_FS_CPP, encoding="utf-8") as f:
            cls.cpp = f.read()

    def test_svc_fs_includes_gfx_and_numeric(self):
        self.assertRegex(self.cpp, r'#include\s+"gfx\.h"',
                         "svc_fs.cpp must include gfx.h for gfx_virtual_display")
        self.assertRegex(self.cpp, r"#include\s+<numeric>",
                         "svc_fs.cpp must include <numeric> for std::gcd")

    def test_recomp_cvars_gates_aspect_injection_on_virtual_display(self):
        body = function_body(self.cpp, "recomp_cvars")
        self.assertTrue(body, "recomp_cvars body not found")
        self.assertRegex(
            body,
            r"if\s*\(\s*gfx_virtual_display\s*\(\s*&\w+\s*,\s*&\w+\s*\)\s*\)",
            "aspect cvars must be gated strictly on gfx_virtual_display")

    def test_recomp_cvars_gcd_reduces_and_pushes_both_cvars_inside_the_gate(self):
        body = function_body(self.cpp, "recomp_cvars")
        self.assertTrue(body, "recomp_cvars body not found")
        self.assertRegex(
            body,
            r"if\s*\(\s*gfx_virtual_display\s*\(\s*&\w+\s*,\s*&\w+\s*\)\s*\)\s*\{[\s\S]{0,240}?"
            r"std::gcd\s*\([\s\S]{0,240}?"
            r"push_back\s*\(\s*\{\s*\"render\.aspect_ratio_x\"[\s\S]{0,240}?"
            r"push_back\s*\(\s*\{\s*\"render\.aspect_ratio_y\"",
            "the wide branch must gcd-reduce the virtual size and push both aspect cvars")


if __name__ == "__main__":
    unittest.main()
