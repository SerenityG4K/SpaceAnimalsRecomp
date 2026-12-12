#!/usr/bin/env python3
"""Darwin aspect_ratio + fov settings regression tests.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_aspect_fov_settings.py

The probe compiles the production settings.cpp directly (pattern: test_darwin_hle_os.py)
and drives its internal apply() parser plus settings_init() end-to-end, so a parsing or
platform-default regression fails here before a player hits it at launch.  Pure-Python
source scans pin the ini template, the RECOMP_ASPECT env wiring, the platform default,
the WxH strictness battery (signs, whitespace, ERANGE, 32-bit wraps, octal traps), the
undocumented-oversample hatch policy and the menu write-path guards.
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
#include "settings_ecrire.cpp"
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

// Résolution exacte « WxH » : la largeur demandée est conservée dans resolution_w,
// une hauteur seule (classe) la remet à zéro.
static int test_resolution_exacte() {
    int erreurs = 0;
    struct { const char* val; long h, w; } cas[] = {
        {"3440x1440", 1440, 3440},
        {"3840x2160", 2160, 3840},
        {"1920X1080", 1080, 1920},   // X majuscule accepté
        {"2560x1080", 1080, 2560},
        {"640x360", 360, 640},       // plancher des dimensions, 16:9 exact
        {"3072x768", 768, 3072},     // borne haute 4:1 exacte
        {"7680x1920", 1920, 7680},   // borne haute 4:1 au plafond des dimensions
        {"1728x972", 972, 1728},     // 16:9 exact, pas multiple de 4 (l'alignement se fait au rendu)
        {"1364x768", 768, 1364},     // forme floor-4 du moteur lui-même : l'hystérésis l'accepte
        {"1360x768", 768, 1360},     // idem, alignée sur 4 des deux côtés
        {"1921x1081", 1081, 1921},   // paire impaire : acceptée, alignée au rendu (1920x1080)
        {"03440x01440", 1440, 3440}, // zéros de tête : décimal, pas octal
        {"720", 720, 0},             // classe seule : pas de largeur exacte
        {"1080p", 1080, 0},          // suffixe toléré pour les classes (parse_int, compat d'avant)
        {"uhd", 2160, 0},
        {"4k", 2160, 0},
        {"auto", 0, 0},
    };
    for (auto& c : cas) {
        apply("resolution", "720", "probe");   // classe connue, largeur effacée
        char nom[96];
        std::snprintf(nom, sizeof nom, "resolution %s -> %ldx%ld", c.val, c.w, c.h);
        apply("resolution", c.val, "probe");
        erreurs += check(settings().resolution == c.h && settings().resolution_w == c.w, nom);
    }
    // une largeur exacte posée puis une classe choisie : la largeur est abandonnée
    apply("resolution", "3440x1440", "probe");
    apply("resolution", "1080", "probe");
    erreurs += check(settings().resolution == 1080 && settings().resolution_w == 0,
                     "height-class pick clears the exact width");
    return erreurs ? 1 : 0;
}

// Valeurs rejetées : la résolution exacte précédente survit (parse d'abord, commit ensuite).
static int test_resolution_invalide() {
    int erreurs = 0;
    for (const char* mauvais : {"0x1440", "3440x0", "100x100", "9000x9000", "239x1080", "3440x239",
                                "7681x1080", "3440x", "x1440", "3440xx1440", "3440x1440x", "9999",
                                "3440 x 1440", "-3440x1440", "",
                                "8192x240", "1000x240", "961x240",   // trop large pour 4:1
                                "7680x1919",                           // 4:1 dépassé (7680 > 1919*4)
                                "240x8192", "240x320", "320x240",      // sous 16:9 (caméra Hor+ seulement)
                                "500x1000",                            // sous 16:9 malgré des dimensions valides
                                "1350x768",                            // sous 16:9 - 0,01 : l'hystérésis s'arrête AVANT
                                "1440×900", "1440:900",                // séparateurs non-WxH : refusés, pas 1440 en classe
                                "359x640",                              // plancher-1
                                "+3440x1440", "3440x+1440", "3440x-1440",   // signes
                                "3440x 1440", "3440 x1440",                // espaces
                                "3440x1440p", "3440x1440foo", "1920x1080.5",   // restes
                                "999999999999999999999999x1080",        // ERANGE
                                "4294968736x1440",                      // débordement 32 bits
                                "3440x8193",                            // hauteur > plafond
                                }) {
        apply("resolution", "3440x1440", "probe");
        char nom[96];
        std::snprintf(nom, sizeof nom, "invalid resolution '%s' ignored", mauvais);
        apply("resolution", mauvais, "probe");
        erreurs += check(settings().resolution == 1440 && settings().resolution_w == 3440, nom);
    }
    return erreurs ? 1 : 0;
}

// Ouverture de secours : l'ancien comportement (sans plafond) reste accessible.
static int test_oversample() {
    int erreurs = 0;
    erreurs += check(!settings().resolution_oversample, "resolution_oversample defaults to false");
    apply("resolution_oversample", "true", "probe");
    erreurs += check(settings().resolution_oversample, "resolution_oversample true parsed");
    apply("resolution_oversample", "on", "probe");
    erreurs += check(settings().resolution_oversample, "resolution_oversample on parsed");
    apply("resolution_oversample", "off", "probe");
    erreurs += check(!settings().resolution_oversample, "resolution_oversample off parsed");
    apply("resolution_oversample", "true", "probe");
    apply("resolution_oversample", "bogus", "probe");
    erreurs += check(settings().resolution_oversample, "invalid resolution_oversample keeps the prior value");
    return erreurs ? 1 : 0;
}

// Réécriture du ini par le menu : la résolution exacte ressort en « WxH ». La clé
// resolution_oversample n'y est PAS émise (révision 2026-12-11) : la trappe est un réglage
// env/ini-manuel non documenté, settings_lignes ne sert qu'au menu qui filtre par g_cles,
// et une sauvegarde menu ne doit pas la propager.
static int test_lignes() {
    int erreurs = 0;
    apply("resolution", "3440x1440", "probe");
    apply("resolution_oversample", "true", "probe");
    bool res_ok = false, over_absent = true;
    for (auto& kv : settings_lignes(settings())) {
        if (kv.first == "resolution" && kv.second == "3440x1440") res_ok = true;
        if (kv.first == "resolution_oversample") over_absent = false;
    }
    erreurs += check(res_ok, "settings_lignes emits resolution as WxH when the width is set");
    erreurs += check(over_absent, "settings_lignes never emits resolution_oversample");
    apply("resolution", "1440", "probe");
    bool plain = false;
    for (auto& kv : settings_lignes(settings()))
        if (kv.first == "resolution" && kv.second == "1440") plain = true;
    erreurs += check(plain, "height-class resolution emits a plain number");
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
    if (mode == "ini-init") {
        if (argc != 3) return 64;
        return hos::test_ini_init(argv[2]);
    }
    if (mode == "resolution-exacte") return hos::test_resolution_exacte();
    if (mode == "resolution-invalide") return hos::test_resolution_invalide();
    if (mode == "oversample") return hos::test_oversample();
    if (mode == "lignes") return hos::test_lignes();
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

    def test_probe_resolution_exacte_wxh(self):
        self.run_probe("resolution-exacte")

    def test_probe_resolution_invalide_garde_precedente(self):
        self.run_probe("resolution-invalide")

    def test_probe_oversample_parse(self):
        self.run_probe("oversample")

    def test_probe_lignes_emission(self):
        self.run_probe("lignes")

    def test_ini_created_does_not_carry_resolution_oversample(self):
        """The escape hatch is deliberately undocumented (2026-12-11): env or hand-written ini
        only, never part of the template a fresh install creates."""
        with tempfile.TemporaryDirectory() as d:
            self.run_probe("env-init", d)
            text = self.read(os.path.join(d, "recomp.ini"))
            self.assertIsNone(re.search(r"^resolution_oversample", text, re.M),
                              "created ini must not mention resolution_oversample")

    def test_ini_migration_never_appends_resolution_oversample(self):
        """Per-key migration must not backfill the hatch into existing inis either."""
        with tempfile.TemporaryDirectory() as d:
            ini = os.path.join(d, "recomp.ini")
            with open(ini, "w", encoding="utf-8") as f:
                f.write("[display]\nrefresh_rate = 60\nresolution = 1080\n")
            self.run_probe("env-init", d)
            text = self.read(ini)
            self.assertIsNone(re.search(r"^resolution_oversample", text, re.M),
                              "migration must not append resolution_oversample")
            self.assertIn("resolution = 1080", text, "existing resolution untouched by migration")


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

    def test_header_declares_exact_width_and_oversample(self):
        self.assertRegex(self.h, r"int\s+resolution_w\s*=\s*0\s*;",
                         "settings.h: resolution_w exact width (int, not long), 0 means height-class")
        self.assertNotIn("long resolution_w", self.h,
                         "resolution_w must not stay long: WxH dims are bounded to 360..7680")
        self.assertRegex(self.h, r"bool\s+resolution_oversample\s*=\s*false\s*;",
                         "settings.h: resolution_oversample defaults to false")

    def test_template_documents_exact_resolution(self):
        # targets kTemplate (the created-file template), NOT kCleFormat, and matches inside
        # the literal only (review round 2: the old scan concatenated the whole cpp file and
        # passed on any stray "WxH" anywhere). The template uses the real form, not a placeholder.
        m = re.search(r"kTemplate\s*=\s*R\"\((.*?)\)\"", self.cpp, re.S)
        self.assertIsNotNone(m, "kTemplate literal found")
        self.assertIn("3440x1440", m.group(1),
                      "the created-file template documents the exact WxH resolution form")

    def test_hatch_parsed_but_never_templated_nor_migrated(self):
        self.assertIn("resolution_oversample", self.cpp, "settings.cpp still parses resolution_oversample")
        self.assertIn('getenv("RECOMP_RESOLUTION_OVERSAMPLE")', self.cpp,
                      "RECOMP_RESOLUTION_OVERSAMPLE env read in settings_init")
        self.assertIn('k == "resolution_oversample"', self.cpp, "apply() parses resolution_oversample")
        self.assertNotIn('vues.count("resolution_oversample")', self.cpp,
                         "no migration append path for the undocumented hatch (2026-12-11)")
        m = re.search(r"kCleFormat\s*=\s*std::string\(R\"\((.*?)\)\"", self.cpp, re.S)
        self.assertIsNotNone(m, "kCleFormat literal found")
        self.assertNotIn("resolution_oversample", m.group(1),
                         "the ini block must not document the hatch")
        # round 3: the created-file template is kTemplate, not only the kCleFormat block —
        # the old scan never looked there (review: hatch scan checks kCleFormat not kTemplate)
        t = re.search(r"kTemplate\s*=\s*R\"\((.*?)\)\"", self.cpp, re.S)
        self.assertIsNotNone(t, "kTemplate literal found")
        self.assertNotIn("resolution_oversample", t.group(1),
                         "the created-file template must not mention the hatch either")

    def test_ecrire_emits_exact_width_form_but_never_the_hatch(self):
        ecrire = os.path.join(build.RUNTIME, "os", "settings_ecrire.cpp")
        with open(ecrire, encoding="utf-8") as f:
            text = f.read()
        self.assertIn("resolution_w", text, "settings_lignes emits the WxH form when the width is set")
        self.assertNotIn("resolution_oversample", text,
                         "settings_lignes must not emit the undocumented hatch (2026-12-11)")

    def test_ini_remplacer_preserves_keys_the_menu_does_not_own(self):
        ecrire = os.path.join(build.RUNTIME, "os", "settings_ecrire.cpp")
        with open(ecrire, encoding="utf-8") as f:
            src = f.read()
        body = function_body(src, "ini_remplacer") or function_body(src, "std::string ini_remplacer")
        self.assertTrue(body, "ini_remplacer body not found")
        # only keys present in `cles` are rewritten; every other line survives byte-for-byte,
        # which is what makes the undocumented hatch safe (review round 2, verified fact)
        self.assertIn("ligne_de(l, k)", body, "rewrite matches only the key's own line")

    def test_menu_enregistrer_skips_rows_back_at_their_written_state(self):
        """The revert-tap fix (review round 2), hardened rounds 3-4: a resolution line is written
        only when the row differs from the WRITTEN state. Round 3 caught the g_depart comparison
        (second-visit freeze) and the empty-list fake failure; round 4 caught that the blanket
        `g_ecrit = g_c` also copied fields changed OUTSIDE the menu (Alt+Enter/F11 flip
        plein_ecran live without touching g_cles), desyncing the written state from the ini so a
        later genuine window_mode change looked 'already written' and was lost."""
        menu = os.path.join(build.RUNTIME, "os", "menu.cpp")
        with open(menu, encoding="utf-8") as f:
            src = f.read()
        body = function_body(src, "void enregistrer")
        self.assertTrue(body, "enregistrer body not found")
        self.assertIn("valeur_changee(groupe)", body,
                      "enregistrer consults valeur_changee (code, not a comment)")
        self.assertIn("if (lignes.empty())", body,
                      "an empty line list returns before settings_enregistrer (no fake failure, no g_cles leak)")
        self.assertIn("sync_ecrit(groupe)", body,
                      "a successful write moves the written state per WRITTEN line (second-visit rewrites "
                      "become visible)")
        self.assertNotIn("g_ecrit = g_c", body,
                         "the blanket copy is gone: fields changed outside the menu (Alt+Enter/F11) must not "
                         "be marked written")
        sync = function_body(src, "void sync_ecrit")
        self.assertTrue(sync, "sync_ecrit body not found")
        self.assertIn('groupe == "window_mode") g_ecrit.plein_ecran = g_c.plein_ecran;', sync,
                      "sync_ecrit knows the window_mode row (the live-toggled field)")
        changee = function_body(src, "bool valeur_changee")
        self.assertTrue(changee, "valeur_changee body not found")
        self.assertIn("g_ecrit.", changee,
                      "valeur_changee compares against the WRITTEN state (g_ecrit)")
        code_lines = [l for l in changee.splitlines() if l.strip().startswith("if (")]
        self.assertTrue(code_lines, "valeur_changee has comparison lines")
        self.assertFalse(any("g_depart" in l for l in code_lines),
                         "no comparison may read g_depart (the boot snapshot): a row returned to "
                         "its boot value on a second visit must still be written")

    def test_menu_vers_always_writes_the_plain_class(self):
        """Round 3: the preserve rule compared against the immutable settings() snapshot, so from
        a 3440x1440 boot the plain 1440 class was unreachable (vers resurrected the boot width).
        The exact width's survival across a browse is valeur_changee's job now."""
        menu = os.path.join(build.RUNTIME, "os", "menu.cpp")
        with open(menu, encoding="utf-8") as f:
            src = f.read()
        body = function_body(src, "void vers")
        self.assertTrue(body, "vers body not found")
        self.assertIn("s.resolution = kResolutions[c.resolution];", body,
                      "vers writes the plain height class unconditionally")
        self.assertIn("s.resolution_w = 0;", body,
                      "vers clears the exact width unconditionally")
        self.assertNotIn("!= s.resolution)", body,
                         "the settings()-comparison preserve rule is gone (immutable snapshot bug)")


if __name__ == "__main__":
    unittest.main()
