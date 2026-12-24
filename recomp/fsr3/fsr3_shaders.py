#!/usr/bin/env python3
"""Shaders du FSR 3.1 (SDK FidelityFX 1.1.4 d'AMD) pour Vulkan, sans FidelityFX_SC.exe (outil Windows seulement).

Compile chaque passe GLSL de sdk/src/backends/vk/shaders/fsr3upscaler avec glslang, pour toutes les combinaisons
d'options (comme CMakeCompileFSR3UpscalerShaders.txt), et écrit les en-têtes <passe>[_wave64][_16bit]_permutations.h
que lit sdk/src/backends/shared/blob_accessors/ffx_fsr3upscaler_shaderblobs.cpp : même format que FidelityFX_SC
(glsl_compiler.cpp, ffx_sc.cpp) : union de clé, table d'indirection, tableau des permutations distinctes avec leurs
données de réflexion (noms, liaisons, nombres, ensembles), lues ici directement dans le SPIR-V.

  python fsr3_shaders.py <racine du SDK> <glslang> <dossier de sortie> [-j N]
"""
import argparse
import concurrent.futures as cf
import hashlib
import itertools
import os
import struct
import subprocess
import sys
import tempfile

BASE = ["-DFFX_GPU=1", "-DFFX_GLSL=1",
        "-DFFX_FSR3UPSCALER_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF=0",
        "-DFFX_FSR3UPSCALER_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF=0",
        "-DFFX_FSR3UPSCALER_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF=1",
        "-DFFX_FSR3UPSCALER_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0",
        "-DFFX_FSR3UPSCALER_OPTION_UPSAMPLE_USE_LANCZOS_TYPE=2"]
# options à deux valeurs, dans l'ordre des bits de la clé (le code d'AMD remplit la clé champ par champ, par nom)
OPTIONS = ["FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE",
           "FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT",
           "FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS",
           "FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS",
           "FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH",
           "FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING"]
# variantes : GLSL ne distingue pas wave32 et wave64 (seul HLSL a [WaveSize(64)]) ; 16 bits = FFX_HALF=1
VARIANTES = [("", 0), ("_wave64", 0), ("_16bit", 1), ("_wave64_16bit", 1)]


# ---------------------------------------------------------------- réflexion SPIR-V (comme SPIRV-Reflect)
def reflexion(spv):
    mots = struct.unpack("<%dI" % (len(spv) // 4), spv)
    noms, deco, membres_nw, types, ptrs, consts, variables = {}, {}, {}, {}, {}, {}, []
    i = 5
    while i < len(mots):
        n, op = mots[i] >> 16, mots[i] & 0xFFFF
        a = mots[i + 1:i + n]
        if op == 5:  # OpName
            noms[a[0]] = bytes(struct.pack("<%dI" % (n - 2), *a[1:])).split(b"\0")[0].decode()
        elif op == 71:  # OpDecorate
            deco.setdefault(a[0], {})[a[1]] = a[2] if len(a) > 2 else True
        elif op == 72 and a[2] == 24:  # OpMemberDecorate NonWritable
            membres_nw.setdefault(a[0], set()).add(a[1])
        elif op == 25:  # OpTypeImage : résultat, type, dim, profondeur, tableau, ms, échantillonné
            types[a[0]] = ("image", a[2], a[6])
        elif op == 26:
            types[a[0]] = ("sampler",)
        elif op == 27:
            types[a[0]] = ("sampled_image",)
        elif op == 28:
            types[a[0]] = ("array", a[1], a[2])
        elif op == 29:
            types[a[0]] = ("runtime_array", a[1])
        elif op == 30:
            types[a[0]] = ("struct", len(a) - 1)
        elif op == 32:
            ptrs[a[0]] = (a[1], a[2])
        elif op == 43:
            consts[a[1]] = a[2]
        elif op == 5341:
            types[a[0]] = ("accel",)
        elif op == 59:  # OpVariable : type, résultat, classe
            variables.append((a[0], a[1], a[2]))
        i += n
    res = {k: [] for k in ("CBV", "TextureSRV", "TextureUAV", "BufferSRV", "BufferUAV", "Sampler", "RTAccelerationStructure")}
    for t_ptr, var, classe in variables:
        d = deco.get(var, {})
        if 33 not in d:   # pas de Binding : pas une ressource
            continue
        t = ptrs[t_ptr][1]
        compte = 1
        while types.get(t, ("?",))[0] in ("array", "runtime_array"):
            ty = types[t]
            compte = compte * consts[ty[2]] if ty[0] == "array" else 0
            t = ty[1]
        ty = types.get(t, ("?",))
        info = (noms.get(var, ""), d[33], compte, d.get(34, 0))
        if ty[0] == "struct":
            bloc = deco.get(t, {})
            if classe == 2 and 2 in bloc:          # Uniform + Block : tampon de constantes
                res["CBV"].append(info)
            elif classe == 12 or (classe == 2 and 3 in bloc):   # tampon de stockage
                lecture = 24 in d or len(membres_nw.get(t, ())) == ty[1]
                res["BufferSRV" if lecture else "BufferUAV"].append(info)
            else:
                raise SystemExit(f"type de ressource inconnu : {info}")
        elif ty[0] == "image" and ty[1] != 5:     # (dim 5 : tampon de texels, non géré, comme FidelityFX_SC)
            res["TextureSRV" if ty[2] == 1 else "TextureUAV"].append(info)
        elif ty[0] == "sampler":
            res["Sampler"].append(info)
        elif ty[0] == "accel":
            res["RTAccelerationStructure"].append(info)
        else:
            raise SystemExit(f"type de ressource non géré : {info} {ty}")
    for k in res:
        res[k].sort(key=lambda r: (r[3], r[1]))
    return res


# ---------------------------------------------------------------- compilation
def compiler(glslang, source, defs, inc, tmp):
    sortie = os.path.join(tmp, hashlib.md5(("|".join(defs) + source).encode()).hexdigest() + ".spv")
    cmd = [glslang, "-V", "--target-env", "vulkan1.2", "-S", "comp", "-Os", *BASE, *defs,
           *("-I" + d for d in inc), "-o", sortie, source]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit(f"glslang : échec pour {os.path.basename(source)} {defs}\n{r.stdout}{r.stderr}")
    with open(sortie, "rb") as f:
        return f.read()


def ecrire_entete(chemin, nom, perms):
    """perms : {clé: spv}. Écrit <nom>_permutations.h au format de FidelityFX_SC."""
    uniques, index_de, cle_index = [], {}, {}
    for cle in sorted(perms):
        h = hashlib.md5(perms[cle]).hexdigest()
        if h not in index_de:
            index_de[h] = len(uniques)
            uniques.append((h, perms[cle]))
        cle_index[cle] = index_de[h]
    o = [f"// {nom}_permutations.h : écrit par fsr3_shaders.py (à la place de FidelityFX_SC), d'après le SDK FidelityFX 1.1.4.\n",
         "#pragma once\n#include <stdint.h>\n\n"]
    for h, spv in uniques:
        pn = f"{nom}_{h}"
        r = reflexion(spv)
        o.append(f"static const uint32_t g_{pn}_size = {len(spv)};\n\nstatic const unsigned char g_{pn}_data[] = {{\n")
        o.append(",\n".join(",".join(f"0x{b:02x}" for b in spv[i:i + 16]) for i in range(0, len(spv), 16)))
        o.append("\n};\n\n")
        for k, liste in r.items():
            if not liste:
                continue
            o.append(f"static const char* g_{pn}_{k}ResourceNames[] = {{ " + "".join(f' "{n}",' for n, *_ in liste) + " };\n")
            o.append(f"static const uint32_t g_{pn}_{k}ResourceBindings[] = {{ " + "".join(f" {b}," for _, b, _, _ in liste) + " };\n")
            o.append(f"static const uint32_t g_{pn}_{k}ResourceCounts[] = {{ " + "".join(f" {c}," for _, _, c, _ in liste) + " };\n")
            o.append(f"static const uint32_t g_{pn}_{k}ResourceSets[] = {{ " + "".join(f" {s}," for *_, s in liste) + " };\n\n")
    o.append(f"typedef union {nom}_PermutationKey {{\n    struct {{\n")
    o.extend(f"        uint32_t {opt} : 1;\n" for opt in OPTIONS)
    o.append(f"    }};\n    uint32_t index;\n}} {nom}_PermutationKey;\n\n")
    o.append(f"typedef struct {nom}_PermutationInfo {{\n    const uint32_t       blobSize;\n    const unsigned char* blobData;\n")
    for champ, k in (("constantBuffer", "numConstantBuffers"), ("srvTexture", "numSRVTextures"), ("uavTexture", "numUAVTextures"),
                     ("srvBuffer", "numSRVBuffers"), ("uavBuffer", "numUAVBuffers"), ("sampler", "numSamplers"),
                     ("rtAccelerationStructure", "numRTAccelerationStructures")):
        o.append(f"\n    const uint32_t  {k};\n    const char**    {champ}Names;\n    const uint32_t* {champ}Bindings;\n"
                 f"    const uint32_t* {champ}Counts;\n    const uint32_t* {champ}Spaces;\n")
    o.append(f"}} {nom}_PermutationInfo;\n\n")
    o.append(f"static const uint32_t g_{nom}_IndirectionTable[] = {{\n")
    o.extend(f"    {cle_index.get(c, 0)},\n" for c in range(1 << len(OPTIONS)))
    o.append("};\n\n")
    o.append(f"static const {nom}_PermutationInfo g_{nom}_PermutationInfo[] = {{\n")
    for h, spv in uniques:
        pn = f"{nom}_{h}"
        r = reflexion(spv)
        champs = []
        for k in ("CBV", "TextureSRV", "TextureUAV", "BufferSRV", "BufferUAV", "Sampler", "RTAccelerationStructure"):
            if r[k]:
                champs.append(f"{len(r[k])}, g_{pn}_{k}ResourceNames, g_{pn}_{k}ResourceBindings, g_{pn}_{k}ResourceCounts, "
                              f"g_{pn}_{k}ResourceSets")
            else:
                champs.append("0, 0, 0, 0, 0")
        o.append(f"    {{ g_{pn}_size, g_{pn}_data, " + ", ".join(champs) + " },\n")
    o.append("};\n")
    with open(chemin, "w", encoding="utf-8") as f:
        f.write("".join(o))
    return len(uniques)


def generer(sdk, glslang, sortie, fils, progres=None):
    """Compile toutes les permutations et écrit les en-têtes dans `sortie`. `progres(x)`, x de 0 à 1 : avancement."""
    gpu = os.path.join(sdk, "sdk", "include", "FidelityFX", "gpu")
    passes_dir = os.path.join(sdk, "sdk", "src", "backends", "vk", "shaders", "fsr3upscaler")
    inc = [gpu, os.path.join(gpu, "fsr3upscaler")]
    os.makedirs(sortie, exist_ok=True)
    passes = sorted(f for f in os.listdir(passes_dir) if f.endswith(".glsl"))
    with tempfile.TemporaryDirectory() as tmp, cf.ThreadPoolExecutor(max(1, fils)) as ex:
        travaux = {}
        for p in passes:
            for half in (0, 1):
                for bits in itertools.product((0, 1), repeat=len(OPTIONS)):
                    cle = sum(b << i for i, b in enumerate(bits))
                    defs = [f"-D{o}={b}" for o, b in zip(OPTIONS, bits)] + [f"-DFFX_HALF={half}"]
                    travaux[(p, half, cle)] = ex.submit(compiler, glslang, os.path.join(passes_dir, p), defs, inc, tmp)
        total = 0
        for i, p in enumerate(passes):
            base = p[:-5]
            for suffixe, half in VARIANTES:
                perms = {cle: travaux[(p, half, cle)].result() for cle in range(1 << len(OPTIONS))}
                nom = base + suffixe
                n = ecrire_entete(os.path.join(sortie, nom + "_permutations.h"), nom, perms)
                total += n
            print(f"FSR 3.1 shaders: {base}, {n} distinct shader(s) per variant", flush=True)
            if progres:
                progres((i + 1) / len(passes))
    print(f"FSR 3.1 shaders: {len(passes)} passes, {total} shaders written", flush=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("sdk")
    ap.add_argument("glslang")
    ap.add_argument("sortie")
    ap.add_argument("-j", type=int, default=os.cpu_count() or 4)
    a = ap.parse_args()
    generer(a.sdk, a.glslang, a.sortie, a.j)


if __name__ == "__main__":
    main()
