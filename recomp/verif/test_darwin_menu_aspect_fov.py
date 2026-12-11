#!/usr/bin/env python3
"""Darwin in-game menu (F1) aspect_ratio + fov regression tests.

Run from the repository root:
    python3 -m unittest recomp/verif/test_darwin_menu_aspect_fov.py

Pure-Python source scans (pattern: DarwinAspectFovSourceScanTest in
test_darwin_aspect_fov_settings.py) pin the F1 Graphics-menu wiring for the aspect
choice (launch-time) and the live FOV slider, plus their persistence: the menu only
writes the recomp.ini keys that settings_lignes (settings_ecrire.cpp) emits, so a
missing pair there silently drops every F1 change of these rows.
"""
import os
import re
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
RECOMP = os.path.dirname(HERE)
import sys
sys.path.insert(0, RECOMP)

import build  # noqa: E402

MENU_CPP = os.path.join(build.RUNTIME, "os", "menu.cpp")
SETTINGS_ECRIRE_CPP = os.path.join(build.RUNTIME, "os", "settings_ecrire.cpp")


def corps(source, signature):
    """Body of a function/struct opening with `signature`, cut at its column-0 closing brace."""
    m = re.search(re.escape(signature) + r".*?^\}", source, re.S | re.M)
    return m.group(0) if m else ""


class DarwinMenuAspectFovScanTest(unittest.TestCase):
    """Static guards: the F1 menu rows, their load/save mapping, their live apply
    and their ini persistence must not drift."""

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

    # ---- Choix fields ----

    def test_choix_fields_exist(self):
        self.assertRegex(self.choix_struct, r"int aspect\s*=\s*\d+;", "Choix carries an aspect index field")
        self.assertRegex(self.choix_struct, r"int fov\s*=\s*\d+;", "Choix carries a fov percent field")

    # ---- load (Settings -> Choix) ----

    def test_choix_de_maps_fov_clamped(self):
        self.assertRegex(self.choix_de, r"c\.fov\s*=\s*std::clamp\(s\.fov,\s*50,\s*200\)",
                         "choix_de clamps fov to 50-200")

    def test_choix_de_maps_aspect(self):
        self.assertRegex(self.choix_de, r"c\.aspect\s*=", "choix_de fills c.aspect")
        self.assertIn("s.aspect_x", self.choix_de, "choix_de reads aspect_x")
        self.assertIn("s.aspect_y", self.choix_de, "choix_de reads aspect_y")

    def test_choix_de_auto_stays_auto(self):
        """0/0 (auto) must map to the auto index 3, not to a preset ratio."""
        self.assertRegex(self.menu, r"aspect_index|!x\s*&&\s*!y|x\s*==\s*0\s*&&\s*y\s*==\s*0",
                         "the aspect mapping has an explicit auto (0/0) branch")

    # ---- save (Choix -> Settings) ----

    def test_vers_maps_fov(self):
        self.assertRegex(self.vers, r"s\.fov\s*=\s*c\.fov", "vers writes fov back")

    def test_vers_maps_aspect_index_to_ratio(self):
        self.assertRegex(self.vers, r"s\.aspect_x\s*=", "vers writes aspect_x")
        self.assertRegex(self.vers, r"s\.aspect_y\s*=", "vers writes aspect_y")
        self.assertIn("c.aspect", self.vers, "vers derives the ratio from the c.aspect index")
        self.assertRegex(self.vers, r"c\.aspect\s*==\s*3", "index 3 is the auto (0/0) branch in vers")

    # ---- text / apply helpers ----

    def test_tx_aspect(self):
        self.assertIn("tx_aspect", self.menu, "tx_aspect exists")
        corps_tx = corps(self.menu, "std::string tx_aspect(int v) {")
        for ratio in ("16:9", "21:9", "32:9"):
            self.assertIn(ratio, corps_tx, f"tx_aspect shows {ratio}")
        self.assertIn('T("auto")', corps_tx, "tx_aspect shows the auto text")

    def test_tx_fov(self):
        corps_tx = corps(self.menu, "std::string tx_fov(int v) {")
        self.assertTrue(corps_tx, "tx_fov exists")
        self.assertIn("x", corps_tx, "tx_fov formats a multiplier (1.50x)")

    def test_ap_fov_writes_live_settings(self):
        corps_ap = corps(self.menu, "void ap_fov(int v) {")
        self.assertTrue(corps_ap, "ap_fov exists")
        self.assertRegex(corps_ap, r"settings_vivants\(\)\.fov\s*=\s*v", "ap_fov writes settings_vivants().fov (live)")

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

    # ---- persistence (settings_ecrire.cpp) ----

    def test_settings_lignes_emits_aspect_ratio(self):
        self.assertIn('{"aspect_ratio",', self.ecrire,
                      "settings_lignes emits aspect_ratio (else F1 changes never persist)")
        self.assertRegex(self.ecrire, r"s\.aspect_x\s*==\s*0\s*&&\s*s\.aspect_y\s*==\s*0",
                         "0/0 serializes as auto")
        self.assertIn('"auto"', self.ecrire, "the auto branch writes the auto literal")
        self.assertRegex(self.ecrire, r'std::to_string\(s\.aspect_x\)\s*\+\s*":"\s*\+\s*std::to_string\(s\.aspect_y\)',
                         "a set ratio serializes as W:H")

    def test_settings_lignes_emits_fov(self):
        self.assertRegex(self.ecrire, r'\{"fov",\s*std::to_string\(s\.fov\)\}',
                         "settings_lignes emits fov as a plain percent (else F1 changes never persist)")


if __name__ == "__main__":
    unittest.main()
