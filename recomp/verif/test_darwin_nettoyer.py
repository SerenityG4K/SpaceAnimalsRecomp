#!/usr/bin/env python3
"""Darwin/ARM64 developer-folder cleaner (nettoyer.py) regression tests.

Run from the repository root:
    python3 -m pytest recomp/verif/test_darwin_nettoyer.py

nettoyer.py is the development-worktree counterpart of launcher/desinstaller.py
(which refuses source folders). It reclaims debug artifacts, shader/pipeline
caches, and the build/out trees in tiers, while NEVER touching the player's game
copy (.nup/.nsp/.xci/.nsz), the saves, or recomp.ini. These tests build a fake
recomp tree in a temp dir and drive the real script via subprocess with a fake
TMPDIR, so nothing real is touched.
"""

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = os.path.dirname(os.path.abspath(__file__))
RECOMP = os.path.dirname(HERE)
SCRIPT = os.path.join(RECOMP, "nettoyer.py")


def fabriquer(td):
    """Faux dossier recomp/ de développement : marqueurs, build/full avec artefacts de debug, caches,
    recomp.ini, sauvegarde, copie du jeu ; out/ ; et un TMPDIR d'essai avec un temporaire recomp."""
    racine = Path(td) / "recomp"
    full = racine / "build" / "full"
    (full / "tex_dump").mkdir(parents=True)
    (full / "tex_dump" / "i000001_t0001.bin").write_bytes(b"x" * 64)
    (full / "drawdump").mkdir()
    (full / "drawdump" / "bank2_1.bin").write_bytes(b"x" * 16)
    (full / "rt_1000_000_rt0.png").write_bytes(b"x" * 32)
    (full / "snapshot_000300.png").write_bytes(b"x" * 32)
    (full / "shader_cache").mkdir()
    (full / "shader_cache" / "abc.spv").write_bytes(b"x" * 64)
    (full / "pipelines.cache").write_bytes(b"x" * 128)
    (full / "pipelines.pso").write_bytes(b"x" * 16)
    (full / "main").mkdir()
    (full / "main" / "f0.o").write_bytes(b"x" * 64)
    (full / "recomp_main").write_bytes(b"x" * 128)
    (full / "recomp.ini").write_text("render_scale = 100\n", encoding="utf-8")
    (full / "save").mkdir()
    (full / "save" / "save_game_data.save").write_bytes(b"s" * 100)
    (racine / "out").mkdir()
    (racine / "out" / "main.cpp").write_text("// generated\n", encoding="utf-8")
    # marqueurs d'un dossier de développement recomp/
    for marque in ("build.py", "link.py", "fullbuild.py"):
        (racine / marque).write_text("# fake\n", encoding="utf-8")
    # copie du jeu du joueur : jamais supprimée
    copie = Path(td) / "Mon jeu [0400E88025B1A000][v131072].nup"
    copie.write_bytes(b"n" * 256)
    tmp = Path(td) / "tmp"
    tmp.mkdir()
    (tmp / "recomp_textures_123.tmp").write_bytes(b"x" * 32)
    env = dict(os.environ, TMPDIR=str(tmp), TEMP=str(tmp), TMP=str(tmp))
    return racine, copie, tmp, env


def lancer(racine, env, *args):
    if "--racine" not in args:
        args = (*args, "--racine", str(racine))
    r = subprocess.run([sys.executable, "-X", "utf8", SCRIPT, *args],
                       capture_output=True, text=True, encoding="utf-8", errors="replace",
                       env=env, cwd=env["TMPDIR"], input="")
    return r.returncode, r.stdout + r.stderr


class DarwinNettoyerTest(unittest.TestCase):
    def test_lister_ne_supprime_rien(self):
        with tempfile.TemporaryDirectory() as td:
            racine, copie, tmp, env = fabriquer(td)
            code, sortie = lancer(racine, env, "--lister")
            self.assertEqual(code, 0, sortie)
            self.assertIn("debug", sortie.lower())
            self.assertTrue((racine / "build" / "full" / "tex_dump").exists())
            self.assertTrue((racine / "build" / "full" / "shader_cache").exists())
            self.assertTrue(copie.exists())

    def test_nettoyer_debug_seulement(self):
        with tempfile.TemporaryDirectory() as td:
            racine, copie, tmp, env = fabriquer(td)
            full = racine / "build" / "full"
            code, sortie = lancer(racine, env, "--nettoyer", "--oui")
            self.assertEqual(code, 0, sortie)
            self.assertFalse((full / "tex_dump").exists(), "tex_dump doit partir")
            self.assertFalse((full / "drawdump").exists(), "drawdump doit partir")
            self.assertFalse((full / "rt_1000_000_rt0.png").exists(), "rt_*.png doit partir")
            self.assertFalse((full / "snapshot_000300.png").exists(), "snapshot_*.png doit partir")
            self.assertFalse((tmp / "recomp_textures_123.tmp").exists(), "temporaires recomp doivent partir")
            # caches, build, réglages, sauvegarde, copie : restent
            self.assertTrue((full / "shader_cache").exists())
            self.assertTrue((full / "pipelines.cache").exists())
            self.assertTrue((full / "recomp_main").exists())
            self.assertTrue((full / "main" / "f0.o").exists())
            self.assertTrue((racine / "out" / "main.cpp").exists())
            self.assertEqual((full / "recomp.ini").read_text(), "render_scale = 100\n")
            self.assertTrue((full / "save" / "save_game_data.save").exists())
            self.assertTrue(copie.exists())

    def test_nettoyer_caches(self):
        with tempfile.TemporaryDirectory() as td:
            racine, copie, tmp, env = fabriquer(td)
            full = racine / "build" / "full"
            code, sortie = lancer(racine, env, "--nettoyer", "--caches", "--oui")
            self.assertEqual(code, 0, sortie)
            self.assertFalse((full / "tex_dump").exists())
            self.assertFalse((full / "shader_cache").exists(), "shader_cache doit partir avec --caches")
            self.assertFalse((full / "pipelines.cache").exists(), "pipelines.cache doit partir avec --caches")
            self.assertTrue((full / "recomp_main").exists(), "le build reste sans --build")
            self.assertTrue((full / "recomp.ini").exists())
            self.assertTrue(copie.exists())

    def test_nettoyer_build_garde_reglages_sauvegarde_copie(self):
        with tempfile.TemporaryDirectory() as td:
            racine, copie, tmp, env = fabriquer(td)
            code, sortie = lancer(racine, env, "--nettoyer", "--build", "--oui")
            self.assertEqual(code, 0, sortie)
            self.assertFalse((racine / "out").exists(), "out/ doit partir avec --build")
            self.assertFalse((racine / "build" / "full" / "recomp_main").exists(), "le build doit partir")
            self.assertFalse((racine / "build" / "full" / "shader_cache").exists())
            # réglages, sauvegarde et copie du jeu survivent à --build
            self.assertEqual((racine / "build" / "full" / "recomp.ini").read_text(), "render_scale = 100\n")
            self.assertTrue((racine / "build" / "full" / "save" / "save_game_data.save").exists())
            self.assertTrue(copie.exists())

    def test_refus_hors_dossier_recomp(self):
        with tempfile.TemporaryDirectory() as td:
            racine, copie, tmp, env = fabriquer(td)
            code, sortie = lancer(racine, env, "--nettoyer", "--oui", "--racine", str(tmp))
            self.assertEqual(code, 2, sortie)
            self.assertIn("@erreur", sortie)
            self.assertTrue((tmp / "recomp_textures_123.tmp").exists(), "rien supprimé hors dossier recomp")

    def test_sans_oui_sans_reponse_ne_supprime_rien(self):
        with tempfile.TemporaryDirectory() as td:
            racine, copie, tmp, env = fabriquer(td)
            code, sortie = lancer(racine, env, "--nettoyer")
            self.assertEqual(code, 1, sortie)
            self.assertTrue((racine / "build" / "full" / "tex_dump").exists())


if __name__ == "__main__":
    unittest.main()