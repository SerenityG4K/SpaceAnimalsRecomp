#!/usr/bin/env python3
"""Mods du jeu, pour la page Mods du launcher (lanceur.cpp).

  mods.py installer <archive.zip> <dossier mods> [--remplacer]

Installe un mod depuis une archive zip, comme mkw-recomp : la racine du mod est le dossier de l'archive qui contient
mod.json (ou, à défaut, plugin/ ou hooks.txt) ; tout l'archive à la racine si ces fichiers y sont. Le mod va dans
<dossier mods>/<id>, id venant de mod.json (« id »), sinon du dossier, sinon du nom de l'archive. Un mod du même id
déjà installé n'est remplacé (mise à jour) qu'avec --remplacer : sans, rien n'est écrit et la sortie finit par
« @deja <version installée> », pour que le launcher demande au joueur. Ses réglages, ailleurs (mod-settings), restent.

Les entrées dangereuses sont refusées (chemin absolu, « .. », lecteur, lien, nom que Windows refuse : « : », CON, NUL…,
point ou espace final, caractère de contrôle) et l'archive est bornée (taille, nombre de fichiers). Extraction dans un
dossier provisoire, puis renommage : un échec, une archive abîmée ou chiffrée comprises, ne laisse ni mod à moitié
écrit ni dossier provisoire.

Sortie au protocole du launcher : « @mod <id> », « @nom <nom> », « @version <v> », puis « @deja <v> », ou « @hooks 0|1 »
et « @ok », ou « @erreur <message en anglais> ».
"""
import json
import os
import re
import shutil
import stat
import sys
import zipfile
import zlib

MAX_OCTETS = 2 << 30        # 2 Gio décompressés
MAX_FICHIERS = 20000


def dire(*a):
    print(*a, flush=True)


def echec(msg):
    dire("@erreur " + msg)
    sys.exit(1)


def propre_id(s):
    s = re.sub(r"[^A-Za-z0-9_.-]+", "_", s or "").strip("._-")
    return s[:64]


def racine_du_mod(noms):
    """Préfixe (« », « dossier/ ») sous lequel le mod est rangé dans l'archive."""
    candidats = []
    for n in noms:
        parts = n.rstrip("/").split("/")
        if parts[-1] in ("mod.json", "hooks.txt") and not n.endswith("/"):
            candidats.append("/".join(parts[:-1]))
        if "plugin" in parts[:-1] or (n.endswith("/") and parts[-1] == "plugin"):
            k = parts.index("plugin")
            candidats.append("/".join(parts[:k]))
    if not candidats:
        return None
    # le moins profond : un mod embarque parfois d'autres fichiers rangés plus bas
    return min(candidats, key=lambda p: (p.count("/"), len(p)))


# noms que Windows refuse ou détourne (périphériques, même suivis d'une extension) : un mod se partage entre systèmes
RESERVES = re.compile(r"^(con|prn|aux|nul|com[0-9¹²³]|lpt[0-9¹²³]|conin\$|conout\$)(\..*)?$", re.I)


def partie_sure(p):
    return not (p == ".." or RESERVES.match(p) or p.endswith((".", " ")) or any(c in p for c in '<>:"|?*')
                or any(ord(c) < 32 for c in p))


def nom_sur(n):
    """Chemin relatif sûr d'une entrée, ou None."""
    if not n or n.startswith(("/", "\\")) or re.match(r"^[A-Za-z]:", n) or "\\" in n:
        return None
    parts = [p for p in n.split("/") if p not in ("", ".")]
    if not all(partie_sure(p) for p in parts):
        return None
    return "/".join(parts)


def version_installee(cible):
    try:
        meta = json.loads(open(os.path.join(cible, "mod.json"), encoding="utf-8-sig").read())
        return str(meta.get("version") or "?") if isinstance(meta, dict) else "?"
    except (OSError, ValueError):
        return "?"


# Fichiers d'un mod jamais repris de l'ancienne version (garder_fichiers) : son code et ce qui décrit le mod
JAMAIS_GARDES = (".dll", ".so", ".dylib", ".exe", ".sh", ".bat", ".cmd")


def garder_anciens(cible, provisoire):
    """Mise à jour : copie dans la nouvelle version les fichiers de l'ancienne qu'elle n'apporte pas (journal du mod,
    certificat du serveur choisi…), sauf plugin/, mod.json, hooks.txt, bibliothèques et programmes : un fichier de code
    retiré par la mise à jour doit le rester."""
    n = 0
    for racine, dossiers, fichiers in os.walk(cible):
        rel = os.path.relpath(racine, cible)
        if rel.split(os.sep)[0] == "plugin":
            dossiers[:] = []
            continue
        for f in fichiers:
            r = os.path.normpath(os.path.join(rel, f))
            if r in ("mod.json", "hooks.txt") or f.lower().endswith(JAMAIS_GARDES) or f.endswith("-updater"):
                continue
            dest = os.path.join(provisoire, r)
            if not os.path.exists(dest):
                os.makedirs(os.path.dirname(dest), exist_ok=True)
                shutil.copy2(os.path.join(racine, f), dest)
                n += 1
    return n


def installer(archive, dossier_mods, remplacer=False, garder_fichiers=False):
    if not zipfile.is_zipfile(archive):
        echec("not a zip archive")
    with zipfile.ZipFile(archive) as z:
        infos = z.infolist()
        if len(infos) > MAX_FICHIERS:
            echec(f"too many files in the archive ({len(infos)})")
        if sum(i.file_size for i in infos) > MAX_OCTETS:
            echec("the archive is too large once extracted")
        noms = []
        for i in infos:
            if stat.S_ISLNK(i.external_attr >> 16):
                echec(f"the archive contains a link: {i.filename}")
            s = nom_sur(i.filename)
            if s is None:
                echec(f"unsafe path in the archive: {i.filename}")
            noms.append(s + ("/" if i.is_dir() and s else ""))
        racine = racine_du_mod(noms)
        if racine is None:
            echec("no mod in this archive (no mod.json, plugin/ or hooks.txt)")
        pref = racine + "/" if racine else ""
        meta = {}
        if pref + "mod.json" in noms:
            try:
                meta = json.loads(z.read(infos[noms.index(pref + "mod.json")]).decode("utf-8-sig"))
                if not isinstance(meta, dict):
                    meta = {}
            except (ValueError, UnicodeDecodeError):
                echec("mod.json is not valid JSON")
        ident = propre_id(str(meta.get("id", ""))) or propre_id(racine.split("/")[-1] if racine else "") \
            or propre_id(os.path.splitext(os.path.basename(archive))[0])
        if not ident:
            echec("the mod has no usable id")
        os.makedirs(dossier_mods, exist_ok=True)
        cible = os.path.join(dossier_mods, ident)
        if os.path.exists(cible) and not remplacer:   # le launcher demande au joueur, puis relance avec --remplacer
            dire(f"@mod {ident}")
            dire(f"@nom {str(meta.get('name') or ident)}")
            if meta.get("version"):
                dire(f"@version {meta['version']}")
            dire(f"@deja {version_installee(cible)}")
            return
        provisoire = os.path.join(dossier_mods, f".installation-{ident}")
        shutil.rmtree(provisoire, ignore_errors=True)
        os.makedirs(provisoire)
        base = os.path.realpath(provisoire) + os.sep
        try:
            for i, n in zip(infos, noms):
                if not n.startswith(pref) or n == pref:
                    continue
                rel = n[len(pref):]
                dest = os.path.join(provisoire, *rel.rstrip("/").split("/"))
                if not os.path.realpath(dest).startswith(base):   # (dernier contrôle : toujours sous le provisoire)
                    raise ValueError(f"unsafe path in the archive: {i.filename}")
                if i.is_dir():
                    os.makedirs(dest, exist_ok=True)
                    continue
                os.makedirs(os.path.dirname(dest), exist_ok=True)
                with z.open(i) as src, open(dest, "wb") as out:
                    shutil.copyfileobj(src, out, 1 << 20)
        except (OSError, ValueError, EOFError, RuntimeError, NotImplementedError, zipfile.BadZipFile, zlib.error) as e:
            # archive abîmée (BadZipFile, zlib, EOFError), chiffrée (RuntimeError), compression inconnue
            # (NotImplementedError), disque plein ou refus (OSError) : rien ne reste
            shutil.rmtree(provisoire, ignore_errors=True)
            echec(f"extraction failed: {e}")
    if garder_fichiers and os.path.isdir(cible):
        try:
            n = garder_anciens(cible, provisoire)
            if n:
                dire(f"kept {n} file(s) the mod wrote in its folder (log, server certificate...)")
        except OSError as e:
            shutil.rmtree(provisoire, ignore_errors=True)
            echec(f"cannot keep the mod's own files: {e}")
    ancien = os.path.join(dossier_mods, f".ancien-{ident}")
    shutil.rmtree(ancien, ignore_errors=True)
    try:
        if os.path.exists(cible):
            os.replace(cible, ancien)   # un plugin chargé (jeu ouvert) le refuse : rien n'est changé
        os.replace(provisoire, cible)
    except OSError as e:
        if os.path.exists(ancien) and not os.path.exists(cible):
            os.replace(ancien, cible)
        shutil.rmtree(provisoire, ignore_errors=True)
        echec(f"cannot replace the installed mod (is the game running?): {e}")
    shutil.rmtree(ancien, ignore_errors=True)
    dire(f"@mod {ident}")
    dire(f"@nom {str(meta.get('name') or ident)}")
    if meta.get("version"):
        dire(f"@version {meta['version']}")
    dire(f"@hooks {1 if os.path.exists(os.path.join(cible, 'hooks.txt')) else 0}")
    dire("@ok")


def main():
    if len(sys.argv) in (4, 5) and sys.argv[1] == "installer" and sys.argv[4:] in ([], ["--remplacer"]):
        try:
            installer(sys.argv[2], sys.argv[3], remplacer=len(sys.argv) == 5)
        except (zipfile.BadZipFile, zipfile.LargeZipFile, OSError, ValueError, EOFError, RuntimeError,
                NotImplementedError, zlib.error) as e:   # (lecture de l'archive elle-même : pas encore de provisoire)
            echec(f"the archive cannot be read: {e}")
        return
    echec("usage: mods.py installer <archive.zip> <mods folder> [--remplacer]")


if __name__ == "__main__":
    main()
