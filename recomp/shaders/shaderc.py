#!/usr/bin/env python3
"""Traduit les shaders vidés par le jeu (RECOMP_DUMP_SHADERS) en SPIR-V.

  python shaders/shaderc.py [--dump build/full/shaders] [--out build/full/shader_cache] [-j 8] [--only HASH]

Pour chaque étage distinct : <hash>.<étage>.glsl puis <hash>.spv (glslangValidator, MSYS2 ucrt64).
Le runtime charge <hash>.spv (hash = SHA-1 du code, 16 premiers caractères). Tout est dérivé du jeu :
privé.
"""
import argparse
import collections
import concurrent.futures as cf
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import nvshader  # noqa: E402
import glsl      # noqa: E402

# glslang : RECOMP_GLSLANG, sinon celui du PATH (outils/ fournis par le launcher), sinon MSYS2
GLSLANG = (os.environ.get("RECOMP_GLSLANG") or shutil.which("glslangValidator")
           or r"C:\msys64\ucrt64\bin\glslangValidator.exe")
SPIRV_VAL = shutil.which("spirv-val") or r"C:\msys64\ucrt64\bin\spirv-val.exe"
STAGE_EXT = {"vert": "vert", "frag": "frag", "comp": "comp", "geom": "geom", "tesc": "tesc", "tese": "tese"}

def harmonise_types_image_profondeur(spv):
    """Bascule à depth=1 les types d'image depth=0 qui ont un jumeau depth=1 identique.

    Certains shaders construisent un sampler2DShadow à la volée depuis les éléments du
    tableau général texture2D T2D[] : le module contient alors le type du tableau en
    depth=0 et le type de la comparaison en depth=1, à opérandes identiques. spirv-cross
    type le tableau MSL texture2d<float> et sample_compare ne compile pas (c'était le
    dernier échec de pipeline sous MoltenVK, shader dcf771efb55667e4). En MSL les types
    depth2d supportent aussi sample() ordinaire, donc basculer le type depth=0 à depth=1
    ne casse pas l'échantillonnage classique ; la contrainte restante est que Metal veut
    des textures au format profondeur dans un tableau typé profondeur — exactement ce que
    le jeu alimente dans un passage d'ombres.
    """
    import struct as st_
    if len(spv) < 24 or st_.unpack_from("<I", spv, 0)[0] != 0x07230203:
        return spv
    mots = list(st_.unpack(f"<{len(spv) // 4}I", spv))
    i, types = 5, {}
    while i < len(mots):
        op, cnt = mots[i] & 0xFFFF, mots[i] >> 16
        if cnt == 0:
            break
        if op == 25 and cnt >= 9:   # OpTypeImage
            rid = mots[i + 1]
            types[rid] = (i, tuple(mots[j] for j in (i + 2, i + 3, i + 5, i + 6, i + 7, i + 8)), mots[i + 4])
        i += cnt
    avec_depth = {clef for _, clef, d in types.values() if d == 1}
    bascules = 0
    donnees = bytearray(spv)
    for rid, (pos, clef, d) in types.items():
        if d == 0 and clef in avec_depth:
            st_.pack_into("<I", donnees, (pos + 4) * 4, 1)
            bascules += 1
    return bytes(donnees) if bascules else spv



def work(args):
    st, out = args
    base = os.path.join(out, st.hash)
    try:
        src, em = glsl.translate(st)
    except glsl.Unsupported as e:
        return st, "unsupported", str(e)
    gl = f"{base}.{STAGE_EXT[st.kind]}.glsl"
    open(gl, "w", encoding="utf-8", newline="\n").write(src)
    spv = base + ".spv"
    r = subprocess.run([GLSLANG, "-V", "--target-env", "vulkan1.3", "-S", STAGE_EXT[st.kind], gl, "-o", spv],
                       capture_output=True, text=True)
    if r.returncode:
        msg = (r.stdout + r.stderr).strip().splitlines()
        err = next((l for l in msg if "ERROR" in l), msg[-1] if msg else "?")
        return st, "glslang", err[:300]
    open(base + ".meta", "w", encoding="utf-8", newline="\n").write(glsl.metadata(em))
    brut = open(spv, "rb").read()
    corrige = harmonise_types_image_profondeur(brut)
    if corrige != brut:
        open(spv, "wb").write(corrige)
    return st, "ok", "; ".join(sorted(set(em.warn)))[:200]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dump", default=os.path.join(HERE, "..", "build", "full", "shaders"))
    ap.add_argument("--out", default=os.path.join(HERE, "..", "build", "full", "shader_cache"))
    ap.add_argument("-j", type=int, default=os.cpu_count())
    ap.add_argument("--only")
    ap.add_argument("--kinds", default="vert,frag,comp")
    ap.add_argument("--nouveaux", action="store_true",
                    help="ne traduit que les étages sans SPIR-V (vidés en jeu depuis la dernière traduction)")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    stages = [s for s in nvshader.load_dump(a.dump) if s.kind in a.kinds.split(",")]
    if a.only:
        stages = [s for s in stages if s.hash.startswith(a.only) or s.name == a.only]
    if a.nouveaux:
        stages = [s for s in stages if not os.path.exists(os.path.join(a.out, s.hash + ".spv"))]
    res = collections.Counter()
    reasons = collections.Counter()
    by_kind = collections.Counter()
    ex = {}
    with cf.ThreadPoolExecutor(a.j) as pool:
        for st, status, msg in pool.map(work, [(s, a.out) for s in stages]):
            res[status] += 1
            by_kind[(st.kind, status)] += 1
            if status != "ok":
                key = msg.split("(")[0][:90] if status == "unsupported" else msg[:120]
                reasons[(status, key)] += 1
                ex.setdefault((status, key), st.name)
            elif msg and a.only:
                print("warnings:", msg)
    print(f"{len(stages)} stages: " + ", ".join(f"{k} {v}" for k, v in res.items()))
    print("by type: " + ", ".join(f"{k}/{s} {v}" for (k, s), v in sorted(by_kind.items())))
    for (status, key), n in reasons.most_common(40):
        print(f"  {n:4d}  [{status}] {key}   (ex. {ex[(status, key)]})")


if __name__ == "__main__":
    main()
