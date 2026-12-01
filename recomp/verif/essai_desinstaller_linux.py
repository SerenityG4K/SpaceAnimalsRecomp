#!/usr/bin/env python3
"""Essai de desinstaller_linux.py (AppImage) sur de fausses installations, avec XDG_DATA_HOME, XDG_CACHE_HOME, TMPDIR,
HOME et bureau d'essai : rien de réel n'est touché.

  python3 essai_desinstaller_linux.py <recomp/launcher de développement> <dossier de travail>

Fausse installation comme celle que pose AppRun : ${XDG_DATA_HOME}/SpaceAnimalsRecomp/app (dossier à espaces et
crochets), outils/ lien vers une fausse image montée (jamais suivie), AppImage dans un autre dossier, raccourci du bureau,
entrées de menu et icônes, caches de zig, fichier temporaire des textures. Le même script que desinstaller_linux.py
pour Windows (essai_desinstaller.py) : liste, nettoyage, désinstallation avec et sans sauvegardes, copie du jeu
jamais supprimée, refus (sources, dossier quelconque, jeu en marche), sans réponse. Imprime « tout passe » si c'est le
cas.
"""
import os
import shutil
import subprocess
import sys
import time

sys.stdout.reconfigure(encoding="utf-8", errors="replace")
dev, travail = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
if "scratchpad" not in travail and "sar_verif" not in travail:
    sys.exit("refus : dossier de travail inattendu")
echecs = []
RACCOURCI = "StarFox Remake [recompiled].desktop"
COPIE = "Mon jeu [0400E88025B1A000][v131072].nup"
APPIMAGE = "SpaceAnimalsRecomp-9.9.9-x86_64.AppImage"


def ecrire(p, contenu):
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "wb") as f:
        f.write(contenu if isinstance(contenu, bytes) else contenu.encode("utf-8"))


def fabriquer(nom, avec_copie, sources=False, raccourci_ici=True):
    base = os.path.join(travail, nom)
    shutil.rmtree(base, ignore_errors=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith(("XDG_", "LANCEUR_", "APPIMAGE"))}
    for cle, d in (("HOME", "maison"), ("XDG_DATA_HOME", "données [x] y"), ("XDG_CACHE_HOME", "cache"),
                   ("XDG_CONFIG_HOME", "config"), ("TMPDIR", "tmp"), ("LANCEUR_BUREAU", "bureau")):
        env[cle] = os.path.join(base, d)   # bureau d'essai : jamais celui de la machine
        os.makedirs(env[cle], exist_ok=True)
    donnees = os.path.join(env["XDG_DATA_HOME"], "SpaceAnimalsRecomp")
    racine = os.path.join(donnees, "app")
    fichiers = {"lanceur": b"\x7fELF" + b"x" * 2000, ".paquet": "9.9.9 abc\n", "recomp/fullbuild.py": "#\n",
                "recomp/VERSION": "9.9.9\n", "recomp/build/full/recomp_main": b"\x7fELF" + b"x" * 5000,
                "recomp/build/full/recomp.ini": "[recomp]\nresolution = auto\n",
                "recomp/build/full/shader_cache/a.spv": b"s" * 100, "recomp/out/main/lot_000.cpp": b"c" * 9000,
                "extracted/patch/exefs/main": b"e" * 4000, "work/main.img": b"w" * 4000, "tools/nup.py": "#\n",
                "polices/Barlow-Regular.ttf": b"f" * 100}
    for f, c in fichiers.items():
        ecrire(os.path.join(racine, f), c)
    for f in ("desinstaller_linux.py", "sauvegardes.py"):
        ecrire(os.path.join(racine, "recomp", "launcher", f), open(os.path.join(dev, f), "rb").read())
    # sauvegardes.py trouve le dossier des données par plateforme.py (recomp/, dans l'AppImage aussi)
    ecrire(os.path.join(racine, "recomp", "plateforme.py"), open(os.path.join(dev, "..", "plateforme.py"), "rb").read())
    # outils/ : lien vers l'image montée de l'AppImage (lecture seule chez le joueur) ; le lien part, jamais sa cible
    montage = os.path.join(base, "image montée", "outils")
    ecrire(os.path.join(montage, "python", "bin", "python3"), b"p" * 100)
    os.symlink(montage, os.path.join(racine, "outils"))
    if avec_copie:
        ecrire(os.path.join(racine, COPIE), b"n" * 1000)
    if sources:
        ecrire(os.path.join(racine, "recomp", "launcher", "lanceur.cpp"), "// sources")
    ecrire(os.path.join(donnees, "save", "save_game_data.save"), b"s" * 34057)
    appimage = os.path.join(base, "Téléchargements", APPIMAGE)
    ecrire(appimage, b"\x7fELF" + b"a" * 3000)
    # raccourci du launcher (page Réglages) : Exec entre guillemets, comme raccourci_creer (lanceur.cpp)
    cible = os.path.join(racine if raccourci_ici else os.path.join(base, "autre installation"), "lanceur")
    ecrire(os.path.join(env["LANCEUR_BUREAU"], RACCOURCI),
           f'[Desktop Entry]\nType=Application\nName=StarFox Remake [recompiled]\nExec="{cible}"\n')
    apps = os.path.join(env["XDG_DATA_HOME"], "applications")
    icones = os.path.join(env["XDG_DATA_HOME"], "icons", "hicolor", "256x256", "apps")
    for n in ("spaceanimalsrecomp", "spaceanimalsrecomp-game"):
        ecrire(os.path.join(apps, n + ".desktop"), "[Desktop Entry]\n")
        ecrire(os.path.join(icones, n + ".png"), b"i" * 100)
    ecrire(os.path.join(apps, "autre-programme.desktop"), "[Desktop Entry]\n")   # pas à nous : reste
    ecrire(os.path.join(env["XDG_CACHE_HOME"], "spaceanimalsrecomp-zig", "c.abc", "o"), b"z" * 3000)
    ecrire(os.path.join(env["XDG_CACHE_HOME"], "zig", "o"), b"z" * 100)   # cache zig de l'utilisateur : reste
    ecrire(os.path.join(env["TMPDIR"], "recomp_textures_123.tmp"), b"t" * 500)
    return base, racine, env, appimage


def lancer(racine, env, *args, entree=None):
    r = subprocess.run([sys.executable, "-X", "utf8", os.path.join(racine, "recomp", "launcher", "desinstaller_linux.py"),
                        *args], capture_output=True, text=True, encoding="utf-8", errors="replace", env=env,
                       cwd=env["TMPDIR"], input=entree, timeout=120)
    return r.returncode, r.stdout + r.stderr


def verifier(nom, conditions, sortie=""):
    for texte, ok in conditions:
        if not ok:
            echecs.append(f"{nom} : {texte}")
    print(f"{nom} : {sum(1 for _, ok in conditions if ok)}/{len(conditions)} conditions")
    if not all(ok for _, ok in conditions) and sortie:
        print("   " + sortie.strip()[-800:].replace("\n", "\n   "))


def existe(*p):
    return os.path.lexists(os.path.join(*p))


def donnees(env):
    return os.path.join(env["XDG_DATA_HOME"], "SpaceAnimalsRecomp")


def sauve(env):
    p = os.path.join(donnees(env), "save", "save_game_data.save")
    return os.path.exists(p) and os.path.getsize(p) == 34057


def integration(env):
    return [existe(env["XDG_DATA_HOME"], "applications", n + ".desktop") for n in
            ("spaceanimalsrecomp", "spaceanimalsrecomp-game")] + \
           [existe(env["XDG_DATA_HOME"], "icons", "hicolor", "256x256", "apps", n + ".png") for n in
            ("spaceanimalsrecomp", "spaceanimalsrecomp-game")]


def intact(racine, env, appimage):
    return (existe(racine, "recomp", "build", "full", "recomp_main") and existe(racine, "recomp", "out")
            and existe(racine, "lanceur") and os.path.exists(appimage) and sauve(env)
            and existe(env["XDG_CACHE_HOME"], "spaceanimalsrecomp-zig"))


def montage_intact(base):
    return existe(base, "image montée", "outils", "python", "bin", "python3")


# 1. liste
base, racine, env, appimage = fabriquer("liste", True)
code, sortie = lancer(racine, env, "--lister", "--appimage", appimage)
verifier("lister", [("code 0", code == 0), ("jeu listé", "built game" in sortie),
                    ("copie signalée", "never deleted" in sortie), ("raccourci du bureau listé", "desktop shortcut" in sortie),
                    ("AppImage listée", "the AppImage" in sortie), ("rien supprimé", intact(racine, env, appimage))], sortie)

# 2. nettoyage : la place revient ; le launcher, les réglages, la copie, les sauvegardes et le reste restent
base, racine, env, appimage = fabriquer("nettoyer", True)
code, sortie = lancer(racine, env, "--nettoyer", "--oui", "--appimage", appimage)
verifier("nettoyer", [
    ("code 0", code == 0), ("@fini", "@fini cleaned" in sortie),
    ("jeu construit supprimé", not existe(racine, "recomp", "build", "full", "recomp_main")),
    ("shaders supprimés", not existe(racine, "recomp", "build", "full", "shader_cache")),
    ("code généré supprimé", not existe(racine, "recomp", "out")),
    ("extraits supprimés", not existe(racine, "extracted") and not existe(racine, "work")),
    ("cache du compilateur supprimé", not existe(env["XDG_CACHE_HOME"], "spaceanimalsrecomp-zig")),
    ("cache zig de l'utilisateur gardé", existe(env["XDG_CACHE_HOME"], "zig", "o")),
    ("fichier temporaire supprimé", not existe(env["TMPDIR"], "recomp_textures_123.tmp")),
    ("réglages gardés", existe(racine, "recomp", "build", "full", "recomp.ini")),
    ("launcher et sources gardés", existe(racine, "lanceur") and existe(racine, ".paquet")
     and existe(racine, "recomp", "fullbuild.py") and os.path.islink(os.path.join(racine, "outils"))),
    ("image montée intacte", montage_intact(base)),
    ("AppImage gardée", os.path.exists(appimage)),
    ("raccourci du bureau gardé", existe(env["LANCEUR_BUREAU"], RACCOURCI)),
    ("entrées de menu gardées", all(integration(env))),
    ("copie du jeu gardée", existe(racine, COPIE)),
    ("sauvegardes gardées", sauve(env)),
    ("copie de secours faite", existe(donnees(env), "save_backups")),
], sortie)

# 3. désinstallation avec une copie du jeu dans le dossier : tout part sauf elle ; les sauvegardes restent
base, racine, env, appimage = fabriquer("avec_copie", True)
code, sortie = lancer(racine, env, "--desinstaller", "--oui", "--appimage", appimage)
reste = sorted(os.listdir(racine)) if os.path.isdir(racine) else None
verifier("désinstaller avec copie", [
    ("code 0", code == 0), ("@fini", "@fini uninstalled" in sortie),
    ("il ne reste que la copie du jeu", reste == [COPIE]),
    ("copie du jeu signalée", "your game copy is still in" in sortie),
    ("image montée intacte (lien outils/ non suivi)", montage_intact(base)),
    ("AppImage supprimée", not os.path.exists(appimage)),
    ("raccourci du bureau supprimé", not existe(env["LANCEUR_BUREAU"], RACCOURCI)),
    ("entrées de menu et icônes supprimées", not any(integration(env))),
    ("entrée de menu d'un autre programme gardée", existe(env["XDG_DATA_HOME"], "applications", "autre-programme.desktop")),
    ("cache du compilateur supprimé", not existe(env["XDG_CACHE_HOME"], "spaceanimalsrecomp-zig")),
    ("cache zig de l'utilisateur gardé", existe(env["XDG_CACHE_HOME"], "zig", "o")),
    ("sauvegardes gardées", sauve(env)),
    ("copie de secours faite", existe(donnees(env), "save_backups")),
], sortie)

# 4. désinstallation complète, sauvegardes comprises, sans copie du jeu : plus rien, sauf le raccourci d'une autre
# installation
base, racine, env, appimage = fabriquer("tout", False, raccourci_ici=False)
code, sortie = lancer(racine, env, "--desinstaller", "--oui", "--sauvegardes", "--appimage", appimage)
verifier("désinstaller tout", [
    ("code 0", code == 0), ("@fini", "@fini uninstalled" in sortie),
    ("dossier de données supprimé (installation, sauvegardes)", not os.path.exists(donnees(env))),
    ("AppImage supprimée", not os.path.exists(appimage)),
    ("image montée intacte", montage_intact(base)),
    ("raccourci d'une autre installation gardé", existe(env["LANCEUR_BUREAU"], RACCOURCI)),
    ("entrées de menu supprimées", not any(integration(env))),
], sortie)

# 5. refus : dossier de sources, dossier quelconque, jeu de cette installation en marche
base, racine, env, appimage = fabriquer("sources", True, sources=True)
code, sortie = lancer(racine, env, "--desinstaller", "--oui", "--sauvegardes", "--appimage", appimage)
verifier("refus dans des sources", [("code 2", code == 2), ("@erreur", "@erreur" in sortie),
                                    ("rien supprimé", intact(racine, env, appimage))], sortie)
code, sortie = lancer(racine, env, "--nettoyer", "--oui", "--racine", env["TMPDIR"])
verifier("refus hors installation", [("code 2", code == 2),
                                     ("fichier temporaire intact", existe(env["TMPDIR"], "recomp_textures_123.tmp"))], sortie)
base, racine, env, appimage = fabriquer("jeu_en_marche", True)
jeu = os.path.join(racine, "recomp", "build", "full", "recomp_main")
shutil.copy2(shutil.which("sleep") or "/bin/sleep", jeu)   # un « recomp_main » de cette installation qui tourne
p = subprocess.Popen([jeu, "60"])
try:
    time.sleep(0.3)
    code, sortie = lancer(racine, env, "--desinstaller", "--oui", "--sauvegardes", "--appimage", appimage)
finally:
    p.kill()
    p.wait()
verifier("refus, jeu en marche", [("code 2", code == 2), ("@erreur", "@erreur" in sortie),
                                  ("rien supprimé", intact(racine, env, appimage))], sortie)

# 6. sans --oui et sans réponse : rien n'est supprimé
base, racine, env, appimage = fabriquer("sans_reponse", True)
code, sortie = lancer(racine, env, "--desinstaller", "--appimage", appimage, entree="")
verifier("sans réponse", [("code 1", code == 1), ("rien supprimé", intact(racine, env, appimage))], sortie)

print("ÉCHECS :" if echecs else "tout passe")
for e in echecs:
    print("  " + e)
sys.exit(1 if echecs else 0)
