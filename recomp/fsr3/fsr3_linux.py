#!/usr/bin/env python3
"""FSR 3.1 d'AMD pour Linux (2026-12-01) : construit amd_fidelityfx_vk.so sur le PC du joueur, depuis les sources
officielles du SDK FidelityFX 1.1.4 (licence MIT), avec les outils du paquet (zig, glslang). Étape « fsr3 » de
preparer.py ; le jeu la charge quand aucune bibliothèque FSR 4 n'est choisie (runtime/os/fsr.cpp).

AMD ne publie le FSR que pour Windows. Le SDK 1.1.4 est le dernier dont le code source contient le FSR 3.1 et son
backend Vulkan (le SDK 2.x ne fournit plus que des DLL signées). Sous Linux il manque :
  * l'outil de compilation des shaders d'AMD (FidelityFX_SC.exe, Windows seulement) : fsr3_shaders.py le remplace ;
  * quelques fonctions de Windows et l'export des fonctions de l'API : ffx_linux_compat.h ;
  * ffx-api/src/ffx_provider.cpp (inclut Direct3D 12) : ffx_provider_linux.cpp, le FSR 3.1 seul ;
  * huit fonctions Vulkan appelées directement (la DLL d'AMD est liée à vulkan-1.lib) : ffx_vk_loader_linux.cpp.
Et quelques corrections du code d'AMD, faites sur une copie (CORRECTIONS ci-dessous).

  python fsr3_linux.py --sortie <dossier du .so> --cache <dossier de travail> [-j N]

Lignes « @progres x » et « @info texte » pour le launcher (preparer.py les transmet).
"""
import argparse
import concurrent.futures as cf
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tarfile

sys.dont_write_bytecode = True   # (pas de __pycache__ dans les sources : lecture seule dans l'AppImage)
ICI = os.path.dirname(os.path.abspath(__file__))
RECOMP = os.path.dirname(ICI)
sys.path.insert(0, RECOMP)
sys.path.insert(0, ICI)
import plateforme  # noqa: E402
import fsr3_shaders  # noqa: E402

ARCHIVE_URL = "https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/archive/refs/tags/v1.1.4.tar.gz"
ARCHIVE_SHA256 = "25c46398a656150397597f78d44bf7cb445e9e177dd116b309bbfdf50d50cc9f"
ARCHIVE_NOM = "FidelityFX-SDK-1.1.4.tar.gz"
RACINE_ARCHIVE = "FidelityFX-SDK-1.1.4/"
# parties de l'archive (198 Mo) qui servent : ≈ 18 Mo
GARDER = ("ffx-api/", "sdk/include/", "sdk/src/", "LICENSE.txt")

CORRECTIONS = [
    # littéral 64 bits de MSVC
    (("ffx-api", "src", "ffx_provider_fsr3upscale.cpp"), "CA1Eui64", "CA1Eull"),
    # contexte opaque : wchar_t fait 4 octets sous Linux (2 sous Windows) ; les noms des passes et des ressources du
    # contexte privé dépassent les 512 Ko prévus (static_assert de ffx_fsr3upscaler.cpp)
    (("sdk", "include", "FidelityFX", "host", "ffx_types.h"), "#define FFX_SDK_DEFAULT_CONTEXT_SIZE (1024 * 128)",
     "#define FFX_SDK_DEFAULT_CONTEXT_SIZE (1024 * 256)"),
    # vkGetBufferMemoryRequirements2KHR : nul quand le jeu n'a pas activé VK_KHR_get_memory_requirements2 (le code
    # d'AMD vérifie seulement que le pilote la propose), puis appelé sans vérification à la création du contexte : la
    # même fonction, dans Vulkan depuis la 1.1, sous son nom sans KHR
    (("sdk", "src", "backends", "vk", "ffx_vk.cpp"),
     'backendContext->vkFunctionTable.vkGetBufferMemoryRequirements2KHR = (PFN_vkGetBufferMemoryRequirements2KHR)'
     'vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkGetBufferMemoryRequirements2KHR");',
     'backendContext->vkFunctionTable.vkGetBufferMemoryRequirements2KHR = (PFN_vkGetBufferMemoryRequirements2KHR)'
     'vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkGetBufferMemoryRequirements2KHR");\n'
     '        if (!backendContext->vkFunctionTable.vkGetBufferMemoryRequirements2KHR)\n'
     '            backendContext->vkFunctionTable.vkGetBufferMemoryRequirements2KHR = (PFN_vkGetBufferMemoryRequirements2KHR)'
     'vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkGetBufferMemoryRequirements2");'),
    # mémoire de travail du backend : découpée en tableaux alignés sur 4 octets seulement. clang (pas MSVC) suppose ces
    # structures alignées sur 16 et y écrit par movdqa : faute à la création du contexte. Début de la découpe aligné sur
    # 64 (64 octets de plus réservés) ; chaque tableau aussi (ALIGNEMENT plus bas)
    (("sdk", "src", "backends", "vk", "ffx_vk.cpp"),
     "uint8_t* pMem = (uint8_t*)((BackendContext_VK*)(backendContext + 1));",
     "uint8_t* pMem = (uint8_t*)FFX_ALIGN_UP((uintptr_t)(backendContext + 1), (uintptr_t)64);"),
    (("sdk", "src", "backends", "vk", "ffx_vk.cpp"),
     "return FFX_ALIGN_UP(sizeof(BackendContext_VK) + extensionPropArraySize",
     "return FFX_ALIGN_UP(sizeof(BackendContext_VK) + 64 + extensionPropArraySize"),
]
# chaque tableau de la mémoire de travail du backend aligné sur 64 octets : 12 lignes (taille et découpe)
ALIGNEMENT = (("sdk", "src", "backends", "vk", "ffx_vk.cpp"),
              r"(ArraySize\s*=\s*FFX_ALIGN_UP\(.*), sizeof\(uint32_t\)\);", r"\1, 64);", 12)


class Echec(Exception):
    pass


def dire(ligne):
    print(ligne, flush=True)


def empreinte(chemin):
    h = hashlib.sha256()
    with open(chemin, "rb") as f:
        for b in iter(lambda: f.read(1 << 22), b""):
            h.update(b)
    return h.hexdigest()


def archive(cache):
    """L'archive du SDK 1.1.4, téléchargée une fois depuis GitHub (dépôt d'AMD), SHA-256 vérifié."""
    chemin = os.path.join(cache, ARCHIVE_NOM)
    if os.path.exists(chemin) and empreinte(chemin) == ARCHIVE_SHA256:
        dire(f"FidelityFX SDK 1.1.4: archive already there, SHA-256 verified ({chemin})")
        return chemin
    import importlib.util
    spec = importlib.util.spec_from_file_location("outils_fsr3", os.path.join(RECOMP, "launcher", "outils.py"))
    outils = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(outils)
    dire("@info FidelityFX SDK 1.1.4 (198 MB)")
    dire(f"FidelityFX SDK 1.1.4: download {ARCHIVE_URL}")
    try:
        outils.telecharger(ARCHIVE_URL, chemin)
    except SystemExit as e:   # (RECOMP_OUTILS_SANS_RESEAU)
        raise Echec(str(e))
    except OSError as e:
        raise Echec(f"download failed ({e})")
    h = empreinte(chemin)
    if h != ARCHIVE_SHA256:
        os.remove(chemin)
        raise Echec(f"SHA-256 of the FidelityFX SDK archive differs: {h} (expected {ARCHIVE_SHA256}): deleted")
    dire(f"FidelityFX SDK 1.1.4: SHA-256 verified ({h})")
    return chemin


def extraire(chemin, dest):
    """Les seules parties utiles de l'archive, sans chemin absolu ni « .. »."""
    if os.path.isdir(dest):
        shutil.rmtree(dest)
    os.makedirs(dest)
    racine = os.path.abspath(dest)
    with tarfile.open(chemin) as t:
        for m in t.getmembers():
            if not m.name.startswith(RACINE_ARCHIVE):
                continue
            rel = m.name[len(RACINE_ARCHIVE):]
            if not rel.startswith(GARDER) or not (m.isfile() or m.isdir()):
                continue
            cible = os.path.abspath(os.path.join(dest, rel))
            if not cible.startswith(racine + os.sep):
                raise Echec(f"unexpected path in the archive: {m.name}")
            if m.isdir():
                os.makedirs(cible, exist_ok=True)
                continue
            os.makedirs(os.path.dirname(cible), exist_ok=True)
            with t.extractfile(m) as src, open(cible, "wb") as out:
                shutil.copyfileobj(src, out)


def corriger(sdk):
    for chemin, avant, apres in CORRECTIONS:
        f = os.path.join(sdk, *chemin)
        t = open(f, encoding="utf-8", errors="surrogateescape").read()
        if t.count(avant) != 1:
            raise Echec(f"patch not found in {os.path.relpath(f, sdk)}: {avant[:60]}")
        open(f, "w", encoding="utf-8", errors="surrogateescape").write(t.replace(avant, apres))
    chemin, motif, remplacement, attendu = ALIGNEMENT
    f = os.path.join(sdk, *chemin)
    t = open(f, encoding="utf-8", errors="surrogateescape").read()
    t, n = re.subn(motif, remplacement, t)
    if n != attendu:
        raise Echec(f"alignment patch: {n} lines changed instead of {attendu}")
    open(f, "w", encoding="utf-8", errors="surrogateescape").write(t)
    # ffx_provider.h inclut <FidelityFx/host/ffx_types.h> (casse : Windows ne la distingue pas) : lien vers FidelityFX
    casse = os.path.join(sdk, "casse")
    os.makedirs(casse, exist_ok=True)
    lien = os.path.join(casse, "FidelityFx")
    if os.path.lexists(lien):
        os.remove(lien)
    os.symlink(os.path.join(sdk, "sdk", "include", "FidelityFX"), lien)


def compiler(sdk, gen, objets, fils):
    cxx = plateforme.zig_cxx()
    S = lambda *p: os.path.join(sdk, *p)
    sources = [
        S("ffx-api", "src", "ffx_api.cpp"),
        S("ffx-api", "src", "backends.cpp"),
        S("ffx-api", "src", "validation.cpp"),
        S("ffx-api", "src", "ffx_provider_fsr3upscale.cpp"),
        os.path.join(ICI, "ffx_provider_linux.cpp"),
        S("sdk", "src", "backends", "vk", "ffx_vk.cpp"),
        S("sdk", "src", "backends", "shared", "ffx_shader_blobs.cpp"),
        S("sdk", "src", "backends", "shared", "blob_accessors", "ffx_fsr3upscaler_shaderblobs.cpp"),
        S("sdk", "src", "components", "fsr3upscaler", "ffx_fsr3upscaler.cpp"),
        S("sdk", "src", "shared", "ffx_assert.cpp"),
        S("sdk", "src", "shared", "ffx_message.cpp"),
        S("sdk", "src", "shared", "ffx_object_management.cpp"),
        S("sdk", "src", "shared", "ffx_breadcrumbs_list.cpp"),
        os.path.join(ICI, "ffx_vk_loader_linux.cpp"),
    ]
    drapeaux = [*plateforme.cible_linux(cxx), "-std=c++17", "-O2", "-fPIC", "-fvisibility=hidden", "-g0",
                "-DFFX_BACKEND_VK", "-DFFX_FSR3UPSCALER", "-DFFX_GCC", "-DNDEBUG", "-w",
                "-include", os.path.join(ICI, "ffx_linux_compat.h"),
                "-I" + S("sdk", "include"), "-I" + S("ffx-api", "include"), "-I" + S("ffx-api", "src"),
                "-I" + S("sdk", "src", "components"), "-I" + S("sdk", "src", "backends", "shared"),
                "-I" + S("sdk", "src", "shared"), "-I" + S("sdk", "src"), "-I" + os.path.join(sdk, "casse"),
                "-I" + gen, "-I" + os.path.join(RECOMP, "runtime", "third_party")]   # (en-têtes Vulkan du projet)
    os.makedirs(objets, exist_ok=True)

    def un(src):
        obj = os.path.join(objets, os.path.basename(src) + ".o")
        r = subprocess.run([cxx, *drapeaux, "-c", src, "-o", obj], capture_output=True, text=True)
        return src, obj, r.returncode, r.stdout + r.stderr

    faits = 0
    with cf.ThreadPoolExecutor(max(1, min(fils, len(sources)))) as ex:
        res = []
        for r in ex.map(un, sources):
            res.append(r)
            faits += 1
            dire(f"@progres {0.45 + 0.45 * faits / len(sources):.3f}")
    erreurs = [(s, e) for s, _, rc, e in res if rc]
    for s, e in erreurs:
        dire(f"compile error: {os.path.basename(s)}")
        dire("\n".join(l for l in e.splitlines() if "error" in l)[:4000])
    if erreurs:
        raise Echec(f"{len(erreurs)} FSR 3.1 source file(s) did not compile (see the log)")
    so = os.path.join(objets, "amd_fidelityfx_vk.so")
    r = subprocess.run([cxx, *plateforme.cible_linux(cxx), "-shared", "-o", so, *[o for _, o, _, _ in res],
                        "-Wl,--no-undefined", "-lm"], capture_output=True, text=True)
    if r.returncode:
        dire(r.stdout + r.stderr[-4000:])
        raise Echec("the FSR 3.1 library did not link (see the log)")
    return so


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sortie", required=True, help="dossier où poser amd_fidelityfx_vk.so (build/full/fsr)")
    ap.add_argument("--cache", required=True, help="archive du SDK et dossier de travail")
    ap.add_argument("-j", type=int, default=os.cpu_count() or 4)
    a = ap.parse_args()
    a.sortie, a.cache = os.path.abspath(a.sortie), os.path.abspath(a.cache)   # (lien symbolique de corriger)
    if not plateforme.LINUX:
        dire("FSR 3.1 library: Linux only (Windows uses AMD's signed libraries)")
        return 0
    try:
        glslang = plateforme.glslang()
        if not glslang:
            raise Echec("glslang not found (outils/glslang)")
        os.makedirs(a.cache, exist_ok=True)
        chemin = archive(a.cache)
        dire("@progres 0.05")
        travail = os.path.join(a.cache, "travail")
        sdk = os.path.join(travail, "sdk")
        extraire(chemin, sdk)
        corriger(sdk)
        dire("@progres 0.1")
        dire("@info FSR 3.1 shaders")
        gen = os.path.join(travail, "shaders")
        fsr3_shaders.generer(sdk, glslang, gen, a.j, lambda x: dire(f"@progres {0.1 + 0.35 * x:.3f}"))
        dire("@info FSR 3.1 library")
        so = compiler(sdk, gen, os.path.join(travail, "objets"), a.j)
        os.makedirs(a.sortie, exist_ok=True)
        # copie puis renommage : un jeu ouvert qui a l'ancienne bibliothèque chargée garde son fichier intact
        dest = os.path.join(a.sortie, "amd_fidelityfx_vk.so")
        shutil.copy2(so, dest + ".tmp")
        os.replace(dest + ".tmp", dest)
        shutil.copy2(os.path.join(sdk, "LICENSE.txt"), os.path.join(a.sortie, "AMD-FidelityFX-SDK-1.1.4-LICENSE.txt"))
        shutil.rmtree(travail, ignore_errors=True)   # (l'archive reste : une reconstruction ne la retélécharge pas)
        dire(f"FSR 3.1 library built: {dest} ({os.path.getsize(dest) / 1e6:.1f} MB, FidelityFX SDK 1.1.4)")
        dire("@progres 1")
    except (Echec, OSError, subprocess.SubprocessError) as e:
        dire(f"@erreur {e}")
        return 1
    except SystemExit as e:   # (glslang : échec d'un shader, fsr3_shaders.compiler)
        dire(f"@erreur {e}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
