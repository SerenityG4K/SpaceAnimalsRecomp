#!/usr/bin/env python3
"""Darwin in-game menu (F1) aspect_ratio + fov regression tests.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_menu_aspect_fov.py

The probe compiles the production settings_ecrire.cpp directly (pattern:
test_darwin_aspect_fov_settings.py — the file is dependency-free: settings.h plus
standard headers, and its own comment invites offline verification) and asserts the
real settings_lignes()/ini_remplacer() output, so an inverted or deleted serialization
fails here before a player's F1 change silently stops persisting.  Pure-Python source
scans pin the menu.cpp wiring: the Choix fields, the load/save mapping, the two rows,
the live apply and the text keys.  Every scan is coupled to the exact logic it guards
(review round 2: no bare-name or single-letter assertions).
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

MENU_CPP = os.path.join(build.RUNTIME, "os", "menu.cpp")
SETTINGS_ECRIRE_CPP = os.path.join(build.RUNTIME, "os", "settings_ecrire.cpp")


def corps(source, signature):
    """Body of a function/struct opening with `signature`.  A body closing on the
    signature line itself (« void f(int v) { …; } ») ends at that line's first closing
    brace; anything longer ends at the next column-0 closing brace.  Returns "" when
    the signature is absent, so callers must assert the extraction is non-empty."""
    i = source.find(signature)
    if i < 0:
        return ""
    fin = source.find("\n", i)
    if fin < 0:
        fin = len(source)
    tete = source[i:fin]
    if "}" in tete:   # corps d'une ligne : la fermeture tient sur la ligne de la signature
        return source[i:i + tete.index("}") + 1]
    m = re.search(r"^}", source[fin:], re.M)
    return source[i:fin + m.end()] if m else ""


# settings_ecrire.cpp is included directly so the probe drives the production
# settings_lignes() and ini_remplacer() with controlled Settings.  Only settings()
# is external (used by settings_enregistrer, not exercised here); the probe defines it.
ECRIRE_PROBE = r'''
#include "settings_ecrire.cpp"

#include <cstdio>
#include <string>
#include <vector>

namespace hos {

static Settings g_probe;
const Settings& settings() { return g_probe; }

static int check(bool ok, const char* nom) {
    if (!ok) std::fprintf(stderr, "FAIL %s\n", nom);
    return ok ? 0 : 1;
}

static const std::string* valeur(const std::vector<std::pair<std::string, std::string>>& v, const char* cle) {
    for (const auto& [k, val] : v)
        if (k == cle) return &val;
    return nullptr;
}

// settings_lignes : aspect_ratio auto ou W:H, fov en pourcentage — les deux clés que le
// menu F1 écrit ; sans elles enregistrer() filtre tout et rien ne persiste.
static int test_lignes() {
    int erreurs = 0;
    struct { int x, y; const char* want; } cas[] = {
        {0, 0, "auto"}, {16, 9, "16:9"}, {21, 9, "21:9"}, {32, 9, "32:9"}, {43, 18, "43:18"},
    };
    for (auto& c : cas) {
        Settings s;
        s.aspect_x = c.x;
        s.aspect_y = c.y;
        // le vecteur rendu est gardé en vie le temps des pointeurs pris dedans
        const std::vector<std::pair<std::string, std::string>> lignes = settings_lignes(s);
        const std::string* v = valeur(lignes, "aspect_ratio");
        char nom[96];
        std::snprintf(nom, sizeof nom, "aspect_ratio (%d,%d) -> '%s'", c.x, c.y, c.want);
        erreurs += check(v && *v == c.want, nom);
        if (!(v && *v == c.want))
            std::fprintf(stderr, "  got: %s\n", v ? v->c_str() : "<key absent>");
    }
    for (int f : {50, 100, 150, 200}) {
        Settings s;
        s.fov = f;
        const std::vector<std::pair<std::string, std::string>> lignes = settings_lignes(s);
        const std::string* v = valeur(lignes, "fov");
        char nom[64];
        std::snprintf(nom, sizeof nom, "fov %d emitted as a plain percent", f);
        erreurs += check(v && *v == std::to_string(f), nom);
        if (!(v && *v == std::to_string(f)))
            std::fprintf(stderr, "  got: %s\n", v ? v->c_str() : "<key absent>");
    }
    return erreurs ? 1 : 0;
}

// ini_remplacer : les deux clés sont remplacées en place dans un recomp.ini existant
// (le chemin d'écriture exact du menu à sa fermeture).
static int test_ini() {
    int erreurs = 0;
    Settings s;
    s.aspect_x = 32;
    s.aspect_y = 9;
    s.fov = 150;
    std::vector<std::pair<std::string, std::string>> lignes;
    for (const auto& l : settings_lignes(s))
        if (l.first == "aspect_ratio" || l.first == "fov") lignes.push_back(l);
    const std::string nouveau = ini_remplacer("[display]\naspect_ratio = 16:9\nfov = 100\n", lignes);
    erreurs += check(nouveau.find("aspect_ratio = 32:9") != std::string::npos,
                     "ini_remplacer replaces aspect_ratio in place");
    erreurs += check(nouveau.find("aspect_ratio = 16:9") == std::string::npos, "the old aspect_ratio line is gone");
    erreurs += check(nouveau.find("fov = 150") != std::string::npos, "ini_remplacer replaces fov in place");
    erreurs += check(nouveau.find("fov = 100") == std::string::npos, "the old fov line is gone");
    // valeur auto : remplacée comme les autres
    Settings a;
    a.aspect_x = 0;
    a.aspect_y = 0;
    std::vector<std::pair<std::string, std::string>> lignes_auto;
    for (const auto& l : settings_lignes(a))
        if (l.first == "aspect_ratio") lignes_auto.push_back(l);
    const std::string avec_auto = ini_remplacer("[display]\naspect_ratio = 21:9\n", lignes_auto);
    erreurs += check(avec_auto.find("aspect_ratio = auto") != std::string::npos,
                     "ini_remplacer writes the auto form over a set ratio");
    return erreurs ? 1 : 0;
}

}  // namespace hos

int main(int argc, char** argv) {
    if (argc < 2) return 64;
    const std::string mode = argv[1];
    if (mode == "lignes") return hos::test_lignes();
    if (mode == "ini") return hos::test_ini();
    return 64;
}
'''


@unittest.skipUnless(sys.platform == "darwin", "Darwin-only settings_ecrire probe")
class DarwinMenuAspectFovEcrireProbeTest(unittest.TestCase):
    """Behavioral guard: the real settings_lignes()/ini_remplacer() output for the two
    keys the F1 menu writes."""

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
        probe_cpp = os.path.join(td, "ecrire_probe.cpp")
        with open(probe_cpp, "w", encoding="utf-8") as f:
            f.write(ECRIRE_PROBE)
        obj = os.path.join(td, "ecrire_probe.o")
        r = subprocess.run([cxx, *common, "-c", probe_cpp, "-o", obj], capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError(f"compile ecrire probe failed:\n{r.stderr}")
        exe = os.path.join(td, "ecrire_probe")
        r = subprocess.run([cxx, *target, "-pthread", "-o", exe, obj], capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError(f"link ecrire probe failed:\n{r.stderr}")
        return exe

    def run_probe(self, *args):
        r = subprocess.run([self.probe_exe, *args], capture_output=True, text=True, timeout=8)
        self.assertEqual(0, r.returncode,
                         f"{' '.join(args)} exited {r.returncode}\nstdout:\n{r.stdout}\nstderr:\n{r.stderr}")
        return r

    def test_settings_lignes_aspect_ratio_and_fov(self):
        self.run_probe("lignes")

    def test_ini_remplacer_writes_both_keys_in_place(self):
        self.run_probe("ini")


class DarwinMenuAspectFovScanTest(unittest.TestCase):
    """Static guards: the F1 menu rows, their load/save mapping, their live apply
    and their ini persistence must not drift.  Each assertion is coupled to the exact
    expression it guards; a failed extraction yields "" and fails red, never skips."""

    @classmethod
    def setUpClass(cls):
        with open(MENU_CPP, encoding="utf-8") as f:
            cls.menu = f.read()
        with open(SETTINGS_ECRIRE_CPP, encoding="utf-8") as f:
            cls.ecrire = f.read()
        cls.choix_struct = corps(cls.menu, "struct Choix {")
        cls.choix_de = corps(cls.menu, "Choix choix_de(const Settings& s) {")
        cls.vers = corps(cls.menu, "void vers(const Choix& c, Settings& s) {")
        cls.lignes_init = corps(cls.menu, "void lignes_init() {")
        cls.aspect_index = corps(cls.menu, "int aspect_index(int x, int y) {")

    # ---- Choix fields ----

    def test_choix_fields_exist(self):
        self.assertRegex(self.choix_struct, r"int aspect\s*=\s*\d+;", "Choix carries an aspect index field")
        self.assertRegex(self.choix_struct, r"int fov\s*=\s*\d+;", "Choix carries a fov percent field")

    # ---- load (Settings -> Choix) ----

    def test_choix_de_maps_fov_clamped(self):
        self.assertRegex(self.choix_de, r"c\.fov\s*=\s*std::clamp\(s\.fov,\s*50,\s*200\)",
                         "choix_de clamps fov to 50-200")

    def test_choix_de_maps_aspect(self):
        self.assertRegex(self.choix_de, r"c\.aspect\s*=\s*aspect_index\(s\.aspect_x,\s*s\.aspect_y\)",
                         "choix_de fills c.aspect from the settings ratio through aspect_index")

    def test_choix_de_auto_stays_auto(self):
        """The auto branch of aspect_index itself: deleting it or changing its return must fail."""
        self.assertRegex(self.aspect_index, r"if\s*\(\s*!x\s*&&\s*!y\s*\)\s*return\s+3\s*;",
                         "0/0 (auto) maps to the auto index 3 in aspect_index")

    def test_aspect_index_presets_in_order(self):
        """The ratio table pins 16:9 < 21:9 < 32:9 to indexes 0/1/2 — a swap breaks nearest snapping."""
        self.assertRegex(self.aspect_index, r"\{\s*16\.0\s*/\s*9\s*,\s*21\.0\s*/\s*9\s*,\s*32\.0\s*/\s*9\s*\}",
                         "aspect_index compares against 16:9, 21:9, 32:9 in index order")

    # ---- save (Choix -> Settings) ----

    def test_vers_maps_fov(self):
        self.assertRegex(self.vers, r"s\.fov\s*=\s*c\.fov", "vers writes fov back")

    def test_vers_maps_aspect_index_to_ratio(self):
        """Coupled to the exact ternary: inverting the auto branch or the denominator fails."""
        self.assertRegex(self.vers, r"s\.aspect_x\s*=\s*c\.aspect\s*==\s*3\s*\?\s*0\s*:\s*kAspectsX\[",
                         "aspect_x: 0 for the auto index 3, else the preset width")
        self.assertRegex(self.vers, r"s\.aspect_y\s*=\s*c\.aspect\s*==\s*3\s*\?\s*0\s*:\s*9",
                         "aspect_y: 0 for the auto index 3, else 9")

    def test_kaspectsx_preset_widths(self):
        self.assertRegex(self.menu, r"kAspectsX\[\]\s*=\s*\{\s*16\s*,\s*21\s*,\s*32\s*\}",
                         "preset widths are 16/21/32 in index order")

    # ---- text / apply helpers ----

    def test_tx_aspect(self):
        corps_tx = corps(self.menu, "std::string tx_aspect(int v) {")
        self.assertTrue(corps_tx, "tx_aspect extraction")
        for ratio in ('"16:9"', '"21:9"', '"32:9"'):
            self.assertIn(ratio, corps_tx, f"tx_aspect shows {ratio}")
        self.assertIn('T("auto")', corps_tx, "tx_aspect shows the auto text")

    def test_tx_fov(self):
        corps_tx = corps(self.menu, "std::string tx_fov(int v) {")
        self.assertTrue(corps_tx, "tx_fov extraction")
        self.assertIn("%d.%02dx", corps_tx, "tx_fov formats a locale-independent multiplier (1.50x)")

    def test_ap_fov_writes_live_settings(self):
        corps_ap = corps(self.menu, "void ap_fov(int v) {")
        self.assertTrue(corps_ap, "ap_fov extraction (single-line body)")
        self.assertRegex(corps_ap, r"settings_vivants\(\)\.fov\s*=\s*v\s*;",
                         "ap_fov writes settings_vivants().fov (live)")

    # ---- rows ----

    def test_aspect_row_launch_time(self):
        self.assertRegex(
            self.lignes_init,
            r'choix\(V_GRAPHISMES,\s*"aspect",\s*&Choix::aspect,\s*3,\s*tx_aspect,\s*true,\s*"aspect_ratio"\)',
            "aspect is a choix row: hi=3, relance=true (launch-time), ini key aspect_ratio")

    def test_aspect_row_after_res(self):
        res = self.lignes_init.find('"res"')
        aspect = self.lignes_init.find('"aspect"')
        self.assertGreater(res, -1, "res row present")
        self.assertGreater(aspect, res, "aspect row placed after the res row")

    def test_fov_row_custom_curseur(self):
        self.assertRegex(
            self.lignes_init,
            r'G_CURSEUR,\s*"fov",\s*&Choix::fov,\s*50,\s*200,\s*5,\s*tx_fov,\s*false,\s*"fov",\s*ap_fov',
            "fov is a custom G_CURSEUR Ligne: lo=50 hi=200 pas=5, live ap_fov, ini key fov")

    def test_fov_row_after_echelle(self):
        echelle = self.lignes_init.find('"echelle"')
        fov = self.lignes_init.find('"fov"')
        self.assertGreater(echelle, -1, "echelle row present")
        self.assertGreater(fov, echelle, "fov row placed after the echelle row")

    def test_fov_row_not_zero_hundred(self):
        """The shared curseur lambda hardcodes 0-100; the fov row must not use it."""
        for m in re.finditer(r'curseur\(V_GRAPHISMES,\s*"fov"', self.lignes_init):
            self.fail("fov row must be a custom Ligne (the curseur lambda hardcodes lo=0 hi=100)")

    # ---- text table ----

    def test_text_keys(self):
        for cle in ('{"aspect",', '{"aspect_aide",', '{"fov",', '{"fov_aide",'):
            self.assertIn(cle, self.menu, f"text table carries {cle}")

    # ---- persistence (settings_ecrire.cpp) : exact pairs, scoped to settings_lignes ----

    def test_settings_lignes_aspect_pair_exact(self):
        corps_sl = corps(self.ecrire, "std::vector<std::pair<std::string, std::string>> settings_lignes(const Settings& s) {")
        self.assertTrue(corps_sl, "settings_lignes extraction")
        self.assertRegex(
            corps_sl,
            r'\{"aspect_ratio",\s*s\.aspect_x\s*==\s*0\s*&&\s*s\.aspect_y\s*==\s*0\s*\?\s*"auto"\s*:\s*'
            r'std::to_string\(s\.aspect_x\)\s*\+\s*":"\s*\+\s*std::to_string\(s\.aspect_y\)\s*\}',
            "the aspect_ratio pair serializes 0/0 as auto, anything else as W:H (inside settings_lignes)")

    def test_settings_lignes_fov_pair_exact(self):
        corps_sl = corps(self.ecrire, "std::vector<std::pair<std::string, std::string>> settings_lignes(const Settings& s) {")
        self.assertTrue(corps_sl, "settings_lignes extraction")
        self.assertRegex(corps_sl, r'\{"fov",\s*std::to_string\(s\.fov\)\}',
                         "settings_lignes emits fov as a plain percent")


if __name__ == "__main__":
    unittest.main()
