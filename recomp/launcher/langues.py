#!/usr/bin/env python3
"""Langues du launcher : textes.cpp (français, anglais) et textes_langues.cpp (espagnol, allemand, italien, portugais du
Brésil). Dit, pour chaque langue, les clés pas encore traduites (le launcher les affiche en anglais) et refuse une
traduction dont les spécificateurs de format (%ls, %d, %.1f…) ou les retours à la ligne (\\n) diffèrent de l'anglais :
swprintf les lit dans l'ordre, un écart ferait planter le launcher.

  python langues.py                  état de chaque langue ; code 1 si une traduction est fautive
  python langues.py manquants es     les clés à traduire en espagnol, en JSON (clé, plateforme, français, anglais)

Pour ajouter un texte : sa clé dans textes.cpp (français et anglais), puis sa traduction dans chaque table de
textes_langues.cpp, au même endroit (dans un bloc #ifdef _WIN32 si elle est propre à Windows ou à Linux).
"""
import json
import os
import re
import sys

ICI = os.path.dirname(os.path.abspath(__file__))
LIT = re.compile(r'(L?)"((?:[^"\\\n]|\\.)*)"')
FMT = re.compile(r"%[-+ #0]*\d*(?:\.\d+)?(?:ls|lc|zu|ld|lu|lld|llu|[dsifcuxXg%])")
TABLES = {"es": "ES", "de": "DE", "it": "IT", "pt-BR": "PT_BR"}   # code de la langue → table de textes_langues.cpp


def entrees(src, debut_tableau):
    """Entrées {"clé", L"…"[, L"…"]} du tableau qui commence par debut_tableau : [(clé, plateforme, [textes])]."""
    debut = src.index(debut_tableau) + len(debut_tableau)
    corps = src[debut:src.index("\n};", debut)]
    res, pile, plateforme, tampon = [], [], "tous", ""
    for ligne in corps.split("\n"):
        s = ligne.strip()
        if s.startswith("#ifdef _WIN32"):
            pile.append("win")
            plateforme = "win"
            continue
        if s.startswith("#else"):
            plateforme = "linux"
            continue
        if s.startswith("#endif"):
            pile.pop()
            plateforme = "tous"
            continue
        if s.startswith("#"):
            raise SystemExit(f"directive inattendue : {s}")
        if s.startswith("//") and not tampon:
            continue
        sans, k = "", 0   # sans le commentaire de fin de ligne (hors littéral)
        while k < len(ligne):
            m = LIT.match(ligne, k)
            if m:
                sans += m.group(0)
                k = m.end()
            elif ligne.startswith("//", k):
                break
            else:
                sans += ligne[k]
                k += 1
        tampon += sans + "\n"
        reste = LIT.sub("", tampon)
        if reste.count("{") and reste.count("{") == reste.count("}"):
            lits, fin = [], None
            for m in LIT.finditer(tampon):   # littéraux voisins réunis
                if fin is not None and not tampon[fin:m.start()].strip() and m.group(1) == "L" and lits[-1][0] == "L":
                    lits[-1] = ("L", lits[-1][1] + m.group(2))
                else:
                    lits.append((m.group(1), m.group(2)))
                fin = m.end()
            if not lits or lits[0][0] != "" or any(p != "L" for p, _ in lits[1:]):
                raise SystemExit(f"entrée illisible : {tampon.strip()}")
            res.append((lits[0][1], plateforme, [t for _, t in lits[1:]]))
            tampon = ""
    return res


def defaut(t_ref, t):
    """Écart d'une traduction avec l'anglais : spécificateurs de format, retours à la ligne ; None si aucun."""
    if FMT.findall(t) != FMT.findall(t_ref):
        return f"spécificateurs {FMT.findall(t)} au lieu de {FMT.findall(t_ref)}"
    if t.count("\\n") != t_ref.count("\\n"):
        return f"{t.count(chr(92) + 'n')} retour(s) à la ligne au lieu de {t_ref.count(chr(92) + 'n')}"
    if not re.fullmatch(r'(?:[^\\"]|\\[n"\\])*', t):   # littéral C : \n, \" et \\ seulement
        return "guillemet ou échappement inconnu"
    return None


def main():
    ref = entrees(open(os.path.join(ICI, "textes.cpp"), encoding="utf-8").read(), "const Texte TEXTES[] = {")
    anglais = {(c, p): ts[1] for c, p, ts in ref}
    src = open(os.path.join(ICI, "textes_langues.cpp"), encoding="utf-8").read()
    fautes, etat, manquants = 0, [], {}
    for code, table in TABLES.items():
        trad = {(c, p): ts[0] for c, p, ts in entrees(src, f"const TexteL {table}[] = {{") if c}   # ("" : la
        # première entrée, qui empêche une table d'être vide)
        manque = [k for k in anglais if k not in trad]
        manquants[code] = manque
        for k, t in trad.items():
            if k not in anglais:
                print(f"{code} : clé inconnue de textes.cpp : {k[0]} ({k[1]})")
                fautes += 1
            elif (d := defaut(anglais[k], t)):
                print(f"{code} : {k[0]} ({k[1]}) : {d}")
                fautes += 1
        etat.append(f"{code} {len(anglais) - len(manque)}/{len(anglais)}")
    if len(sys.argv) > 2 and sys.argv[1] == "manquants":
        fr = {(c, p): ts[0] for c, p, ts in ref}
        print(json.dumps([{"cle": c, "plateforme": p, "fr": fr[(c, p)], "en": anglais[(c, p)]}
                          for c, p in manquants[sys.argv[2]]], ensure_ascii=False, indent=1))
        return 0
    print("traduites : " + ", ".join(etat) + (f" ; {fautes} faute(s)" if fautes else ""))
    return 1 if fautes else 0


if __name__ == "__main__":
    sys.exit(main())
