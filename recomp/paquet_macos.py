#!/usr/bin/env python3
"""Gate 5 — macOS self-contained packaging route.

Assemble SpaceAnimalsRecomp.app with bundle-relative library installs: the executable plus SDL3 and
MoltenVK in Contents/Frameworks, install names rewritten to @rpath, the Homebrew rpath stripped so the
bundle cannot fall back to a system install, and an ad-hoc signature. A launcher (Contents/MacOS/launch)
points SDL_VULKAN_LIBRARY at the bundled MoltenVK (SDL3's own search would otherwise pick Homebrew first)
and runs against LOCAL game data: the NUP-derived work images, manifest and shader cache stay local
("any locally linked game remains local"); set RECOMP_DATA_DIR or run from the build/full directory.

Usage, from recomp/:
    python3 paquet_macos.py [--out ../build/SpaceAnimalsRecomp.app] [--data build/full]

Verified: dyld loads Contents/Frameworks/libSDL3.0.dylib and libMoltenVK.dylib (DYLD_PRINT_LIBRARIES),
the pipeline cache loads from the local shader cache, and frames render with 0 missing shaders.
"""
import argparse
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import plateforme  # noqa: E402

LAUNCHER = """#!/bin/bash
# Self-contained launcher: bundled MoltenVK (SDL3's own search would pick Homebrew first), local game data.
HERE=$(cd "$(dirname "$0")" && pwd)
FRAMEWORKS=$(cd "$HERE/../Frameworks" && pwd)
export SDL_VULKAN_LIBRARY="$FRAMEWORKS/libMoltenVK.dylib"
DATA="${RECOMP_DATA_DIR:-$PWD}"
if [ ! -f "$DATA/manifest.txt" ]; then
  echo "SpaceAnimalsRecomp: no manifest.txt in '$DATA'." >&2
  echo "Run from the game's build/full directory, or set RECOMP_DATA_DIR to it." >&2
  exit 1
fi
# Derived shader cache and shaders are looked up next to the executable; expose the local ones.
[ -d "$DATA/shader_cache" ] && ln -sfn "$DATA/shader_cache" "$HERE/shader_cache"
[ -d "$DATA/shaders" ] && ln -sfn "$DATA/shaders" "$HERE/shaders"
exec "$HERE/recomp_main" --manifest "$DATA/manifest.txt" "$@"
"""

PLIST = """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleExecutable</key><string>launch</string>
  <key>CFBundleIdentifier</key><string>com.fabzter.spaceanimalsrecomp</string>
  <key>CFBundleName</key><string>SpaceAnimalsRecomp</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>1.0</string>
  <key>NSHighResolutionCapable</key><true/>
</dict></plist>
"""


def run(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"command failed: {' '.join(cmd)}\n{r.stderr}")
    return r.stdout


def moltenvk_path():
    e = os.environ.get("RECOMP_MOLTENVK")
    if e and os.path.exists(e):
        return e
    for p in ("/opt/homebrew/opt/molten-vk/lib/libMoltenVK.dylib",
              "/usr/local/opt/molten-vk/lib/libMoltenVK.dylib"):
        if os.path.exists(p):
            return p
    try:
        prefix = subprocess.run(["brew", "--prefix", "molten-vk"],
                                capture_output=True, text=True).stdout.strip()
        p = os.path.join(prefix, "lib", "libMoltenVK.dylib")
        if prefix and os.path.exists(p):
            return p
    except OSError:
        pass
    sys.exit("MoltenVK not found; set RECOMP_MOLTENVK to libMoltenVK.dylib")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=os.path.join(HERE, "..", "build", "SpaceAnimalsRecomp.app"))
    ap.add_argument("--exe", default=os.path.join(HERE, "build", "full", "recomp_main"))
    a = ap.parse_args()
    if not plateforme.DARWIN:
        sys.exit("macOS packaging only")
    app = os.path.abspath(a.out)
    exe = os.path.abspath(a.exe)
    if not os.path.exists(exe):
        sys.exit(f"executable not found: {exe} (run link.py first)")
    # Use the EXACT SDL3 path the executable references (otool -L) so install_name_tool -change
    # matches; plateforme.sdl3() may report a different prefix (/opt/homebrew/lib vs opt/sdl3/lib).
    sdl = None
    for ln in run(["otool", "-L", exe]).splitlines():
        ln = ln.strip()
        if "libSDL3.0.dylib" in ln:
            sdl = ln.split(" (")[0].strip()
            break
    if not sdl:
        _, sdl_lib = plateforme.sdl3()
        sdl = os.path.join(sdl_lib, "libSDL3.0.dylib") if sdl_lib else "/opt/homebrew/opt/sdl3/lib/libSDL3.0.dylib"
    mvk = moltenvk_path()
    if not os.path.exists(sdl):
        sys.exit(f"SDL3 not found: {sdl}")

    macos = os.path.join(app, "Contents", "MacOS")
    fw = os.path.join(app, "Contents", "Frameworks")
    shutil.rmtree(app, ignore_errors=True)
    os.makedirs(macos)
    os.makedirs(fw)
    os.makedirs(os.path.join(app, "Contents", "Resources"))
    shutil.copy(exe, os.path.join(macos, "recomp_main"))
    shutil.copy(sdl, os.path.join(fw, "libSDL3.0.dylib"))
    shutil.copy(mvk, os.path.join(fw, "libMoltenVK.dylib"))
    for f in (os.path.join(macos, "recomp_main"), os.path.join(fw, "libSDL3.0.dylib"),
              os.path.join(fw, "libMoltenVK.dylib")):
        os.chmod(f, 0o755)

    run(["install_name_tool", "-id", "@rpath/libSDL3.0.dylib", os.path.join(fw, "libSDL3.0.dylib")])
    run(["install_name_tool", "-id", "@rpath/libMoltenVK.dylib", os.path.join(fw, "libMoltenVK.dylib")])
    run(["install_name_tool", "-change", sdl, "@rpath/libSDL3.0.dylib", os.path.join(macos, "recomp_main")])
    # strip any absolute Homebrew rpath so only @executable_path-relative Frameworks remain
    rpaths = run(["otool", "-l", os.path.join(macos, "recomp_main")])
    lines = rpaths.splitlines()
    for i, ln in enumerate(lines):
        if "LC_RPATH" in ln:
            for j in range(i, min(i + 4, len(lines))):
                if "path " in lines[j]:
                    p = lines[j].split("path ", 1)[1].split(" (")[0].strip()
                    if p.startswith("/opt/homebrew") or p.startswith("/usr/local"):
                        subprocess.run(["install_name_tool", "-delete_rpath", p,
                                        os.path.join(macos, "recomp_main")], capture_output=True)
    with open(os.path.join(macos, "launch"), "w") as f:
        f.write(LAUNCHER)
    os.chmod(os.path.join(macos, "launch"), 0o755)
    with open(os.path.join(app, "Contents", "Info.plist"), "w") as f:
        f.write(PLIST)
    subprocess.run(["codesign", "--force", "--deep", "-s", "-", app], capture_output=True)
    print(f"bundle: {app}")
    print("run: RECOMP_DATA_DIR=<build/full> " + os.path.join(app, "Contents", "MacOS", "launch"))


if __name__ == "__main__":
    main()