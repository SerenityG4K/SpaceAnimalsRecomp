#!/usr/bin/env python3
"""Darwin aspect_ratio + fov settings regression tests.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_aspect_fov_settings.py

The probe compiles the production settings.cpp directly (pattern: test_darwin_hle_os.py)
and drives its internal apply() parser plus settings_init() end-to-end, so a parsing or
platform-default regression fails here before a player hits it at launch.  Pure-Python
source scans pin the ini block, the RECOMP_ASPECT env wiring and the platform default.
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

SETTINGS_CPP = os.path.join(build.RUNTIME, "os", "settings.cpp")
SETTINGS_H = os.path.join(build.RUNTIME, "os", "settings.h")

# settings.cpp is included directly so the probe can drive apply() (anonymous namespace)
# and settings_init() with controlled environment variables.  This is still the production
# implementation; the test merely chooses narrow entry points instead of booting the runtime.
SETTINGS_PROBE = r'''
#include "settings.cpp"
#include <cstdio>
#include <cstdlib>
#include <string>

namespace hos {
void logf(const char*, const char*, ...) {}

static int check(bool ok, const char* nom) {
    if (!ok) std::fprintf(stderr, "FAIL %s\n", nom);
    return ok ? 0 : 1;
}

static int test_aspect_valid() {
    int erreurs = 0;
    struct { const char* val; int x, y; } cas[] = {
        {"16:9", 16, 9}, {"21:9", 21, 9}, {"32:9", 32, 9}, {"43:18", 43, 18},
    };
    for (auto& c : cas) {
        char nom[64];
        std::snprintf(nom, sizeof nom, "aspect_ratio %s -> %d:%d", c.val, c.x, c.y);
        apply("aspect_ratio", c.val, "probe");
        erreurs += check(settings().aspect_x == c.x && settings().aspect_y == c.y, nom);
    }
    apply("aspect_ratio", "21:9", "probe");
    apply("aspect_ratio", "auto", "probe");
    erreurs += check(settings().aspect_x == 0 && settings().aspect_y == 0, "aspect_ratio auto -> 0,0");
    apply("aspect_ratio", "21:9", "probe");
    apply("aspect_ratio", "screen", "probe");
    erreurs += check(settings().aspect_x == 0 && settings().aspect_y == 0, "aspect_ratio screen -> 0,0");
    apply("aspect_ratio", "21:9", "probe");
    apply("aspect_ratio", "Auto", "probe");
    erreurs += check(settings().aspect_x == 0 && settings().aspect_y == 0, "aspect_ratio is case-insensitive");
    apply("aspect_ratio", "32:9", "probe");
    erreurs += check(settings_vivants().aspect_x == 32 && settings_vivants().aspect_y == 9,
                     "settings_vivants exposes aspect");
    apply("fov", "125", "probe");
    erreurs += check(settings_vivants().fov == 125, "settings_vivants exposes fov");
    return erreurs ? 1 : 0;
}

static int test_aspect_invalid() {
    int erreurs = 0;
    for (const char* mauvais : {"foo", "1:9", "5:1"}) {
        apply("aspect_ratio", "21:9", "probe");
        char nom[80];
        std::snprintf(nom, sizeof nom, "invalid aspect_ratio '%s' ignored", mauvais);
        apply("aspect_ratio", mauvais, "probe");
        erreurs += check(settings().aspect_x == 21 && settings().aspect_y == 9, nom);
    }
    return erreurs ? 1 : 0;
}

static int test_fov() {
    int erreurs = 0;
    apply("fov", "150", "probe");
    erreurs += check(settings().fov == 150, "fov 150 -> 150");
    apply("fov", "10", "probe");
    erreurs += check(settings().fov == 50, "fov 10 clamped to 50");
    apply("fov", "999", "probe");
    erreurs += check(settings().fov == 200, "fov 999 clamped to 200");
    apply("fov", "abc", "probe");
    erreurs += check(settings().fov == 200, "invalid fov ignored (keeps prior)");
    return erreurs ? 1 : 0;
}

static int test_defaults() {
    int erreurs = 0;
#ifdef __APPLE__
    erreurs += check(settings().aspect_x == 0 && settings().aspect_y == 0,
                     "macOS default aspect is auto (0,0)");
#else
    erreurs += check(settings().aspect_x == 16 && settings().aspect_y == 9,
                     "default aspect is 16:9");
#endif
    erreurs += check(settings().fov == 100, "default fov is 100");
    return erreurs ? 1 : 0;
}

// End-to-end: settings_init with a controlled RECOMP_DATA_DIR and RECOMP_ASPECT.  The ini
// file is created (or completed) in the given directory; the env var must win over it.
static int test_env_init(const char* dir) {
    int erreurs = 0;
    setenv("RECOMP_DATA_DIR", dir, 1);
    setenv("RECOMP_ASPECT", "32:9", 1);
    char prog[] = "probe";
    char* argv[] = {prog, nullptr};
    settings_init(1, argv);
    erreurs += check(settings().aspect_x == 32 && settings().aspect_y == 9,
                     "RECOMP_ASPECT 32:9 applied by settings_init");
    erreurs += check(!settings().file.empty(), "settings file path recorded");
    return erreurs ? 1 : 0;
}
}  // namespace hos

int main(int argc, char** argv) {
    if (argc < 2) return 64;
    const std::string mode = argv[1];
    if (mode == "aspect-valid") return hos::test_aspect_valid();
    if (mode == "aspect-invalid") return hos::test_aspect_invalid();
    if (mode == "fov") return hos::test_fov();
    if (mode == "defaults") return hos::test_defaults();
    if (mode == "env-init") {
        if (argc != 3) return 64;
        return hos::test_env_init(argv[2]);
    }
    return 64;
}
'''


@unittest.skipUnless(sys.platform == "darwin", "Darwin-only settings probe")
class DarwinAspectFovSettingsProbeTest(unittest.TestCase):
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
        probe_cpp = os.path.join(td, "settings_probe.cpp")
        with open(probe_cpp, "w", encoding="utf-8") as f:
            f.write(SETTINGS_PROBE)
        obj = os.path.join(td, "settings_probe.o")
        r = subprocess.run([cxx, *common, "-c", probe_cpp, "-o", obj], capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError(f"compile settings probe failed:\n{r.stderr}")
        exe = os.path.join(td, "settings_probe")
        r = subprocess.run([cxx, *target, "-pthread", "-o", exe, obj], capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError(f"link settings probe failed:\n{r.stderr}")
        return exe

    def run_probe(self, *args):
        r = subprocess.run([self.probe_exe, *args], capture_output=True, text=True, timeout=8)
        self.assertEqual(0, r.returncode,
                         f"{' '.join(args)} exited {r.returncode}\nstdout:\n{r.stdout}\nstderr:\n{r.stderr}")

    def test_probe_aspect_valid_ratios(self):
        self.run_probe("aspect-valid")

    def test_probe_aspect_invalid_ratios_keep_prior(self):
        self.run_probe("aspect-invalid")

    def test_probe_fov_parse_and_clamp(self):
        self.run_probe("fov")

    def test_probe_platform_defaults(self):
        self.run_probe("defaults")

    def test_probe_env_aspect_and_ini_creation(self):
        with tempfile.TemporaryDirectory() as d:
            self.run_probe("env-init", d)
            ini = os.path.join(d, "recomp.ini")
            self.assertTrue(os.path.isfile(ini), "settings_init created recomp.ini")
            with open(ini, encoding="utf-8") as f:
                text = f.read()
            self.assertIn("aspect_ratio", text, "created ini carries the aspect_ratio key")
            self.assertIn("fov", text, "created ini carries the fov key")
            self.assertIn("aspect_ratio = auto", text,
                          "created ini defaults aspect_ratio to auto on macOS")

    def test_probe_env_init_appends_missing_keys(self):
        with tempfile.TemporaryDirectory() as d:
            ini = os.path.join(d, "recomp.ini")
            with open(ini, "w", encoding="utf-8") as f:
                f.write("[display]\nrefresh_rate = 60\n")
            self.run_probe("env-init", d)
            with open(ini, encoding="utf-8") as f:
                text = f.read()
            self.assertIn("refresh_rate = 60", text, "existing ini content preserved")
            self.assertIn("aspect_ratio", text, "missing aspect_ratio key appended")
            self.assertIn("fov", text, "missing fov key appended")
            self.assertIn("aspect_ratio = auto", text,
                          "appended aspect_ratio defaults to auto on macOS")


class DarwinAspectFovSourceScanTest(unittest.TestCase):
    """Static guards: the ini block, the env wiring and the platform default must not drift."""

    @classmethod
    def setUpClass(cls):
        with open(SETTINGS_CPP, encoding="utf-8") as f:
            cls.cpp = f.read()
        with open(SETTINGS_H, encoding="utf-8") as f:
            cls.h = f.read()

    def test_ini_block_present_with_both_keys(self):
        m = re.search(r"kCleFormat\s*=\s*R\"\((.*?)\)\"", self.cpp, re.S)
        self.assertIsNotNone(m, "settings.cpp carries a kCleFormat ini block")
        block = m.group(1)
        self.assertIn("aspect_ratio", block, "ini block documents aspect_ratio")
        self.assertIn("fov", block, "ini block documents fov")
        self.assertRegex(self.cpp, r"aspect_ratio = 16:9", "ini block keeps the 16:9 default line")
        self.assertRegex(self.cpp, r"aspect_ratio = auto", "ini block has the macOS auto default line")
        self.assertRegex(self.cpp, r"fov = 100", "ini block writes fov = 100")

    def test_ini_block_wired_in_load_file_paths(self):
        self.assertIn("fputs(kCleFormat, w)", self.cpp,
                      "load_file writes kCleFormat when creating recomp.ini")
        self.assertIn('vues.count("aspect_ratio")', self.cpp,
                      "load_file appends kCleFormat to an older recomp.ini missing the key")

    def test_env_aspect_applied_in_settings_init(self):
        self.assertIn('getenv("RECOMP_ASPECT")', self.cpp, "RECOMP_ASPECT env read in settings_init")
        self.assertIn('apply("aspect_ratio"', self.cpp, "RECOMP_ASPECT applies the aspect_ratio key")

    def test_parse_branches_exist(self):
        self.assertIn('k == "aspect_ratio"', self.cpp, "apply() parses aspect_ratio")
        self.assertIn('k == "fov"', self.cpp, "apply() parses fov")

    def test_header_platform_default(self):
        apple = re.search(
            r"#ifdef __APPLE__\s+int aspect_x = 0;\s+int aspect_y = 0;\s+#else\s+"
            r"int aspect_x = 16;\s+int aspect_y = 9;\s+#endif", self.h)
        self.assertIsNotNone(apple, "settings.h: aspect default is auto on __APPLE__, 16:9 elsewhere")
        self.assertRegex(self.h, r"int fov = 100;", "settings.h: fov defaults to 100")


if __name__ == "__main__":
    unittest.main()
