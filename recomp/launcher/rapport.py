#!/usr/bin/env python3
"""Rapport de bug : un seul fichier à joindre à une issue GitHub (bouton « RAPPORT DE BUG » du launcher).

  python rapport.py [--sortie <fichier.zip>]

Crée <racine>/SpaceAnimalsRecomp-bug-report.zip :
  report.txt   version, Windows, processeur, mémoire, GPU et pilote, disque, dossier d'installation, état de la
               construction, réglages, liste des journaux joints
  logs/…       journaux de la construction, des shaders, du jeu, de la mise à jour et du launcher
  mods/…       mod.json et hooks.txt de chaque mod installé (report.txt : leur liste, activés ou non, leurs
               bibliothèques) ; jamais leurs réglages ni leurs données (mod-settings, mod-data : un mod de jeu en
               ligne peut y garder un compte)

Rien du jeu n'y entre (ni la copie, ni le code généré, ni les shaders, ni la sauvegarde) : seulement des journaux texte.
Les chemins sont anonymisés : le chemin de la copie du jeu devient <copy> (celui de lanceur.ini, de RECOMP_NUP, et tout
chemin absolu en .nup, anciennes copies comprises), le dossier d'installation <install>, le profil Windows
%USERPROFILE%, le nom d'utilisateur <user>, le nom du PC <pc>, et tout autre chemin absolu <path> (lettre du lecteur
et extension gardées ; sauf ceux de Windows, Program Files et ProgramData). Le joueur peut ouvrir le zip et relire le
texte avant de l'envoyer.

Avant le 2026-11-12 (issue n° 5) : le chemin de la copie passé à preparer.py (--copie) restait dans lanceur.log, et
lanceur.ini (UTF-16) était lu comme de l'UTF-8, si bien que rien n'y était anonymisé (caractères nuls intercalés).
"""
import argparse
import ctypes
import datetime
import glob
import os
import platform
import re
import shutil
import sys
import zipfile

LANCEUR = os.path.dirname(os.path.abspath(__file__))
RECOMP = os.path.dirname(LANCEUR)
RACINE = os.path.dirname(RECOMP)
FULL = os.path.join(RECOMP, "build", "full")
NOM = "SpaceAnimalsRecomp-bug-report.zip"
LINUX = sys.platform.startswith("linux")
EXE = os.path.join(FULL, "recomp_main" if LINUX else "recomp_main.exe")
TAILLE_MAX = 6 << 20          # par journal : au-delà, le début et la fin sont gardés

# (chemin, nom dans le zip) : du plus utile au moins utile
JOURNAUX = [
    (os.path.join(FULL, "recomp_run.log"), "logs/recomp_run.log"),                    # dernière partie
    (os.path.join(FULL, "recomp_run_precedent.log"), "logs/recomp_run_previous.log"),  # partie d'avant
    (os.path.join(FULL, "preparation.log"), "logs/preparation.log"),                  # construction
    (os.path.join(FULL, "precompile.log"), "logs/precompile.log"),                    # shaders pour ce GPU
    (os.path.join(FULL, "precompile_controle.log"), "logs/precompile_controle.log"),
    (os.path.join(FULL, "precompile_isolement.log"), "logs/precompile_isolement.log"),
    (os.path.join(FULL, "shaders_exclus.txt"), "logs/shaders_exclus.txt"),
    (os.path.join(FULL, "releve_shaders.log"), "logs/releve_shaders.log"),
    (os.path.join(FULL, "extraits.log"), "logs/extraits.log"),
    (os.path.join(RACINE, "mise_a_jour.log"), "logs/mise_a_jour.log"),
    (os.path.join(RACINE, "lanceur.log"), "logs/lanceur.log"),
    (os.path.join(FULL, "recomp.ini"), "settings/recomp.ini"),
    (os.path.join(RACINE, "lanceur.ini"), "settings/lanceur.ini"),
]


# ---------------------------------------------------------------- copie du jeu
def decoder(data):
    """Texte d'un fichier : UTF-16 avec BOM (lanceur.ini, écrit par WritePrivateProfileStringW), UTF-8 avec ou sans
    BOM."""
    if data[:2] in (b"\xff\xfe", b"\xfe\xff"):
        return data.decode("utf-16", errors="replace")
    if data[:3] == b"\xef\xbb\xbf":
        return data[3:].decode("utf-8", errors="replace")
    return data.decode("utf-8", errors="replace")


def copies():
    """Chemins connus de la copie du jeu : celui que garde le launcher (lanceur.ini, clé « copie ») et RECOMP_NUP."""
    out = []
    try:
        with open(os.path.join(RACINE, "lanceur.ini"), "rb") as f:
            for ligne in decoder(f.read()).splitlines():
                cle, _, valeur = ligne.partition("=")
                if cle.strip().lower() == "copie" and valeur.strip():
                    out.append(valeur.strip())
    except OSError:
        pass
    if os.environ.get("RECOMP_NUP", "").strip():
        out.append(os.environ["RECOMP_NUP"].strip())
    return list(dict.fromkeys(out))


def description_copie(chemins):
    """Ce qui peut aider sur la copie, sans son chemin : lecteur, espaces, caractères non ASCII, taille…"""
    if not chemins:
        return "none chosen"
    c = chemins[0]
    notes = []
    lecteur = os.path.splitdrive(c)[0].upper()
    if lecteur:
        meme = lecteur == os.path.splitdrive(os.path.abspath(RACINE))[0].upper()
        notes.append(f"drive {lecteur}" + ("" if meme else " (not the install's drive)"))
    if os.path.normcase(os.path.abspath(c)).startswith(os.path.normcase(os.path.abspath(RACINE)) + os.sep):
        notes.append("inside the install folder")
    if " " in c:
        notes.append("path has spaces")
    if any(ord(x) > 127 for x in c):
        notes.append("path has non-ASCII characters")
    if "onedrive" in c.lower():
        notes.append("inside OneDrive")
    if len(c) > 200:
        notes.append(f"path of {len(c)} characters")
    try:
        notes.append(f"{os.path.getsize(c) / (1 << 30):.1f} GB")
    except OSError:
        notes.append("not found")
    return "<copy> (" + ", ".join(notes) + ")"


# ---------------------------------------------------------------- anonymisation
# Chemins absolus : lecteur, segments intermédiaires quelconques (espaces et parenthèses compris), dernier segment fait
# de mots séparés par une seule espace (il s'arrête à « ( », « , », « ; », « ) », aux guillemets…). Gardés tels quels :
# Windows, Program Files et ProgramData (rien de personnel), et ce qui est déjà anonymisé.
_SEG = r"[^\\/:*?\"<>|\r\n]+"
_DERNIER = r"[^\\/:*?\"<>|\r\n\s,;()]+(?: [^\\/:*?\"<>|\r\n\s,;()]+)*"
CHEMIN = re.compile(r"(?<![A-Za-z0-9])([A-Za-z]):[\\/]+(?:" + _SEG + r"[\\/]+)*(?:" + _DERNIER + r")?")
SURS = re.compile(r"[A-Za-z]:[\\/]+(?:Windows|Program Files(?: \(x86\))?|ProgramData)(?:[\\/]|$)", re.IGNORECASE)
# tout chemin absolu d'une copie (.nup), même ancienne (« the manifest says … »), jusqu'au premier « .nup »
NUP = re.compile(r"(?<![A-Za-z0-9])[A-Za-z]:[\\/][^:*?\"<>|\r\n]*?\.nup(?![A-Za-z0-9])", re.IGNORECASE)
# Linux : les mêmes, en chemins absolus « /… » (ou « ~/… », le jeu écrit ~ pour le dossier personnel). Un chemin commence
# à une barre précédée d'une espace, d'un guillemet, d'une parenthèse ou de « = », jamais d'une lettre, d'un chiffre,
# de « ~ », « < », « > », « / » ou « : » (« 3/5 », « <install>/… », « https://… »). Gardés tels quels : le système
# (rien de personnel), et les chemins du jeu lui-même (romfs, sauvegarde : « /data/eclipse/… », « /save_game_data.save »),
# qui ne sont pas des chemins de cette machine. Un chemin de la machine (premier dossier habituel des données :
# /home, /mnt, /media, /run/media, /srv, /opt…, ou qui existe à la racine) devient <path>, après son premier dossier
# s'il est un nom générique.
_AVANT_L = r"(?<![\w.~/<>:-])"
_SEG_L = r"[^/:*?\"<>|\r\n]+"
_DERNIER_L = r"[^/:*?\"<>|\r\n\s,;()]+(?: [^/:*?\"<>|\r\n\s,;()]+)*"
CHEMIN_LINUX = re.compile(_AVANT_L + r"/(?:" + _SEG_L + r"/)*(?:" + _DERNIER_L + r")?")
SURS_LINUX = re.compile(r"/(?:usr|lib|lib32|lib64|bin|sbin|etc|proc|sys|dev|tmp|snap|nix/store|run/user|var/lib/flatpak)"
                        r"(?:/|$)")
RACINES_LINUX = ("mnt", "media", "run", "srv", "opt", "home", "var", "root")
NUP_LINUX = re.compile(_AVANT_L + r"~?/[^:*?\"<>|\r\n]*?\.nup(?![A-Za-z0-9])", re.IGNORECASE)
# dossiers personnels d'autres comptes : /home/<user>/… (comme le dossier Users de Windows). Les disques montés au nom
# d'un compte (udisks : /media/<compte>, /run/media/<compte>) sont d'autres disques : masqués en entier par CHEMIN_LINUX.
PROFIL_LINUX = re.compile(r"(?<![\w.~/-])(/home/)(?!<user>)([^/\s:*?\"<>|]+)(?=[/\s\"',;)]|$)")


def anonymiseur(chemins_copie=()):
    remplacements = []

    def ajouter(chemin, par):
        if not chemin or len(chemin) < 4:
            return
        for c in {chemin, chemin.replace("\\", "/"), chemin.replace("/", "\\")}:
            remplacements.append((re.compile(re.escape(c), re.IGNORECASE), par))

    # la copie avant le dossier d'installation (elle peut s'y trouver), puis son nom seul
    for c in sorted(chemins_copie, key=len, reverse=True):
        ajouter(os.path.normpath(c), "<copy>")
        ajouter(c, "<copy>")
    noms_copie = [re.compile(r"(?<![A-Za-z0-9])" + re.escape(os.path.basename(c)) + r"(?![A-Za-z0-9])", re.IGNORECASE)
                  for c in chemins_copie if len(os.path.basename(c)) >= 5]
    installation = []
    profil_os = (os.path.expanduser("~"), "~") if LINUX else (os.environ.get("USERPROFILE", ""), "%USERPROFILE%")
    for chemin, par in ((os.path.normpath(RACINE), "<install>"), profil_os):
        if chemin and len(chemin) >= 4:
            for c in {chemin, chemin.replace("\\", "/"), chemin.replace("/", "\\")}:
                installation.append((re.compile(re.escape(c), re.IGNORECASE), par))
    profil = re.compile(r"([A-Za-z]:[\\/]+Users[\\/]+)(?!<user>)([^\\/:*?\"<>|\r\n]+)", re.IGNORECASE)
    noms = []
    valeurs = [(os.environ.get(v, ""), par) for v, par in (("USERNAME", "<user>"), ("COMPUTERNAME", "<pc>"), ("USERDOMAIN", "<pc>"))]
    if LINUX:   # Linux : USER, nom de la machine
        import socket
        valeurs += [(os.environ.get("USER", ""), "<user>"), (socket.gethostname(), "<pc>")]
    for v, par in valeurs:
        if len(v) >= 3:
            noms.append((re.compile(r"(?<![A-Za-z0-9])" + re.escape(v) + r"(?![A-Za-z0-9])", re.IGNORECASE), par))

    def autre_chemin_linux(m, texte):
        chemin = m.group(0)
        if len(chemin) <= 3 or SURS_LINUX.match(chemin) or texte[m.end():m.end() + 1] in ("<", "%"):
            return chemin   # système, ou suivi d'une partie déjà anonymisée (/home/<user>/…)
        haut = chemin.split("/")[1]
        if haut not in RACINES_LINUX and not (haut.strip() == haut and haut and os.path.isdir("/" + haut)):
            return chemin   # pas un chemin de cette machine : chemin du jeu, ou simple « / » dans une phrase
        if haut in RACINES_LINUX and not chemin[len(haut) + 2:]:
            return chemin   # « /mnt », « /media/ » seuls : rien de personnel
        ext = re.search(r"\.[A-Za-z0-9]{1,5}$", chemin)
        return ("/" + haut if haut in RACINES_LINUX else "") + "/<path>" + (ext.group(0) if ext else "")

    def autre_chemin(m, texte):
        chemin = m.group(0)
        if len(chemin) <= 3 or SURS.match(chemin) or texte[m.end():m.end() + 1] in ("<", "%"):
            return chemin   # sûr, ou suivi d'une partie déjà anonymisée (profil d'un autre compte : …\Users\<user>\…)
        ext = re.search(r"\.[A-Za-z0-9]{1,5}$", chemin)
        return m.group(1).upper() + ":\\<path>" + (ext.group(0) if ext else "")

    def anonymiser(texte):
        for motif, par in remplacements:
            texte = motif.sub(lambda m, p=par: p, texte)
        texte = NUP.sub("<copy>", texte)
        if LINUX:
            texte = NUP_LINUX.sub("<copy>", texte)
        for motif in noms_copie:
            texte = motif.sub("<copy>", texte)
        for motif, par in installation:
            texte = motif.sub(lambda m, p=par: p, texte)
        texte = profil.sub(lambda m: m.group(1) + "<user>", texte)
        texte = CHEMIN.sub(lambda m: autre_chemin(m, texte), texte)
        if LINUX:
            texte = PROFIL_LINUX.sub(lambda m: m.group(1) + "<user>", texte)
            texte = CHEMIN_LINUX.sub(lambda m: autre_chemin_linux(m, texte), texte)
        for motif, par in noms:
            texte = motif.sub(par, texte)
        return texte

    return anonymiser


# ---------------------------------------------------------------- système
def registre(cle, valeur, racine=None):
    try:
        import winreg
        with winreg.OpenKey(racine or winreg.HKEY_LOCAL_MACHINE, cle) as k:
            return winreg.QueryValueEx(k, valeur)[0]
    except OSError:
        return None


def windows():
    cle = r"SOFTWARE\Microsoft\Windows NT\CurrentVersion"
    nom = registre(cle, "ProductName") or platform.platform()
    build = registre(cle, "CurrentBuild") or ""
    ubr = registre(cle, "UBR")
    if build.isdigit() and int(build) >= 22000:
        nom = nom.replace("Windows 10", "Windows 11")
    return f"{nom} {registre(cle, 'DisplayVersion') or ''} (build {build}{'.' + str(ubr) if ubr is not None else ''})"


class Memoire(ctypes.Structure):
    _fields_ = [("dwLength", ctypes.c_ulong), ("dwMemoryLoad", ctypes.c_ulong), ("ullTotalPhys", ctypes.c_ulonglong),
                ("ullAvailPhys", ctypes.c_ulonglong), ("ullTotalPageFile", ctypes.c_ulonglong),
                ("ullAvailPageFile", ctypes.c_ulonglong), ("ullTotalVirtual", ctypes.c_ulonglong),
                ("ullAvailVirtual", ctypes.c_ulonglong), ("ullAvailExtendedVirtual", ctypes.c_ulonglong)]


def memoire():
    m = Memoire()
    m.dwLength = ctypes.sizeof(Memoire)
    if not ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m)):
        return "?"
    go = 1 << 30
    return (f"RAM {m.ullTotalPhys / go:.1f} GB ({m.ullAvailPhys / go:.1f} GB free); commit limit (RAM + page file) "
            f"{m.ullTotalPageFile / go:.1f} GB ({m.ullAvailPageFile / go:.1f} GB free)")


def processeur():
    nom = (registre(r"HARDWARE\DESCRIPTION\System\CentralProcessor\0", "ProcessorNameString") or platform.processor()).strip()
    avx2 = bool(ctypes.windll.kernel32.IsProcessorFeaturePresent(40))   # PF_AVX2_INSTRUCTIONS_AVAILABLE
    return f"{nom}, {os.cpu_count()} threads, AVX2 {'yes' if avx2 else 'NO (required)'}"


def cartes_presentes():
    """Noms des cartes graphiques que Windows voit en ce moment (EnumDisplayDevices), en minuscules ; ensemble vide si
    l'appel échoue. Le registre garde aussi l'entrée du pilote d'une carte retirée du PC."""
    import ctypes
    import ctypes.wintypes as wt

    class DD(ctypes.Structure):
        _fields_ = [("cb", wt.DWORD), ("DeviceName", wt.WCHAR * 32), ("DeviceString", wt.WCHAR * 128),
                    ("StateFlags", wt.DWORD), ("DeviceID", wt.WCHAR * 128), ("DeviceKey", wt.WCHAR * 128)]
    noms = set()
    try:
        i = 0
        while i < 64:
            d = DD()
            d.cb = ctypes.sizeof(DD)
            if not ctypes.windll.user32.EnumDisplayDevicesW(None, i, ctypes.byref(d), 0):
                break
            noms.add(d.DeviceString.strip().lower())
            i += 1
    except Exception:  # noqa: BLE001 - le rapport ne doit jamais échouer pour ça
        return set()
    return noms


def gpus():
    """Cartes graphiques d'après le registre (classe Display) : nom, version du pilote, mémoire vidéo."""
    import winreg
    out = []
    presentes = cartes_presentes()
    base = r"SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}"
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, base) as k:
            i = 0
            while True:
                try:
                    sous = winreg.EnumKey(k, i)
                except OSError:
                    break
                i += 1
                if not sous.isdigit():
                    continue
                nom = registre(base + "\\" + sous, "DriverDesc")
                if not nom:
                    continue
                ver = registre(base + "\\" + sous, "DriverVersion") or "?"
                vram = registre(base + "\\" + sous, "HardwareInformation.qwMemorySize")
                ligne = f"{nom}, driver {ver}"
                chiffres = ver.replace(".", "")
                if "nvidia" in nom.lower() and len(chiffres) >= 5:   # 32.0.15.6201 → 562.01
                    ligne += f" (NVIDIA {chiffres[-5:-2]}.{chiffres[-2:]})"
                if isinstance(vram, int) and vram > 0:
                    ligne += f", {vram / (1 << 30):.1f} GB VRAM"
                if presentes and nom.strip().lower() not in presentes:
                    ligne += ", not present (leftover driver entry)"
                out.append(ligne)
    except OSError:
        pass
    return out or ["?"]


def gpus_linux():
    """Linux : cartes graphiques vues par le noyau (/sys/class/drm : fabricant, identifiant, pilote), version du pilote
    NVIDIA s'il est chargé. Mesa et RADV : ligne Vulkan du dernier jeu (recomp_run.log)."""
    fabricants = {"0x1002": "AMD", "0x10de": "NVIDIA", "0x8086": "Intel"}
    out = []
    for carte in sorted(glob.glob("/sys/class/drm/card[0-9]*")):
        if "-" in os.path.basename(carte):   # sorties (card0-eDP-1…)
            continue
        dev = os.path.join(carte, "device")
        try:
            ven = open(os.path.join(dev, "vendor")).read().strip()
            pid = open(os.path.join(dev, "device")).read().strip()
        except OSError:
            continue
        pilote = os.path.basename(os.path.realpath(os.path.join(dev, "driver"))) if os.path.exists(os.path.join(dev, "driver")) else "?"
        ligne = f"{fabricants.get(ven, ven)} {ven[2:]}:{pid[2:]}, driver {pilote}"
        try:
            vram = int(open(os.path.join(dev, "mem_info_vram_total")).read())   # amdgpu
            ligne += f", {vram / (1 << 30):.1f} GB VRAM"
        except (OSError, ValueError):
            pass
        out.append(ligne)
    try:
        with open("/proc/driver/nvidia/version", encoding="utf-8", errors="replace") as f:
            out.append("NVIDIA driver: " + f.readline().strip())
    except OSError:
        pass
    return out or ["?"]


def lignes_journal(chemin, motifs, n=3):
    """Premières lignes d'un journal qui contiennent un des motifs (GPU vu par Vulkan, etc.)."""
    if not os.path.exists(chemin):
        return []
    out = []
    with open(chemin, encoding="utf-8", errors="replace") as f:
        for ligne in f:
            if any(m in ligne for m in motifs):
                out.append(ligne.rstrip())
                if len(out) >= n:
                    break
    return out


def dossier_installation():
    r = os.path.normpath(RACINE)
    notes = []
    if " " in r:
        notes.append("path has spaces")
    if any(ord(c) > 127 for c in r):
        notes.append("path has non-ASCII characters")
    if "program files" in r.lower():
        notes.append("under Program Files")
    if "onedrive" in r.lower():
        notes.append("inside OneDrive")
    try:
        u = shutil.disk_usage(r)
        notes.append(f"{u.free / (1 << 30):.1f} GB free on the drive")
    except OSError:
        pass
    return "<install> (" + ", ".join(notes) + ")"


def etat_construction():
    out = []
    nom = os.path.basename(EXE)
    if os.path.exists(EXE):
        st = os.stat(EXE)
        out.append(f"game built: {nom} {st.st_size / 1e6:.0f} MB, "
                   f"{datetime.datetime.fromtimestamp(st.st_mtime):%Y-%m-%d %H:%M}")
    else:
        out.append(f"game built: no ({nom} missing)")
    marques = os.path.join(FULL, ".preparation")
    if os.path.isdir(marques):
        faites = []
        for f in sorted(os.listdir(marques)):
            p = os.path.join(marques, f)
            faites.append(f"{f} {datetime.datetime.fromtimestamp(os.path.getmtime(p)):%Y-%m-%d %H:%M}")
        out.append("steps done: " + (", ".join(faites) or "none"))
    spv = len(glob.glob(os.path.join(glob.escape(FULL), "shader_cache", "*.spv")))
    out.append(f"translated shader stages: {spv}")
    out.append(f"pipeline cache: {'yes' if os.path.exists(os.path.join(FULL, 'pipelines.cache')) else 'no'}")
    for m in ("main", "sdk"):
        d = os.path.join(FULL, m)
        if os.path.isdir(d):
            out.append(f"{m} objects: {len(glob.glob(os.path.join(glob.escape(d), '*.o')))}")
    return out


def outils():
    fourni = os.path.normcase(sys.executable).startswith(os.path.normcase(os.path.join(RACINE, "outils")))
    out = [f"Python {platform.python_version()} ({'bundled' if fourni else 'system'})"]
    for d in (os.path.join(RACINE, "outils"), os.path.join(RECOMP, "outils")):
        lis = os.path.join(d, "LISEZMOI.txt")
        if os.path.exists(lis):
            with open(lis, encoding="utf-8", errors="replace") as f:
                out += [l.strip() for l in f if re.match(r"^\S.* \d+\.\d", l) and not l.startswith(("Outils", "Licences"))][:6]
            break
    return out


def version():
    try:
        return open(os.path.join(RECOMP, "VERSION"), encoding="utf-8").read().strip()
    except OSError:
        return "?"


def linux():
    """Linux : distribution, processeur, mémoire (en tête des journaux de construction)."""
    nom = platform.platform()
    try:
        with open("/etc/os-release", encoding="utf-8") as f:
            v = dict(l.rstrip("\n").split("=", 1) for l in f if "=" in l)
        nom = v.get("PRETTY_NAME", nom).strip('"') + f" (kernel {platform.release()})"
    except OSError:
        pass
    # nom du processeur : /proc/cpuinfo (platform.processor() lit « uname -p », qui rend « unknown », traduit selon la
    # langue du système : « inconnu » sur un Ubuntu en français)
    cpu, avx2 = "?", True
    try:
        with open("/proc/cpuinfo", encoding="utf-8", errors="replace") as f:
            for l in f:
                if l.startswith("model name") and cpu == "?":
                    cpu = l.split(":", 1)[1].strip()
                elif l.startswith("flags"):
                    avx2 = " avx2" in l
                    break
    except OSError:
        pass
    mem = {}
    try:
        with open("/proc/meminfo", encoding="utf-8") as f:
            for l in f:
                k, _, r = l.partition(":")
                mem[k] = int(r.split()[0]) * 1024
    except (OSError, ValueError, IndexError):
        pass
    go = 1 << 30
    return (f"{nom}; {cpu}, {os.cpu_count()} threads, AVX2 {'yes' if avx2 else 'NO (required)'}; "
            f"RAM {mem.get('MemTotal', 0) / go:.1f} GB ({mem.get('MemAvailable', 0) / go:.1f} GB free), "
            f"swap {mem.get('SwapTotal', 0) / go:.1f} GB")


def dossier_mods():
    return os.environ.get("RECOMP_MODS_DIR") or os.path.join(RACINE, "mods")   # (comme le launcher et le jeu)


def mods_actives():
    """Ligne « mods = » de recomp.ini (la dernière l'emporte, comme dans le jeu)."""
    actifs = []
    try:
        for ligne in open(os.path.join(FULL, "recomp.ini"), encoding="utf-8-sig", errors="replace"):
            cle, _, val = ligne.partition("=")
            if _ and cle.strip() == "mods" and not ligne.lstrip().startswith((";", "#")):
                actifs = [m.strip() for m in val.split(",") if m.strip()]
    except OSError:
        pass
    return actifs


def mods():
    """(lignes de report.txt, fichiers à joindre) : les mods installés, ce qu'ils apportent, et ce que le launcher et le
    dernier jeu en ont dit."""
    import json
    d = dossier_mods()
    actifs = mods_actives()
    lignes, joints = [], []
    noms = sorted(n for n in os.listdir(d) if not n.startswith(".") and os.path.isdir(os.path.join(d, n))) \
        if os.path.isdir(d) else []
    for n in noms:
        m = os.path.join(d, n)
        meta = {}
        try:
            meta = json.loads(open(os.path.join(m, "mod.json"), encoding="utf-8-sig").read())
            meta = meta if isinstance(meta, dict) else {}
        except (OSError, ValueError):
            pass
        libs = []
        p = os.path.join(m, "plugin")
        for f in sorted(os.listdir(p)) if os.path.isdir(p) else ():
            st = os.stat(os.path.join(p, f))
            libs.append(f"{f} ({st.st_size / 1024:.0f} KB, {datetime.datetime.fromtimestamp(st.st_mtime):%Y-%m-%d})")
        h = os.path.join(m, "hooks.txt")
        crochets = sum(1 for l in open(h, encoding="utf-8", errors="replace") if l.split("#")[0].strip()) \
            if os.path.isfile(h) else None
        titre = n
        if meta.get("name"):
            titre += ' "' + str(meta["name"]) + '"'
        if meta.get("version"):
            titre += " " + str(meta["version"])
        etat = "enabled" if n in actifs else "disabled"
        lignes.append(f"  {titre}: {etat}; plugin/: {', '.join(libs) or 'none'}; "
                      f"hooks.txt: {'none' if crochets is None else str(crochets) + ' line(s)'}")
        for f in ("mod.json", "hooks.txt"):
            if os.path.isfile(os.path.join(m, f)):
                joints.append((os.path.join(m, f), f"mods/{n}/{f}"))
    absents = [a for a in actifs if a not in noms]
    if absents:
        lignes.append("  enabled in recomp.ini but not installed: " + ", ".join(absents))
    ecartes = os.path.join(RACINE, "mods_lanceur_ecartes.txt")
    if os.path.isfile(ecartes):
        for l in open(ecartes, encoding="utf-8", errors="replace"):
            if "\t" in l:
                lignes.append("  set aside by the launcher (it stopped the launcher): "
                              + os.path.basename(l.split("\t", 1)[1].strip()))
    if not lignes:
        lignes = ["  none installed"]
    jeu = lignes_journal(os.path.join(FULL, "recomp_run.log"),
                         ("no mod enabled", "plugin(s) loaded", "mod(s) enabled but not loaded", "plugin not loaded"), 6)
    lignes += [f"  last game: {x.split('] ', 1)[-1]}" for x in jeu]
    return lignes, joints


def ligne_systeme():
    """Résumé d'une ligne (en tête des journaux de construction) : version, Windows, processeur, mémoire, GPU."""
    if sys.platform.startswith("linux"):
        try:
            return f"SpaceAnimalsRecomp {version()}; {linux()}"
        except Exception as e:  # noqa: BLE001
            return f"SpaceAnimalsRecomp {version()} (system: {type(e).__name__})"
    try:
        g = "; ".join(x.split(", driver")[0] + (" (" + x.split("(NVIDIA ")[1] if "(NVIDIA " in x else "")
                      for x in gpus() if "Microsoft" not in x and "Remote" not in x and "not present" not in x)
        return f"SpaceAnimalsRecomp {version()}; {windows()}; {processeur()}; {memoire()}; GPU {g}"
    except Exception as e:  # noqa: BLE001 - un en-tête ne doit jamais faire échouer la construction
        return f"SpaceAnimalsRecomp {version()} (system: {type(e).__name__})"


def lire(chemin):
    taille = os.path.getsize(chemin)
    with open(chemin, "rb") as f:
        if taille <= TAILLE_MAX:
            data = f.read()
        else:   # début (démarrage, configuration) et fin (ce qui s'est passé en dernier)
            tete = f.read(TAILLE_MAX // 4)
            f.seek(taille - TAILLE_MAX * 3 // 4)
            data = tete + f"\n\n[... {taille - TAILLE_MAX} bytes cut by the bug report ...]\n\n".encode() + f.read()
    return decoder(data)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sortie", default=os.path.join(RACINE, NOM))
    a = ap.parse_args()
    chemins_copie = copies()
    anon = anonymiseur(chemins_copie)
    maintenant = datetime.datetime.now()
    joints = [(c, n) for c, n in JOURNAUX if os.path.exists(c)]
    mods_joints = []
    run = os.path.join(FULL, "recomp_run.log")
    r = [f"SpaceAnimalsRecomp bug report, {maintenant:%Y-%m-%d %H:%M}", "",
         f"Version: {version()}"]
    if LINUX:
        r += [f"System: {linux()}"] + [f"GPU: {x}" for x in gpus_linux()]
    else:
        r += [f"Windows: {windows()}", f"CPU: {processeur()}", f"Memory: {memoire()}"] + [f"GPU: {x}" for x in gpus()]
    r += [f"Vulkan (last game): {x.split('] ', 2)[-1]}" for x in lignes_journal(run, ("[vk    ] GPU:", "[vk    ] display ", "[vk    ] pipelines:"))]
    r += [f"Install folder: {dossier_installation()}", f"Game copy: {description_copie(chemins_copie)}", ""]
    r += ["Build:"] + [f"  {x}" for x in etat_construction()]
    r += ["Tools:"] + [f"  {x}" for x in outils()]
    try:
        lignes_mods, mods_joints = mods()
    except OSError as e:   # un rapport doit toujours se faire
        lignes_mods, mods_joints = [f"  ({type(e).__name__}: {e})"], []
    r += ["Mods:"] + lignes_mods
    joints += mods_joints
    r += ["", "Attached files:"]
    for c, n in joints:
        st = os.stat(c)
        r.append(f"  {n}  ({st.st_size / 1024:.0f} KB, {datetime.datetime.fromtimestamp(st.st_mtime):%Y-%m-%d %H:%M})")
    absents = [n for c, n in JOURNAUX if not os.path.exists(c)]
    if absents:
        r.append("Not found: " + ", ".join(os.path.basename(n) for n in absents))
    texte = anon("\n".join(r) + "\n")
    tmp = a.sortie + ".tmp"
    with zipfile.ZipFile(tmp, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("report.txt", texte)
        for c, n in joints:
            try:
                z.writestr(n, anon(lire(c)))
            except OSError as e:
                z.writestr(n + ".error.txt", f"{type(e).__name__}: {e}")
    os.replace(tmp, a.sortie)
    print(texte)
    print(f"@rapport {a.sortie}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
