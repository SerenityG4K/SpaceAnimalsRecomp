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
    struct { const char* val; long x, y; } cas[] = {
        {"16:9", 16, 9}, {"21:9", 21, 9}, {"32:9", 32, 9}, {"43:18", 43, 18},
        {"4:3", 4, 3},   {"4:1", 4, 1},   // bornes incluses du ratio accepté
        {"800000000:400000000", 800000000, 400000000},   // grand ratio 2:1 valide (pas de débordement)
    };
    for (auto& c : cas) {
        char nom[80];
        std::snprintf(nom, sizeof nom, "aspect_ratio %s -> %ld:%ld", c.val, c.x, c.y);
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
    erreurs += check(settings().aspect_x == 0 && settings().aspect_y == 0, "aspect_ratio Auto is case-insensitive");
    apply("aspect_ratio", "21:9", "probe");
    apply("aspect_ratio", "SCREEN", "probe");
    erreurs += check(settings().aspect_x == 0 && settings().aspect_y == 0, "aspect_ratio SCREEN is case-insensitive");
    apply("aspect_ratio", "32:9", "probe");
    erreurs += check(settings_vivants().aspect_x == 32 && settings_vivants().aspect_y == 9,
                     "settings_vivants exposes aspect");
    apply("fov", "125", "probe");
    erreurs += check(settings_vivants().fov == 125, "settings_vivants exposes fov");
    return erreurs ? 1 : 0;
}

static int test_aspect_invalid() {
    int erreurs = 0;
    for (const char* mauvais : {
             "foo", "1:9", "5:1",                    // hors ratio ou pas un ratio
             "13:10", "41:10",                       // juste en dehors de 4:3 et 4:1
             "0:0", "16:0", "0:9", "-16:9", "-16:-9",   // zéros et signes
             "",                                     // vide
             "2.39:1", "16:9.5", "16:9:4", "16:9foo",   // fractions et restes
             "16:+9", "16: 9",                       // signe et espace après le ':'
             "2:1073741825",                         // débordement de y*4 (faux accepté historique)
         }) {
        apply("aspect_ratio", "21:9", "probe");
        char nom[96];
        std::snprintf(nom, sizeof nom, "invalid aspect_ratio '%s' ignored", mauvais);
        apply("aspect_ratio", mauvais, "probe");
        erreurs += check(settings().aspect_x == 21 && settings().aspect_y == 9, nom);
    }
    return erreurs ? 1 : 0;
}

static int test_fov() {
    int erreurs = 0;
    struct { const char* val; int want; } cas[] = {
        {"150", 150}, {"49", 50}, {"50", 50}, {"200", 200}, {"201", 200},
        {"0", 50}, {"-20", 50}, {"10", 50}, {"999", 200},
    };
    for (auto& c : cas) {
        char nom[64];
        std::snprintf(nom, sizeof nom, "fov %s -> %d", c.val, c.want);
        apply("fov", c.val, "probe");
        erreurs += check(settings().fov == c.want, nom);
    }
    apply("fov", "150", "probe");
    apply("fov", "abc", "probe");
    erreurs += check(settings().fov == 150, "invalid fov abc ignored (keeps prior)");
    apply("fov", "", "probe");
    erreurs += check(settings().fov == 150, "empty fov ignored (keeps prior)");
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

// End-to-end without RECOMP_ASPECT: the ini file alone drives the result.  The effective
// values are printed for the Python side to assert (round-trip, migration, idempotency).
static int test_ini_init(const char* dir) {
    unsetenv("RECOMP_ASPECT");
    setenv("RECOMP_DATA_DIR", dir, 1);
    char prog[] = "probe";
    char* argv[] = {prog, nullptr};
    settings_init(1, argv);
    std::printf("aspect %d:%d fov %d\n", settings().aspect_x, settings().aspect_y, settings().fov);
    return 0;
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
    if (mode == "ini-init") {
        if (argc != 3) return 64;
        return hos::test_ini_init(argv[2]);
    }
    return 64;
}
'''

VALUES_RE = re.compile(r"aspect (\d+):(\d+) fov (\d+)")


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
        return r

    def ini_values(self, d):
        """Run the no-env ini probe in directory d and return (aspect_x, aspect_y, fov)."""
        r = self.run_probe("ini-init", d)
        m = VALUES_RE.search(r.stdout)
        self.assertIsNotNone(m, f"ini-init printed the effective values\nstdout:\n{r.stdout}")
        return int(m.group(1)), int(m.group(2)), int(m.group(3))

    @staticmethod
    def read(path):
        with open(path, encoding="utf-8") as f:
            return f.read()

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
            text = self.read(ini)
            self.assertIsNotNone(re.search(r"^aspect_ratio = auto$", text, re.M),
                                 "created ini carries an active aspect_ratio = auto line on macOS")
            self.assertIsNotNone(re.search(r"^fov = 100$", text, re.M),
                                 "created ini carries an active fov = 100 line")

    def test_probe_env_init_appends_missing_keys(self):
        with tempfile.TemporaryDirectory() as d:
            ini = os.path.join(d, "recomp.ini")
            with open(ini, "w", encoding="utf-8") as f:
                f.write("[display]\nrefresh_rate = 60\n")
            self.run_probe("env-init", d)
            text = self.read(ini)
            self.assertIn("refresh_rate = 60", text, "existing ini content preserved")
            self.assertIsNotNone(re.search(r"^aspect_ratio = auto$", text, re.M),
                                 "missing aspect_ratio key appended as auto on macOS")
            self.assertIsNotNone(re.search(r"^fov = 100$", text, re.M), "missing fov key appended")

    def test_probe_env_aspect_overrides_conflicting_ini(self):
        """RECOMP_ASPECT must win over a seeded aspect_ratio = 16:9 in recomp.ini."""
        with tempfile.TemporaryDirectory() as d:
            ini = os.path.join(d, "recomp.ini")
            with open(ini, "w", encoding="utf-8") as f:
                f.write("[display]\naspect_ratio = 16:9\nfov = 130\n")
            # env-init asserts (32,9) internally: it passes only if RECOMP_ASPECT is applied after the file
            self.run_probe("env-init", d)
            text = self.read(ini)
            self.assertIn("aspect_ratio = 16:9", text, "env override does not rewrite the ini file")

    def test_ini_roundtrip_reads_seeded_values(self):
        """Without RECOMP_ASPECT, aspect_ratio and fov round-trip from recomp.ini."""
        with tempfile.TemporaryDirectory() as d:
            ini = os.path.join(d, "recomp.ini")
            with open(ini, "w", encoding="utf-8") as f:
                f.write("[display]\naspect_ratio = 21:9\nfov = 140\n")
            self.assertEqual((21, 9, 140), self.ini_values(d), "ini values round-trip through settings_init")

    def test_ini_second_launch_stays_auto_on_macos(self):
        """The exact regression the platform-conditional ini prevents: launch #1 creates recomp.ini
        (compiled-in auto default), launch #2 reads it back and must stay at (0,0) — plus append
        idempotency (no second kCleFormat block on the second run)."""
        with tempfile.TemporaryDirectory() as d:
            ini = os.path.join(d, "recomp.ini")
            self.assertEqual((0, 0, 100), self.ini_values(d), "first launch: compiled-in auto default")
            self.assertTrue(os.path.isfile(ini), "first launch created recomp.ini")
            self.assertEqual((0, 0, 100), self.ini_values(d), "second launch: ini auto read back as (0,0)")
            text = self.read(ini)
            self.assertEqual(1, len(re.findall(r"^aspect_ratio = ", text, re.M)),
                             "exactly one aspect_ratio line after two launches (append idempotent)")
            self.assertEqual(1, len(re.findall(r"^fov = ", text, re.M)),
                             "exactly one fov line after two launches (append idempotent)")
            self.assertIsNotNone(re.search(r"^aspect_ratio = auto$", text, re.M))
            self.assertIsNotNone(re.search(r"^fov = 100$", text, re.M))

    def test_ini_partial_migration_fov_only(self):
        """A hand-edited ini with only fov must not be clobbered: launch #1 honors fov = 120 and
        appends ONLY the missing aspect_ratio line — never a resetting fov = 100 (review #2)."""
        with tempfile.TemporaryDirectory() as d:
            ini = os.path.join(d, "recomp.ini")
            with open(ini, "w", encoding="utf-8") as f:
                f.write("[display]\nfov = 120\n")
            self.assertEqual((0, 0, 120), self.ini_values(d), "fov = 120 honored, aspect stays auto")
            text = self.read(ini)
            self.assertIsNotNone(re.search(r"^aspect_ratio = auto$", text, re.M),
                                 "missing aspect_ratio line appended alone")
            self.assertEqual(1, len(re.findall(r"^fov = ", text, re.M)),
                             "no second fov line appended")
            self.assertIsNone(re.search(r"^fov = 100$", text, re.M),
                              "no resetting fov = 100 appended (the launch-#2 clobber)")
            # launch #2: the user's fov still wins
            self.assertEqual((0, 0, 120), self.ini_values(d), "second launch keeps the user's fov = 120")

    def test_ini_partial_migration_aspect_only(self):
        """An ini with only aspect_ratio gains the missing fov line alone (review #2)."""
        with tempfile.TemporaryDirectory() as d:
            ini = os.path.join(d, "recomp.ini")
            with open(ini, "w", encoding="utf-8") as f:
                f.write("[display]\naspect_ratio = 21:9\n")
            self.assertEqual((21, 9, 100), self.ini_values(d), "aspect round-trips, fov default")
            text = self.read(ini)
            self.assertIsNotNone(re.search(r"^fov = 100$", text, re.M), "missing fov line appended alone")
            self.assertEqual(1, len(re.findall(r"^aspect_ratio = ", text, re.M)),
                             "no second aspect_ratio line appended")
            self.assertIsNone(re.search(r"^aspect_ratio = auto$", text, re.M),
                              "the user's 21:9 is not duplicated by an auto line")


class DarwinAspectFovSourceScanTest(unittest.TestCase):
    """Static guards: the ini block, the env wiring and the platform default must not drift."""

    @classmethod
    def setUpClass(cls):
        with open(SETTINGS_CPP, encoding="utf-8") as f:
            cls.cpp = f.read()
        with open(SETTINGS_H, encoding="utf-8") as f:
            cls.h = f.read()

    def test_ini_block_present_with_both_keys(self):
        self.assertIn("kCleFormat", self.cpp, "settings.cpp carries a kCleFormat ini block")
        m = re.search(r"kCleFormat\s*=\s*std::string\(R\"\((.*?)\)\"", self.cpp, re.S)
        self.assertIsNotNone(m, "kCleFormat is composed from the comment literal and the key lines")
        block = m.group(1)
        self.assertIn("aspect_ratio", block, "ini block documents aspect_ratio")
        self.assertIn("fov", block, "ini block documents fov")
        self.assertIn("kLigneFov", self.cpp, "the fov default line is single-sourced (kLigneFov)")

    def test_ini_block_polarity(self):
        """The platform default line is bound to the #ifdef: __APPLE__ -> auto, #else -> 16:9."""
        polarity = re.search(
            r"#ifdef __APPLE__\s+const char\* const kLigneAspect = \"aspect_ratio = auto\\n\";\s+"
            r"#else\s+const char\* const kLigneAspect = \"aspect_ratio = 16:9\\n\";\s+#endif", self.cpp)
        self.assertIsNotNone(polarity, "kLigneAspect is auto on __APPLE__, 16:9 elsewhere (polarity)")
        self.assertIn('"fov = 100\\n"', self.cpp, "fov default line is 100")

    def test_ini_block_wired_in_load_file_paths(self):
        self.assertIn("fputs(kCleFormat.c_str(), w)", self.cpp,
                      "load_file writes kCleFormat when creating recomp.ini")
        self.assertIn('vues.count("aspect_ratio")', self.cpp,
                      "load_file tests aspect_ratio presence for the append path")
        self.assertIn('vues.count("fov")', self.cpp,
                      "load_file tests fov presence for the append path (per-key migration)")

    def test_env_aspect_applied_in_settings_init(self):
        self.assertIn('getenv("RECOMP_ASPECT")', self.cpp, "RECOMP_ASPECT env read in settings_init")
        self.assertIn('apply("aspect_ratio"', self.cpp, "RECOMP_ASPECT applies the aspect_ratio key")

    def test_parse_branches_exist(self):
        self.assertIn('k == "aspect_ratio"', self.cpp, "apply() parses aspect_ratio")
        self.assertIn('k == "fov"', self.cpp, "apply() parses fov")

    def test_parse_ratio_strict(self):
        """The strict strtol parser (review #1): digits required, full-token, widened comparisons."""
        self.assertIn("parse_ratio", self.cpp, "aspect_ratio uses a dedicated strict parser")
        self.assertNotIn('sscanf(m.c_str(), "%d:%d"', self.cpp, "sscanf parser is gone")
        self.assertIn("<cerrno>", self.cpp, "cerrno included for ERANGE")
        self.assertIn("<climits>", self.cpp, "climits included for INT_MAX")

    def test_header_platform_default(self):
        apple = re.search(
            r"#ifdef __APPLE__\s+int aspect_x = 0;\s+int aspect_y = 0;\s+#else\s+"
            r"int aspect_x = 16;\s+int aspect_y = 9;\s+#endif", self.h)
        self.assertIsNotNone(apple, "settings.h: aspect default is auto on __APPLE__, 16:9 elsewhere")
        self.assertRegex(self.h, r"int fov = 100;", "settings.h: fov defaults to 100")


if __name__ == "__main__":
    unittest.main()
