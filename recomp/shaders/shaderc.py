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

def recible_types_image_profondeur(spv):
    """Retype en depth=1 la chaîne de types du tableau miroir T2DSH (jeu 2, liaison 9).

    glsl.py route les lectures avec comparaison (sampler2DShadow) vers ce tableau miroir de
    T2D : spirv-cross sous MoltenVK 1.4.2 n'a pas de spvDepthCast et ne déclare depth2d que
    les tableaux dont le type d'image porte depth=1. Sans miroir, le type depth=1 partagé
    avec T2D faisait basculer TOUT le tableau en depth2d — et depth2d::sample() ne rend que
    le canal rouge, splatté en (R,R,R,R) : albedo en gris, normales et PBR cassées.

    La passe retype la variable T2DSH, ses chaînes d'accès et les chargements qui en
    viennent vers le jumeau depth=1 du type d'image ; T2D garde depth=0 (texture2d MSL,
    quatre canaux). OpSampledImage était déjà typé depth=1 par glslang : tout devient
    cohérent. Renvoie le module inchangé si T2DSH n'y est pas déclaré.
    """
    import struct as st_
    if len(spv) < 24 or st_.unpack_from("<I", spv, 0)[0] != 0x07230203:
        return spv
    mots = list(st_.unpack(f"<{len(spv) // 4}I", spv))
    borne = mots[3]
    # instructions : (op, opérandes)
    ins = []
    i = 5
    while i < len(mots):
        op, cnt = mots[i] & 0xFFFF, mots[i] >> 16
        if cnt == 0 or i + cnt > len(mots):
            return spv
        ins.append([op, list(mots[i + 1:i + cnt])])
        i += cnt
    # variable décorée set=2, binding=9
    cible = None
    deco_set, deco_bind = {}, {}
    for op, ops in ins:
        if op == 71 and len(ops) >= 3:
            if ops[1] == 34:
                deco_set[ops[0]] = ops[2]
            elif ops[1] == 33:
                deco_bind[ops[0]] = ops[2]
    for v, s in deco_set.items():
        if s == 2 and deco_bind.get(v) == 9:
            cible = v
            break
    if cible is None:
        return spv
    # chaîne de types de la variable : ptrA -> tableau runtime -> image depth=0
    ptr_de, rta_de, img_de = {}, {}, {}
    variables = {}
    for op, ops in ins:
        if op == 32 and len(ops) >= 3:
            ptr_de[ops[0]] = (ops[1], ops[2])
        elif op == 29 and len(ops) >= 2:
            rta_de[ops[0]] = ops[1]
        elif op == 25 and len(ops) >= 8:
            img_de[ops[0]] = list(ops)
        elif op == 59 and len(ops) >= 3:
            variables[ops[1]] = ops[0]
    ptrA = variables.get(cible)
    if ptrA is None or ptrA not in ptr_de:
        return spv
    rta = ptr_de[ptrA][1]
    img0 = rta_de.get(rta)
    if img0 is None or img0 not in img_de:
        return spv
    ops0 = img_de[img0]
    # déjà reciblé (ou émis depth=1) : rien à faire — une seconde passe allouerait un
    # OpTypeImage depth=1 en double, interdit par la règle SPIR-V 2.16.1
    if ops0[3] == 1:
        return spv
    # jumeau depth=1 du type d'image (glslang l'émet déjà pour OpTypeSampledImage) :
    # mêmes opérandes sauf le champ depth (ops[3])
    img1 = None
    # comparaison champs à champs : result-type, sampled, dim, depth, arrayed, ms, sampled-flag, format
    for rid, ops in img_de.items():
        if rid != img0 and len(ops) == len(ops0) and ops[1] == ops0[1] and ops[2] == ops0[2] \
                and ops[3] == 1 and ops[4:] == ops0[4:]:
            img1 = rid
            break
    nid = borne

    def frais():
        nonlocal nid
        r = nid
        nid += 1
        return r
    nouveaux = []
    if img1 is None:
        img1 = frais()
        nops = list(ops0)
        nops[0] = img1     # result id
        nops[3] = 1        # depth=1 (champ depth : 4e opérande après result+sampled+dim)
        nouveaux.append([25, nops])
    # types à créer sauf s'ils existent déjà : runtime-array de img1, pointeurs UniformConstant
    stockage = ptr_de[ptrA][0]
    rta1 = None
    for rid, el in rta_de.items():
        if el == img1:
            rta1 = rid
            break
    if rta1 is None:
        rta1 = frais()
        nouveaux.append([29, [rta1, img1]])
    ptrA1 = ptrE1 = None
    for rid, (sc, pe) in ptr_de.items():
        if sc == stockage and pe == rta1:
            ptrA1 = rid
        if sc == stockage and pe == img1:
            ptrE1 = rid
    if ptrA1 is None:
        ptrA1 = frais()
        nouveaux.append([32, [ptrA1, stockage, rta1]])
    if ptrE1 is None:
        ptrE1 = frais()
        nouveaux.append([32, [ptrE1, stockage, img1]])
    # retire la variable cible, calcule le point d'insertion dans le flux nettoyé, insère les
    # types puis la variable juste après eux (jamais de référence de type en avant)
    var_ins = None
    k = len(ins)
    while k > 0:
        k -= 1
        if ins[k][0] == 59 and len(ins[k][1]) >= 3 and ins[k][1][1] == cible:
            var_ins = ins.pop(k)
            break
    if var_ins is None:
        return spv

    def type_ou_constante(op):
        return (17 <= op <= 33) or op == 39 or (41 <= op <= 46) or (48 <= op <= 52)
    insertion = 0
    for k, (op, _) in enumerate(ins):
        if type_ou_constante(op):
            insertion = k + 1
    if not insertion:
        return spv
    ins[insertion:insertion] = nouveaux
    var_ins[1][0] = ptrA1   # la variable est retypée vers le tableau depth=1
    ins.insert(insertion + len(nouveaux), var_ins)
    # chaînes d'accès (OpAccessChain 65, OpInBoundsAccessChain 66) et chargements basés sur la
    # variable : retypés depth=1
    chaines = set()
    for op, ops in ins:
        if op in (65, 66) and len(ops) >= 3 and ops[2] == cible:
            ops[0] = ptrE1
            chaines.add(ops[1])
    for op, ops in ins:
        if op == 61 and len(ops) >= 3 and ops[2] in chaines:
            ops[0] = img1
    # sérialisation
    tete = mots[:5]
    tete[3] = nid
    sortie = list(tete)
    for op, ops in ins:
        sortie.append((len(ops) + 1) << 16 | op)
        sortie.extend(ops)
    return st_.pack(f"<{len(sortie)}I", *sortie)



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
    corrige = recible_types_image_profondeur(brut)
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
