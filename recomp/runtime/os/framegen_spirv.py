#!/usr/bin/env python3
"""Compile les passes de génération d’images en SPIR-V embarqué."""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

OS_DIR = os.path.dirname(os.path.abspath(__file__))
RACINE = os.path.dirname(os.path.dirname(OS_DIR))
PASSES = [(f"framegen_{name}.comp", f"FRAMEGEN_{name.upper()}_SPV")
          for name in ("luma", "cut", "flow", "median", "synth")]


def glslang():
    for c in (os.environ.get("RECOMP_GLSLANG"), shutil.which("glslangValidator"), shutil.which("glslang"),
              os.path.join(RACINE, "outils", "glslang", "bin", "glslang.exe")):
        if c and os.path.exists(c):
            return c
    raise SystemExit("glslang introuvable (RECOMP_GLSLANG)")


def main():
    g = glslang()
    lignes = ["// Produit par runtime/os/framegen_spirv.py.",
              "#pragma once", "#include <cstdint>", ""]
    with tempfile.TemporaryDirectory() as tmp:
        for src, nom in PASSES:
            sortie = os.path.join(tmp, src + ".spv")
            r = subprocess.run([g, "-V", "--target-env", "vulkan1.3", "-o", sortie, os.path.join(OS_DIR, src)],
                               capture_output=True, text=True)
            if r.returncode != 0:
                raise SystemExit(f"{src} : échec de glslang\n{r.stdout}{r.stderr}")
            data = open(sortie, "rb").read()
            if len(data) % 4 or data[:4] != b"\x03\x02\x23\x07":
                raise SystemExit(f"{src} : SPIR-V inattendu")
            mots = struct.unpack(f"<{len(data) // 4}I", data)
            lignes.append(f"// {src} : {len(mots)} mots")
            lignes.append(f"static const uint32_t {nom}[] = {{")
            for i in range(0, len(mots), 8):
                lignes.append("    " + ", ".join(f"0x{m:08x}" for m in mots[i:i + 8]) + ",")
            lignes.append("};")
            lignes.append("")
    cible = os.path.join(OS_DIR, "framegen_spirv.h")
    with open(cible, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lignes))
    print(f"écrit : {cible}")


if __name__ == "__main__":
    sys.exit(main())
