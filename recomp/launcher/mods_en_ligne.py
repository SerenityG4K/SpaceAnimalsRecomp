#!/usr/bin/env python3
"""Mods de la communauté téléchargés depuis leurs releases GitHub, pour la page MODS du launcher (lanceur.cpp).
Aujourd'hui un seul : SpaceAnimalsMP (jeu en ligne, par anarqz / InfinityMP, GPL-3.0), id « starfoxmp ».

  python mods_en_ligne.py verifier <dossier mods>
      « @distante <version> », « @taille <octets> », « @date <AAAA-MM-JJ> », « @installee <version> » s'il est là,
      « @ajour » s'il est déjà à cette version ou plus récent ; ou « @erreur <message en anglais> »
  python mods_en_ligne.py installer <dossier mods> <version>
      télécharge la release <version> (celle que le joueur a vue), vérifie son empreinte, l'installe par mods.py ;
      sortie de mods.py (« @mod », « @nom », « @version », « @hooks », « @ok » ou « @erreur »), plus
      « @hooks_change 0|1 » (hooks.txt ajouté, retiré ou changé : le jeu est à reconstruire)

Rien n'est automatique : le launcher ne lance ce script que sur un clic du joueur, qui voit la version, la taille et
un avertissement avant tout téléchargement. Garanties :
- adresses fixes, https : l'API de GitHub pour le dépôt du mod, et ses fichiers de release ; une redirection n'est
  suivie que vers github.com ou *.githubusercontent.com ; taille bornée ;
- les releases du mod ne sont pas signées (pas de clé de publication) : l'archive doit correspondre à sa ligne de
  SHA256SUMS (fichier de la même release), et à l'empreinte que GitHub a calculée à son dépôt (champ digest) quand
  l'API la donne. Cela garantit que l'archive est arrivée entière et qu'elle est celle de la release, pas qui l'a faite ;
- l'archive doit contenir le mod attendu (mod.json, id « starfoxmp »), installé par le même chemin qu'un zip choisi à
  la main (mods.py : chemins sûrs, dossier provisoire, rien d'écrit en cas d'échec) ;
- une mise à jour garde ce que le mod a écrit dans son dossier et que la nouvelle version n'apporte pas (son journal,
  le certificat du serveur choisi lobby-ca.pem…), sauf bibliothèques et programmes ; ses réglages (mod-settings/
  starfoxmp.ini, compte et PIN) sont ailleurs et ne sont jamais touchés. Son propre programme de mise à jour
  (bouton « Update » du menu F1) reste utilisable : les deux remplacent les mêmes fichiers, jamais en même temps (le
  launcher refuse pendant que le jeu tourne).
Hors ligne, ou quand GitHub limite les demandes sans compte (60 par heure), un message le dit ; rien n'est changé.

Essais : SAR_MODS_EN_LIGNE_ESSAI=http://127.0.0.1:<port> remplace github.com et api.github.com (seulement cette
adresse locale).
"""
import hashlib
import json
import os
import re
import shutil
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import zipfile

ICI = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, ICI)
import mods  # noqa: E402  (installation d'une archive : mods.installer)

AGENT = "SpaceAnimalsRecomp-launcher"
TAILLE_MAX = 64 << 20
MOD = {
    "id": "starfoxmp",
    "depot": "InfinityMP/SpaceAnimalsMP",
    "archive": re.compile(r"^starfoxmp-mod-(\d+(?:\.\d+)*)\.zip$"),
    "sommes": ("SHA256SUMS", "SHA256SUMS.txt"),
}
ESSAI = os.environ.get("SAR_MODS_EN_LIGNE_ESSAI", "")
if ESSAI and not re.match(r"^http://127\.0\.0\.1:\d+$", ESSAI):
    ESSAI = ""
API = (ESSAI or "https://api.github.com") + f"/repos/{MOD['depot']}/releases/latest"
FICHIERS = (ESSAI or "https://github.com") + f"/{MOD['depot']}/releases/download/"


def dire(ligne):
    print(ligne, flush=True)


class Echec(Exception):
    pass


def numeros(v):
    """« v0.3.4 » → (0, 3, 4) ; ce qui n'est pas un nombre compte pour 0."""
    out = [int(x) if x.isdigit() else 0 for x in str(v).strip().lstrip("vV").split("-")[0].split(".")]
    return tuple(out + [0] * (3 - len(out)))


def hote_permis(url):
    u = urllib.parse.urlparse(url)
    if ESSAI:
        return url.startswith(ESSAI + "/")
    return u.scheme == "https" and (u.hostname == "github.com" or u.hostname == "api.github.com"
                                    or (u.hostname or "").endswith(".githubusercontent.com"))


class Redirections(urllib.request.HTTPRedirectHandler):
    """Une redirection n'est suivie que vers une adresse permise (github.com → *.githubusercontent.com), refusée avant
    toute connexion sinon."""
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        if not hote_permis(newurl):
            raise Echec(f"redirected to an address that is not GitHub's: {newurl}")
        return super().redirect_request(req, fp, code, msg, headers, newurl)


OUVREUR = urllib.request.build_opener(Redirections)


def ouvrir(url, delai):
    if not hote_permis(url):
        raise Echec(f"address refused: {url}")
    req = urllib.request.Request(url, headers={"User-Agent": AGENT, "Accept": "application/vnd.github+json"})
    try:
        r = OUVREUR.open(req, timeout=delai)
    except urllib.error.HTTPError as e:
        if e.code in (403, 429) and e.headers.get("X-RateLimit-Remaining") == "0":
            try:
                minutes = max(1, (int(e.headers.get("X-RateLimit-Reset", "0")) - int(time.time()) + 59) // 60)
            except ValueError:
                minutes = 60
            raise Echec(f"GitHub limits requests without an account (60 per hour): try again in {minutes} min")
        raise Echec(f"GitHub answered {e.code} for {urllib.parse.urlparse(url).path}")
    except (urllib.error.URLError, OSError) as e:
        raise Echec(f"no connection to GitHub (offline?): {getattr(e, 'reason', e)}")
    if not hote_permis(r.geturl()):   # (redirection vers une autre adresse : refusée)
        r.close()
        raise Echec(f"redirected to an address that is not GitHub's: {r.geturl()}")
    return r


def lire(url, delai, maximum):
    with ouvrir(url, delai) as r:
        data = r.read(maximum + 1)
    if len(data) > maximum:
        raise Echec(f"file too large: {urllib.parse.urlparse(url).path}")
    return data


def release():
    """(version, archive, sommes) de la dernière release : dictionnaires de l'API pour l'archive et SHA256SUMS."""
    try:
        rel = json.loads(lire(API, 15, 4 << 20).decode("utf-8"))
    except ValueError:
        raise Echec("unexpected answer from GitHub")
    if not isinstance(rel, dict) or rel.get("draft") or rel.get("prerelease"):
        raise Echec("no published release")
    archive = sommes = None
    for a in rel.get("assets", []):
        nom, url = a.get("name", ""), a.get("browser_download_url", "")
        if not url.startswith(FICHIERS):
            continue
        if MOD["archive"].match(nom):
            archive = a
        elif nom in MOD["sommes"]:
            sommes = a
    if not archive:
        raise Echec("the latest release has no mod archive")
    if not sommes:
        raise Echec("the latest release has no SHA256SUMS: download refused")
    return MOD["archive"].match(archive["name"]).group(1), archive, sommes, rel.get("published_at", "")[:10]


def installee(dossier_mods):
    try:
        meta = json.loads(open(os.path.join(dossier_mods, MOD["id"], "mod.json"), encoding="utf-8-sig").read())
        return str(meta.get("version") or "?") if isinstance(meta, dict) else "?"
    except (OSError, ValueError):
        return None if not os.path.isdir(os.path.join(dossier_mods, MOD["id"])) else "?"


def verifier(dossier_mods):
    v, archive, _, date = release()
    dire(f"@distante {v}")
    dire(f"@taille {int(archive.get('size') or 0)}")
    if date:
        dire(f"@date {date}")
    loc = installee(dossier_mods)
    if loc is not None:
        dire(f"@installee {loc}")
        if loc != "?" and numeros(loc) >= numeros(v):
            dire("@ajour")


def telecharger(url, chemin):
    h = hashlib.sha256()
    lu = 0
    with ouvrir(url, 60) as r, open(chemin, "wb") as f:
        total = int(r.headers.get("Content-Length") or 0)
        if total > TAILLE_MAX:
            raise Echec("the mod archive is too large")
        while True:
            b = r.read(1 << 20)
            if not b:
                break
            lu += len(b)
            if lu > TAILLE_MAX:
                raise Echec("the mod archive is too large")
            f.write(b)
            h.update(b)
            if total:
                dire(f"@progres {lu / total:.3f}")
    return h.hexdigest()


def empreinte_de_sommes(texte, nom):
    for ligne in texte.splitlines():
        parts = ligne.split()
        if len(parts) == 2 and parts[1].lstrip("*") == nom and re.fullmatch(r"[0-9a-fA-F]{64}", parts[0]):
            return parts[0].lower()
    return None


def crochets(dossier):
    try:
        return open(os.path.join(dossier, "hooks.txt"), "rb").read()
    except OSError:
        return None


def installer(dossier_mods, voulue):
    v, archive, sommes, _ = release()
    if numeros(v) != numeros(voulue):
        raise Echec(f"the latest release is now {v}, not {voulue}: check again")
    attendue = empreinte_de_sommes(lire(sommes["browser_download_url"], 30, 64 << 10).decode("utf-8", "replace"),
                                   archive["name"])
    if not attendue:
        raise Echec(f"{archive['name']} is missing from SHA256SUMS: download refused")
    d = archive.get("digest") or ""
    if d.startswith("sha256:") and d[7:].lower() != attendue:
        raise Echec("SHA256SUMS and GitHub disagree on the archive's hash: download refused")
    os.makedirs(dossier_mods, exist_ok=True)
    tmp = os.path.join(dossier_mods, f".telechargement-{MOD['id']}.zip")
    try:
        dire(f"@info {archive['name']}")
        if telecharger(archive["browser_download_url"], tmp) != attendue:
            raise Echec("the downloaded archive does not match its SHA-256 hash: nothing installed")
        with zipfile.ZipFile(tmp) as z:   # le mod attendu, rien d'autre
            noms = [n for n in z.namelist() if n.rstrip("/").split("/")[-1] == "mod.json"]
            if len(noms) != 1:
                raise Echec("the archive does not hold exactly one mod.json")
            try:
                ident = json.loads(z.read(noms[0]).decode("utf-8-sig")).get("id")
            except (ValueError, AttributeError):
                ident = None
            if ident != MOD["id"]:
                raise Echec(f"the archive holds the mod '{ident}', not '{MOD['id']}': nothing installed")
        avant = crochets(os.path.join(dossier_mods, MOD["id"]))
        mods.installer(tmp, dossier_mods, remplacer=True, garder_fichiers=True)
        apres = crochets(os.path.join(dossier_mods, MOD["id"]))
        dire(f"@hooks_change {int(avant != apres)}")
    except (zipfile.BadZipFile, OSError) as e:
        raise Echec(f"the downloaded archive cannot be read: {e}")
    finally:
        if os.path.exists(tmp):
            os.remove(tmp)


def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")
    try:
        if len(sys.argv) == 3 and sys.argv[1] == "verifier":
            verifier(sys.argv[2])
        elif len(sys.argv) == 4 and sys.argv[1] == "installer":
            installer(sys.argv[2], sys.argv[3])
        else:
            raise Echec("usage: mods_en_ligne.py verifier <mods folder> | installer <mods folder> <version>")
    except Echec as e:
        dire(f"@erreur {e}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
