#!/usr/bin/env python3
"""Mods du jeu, pour la page Mods du launcher (lanceur.cpp).

  mods.py installer <archive.zip> <dossier mods>

Installe un mod depuis une archive zip, comme mkw-recomp : la racine du mod est le dossier de l'archive qui contient
mod.json (ou, à défaut, plugin/ ou hooks.txt) ; tout l'archive à la racine si ces fichiers y sont. Le mod va dans
<dossier mods>/<id>, id venant de mod.json (« id »), sinon du dossier, sinon du nom de l'archive. Un mod déjà là est
remplacé (mise à jour) ; ses réglages, ailleurs (mod-settings), restent.

Les entrées dangereuses sont refusées (chemin absolu, « .. », lecteur, lien) et l'archive est bornée (taille, nombre
de fichiers). Extraction dans un dossier provisoire, puis renommage : un échec ne laisse pas de mod à moitié écrit.

Sortie au protocole du launcher : « @mod <id> », « @nom <nom> », « @version <v> », « @hooks 0|1 », puis « @ok » ou
« @erreur <message en anglais> ».
"""
import json
import os
import re
import shutil
import stat
import sys
import zipfile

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


def nom_sur(n):
    """Chemin relatif sûr d'une entrée, ou None."""
    if not n or n.startswith(("/", "\\")) or re.match(r"^[A-Za-z]:", n) or "\\" in n:
        return None
    parts = [p for p in n.split("/") if p not in ("", ".")]
    if any(p == ".." for p in parts):
        return None
    return "/".join(parts)


def installer(archive, dossier_mods):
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
        provisoire = os.path.join(dossier_mods, f".installation-{ident}")
        shutil.rmtree(provisoire, ignore_errors=True)
        os.makedirs(provisoire)
        try:
            for i, n in zip(infos, noms):
                if not n.startswith(pref) or n == pref:
                    continue
                rel = n[len(pref):]
                dest = os.path.join(provisoire, *rel.rstrip("/").split("/"))
                if i.is_dir():
                    os.makedirs(dest, exist_ok=True)
                    continue
                os.makedirs(os.path.dirname(dest), exist_ok=True)
                with z.open(i) as src, open(dest, "wb") as out:
                    shutil.copyfileobj(src, out, 1 << 20)
        except OSError as e:
            shutil.rmtree(provisoire, ignore_errors=True)
            echec(f"extraction failed: {e}")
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
    if len(sys.argv) == 4 and sys.argv[1] == "installer":
        installer(sys.argv[2], sys.argv[3])
        return
    echec("usage: mods.py installer <archive.zip> <mods folder>")


if __name__ == "__main__":
    main()
