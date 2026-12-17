"""Crochets des mods installés (mods/<mod>/hooks.txt) ajoutés à la recompilation, sans toucher fullbuild.py.

fullbuild.py fait partie de la signature de l'étape « recompiler » : le changer ferait refaire cette étape à tous les
joueurs, mods ou pas (≈ 2 min sans rien recompiler sur 16 fils, bien plus sur un petit PC). preparer.py lance donc
fullbuild.py par « preparer.py --fullbuild » (construction_surveillee), qui appelle installer() : hooked_addrs lit
alors, en plus de recomp/hooks.txt, le hooks.txt de chaque mod installé, dans le processus principal et dans les
processus de fullbuild.py (lancés en « spawn » : ils réimportent fullbuild, d'où _init_fils, qu'ils reçoivent comme
initialisation de leur réserve de processus). Le processus principal écrit aussi build/full/<module>/hooks_built.txt,
la liste des adresses accrochées que le runtime lit (plugin.cpp, is_hooked).

Mods lus : les dossiers de <racine>/mods/ dont le nom ne commence pas par un point (les restes « .installation-* » de
mods.py sont ignorés), les mêmes que le motif « mods/*/hooks.txt » de la signature (preparer.py, DEPENDANCES) : un
hooks.txt ajouté, changé ou retiré fait refaire l'étape, et rien d'autre ne peut entrer dans la construction.
RECOMP_MODS_DIR ne sert qu'au chargement des greffons par le jeu : les crochets d'un mod rangé ailleurs ne sont pas
compilés. Tout mod installé compte, même coupé dans recomp.ini : activer ou couper un mod ne demande jamais de
reconstruire (docs/PLUGIN-ABI.md).

Une ligne fautive de recomp/hooks.txt arrête la construction (comme avant) ; celle d'un mod est seulement signalée
au journal : un mod ne doit pas pouvoir empêcher de construire le jeu.
"""
import os

ICI = os.path.dirname(os.path.abspath(__file__))
RACINE = os.path.dirname(os.path.dirname(ICI))


def dossier_mods():
    return os.path.join(RACINE, "mods")


def fichiers_mods():
    """hooks.txt de chaque mod installé, dans l'ordre des noms de dossier."""
    d = dossier_mods()
    if not os.path.isdir(d):
        return []
    return [os.path.join(d, n, "hooks.txt") for n in sorted(os.listdir(d))
            if not n.startswith(".") and os.path.isfile(os.path.join(d, n, "hooks.txt"))]


def adresses_mods(m, log=None):
    """Adresses (absolues) accrochées par les mods pour le module m (fullbuild.Module)."""
    out = set()
    for chemin in fichiers_mods():
        for n, ligne in enumerate(open(chemin, encoding="utf-8", errors="replace"), 1):
            mots = ligne.split("#")[0].split()
            if len(mots) < 2 or mots[0] != m.name:
                continue
            if mots[1].startswith("0x"):   # offset dans le module (fonction sans symbole)
                try:
                    off = int(mots[1], 16)
                except ValueError:
                    off = -1
                if 0 <= off < len(m.img):
                    out.add(m.base + off)
                elif log:
                    log(f"{chemin}:{n}: offset {mots[1]} outside {m.name}: line ignored")
            elif mots[1] in m.exports:
                out.add(m.base + m.exports[mots[1]])
            elif log:
                log(f"{chemin}:{n}: {mots[1]} missing from {m.name}: line ignored")
    return out


def ecrire_hooks_built(fullbuild, name, adresses):
    """build/full/<module>/hooks_built.txt (lu par le runtime, plugin.cpp) ; écrit seulement s'il change."""
    chemin = os.path.join(fullbuild.FULL, name, "hooks_built.txt")
    texte = "# fonctions accrochées (recomp/hooks.txt et mods/*/hooks.txt) : adresses absolues\n" + \
        "".join(f"{a:x}\n" for a in sorted(adresses))
    try:
        if open(chemin, encoding="utf-8").read() == texte:
            return
    except OSError:
        pass
    os.makedirs(os.path.dirname(chemin), exist_ok=True)
    with open(chemin, "w", encoding="utf-8", newline="\n") as f:
        f.write(texte)


def _avec_mods(fullbuild, principal, log):
    base = fullbuild.hooked_addrs

    def hooked_addrs(m):
        out = base(m)                       # recomp/hooks.txt : une ligne fautive arrête la construction
        de_mods = adresses_mods(m, log if principal else None)
        if de_mods and principal and log:
            log(f"{m.name}: {len(de_mods - out)} more hooked function(s) from the installed mods (mods/*/hooks.txt)")
        out |= de_mods
        if principal:
            ecrire_hooks_built(fullbuild, m.name, out)
        return out
    return hooked_addrs


def _init_fils(name):
    """Initialisation d'un processus de fullbuild.py : mêmes crochets que le processus principal."""
    import fullbuild
    fullbuild.hooked_addrs = _avec_mods(fullbuild, False, None)
    _init_d_origine(fullbuild)(name)


def _init_d_origine(fullbuild):
    return getattr(fullbuild, "_init_sans_mods", fullbuild._init)


def installer(fullbuild, log=print):
    """À appeler avant fullbuild.main() (preparer.py, construction_surveillee)."""
    fullbuild._init_sans_mods = fullbuild._init
    fullbuild.hooked_addrs = _avec_mods(fullbuild, True, log)
    fullbuild._init = _init_fils
