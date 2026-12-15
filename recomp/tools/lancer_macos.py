#!/usr/bin/env python3
"""Lance recomp_main sur macOS via LaunchServices (`open`) pour des minuteries précises.

macOS classe les processus par mode de lancement : seuls ceux spawned par LaunchServices (un .app ouvert via `open`)
obtiennent des minuteries précises ; un lancement direct (binaire depuis un terminal, sous-processus détaché) subit le
regroupement de minuteries / App Nap et le pacing du jeu tombe à ~30 img/s au lieu de 60. Apprentissage de
VoidStrangerRecomp (2026-12-04), vérifié ici : lancement LaunchServices = 60 img/s verrouillées, direct = ~30.

Ce helper emballe recomp_main dans un .app temporaire (script MacOS qui transmet l'environnement RECOMP_*/SDL_* et les
arguments, car `open` ne les transmet pas) puis l'ouvre via LaunchServices. Les autres plateformes : exec direct.
Le paquet autonome (paquet_macos.py) est déjà un .app : le double-clic passe par LaunchServices, donc rien à faire ici.
"""
import os
import shlex
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
FULL = os.path.normpath(os.path.join(HERE, "..", "build", "full"))
BIN = os.path.join(FULL, "recomp_main")

PLIST = """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleExecutable</key><string>run</string>
<key>CFBundleIdentifier</key><string>local.recomp.launch</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleName</key><string>Recomp</string>
<key>NSHighResolutionCapable</key><true/>
</dict></plist>
"""


def main():
    args = sys.argv[1:]
    if sys.platform != "darwin" or not os.path.exists("/usr/bin/open"):
        os.execv(BIN, [BIN] + args)
        return
    app = os.path.join(tempfile.mkdtemp(prefix="recomp-launch."), "Recomp.app")
    os.makedirs(os.path.join(app, "Contents", "MacOS"))
    with open(os.path.join(app, "Contents", "Info.plist"), "w") as f:
        f.write(PLIST)
    env = "".join(f"export {k}={shlex.quote(v)}\n" for k, v in os.environ.items()
                  if k.startswith(("RECOMP_", "SDL_")))
    cmd = " ".join(shlex.quote(a) for a in args)
    run = os.path.join(app, "Contents", "MacOS", "run")
    with open(run, "w") as f:
        f.write("#!/bin/sh\n" + env + f"cd {shlex.quote(FULL)}\nexec ./recomp_main {cmd}\n")
    os.chmod(run, 0o755)
    subprocess.run(["/usr/bin/open", app], check=True)


if __name__ == "__main__":
    main()