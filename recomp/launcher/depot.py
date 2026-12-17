#!/usr/bin/env python3
"""Assemble le dépôt public SpaceAnimalsRecomp (github.com/SerenityG4K/SpaceAnimalsRecomp) dans un dossier : les sources,
les notes de développement et les fichiers de la racine (recomp/depot/). Rien du jeu, rien de personnel.

  python depot.py <dossier>      dossier vide, ou clone du dépôt (ses fichiers suivis sont remplacés, .git gardé)

Ensuite, dans ce dossier : git add -A, git commit, git push ; puis la release (paquet.py, gh release create).
"""
import os
import re
import shutil
import sys

LANCEUR = os.path.dirname(os.path.abspath(__file__))
RECOMP = os.path.dirname(LANCEUR)
PROJET = os.path.dirname(RECOMP)
DEPOT = os.path.join(RECOMP, "depot")

SOURCES = {   # dossier (relatif à recomp/) → extensions
    "a64": (".py",),
    # .comp, .py : passes du DLSS (os/dlss_spirv.py) ; .md, .txt : licence et notice des en-têtes du FSR (third_party/ffx)
    "runtime": (".cpp", ".h", ".hpp", ".c", ".inl", ".comp", ".py", ".md", ".txt"),
    "shaders": (".py",),
    "bench": (".py",),
    "licences": (".txt",),   # avis et licences des outils fournis dans le paquet (THIRD_PARTY_NOTICES.txt)
    "verif": (".py", ".txt"),   # vérifications avant chaque version (pas les rapports, privés)
}
LANCEUR_FICHIERS = (".cpp", ".h", ".rc", ".manifest", ".py")
INTERDITS = (".nup", ".bin", ".o", ".spv", ".mp4", ".log", ".save", ".ini", ".cache", ".png", ".jpg", ".jpeg", ".exe", ".dll",
             ".zip", ".wav")
# (motifs écrits en morceaux : ce fichier, exporté lui aussi, ne doit pas se signaler lui-même)
PERSONNEL = re.compile("C:" + r"[\\/]+" + "Us" + "ers[\\\\/]|" + "mag" + "di|" + "@gm" + "ail|" + "Desk" + r"top[\\/]+Projet", re.I)


def copier(src, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copy2(src, dst)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    out = os.path.abspath(sys.argv[1])
    os.makedirs(out, exist_ok=True)
    for f in os.listdir(out):   # export précédent : remplacé (l'historique git reste)
        if f != ".git":
            p = os.path.join(out, f)
            shutil.rmtree(p) if os.path.isdir(p) else os.remove(p)
    for f in ("README.md", "LICENSE", "CHANGELOG.md", "CONTRIBUTING.md"):
        copier(os.path.join(DEPOT, f), os.path.join(out, f))
    copier(os.path.join(DEPOT, "gitignore.txt"), os.path.join(out, ".gitignore"))
    copier(os.path.join(RECOMP, "README.md"), os.path.join(out, "docs", "DEV-NOTES-fr.md"))
    # notes de développement en anglais (recomp/DEV-NOTES.md) : traduction des précédentes, à mettre à jour avec elles
    if os.path.exists(os.path.join(RECOMP, "DEV-NOTES.md")):
        copier(os.path.join(RECOMP, "DEV-NOTES.md"), os.path.join(out, "docs", "DEV-NOTES.md"))
    # API des greffons (mods avec du code) : sa doc (recomp/PLUGIN-ABI.md → docs/PLUGIN-ABI.md) et les greffons d'essai
    # (recomp/plugin_exemples/*.c → tools/plugin/), tenus avec le code comme les notes de développement
    if os.path.exists(os.path.join(RECOMP, "PLUGIN-ABI.md")):
        copier(os.path.join(RECOMP, "PLUGIN-ABI.md"), os.path.join(out, "docs", "PLUGIN-ABI.md"))
    # guide du modding (2026-12-16) : recomp/MODDING.md → docs/MODDING.md, à côté de la référence de l'API
    if os.path.exists(os.path.join(RECOMP, "MODDING.md")):
        copier(os.path.join(RECOMP, "MODDING.md"), os.path.join(out, "docs", "MODDING.md"))
    exemples = os.path.join(RECOMP, "plugin_exemples")
    for f in sorted(os.listdir(exemples)) if os.path.isdir(exemples) else ():
        if f.endswith(".c"):
            copier(os.path.join(exemples, f), os.path.join(out, "tools", "plugin", f))
    # autres pages de docs/ (LINUX.md, LINUX-fr.md de la version Linux…) : gardées dans recomp/depot/docs, comme les
    # fichiers de la racine ; sans cela l'export les effaçait du dépôt. Les notes de développement viennent de plus haut.
    pages = os.path.join(DEPOT, "docs")
    for f in sorted(os.listdir(pages)) if os.path.isdir(pages) else ():
        if f.endswith(".md") and not f.startswith("DEV-NOTES"):
            copier(os.path.join(pages, f), os.path.join(out, "docs", f))
    r = os.path.join(out, "recomp")
    for f in ("recomp.py", "build.py", "plateforme.py", "fullbuild.py", "link.py", "hooks.txt", "lots.txt", "VERSION"):
        copier(os.path.join(RECOMP, f), os.path.join(r, f))
    for d, ext in SOURCES.items():
        for racine, dossiers, fichiers in os.walk(os.path.join(RECOMP, d)):
            dossiers[:] = [x for x in dossiers if x not in ("__pycache__", "results")]
            for f in fichiers:
                if f.endswith(ext):
                    p = os.path.join(racine, f)
                    copier(p, os.path.join(r, os.path.relpath(p, RECOMP)))
    for f in os.listdir(LANCEUR):
        if f.endswith(LANCEUR_FICHIERS):
            copier(os.path.join(LANCEUR, f), os.path.join(r, "launcher", f))
    # code tiers du launcher (pl_mpeg.h : extraits du fond sous Linux), licences/THIRD_PARTY_NOTICES.txt section 7
    tiers = os.path.join(LANCEUR, "third_party")
    for f in sorted(os.listdir(tiers)) if os.path.isdir(tiers) else ():
        if f.endswith((".h", ".txt")):
            copier(os.path.join(tiers, f), os.path.join(r, "launcher", "third_party", f))
    copier(os.path.join(LANCEUR, "icone.ico"), os.path.join(r, "launcher", "icone.ico"))   # icône du launcher (icone.py)
    for f in ("nup.py", "nso.py"):
        copier(os.path.join(PROJET, "tools", f), os.path.join(out, "tools", f))
    # contrôles : aucun fichier du jeu ni produit, aucune trace personnelle
    n = 0
    for racine, dossiers, fichiers in os.walk(out):
        dossiers[:] = [x for x in dossiers if x != ".git"]
        for f in fichiers:
            p = os.path.join(racine, f)
            n += 1
            if f.lower().endswith(INTERDITS):
                sys.exit(f"fichier interdit dans le dépôt : {p}")
            if f.endswith((".py", ".cpp", ".h", ".md", ".txt", ".rc", ".manifest", ".inl", ".c", ".hpp")) or f.startswith("."):
                texte = open(p, encoding="utf-8", errors="replace").read()
                m = PERSONNEL.search(texte)
                if m:
                    sys.exit(f"trace personnelle « {m.group(0)} » dans {p}")
    taille = sum(os.path.getsize(os.path.join(rt, f)) for rt, ds, fs in os.walk(out) if ".git" not in rt for f in fs)
    print(f"dépôt : {out} ({n} fichiers, {taille / 1e6:.1f} Mo)")


if __name__ == "__main__":
    main()
