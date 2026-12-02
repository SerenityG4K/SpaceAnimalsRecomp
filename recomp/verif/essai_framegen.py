#!/usr/bin/env python3
"""Vérifie la cadence, les ressources et l'INI. --vulkan vérifie aussi les pixels."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
RUNTIME = HERE.parent / "runtime"
OS = RUNTIME / "os"
MODES = ("off", "auto", "2x", "3x", "4x")


def build(compiler, main, binary, extra, libs):
    cmd = [compiler, "-std=c++17", "-O2", *("-I" + str(p) for p in (RUNTIME, OS, RUNTIME / "third_party")),
           str(HERE / main), str(OS / "framegen_vk.cpp"), *(str(OS / p) for p in extra), "-o", str(binary), *libs]
    result = subprocess.run(cmd, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if not result.returncode:
        return 0
    print(result.stdout, end="")
    if any(f"cannot find -l{lib}" in result.stdout for lib in ("vulkan", "vulkan-1")):
        print("Missing prerequisite | Vulkan loader development library")
        return 2
    return 1


def config_cases(binary, directory):
    config = directory / "recomp.ini"
    env = os.environ.copy()
    env.pop("RECOMP_FRAME_GENERATION", None)
    subprocess.run([binary, "off"], env=env, check=True)
    if "frame_generation = off" not in config.read_text(encoding="utf-8"):
        raise AssertionError("fresh config must document the default")
    config.write_text("refresh_rate = 60\n", encoding="utf-8")
    subprocess.run([binary, "off"], env=env, check=True)
    if "frame_generation = off" not in config.read_text(encoding="utf-8"):
        raise AssertionError("legacy config must discover the new key")
    for value in (*MODES, "invalid"):
        config.write_text(f"frame_generation = {value}\n", encoding="utf-8")
        expected = value if value in MODES else "off"
        subprocess.run([binary, expected, "--config", config], env=env, check=True)
    config.write_text("frame_generation = 2x\n", encoding="utf-8")
    env["RECOMP_FRAME_GENERATION"] = "4x"
    subprocess.run([binary, "4x", "--config", config], env=env, check=True)
    env["RECOMP_FRAME_GENERATION"] = "invalid"
    subprocess.run([binary, "2x", "--config", config], env=env, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vulkan", action="store_true", help="exécute aussi les passes sur Vulkan")
    parser.add_argument("--cxx", default=os.environ.get("CXX", "g++"))
    args = parser.parse_args()
    compiler = shutil.which(args.cxx)
    if not compiler:
        print("Missing prerequisite | host C++ compiler")
        return 2
    with tempfile.TemporaryDirectory(prefix="recomp-framegen-") as temp:
        directory = Path(temp)
        binary = directory / ("framegen-test.exe" if os.name == "nt" else "framegen-test")
        result = build(compiler, "framegen_test.cpp", binary, ("settings.cpp", "settings_ecrire.cpp"), [])
        if result:
            return result
        try:
            subprocess.run([binary], check=True)
            config_cases(binary, directory)
        except (subprocess.CalledProcessError, AssertionError) as error:
            print(f"FAIL {error}")
            return 1
        if args.vulkan:
            lib = "-lvulkan-1" if os.name == "nt" else "-lvulkan"
            result = build(compiler, "framegen_vulkan.cpp", binary, (), [lib])
            if result:
                return result
            return subprocess.run([binary]).returncode
    return 0


if __name__ == "__main__":
    sys.exit(main())
