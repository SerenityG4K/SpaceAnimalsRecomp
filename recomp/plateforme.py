"""Différences entre Windows et Linux pour les scripts de construction (build.py, link.py, launcher/preparer.py…).

Sous Windows, rien ne change : ces fonctions rendent ce que les scripts utilisaient déjà. Sous Linux (portage Linux,
AppImage pour le Steam Deck), la chaîne de construction est zig (clang et la bibliothèque C++ de LLVM, avec les
en-têtes de la glibc) : un seul compilateur, fourni avec le paquet, compile le code généré, le runtime et fait
l'édition de liens. SDL3 (fenêtre, son, manettes) et glslang sont fournis aussi, dans outils/.
"""
import os
import platform
import re
import shutil
import subprocess
import sys

LINUX = sys.platform.startswith("linux")
DARWIN = sys.platform == "darwin"
EXE = "" if LINUX or DARWIN else ".exe"      # suffixe des exécutables (recomp_main, lanceur)
ICI = os.path.dirname(os.path.abspath(__file__))   # recomp/
RACINE = os.path.dirname(ICI)
# glibc visée par zig : celle du Steam Runtime « sniper » (Debian 11). Le jeu est construit sur le PC du joueur, mais
# une cible fixe rend la construction identique d'un PC à l'autre (mêmes empreintes d'objets) et l'exécutable
# démarre sur toute distribution au moins aussi récente.
CIBLE_LINUX = "x86_64-linux-gnu.2.31"
# Port macOS du poste de développement : Apple silicon seulement. Le CPU reste explicite plutôt que « native » pour que
# deux objets construits avec la même ligne de drapeaux aient la même cible (RECOMP_MACOS_CPU l'impose autrement).
CIBLE_DARWIN_ARCH = "arm64"
CIBLE_DARWIN_CPU = os.environ.get("RECOMP_MACOS_CPU", "apple-m2")
RECOMP_MEM_OFFSET_DARWIN = 0x1000000000


def dossiers_outils():
    """outils/ du paquet (à côté de recomp/), puis recomp/outils (arbre de développement)."""
    return [d for d in (os.path.join(RACINE, "outils"), os.path.join(ICI, "outils")) if os.path.isdir(d)]


def outil(*chemin):
    """Premier fichier outils/<chemin> trouvé, sinon None."""
    for d in dossiers_outils():
        p = os.path.join(d, *chemin)
        if os.path.exists(p):
            return p
    return None


def _commande_texte(args):
    """stdout d'une commande courte du système, vide si elle n'est pas disponible."""
    try:
        r = subprocess.run(args, capture_output=True, text=True, timeout=5)
    except (OSError, subprocess.SubprocessError):
        return ""
    return r.stdout.strip() if r.returncode == 0 else ""


def clang_cxx_darwin():
    """clang++ d'Apple sous macOS : RECOMP_CXX, sinon celui du Xcode actif (xcrun), sinon celui du PATH."""
    choix = os.environ.get("RECOMP_CXX")
    if choix:
        return choix
    return _commande_texte(["xcrun", "-f", "clang++"]) or shutil.which("clang++") or "clang++"


def sdk_macos():
    """SDK macOS explicite de la construction (RECOMP_MACOS_SDK, sinon le SDK macOS actif)."""
    return os.environ.get("RECOMP_MACOS_SDK") or _commande_texte(["xcrun", "--sdk", "macosx", "--show-sdk-path"])


def sdk_macos_version():
    return _commande_texte(["xcrun", "--sdk", "macosx", "--show-sdk-version"])


def version_cible_macos():
    """Version minimale de macOS visée : RECOMP_MACOS_DEPLOYMENT, sinon le système hôte (majeur.mineur)."""
    choix = os.environ.get("RECOMP_MACOS_DEPLOYMENT")
    if choix:
        return choix
    m = re.match(r"(\d+\.\d+)", platform.mac_ver()[0] or "")
    return m.group(1) if m else "14.0"


def cible_darwin(cxx):
    """Drapeaux de cible du compilateur macOS : arm64, CPU Apple silicon, SDK et version de déploiement explicites.
    Même interface que cible_linux ; ici la cible ne dépend pas du chemin de clang++."""
    flags = ["-arch", CIBLE_DARWIN_ARCH, "-mcpu=" + CIBLE_DARWIN_CPU,
             "-mmacosx-version-min=" + version_cible_macos(),
             "-D_XOPEN_SOURCE=700", "-D_DARWIN_C_SOURCE",
             f"-DRECOMP_MEM_OFFSET={RECOMP_MEM_OFFSET_DARWIN:#x}"]
    sdk = sdk_macos()
    if sdk:
        flags += ["-isysroot", sdk]
    return flags


def zig_cxx():
    """Compilateur C++ sous Linux : RECOMP_CXX, sinon le zig fourni (outils/zig), appelé par un petit script « c++ »
    (zig se lance en « zig c++ » : deux mots, alors que les scripts passent un seul chemin de compilateur), sinon zig
    ou clang++ du PATH."""
    choix = os.environ.get("RECOMP_CXX")
    if choix:
        return choix
    zig = outil("zig", "zig")
    if not zig:
        import shutil
        zig = shutil.which("zig")
        if not zig:
            return shutil.which("clang++") or "clang++"
    return enveloppe_zig(zig) or os.path.join(os.path.dirname(zig), "c++")


def enveloppe_zig(zig):
    """Pose (si besoin) le script « c++ » à côté de zig ; rend son chemin, None s'il n'a pas pu être écrit."""
    enveloppe = os.path.join(os.path.dirname(zig), "c++")
    # (zig nomme les processeurs à sa façon : « x86_64_v3 » pour le « x86-64-v3 » de clang et de GCC)
    # Une compilation (-c) a son propre cache de zig, sur le disque du dossier personnel : plusieurs zig compilant en
    # même temps dans le même cache échouaient au hasard (« unable to rename temporary … to output file », vu le
    # 2026-11-14 sur un tiers des lots). L'édition de liens garde le cache commun (libc++ compilée une fois).
    texte = ('#!/bin/sh\n'
             'for a do shift; case "$a" in -march=x86-64-v*) a="-march=x86_64_v${a#-march=x86-64-v}";; esac; set -- "$@" "$a"; done\n'
             'z="$(dirname "$0")/zig"\n'
             'case " $* " in *" -c "*)\n'
             '  b="${XDG_CACHE_HOME:-$HOME/.cache}/spaceanimalsrecomp-zig"; mkdir -p "$b"\n'
             '  c=$(mktemp -d "$b/c.XXXXXX") || exit 1\n'
             '  ZIG_GLOBAL_CACHE_DIR="$c" ZIG_LOCAL_CACHE_DIR="$c" "$z" c++ "$@"; r=$?; rm -rf "$c"; exit $r;;\n'
             'esac\n'
             'exec "$z" c++ "$@"\n')
    try:
        if not os.path.exists(enveloppe) or open(enveloppe).read() != texte:
            with open(enveloppe, "w") as f:
                f.write(texte)
            os.chmod(enveloppe, 0o755)
    except OSError:   # dossier en lecture seule (image montée) : le script y est déjà
        return enveloppe if os.path.exists(enveloppe) else None
    return enveloppe


def est_zig(cxx):
    return os.path.basename(str(cxx)) == "c++" and os.path.exists(os.path.join(os.path.dirname(str(cxx)), "zig"))


def cible_linux(cxx):
    """Drapeaux de cible du compilateur Linux (zig : glibc 2.31 ; clang du système : sa glibc)."""
    return ["-target", CIBLE_LINUX] if est_zig(cxx) else ["--target=x86_64-linux-gnu"]


def sdl3():
    """(dossier des en-têtes, dossier de la bibliothèque SDL3) fournis avec le paquet ou installés sur l'hôte."""
    inc, lib = outil("sdl3", "include"), outil("sdl3", "lib")
    if inc and lib:
        return inc, lib
    if DARWIN:
        # Pas de SDL3 dans le paquet de développement macOS : Homebrew est la source de développement. Les liens de
        # /opt/homebrew suffisent en général ; opt/sdl3 garde le cas d'un keg non relié. /usr/local reste le repli Intel.
        prefixes = []
        homebrew = os.environ.get("HOMEBREW_PREFIX")
        if homebrew:
            prefixes += [homebrew, os.path.join(homebrew, "opt", "sdl3")]
        prefixes += ["/opt/homebrew", "/opt/homebrew/opt/sdl3", "/usr/local", "/usr/local/opt/sdl3"]
        vus = set()
        for pre in prefixes:
            if pre in vus:
                continue
            vus.add(pre)
            inc = os.path.join(pre, "include")
            lib = os.path.join(pre, "lib")
            if os.path.exists(os.path.join(inc, "SDL3", "SDL.h")) and os.path.exists(os.path.join(lib, "libSDL3.dylib")):
                return inc, lib
    return None, None


def glslang():
    """glslang fourni (outils/glslang/bin), sinon None."""
    for nom in ("glslang" + EXE, "glslangValidator" + EXE):   # (Linux : glslangValidator est un lien vers glslang)
        p = outil("glslang", "bin", nom)
        if p:
            return p
    return None


def _meminfo():
    v = {}
    with open("/proc/meminfo") as f:
        for ligne in f:
            k, _, reste = ligne.partition(":")
            try:
                v[k] = int(reste.split()[0]) * 1024
            except (ValueError, IndexError):
                pass
    return v


def _memoire_libre_darwin():
    """(Go disponibles, Go validables) sous macOS, d'après vm_stat et vm.swapusage.

    macOS n'a pas MemAvailable : les pages libres, inactives, spéculatives et purgeables sont reprises avant de créer
    des pages compressées ou d'échanger. C'est une borne de conduite des compilations, pas une mesure exacte du système.
    """
    r = subprocess.run(["vm_stat"], capture_output=True, text=True, timeout=5)
    if r.returncode:
        raise OSError("vm_stat")
    m = re.search(r"page size of (\d+) bytes", r.stdout)
    if not m:
        raise OSError("vm_stat: page size")
    taille_page = int(m.group(1))
    pages = {}
    for ligne in r.stdout.splitlines():
        m = re.match(r"^(.+?):\s+(\d+)\.$", ligne.strip())
        if m:
            pages[m.group(1)] = int(m.group(2))
    try:
        disponibles = (pages["Pages free"] + pages["Pages inactive"] + pages["Pages speculative"] +
                       pages["Pages purgeable"])
    except KeyError as e:
        raise OSError("vm_stat: " + str(e)) from e
    ram = disponibles * taille_page
    swap = 0
    r = subprocess.run(["sysctl", "vm.swapusage"], capture_output=True, text=True, timeout=5)
    m = re.search(r"free\s*=\s*([0-9]+(?:\.[0-9]+)?)M", r.stdout)
    if r.returncode == 0 and m:
        swap = int(float(m.group(1)) * 1e6)
    return ram / 1e9, (ram + swap) / 1e9


def memoire_libre():
    """(Go de RAM disponibles, Go « validables » disponibles). Linux : MemAvailable, et MemAvailable + SwapFree (Linux
    surengage : la mémoire validable de Windows n'a pas d'équivalent strict). Lève OSError si illisible."""
    if os.environ.get("RECOMP_MEM_LIBRE_GO"):
        v = float(os.environ["RECOMP_MEM_LIBRE_GO"])
        return v, v
    if LINUX:
        m = _meminfo()
        ram = m.get("MemAvailable", 0)
        return ram / 1e9, (ram + m.get("SwapFree", 0)) / 1e9
    if DARWIN:
        return _memoire_libre_darwin()
    import ctypes

    class Etat(ctypes.Structure):
        _fields_ = [("dwLength", ctypes.c_ulong), ("dwMemoryLoad", ctypes.c_ulong), ("ullTotalPhys", ctypes.c_ulonglong),
                    ("ullAvailPhys", ctypes.c_ulonglong), ("ullTotalPageFile", ctypes.c_ulonglong),
                    ("ullAvailPageFile", ctypes.c_ulonglong), ("ullTotalVirtual", ctypes.c_ulonglong),
                    ("ullAvailVirtual", ctypes.c_ulonglong), ("ullAvailExtendedVirtual", ctypes.c_ulonglong)]
    e = Etat()
    e.dwLength = ctypes.sizeof(Etat)
    if not ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(e)):
        raise OSError("GlobalMemoryStatusEx")
    return e.ullAvailPhys / 1e9, e.ullAvailPageFile / 1e9


def _enfants_linux(pid):
    """pids des enfants directs (/proc/<pid>/task/*/children ; sinon le ppid de chaque /proc/<n>/stat)."""
    enfants = []
    try:
        for t in os.listdir(f"/proc/{pid}/task"):
            with open(f"/proc/{pid}/task/{t}/children") as f:
                enfants += [int(x) for x in f.read().split()]
        return enfants
    except (OSError, ValueError):
        pass
    for n in os.listdir("/proc"):
        if n.isdigit():
            try:
                with open(f"/proc/{n}/stat") as f:
                    if int(f.read().rsplit(")", 1)[1].split()[1]) == pid:
                        enfants.append(int(n))
            except (OSError, ValueError, IndexError):
                pass
    return enfants


def memoire_processus_linux(pid):
    """Mémoire (Go) d'un processus Linux et de ses descendants : pour chacun, le plus grand de VmHWM (pic) et VmRSS,
    additionnés ; 0 si illisible. Les descendants comptent : une compilation est lancée par le script c++ (zig), qui
    passe la main à zig puis à clang, son enfant ; le seul processus lancé ne pèse que quelques Mo (« 0.00 GB each »
    jusqu'au 2026-11-15, et le garde-fou mémoire ne freinait jamais rien)."""
    total, vus, a_voir = 0, set(), [pid]
    while a_voir:
        p = a_voir.pop()
        if p in vus:
            continue
        vus.add(p)
        try:
            with open(f"/proc/{p}/status") as f:
                v = [int(l.split()[1]) * 1024 for l in f if l.startswith(("VmHWM:", "VmRSS:"))]
            total += max(v) if v else 0
        except (OSError, ValueError, IndexError):
            continue
        a_voir += _enfants_linux(p)
    return total / 1e9

def memoire_processus_darwin(pid):
    """Mémoire (Go) d'un processus macOS et de ses descendants actuels, d'après leur RSS ps ; 0 si illisible.
    ps ne donne pas le pic : cette borne sert seulement au garde-fou de parallélisme des compilations."""
    try:
        r = subprocess.run(["ps", "-xo", "pid=,ppid=,rss="], capture_output=True, text=True, timeout=5)
    except (OSError, subprocess.SubprocessError):
        return 0
    if r.returncode:
        return 0
    infos, enfants = {}, {}
    for ligne in r.stdout.splitlines():
        champs = ligne.split()
        if len(champs) != 3 or not champs[0].isdigit() or not champs[1].isdigit():
            continue
        p, ppid = int(champs[0]), int(champs[1])
        infos[p] = int(champs[2]) * 1024 if champs[2].isdigit() else 0
        enfants.setdefault(ppid, []).append(p)
    if pid not in infos:
        return 0
    total, vus, a_voir = 0, set(), [pid]
    while a_voir:
        p = a_voir.pop()
        if p in vus:
            continue
        vus.add(p)
        total += infos.get(p, 0)
        a_voir += enfants.get(p, [])
    return total / 1e9


def avx2():
    """Le processeur a-t-il l'AVX2 ? (Linux : /proc/cpuinfo ; Windows : IsProcessorFeaturePresent)."""
    if DARWIN:
        return False   # Apple silicon n'a pas d'AVX2 ; le port macOS ne l'exige pas.
    if LINUX:
        try:
            with open("/proc/cpuinfo") as f:
                for ligne in f:
                    if ligne.startswith("flags"):
                        return " avx2" in ligne
        except OSError:
            return True
        return True
    import ctypes
    return bool(ctypes.windll.kernel32.IsProcessorFeaturePresent(40))   # PF_AVX2_INSTRUCTIONS_AVAILABLE


def dossier_donnees():
    """Dossier des données du joueur hors de l'installation : %APPDATA%\\SpaceAnimalsRecomp sous Windows,
    $XDG_DATA_HOME/SpaceAnimalsRecomp (~/.local/share/…) sous Linux, ~/Library/Application Support/… sous macOS."""
    if LINUX:
        base = os.environ.get("XDG_DATA_HOME") or (os.path.join(os.environ["HOME"], ".local", "share")
                                                   if os.environ.get("HOME") else None)
    elif DARWIN:
        base = os.path.join(os.environ["HOME"], "Library", "Application Support") if os.environ.get("HOME") else None
    else:
        base = os.environ.get("APPDATA")
    return os.path.join(base, "SpaceAnimalsRecomp") if base else None
