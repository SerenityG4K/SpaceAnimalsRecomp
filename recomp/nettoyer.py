#!/usr/bin/env python3
"""Nettoyage du dossier de développement SpaceAnimalsRecomp (macOS/Linux) : la place revient sans toucher au jeu.

  python nettoyer.py --lister                  ce qui existe, avec les tailles ; rien n'est supprimé
  python nettoyer.py --nettoyer [--oui]        artefacts de debug : tex_dump/, drawdump/, rt_*.png,
                                               snapshot_*.png, temporaires recomp_textures_*.tmp
  python nettoyer.py --nettoyer --caches       + caches de shaders/pipelines (recompilés au prochain lancement)
  python nettoyer.py --nettoyer --build        + build/ et out/ (reconstruction complète : fullbuild.py + link.py)
  python nettoyer.py --nettoyer --tout         debug + caches + build + out

Options : --racine R (dossier recomp/, par défaut celui de ce script), --oui (sans question).

Jamais supprimés : votre copie du jeu (.nup, .nsp, .xci, .nsz, où qu'elle soit sous la racine), vos sauvegardes
(build/full/save et ~/.local/share/SpaceAnimalsRecomp), et recomp.ini (vos réglages). Contraire de
launcher/desinstaller.py, qui vise les installations joueur et refuse les dossiers de sources : ce script-ci vise
le dossier de développement recomp/ (marqueurs build.py / link.py / fullbuild.py) et refuse tout autre dossier.
Journal : $TMPDIR/SpaceAnimalsRecomp-nettoyage.log (en anglais).
"""
import argparse
import glob
import os
import shutil
import stat
import sys
import tempfile

ICI = os.path.dirname(os.path.abspath(__file__))
COPIES_DU_JEU = (".nup", ".nsp", ".xci", ".nsz")
JOURNAL = os.path.join(tempfile.gettempdir(), "SpaceAnimalsRecomp-nettoyage.log")


def dire(texte):
    print(texte, flush=True)
    try:
        with open(JOURNAL, "a", encoding="utf-8") as f:
            import time
            f.write(time.strftime("%Y-%m-%d %H:%M:%S  ") + texte + "\n")
    except OSError:
        pass


def go(n):
    return f"{n / 2**30:.1f} GB" if n >= 2**30 else f"{n / 2**20:.0f} MB"


def taille(p):
    if os.path.isfile(p):
        return os.path.getsize(p)
    n = 0
    for d, _, fichiers in os.walk(p):
        for f in fichiers:
            try:
                n += os.path.getsize(os.path.join(d, f))
            except OSError:
                pass
    return n


def copies_du_jeu(racine):
    """Copies du jeu du joueur sous la racine : jamais supprimées."""
    out = []
    for d, sous, fichiers in os.walk(racine):
        sous[:] = [s for s in sous if s.lower() not in ("shader_cache",)]   # rien à y chercher
        out += [os.path.join(d, f) for f in fichiers if f.lower().endswith(COPIES_DU_JEU)]
    return out


def elements(racine):
    """(clé, description en anglais, chemins) par catégorie ; les chemins absents sont retirés."""
    full = os.path.join(racine, "build", "full")
    tmp = glob.escape(tempfile.gettempdir())
    liste = [
        ("debug", "debug artifacts (texture dumps, render-target/frame captures, temp files)",
         [os.path.join(full, "tex_dump"), os.path.join(full, "drawdump")]
         + glob.glob(os.path.join(full, "rt_*.png"))
         + glob.glob(os.path.join(full, "snapshot_*.png"))
         + glob.glob(os.path.join(tmp, "recomp_textures_*.tmp"))),
        ("caches", "shader / pipeline caches (rebuilt on next launch)",
         [os.path.join(full, "shader_cache"), os.path.join(full, "pipelines.cache"),
          os.path.join(full, "pipelines.pso"), os.path.join(full, "pipelines.ok")]),
        ("build", "built game and generated C++ (full rebuild)",
         [os.path.join(racine, "build"), os.path.join(racine, "out")]),
    ]
    return [(k, d, [p for p in ch if os.path.exists(p)]) for k, d, ch in liste]


def dossier_recomp(racine):
    """None si `racine` est le dossier de développement recomp/, sinon la raison du refus (en anglais)."""
    if not all(os.path.exists(os.path.join(racine, m)) for m in ("build.py", "link.py", "fullbuild.py")):
        return "this folder is not a SpaceAnimalsRecomp development folder (recomp/)"
    return None


def supprimer(chemin, garder=()):
    """Supprime un fichier ou un dossier, sauf les chemins de `garder` (et les dossiers qui les contiennent).
    Rend la liste de ce qui n'a pas pu être supprimé (fichiers en cours d'utilisation)."""
    garder = {os.path.normcase(os.path.abspath(g)) for g in garder}
    restes = []
    if os.path.normcase(os.path.abspath(chemin)) in garder:   # le chemin protégé lui-même (sauvegarde, réglages)
        return restes

    def forcer(fonction, p, _):
        try:
            os.chmod(p, stat.S_IWRITE)
            fonction(p)
        except OSError:
            restes.append(p)

    if os.path.isfile(chemin) or os.path.islink(chemin):
        if os.path.normcase(os.path.abspath(chemin)) not in garder:
            try:
                os.chmod(chemin, stat.S_IWRITE)
                os.remove(chemin)
            except OSError:
                restes.append(chemin)
        return restes
    if not any(g.startswith(os.path.normcase(os.path.abspath(chemin)) + os.sep) for g in garder):
        shutil.rmtree(chemin, onerror=forcer)
        return restes
    for nom in os.listdir(chemin):   # ce dossier contient un chemin protégé : il reste, vidé du reste
        restes += supprimer(os.path.join(chemin, nom), garder)
    return restes


def question(texte):
    try:
        return input(texte + " [o/y = oui/yes, autre = non/no] ").strip().lower() in ("o", "oui", "y", "yes")
    except EOFError:
        return False


def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--lister", action="store_true")
    g.add_argument("--nettoyer", action="store_true")
    ap.add_argument("--caches", action="store_true")
    ap.add_argument("--build", action="store_true")
    ap.add_argument("--tout", action="store_true")
    ap.add_argument("--oui", action="store_true")
    ap.add_argument("--racine", default=ICI)
    a = ap.parse_args()
    racine = os.path.abspath(a.racine)
    el = elements(racine)
    copies = copies_du_jeu(racine)
    ini = os.path.join(racine, "build", "full", "recomp.ini")
    save = os.path.join(racine, "build", "full", "save")

    if a.lister:
        dire(f"SpaceAnimalsRecomp development folder ({racine})")
        for cle, desc, chemins in el:
            for p in chemins:
                dire(f"  {cle}: {desc}: {p} ({go(taille(p))})")
        for c in copies:
            dire(f"  your game copy, never deleted: {c}")
        dire(f"  kept, your settings: {ini}")
        dire(f"  kept, your saves: {save}")
        return 0

    refus = dossier_recomp(racine)
    if refus:
        dire("@erreur " + refus)
        return 2
    voulu = {"debug"}
    if a.caches or a.build or a.tout:
        voulu.add("caches")
    if a.build or a.tout:
        voulu.add("build")
    cibles = [(cle, desc, chemins) for cle, desc, chemins in el if cle in voulu and chemins]
    dire(f"Cleaning SpaceAnimalsRecomp development folder ({racine})")
    for cle, desc, chemins in cibles:
        for p in chemins:
            dire(f"  to delete: {desc}: {p} ({go(taille(p))})")
    for c in copies:
        dire(f"  kept, your game copy: {c}")
    dire(f"  kept, your settings: {ini}")
    dire(f"  kept, your saves: {save}")
    if not a.oui:
        if not question("Supprimer ces fichiers ? / Delete these files?"):
            dire("nothing deleted")
            return 1
    # build/ contient réglages et sauvegarde : on les protège explicitement en plus des copies du jeu
    protege = copies + [ini, save]
    restes = []
    for cle, desc, chemins in cibles:
        garder = protege if cle == "build" else copies
        for p in chemins:
            r = supprimer(p, garder)
            restes += r
            dire(f"  deleted: {p}" + (f" (except {len(r)} file(s) in use)" if r else ""))
    if restes:
        dire(f"  {len(restes)} file(s) in use could not be deleted, for example {restes[0]}")
    dire("@fini cleaned" + (" (build/out removed: rebuild with fullbuild.py then link.py)" if "build" in voulu
                            else " (caches removed: shaders recompile on next launch)" if "caches" in voulu else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())