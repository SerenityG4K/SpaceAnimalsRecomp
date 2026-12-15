#!/usr/bin/env python3
"""Local Apple Silicon setup runner. The AppKit app owns the GUI and launches this script."""
import argparse
import hashlib
from importlib import import_module
import json
import os
from pathlib import Path, PurePosixPath
import platform
import re
import signal
import stat
import struct
import subprocess
import sys
import time
import uuid


HOMEBREW = Path("/opt/homebrew")
SYSTEM_PATH = "/usr/bin:/bin:/usr/sbin:/sbin"
CODESIGN = "/usr/bin/codesign"
APPLE_TOOLS = ("clang++", "otool", "install_name_tool")
OWNER_MARKER = ".setup-owner"
OWNER_BYTES = b"com.fabzter.spaceanimalsrecomp.setup/v1\n"
PLAYER_NAME = "SpaceAnimalsRecomp.app"
MAX_TOC = 64 << 20
CANCEL_REQUESTED = False


class Cancelled(Exception):
    pass


def base_environment():
    return {"PATH": f"{HOMEBREW}/opt/sdl3/bin:{HOMEBREW}/bin:{SYSTEM_PATH}",
            "LC_ALL": "en_US.UTF-8", "PYTHONUTF8": "1", "PYTHONNOUSERSITE": "1",
            "PYTHONDONTWRITEBYTECODE": "1", "PYTHONUNBUFFERED": "1"}


def check_cancelled(parent=None):
    if CANCEL_REQUESTED or (parent is not None and os.getppid() != parent):
        raise Cancelled()


def probe(args, data=None):
    check_cancelled()
    try:
        result = subprocess.run(args, input=data, capture_output=True, text=True, errors="replace",
                                timeout=12, env=base_environment())
        if result.returncode == 0:
            return result.stdout.strip() or "OK"
    except (OSError, subprocess.SubprocessError):
        pass
    return ""


def preflight(selected_glslang=None):
    missing = []
    if platform.machine() != "arm64":
        missing.append("Apple Silicon (arm64) Python is required; select an arm64 interpreter, not Rosetta.")
    if sys.version_info < (3, 13):
        missing.append("Python 3.13 or newer is required; select that interpreter or its virtual environment.")
    for name, api in (("capstone", "Cs"), ("lz4.block", "decompress"), ("zstandard", "ZstdDecompressor")):
        try:
            getattr(import_module(name), api)
        except (ImportError, OSError, AttributeError) as exc:
            missing.append(f"Python module {name} could not load ({exc}).")
    developer = probe(["/usr/bin/xcode-select", "-p"])
    xcrun = ["/usr/bin/xcrun", "--no-cache", "--sdk", "macosx"]
    tool_paths = [probe([*xcrun, "--find", tool]) if developer else "" for tool in APPLE_TOOLS]
    sdk = probe([*xcrun, "--show-sdk-path"]) if developer else ""
    clang = tool_paths[0]
    if not (all(p.startswith("/") and os.access(p, os.X_OK) for p in tool_paths)
            and sdk.startswith("/") and Path(sdk).is_dir()
            and "Apple clang" in probe([clang, "--version"])):
        clang = ""
        missing.append("Xcode or Apple Command Line Tools (clang++, macOS SDK, otool, install_name_tool): use Apple's "
                       "Command Line Tools installer or select your installed Xcode.")
    if selected_glslang is not None:
        glslang = str(selected_glslang)
        if not (selected_glslang.is_absolute() and ".." not in selected_glslang.parts
                and not any(c in glslang for c in "\0\r\n")
                and selected_glslang.is_file() and os.access(selected_glslang, os.X_OK)
                and probe(["/usr/bin/lipo", "-verify_arch", "arm64", glslang])
                and re.search(r"^glslang\s+version\s*:", probe([glslang, "--version"]), re.IGNORECASE | re.MULTILINE)):
            missing.append("Selected glslang is missing, not executable, or not an arm64 glslang compiler. "
                           "Choose a working glslang executable or use Homebrew.")
    else:
        glslang = next((str(p) for prefix in (HOMEBREW, HOMEBREW / "opt" / "glslang")
                       for name in ("glslang", "glslangValidator") if (p := prefix / "bin" / name).is_file()
                       and os.access(p, os.X_OK)), "")
        if not glslang or not probe([glslang, "--version"]):
            missing.append("glslang with Vulkan 1.3 support: choose an existing arm64 executable or install "
                           "the arm64 Homebrew glslang formula.")
    sdl = next((p for p in (HOMEBREW / "opt" / "sdl3", HOMEBREW)
                if (p / "include/SDL3/SDL.h").is_file() and (p / "lib/libSDL3.dylib").is_file()), None)
    if (not sdl or not probe(["/usr/bin/lipo", "-verify_arch", "arm64", sdl / "lib/libSDL3.dylib"])
            or (clang and not probe([clang, "-arch", "arm64", "-mcpu=apple-m1", "-std=c++17", "-isysroot", sdk,
                                      "-fsyntax-only", "-I", sdl / "include", "-x", "c++", "-"],
                                     "#include <SDL3/SDL.h>\n#include <vector>\n"))):
        missing.append("SDL3 arm64 headers and library (or working SDK): install the arm64 Homebrew sdl3 formula.")
    molten = HOMEBREW / "opt/molten-vk/lib/libMoltenVK.dylib"
    if not molten.is_file() or not probe(["/usr/bin/lipo", "-verify_arch", "arm64", molten]):
        missing.append("MoltenVK arm64 libMoltenVK.dylib: install the arm64 Homebrew molten-vk formula.")
    if not os.access(CODESIGN, os.X_OK):
        missing.append("The macOS codesign command is required to sign the locally built player.")
    if missing:
        raise ValueError("Prerequisites missing or incompatible:\n• " + "\n• ".join(missing) +
                         "\nSetup does not install anything. See the setup window for manual commands.")
    # Headless precompile uses dlopen by basename instead of SDL_VULKAN_LIBRARY.
    # Export only the directory checked above; the worker never inherits a caller's dyld search path.
    return {"RECOMP_CXX": clang, "RECOMP_MACOS_CPU": "apple-m1", "RECOMP_MACOS_SDK": sdk, "RECOMP_GLSLANG": glslang,
            "RECOMP_SDL3": str(sdl / "lib/libSDL3.0.dylib"), "HOMEBREW_PREFIX": str(sdl),
            "RECOMP_MOLTENVK": str(molten), "SDL_VULKAN_LIBRARY": str(molten),
            "DYLD_LIBRARY_PATH": str(molten.parent)}


def ordinary(path, kind):
    try:
        info = path.lstat()
    except OSError as exc:
        raise ValueError(f"Missing {path.name}: {exc.strerror}") from exc
    if not kind(info.st_mode):
        raise ValueError(f"Unsafe file or directory: {path.name} (symbolic links are not allowed here)")
    return info


def check_ancestors(path):
    if not path.is_absolute() or ".." in path.parts or path.anchor != "/":
        raise ValueError("Unsafe path: expected an absolute path without '..'.")
    for ancestor in reversed(path.parents):
        ordinary(ancestor, stat.S_ISDIR)


def make_run(root):
    check_ancestors(root)
    # Existing roots are never adopted (including an empty one). All attempts have unique directories.
    try:
        root.mkdir(mode=0o700)
    except FileExistsError:
        info = ordinary(root, stat.S_ISDIR)
        if info.st_uid != os.geteuid() or info.st_mode & 0o077:
            raise ValueError("Setup folder is not private to this user; it was left untouched.")
        marker = root / OWNER_MARKER
        if ordinary(marker, stat.S_ISREG).st_size != len(OWNER_BYTES) or marker.read_bytes() != OWNER_BYTES:
            raise ValueError("Existing folder belongs to something else; it was left untouched.")
    else:
        with (root / OWNER_MARKER).open("xb") as out:
            out.write(OWNER_BYTES)
    run = root / f"build-{uuid.uuid4()}"
    run.mkdir(mode=0o700)
    return run


def validate_nup(path):
    check_ancestors(path)
    if path.suffix.lower() != ".nup" or any(c in str(path) for c in "\r\n\0"):
        raise ValueError("Choose a .nup file with no line breaks in its path.")
    ordinary(path, stat.S_ISREG)
    with os.fdopen(os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK), "rb") as selected:
        info = os.fstat(selected.fileno())
        head = selected.read(128) if stat.S_ISREG(info.st_mode) else b""
        if len(head) != 128 or head[:4] != b"NUP\x01":
            raise ValueError("The selected file is not a readable .nup dump.")
        off, = struct.unpack_from("<I", head, 8)
        size, = struct.unpack_from("<Q", head, 16)
        if off < 128 or not (48 <= size <= MAX_TOC) or off + size > info.st_size:
            raise ValueError("The .nup index is invalid or truncated.")
        selected.seek(off)
        toc = selected.read(size)
        if len(toc) != size or toc[:4] != b"TOC\x01":
            raise ValueError("The .nup index signature is invalid.")
        content_count, = struct.unpack_from("<I", head, 0x48)
        directory_count, = struct.unpack_from("<I", toc, 8)
        file_count, strings, string_size = struct.unpack_from("<QQQ", toc, 0x10)
        directory_offset = 0x30 + content_count * 0x40
        file_offset = directory_offset + directory_count * 0x18
        children_offset = file_offset + file_count * 0x50
        if (content_count > 4096 or directory_count + file_count > 500_000 or
                children_offset > size or strings + string_size > size or
                ((directory_count or file_count) and strings < children_offset)):
            raise ValueError("The .nup index tables are invalid.")
        patches = 0
        for pos in range(0x30, directory_offset, 0x40):
            kind, = struct.unpack_from("<I", toc, pos + 24)
            metadata_offset, metadata_size = struct.unpack_from("<QQ", toc, pos + 32)
            if metadata_size > MAX_TOC or metadata_offset + metadata_size > info.st_size:
                raise ValueError("The .nup metadata is invalid.")
            patches += kind == 1
        # The existing renderer reads the first patch and runtime reads all patch entries.
        if patches > 1:
            raise ValueError("Choose a .nup containing one Star Fox update, not multiple updates.")
        for start, end, step in ((directory_offset, file_offset, 0x18), (file_offset, children_offset, 0x50)):
            for pos in range(start, end, step):
                offset, length = struct.unpack_from("<II", toc, pos)
                name = toc[strings + offset:strings + offset + length]
                if (offset + length > string_size or any(c in name for c in (b"\0", b"\r", b"\n", b"/", b"\\")) or
                        name in (b".", b"..")):
                    raise ValueError("Unsafe name in the .nup index.")
                if step == 0x50:
                    _, data_offset, stored = struct.unpack_from("<QQQ", toc, pos + 8)
                    if data_offset + stored > info.st_size:
                        raise ValueError("The .nup contains a truncated item.")
    return path


def load_payload(resources):
    manifest = (resources / "payload.json").read_bytes()
    entries = json.loads(manifest)
    if not isinstance(entries, dict) or "recomp/launcher/preparer.py" not in entries:
        raise ValueError("Invalid setup payload inventory.")
    root = resources / "payload"
    ordinary(root, stat.S_ISDIR)
    dirs = set()
    for name, digest in entries.items():
        p = PurePosixPath(name)
        if (p.is_absolute() or p.as_posix() != name or not p.parts or ".." in p.parts
                or any(part.startswith(".") for part in p.parts)
                or not isinstance(digest, str) or not re.fullmatch(r"[a-f0-9]{64}", digest)):
            raise ValueError("Unsafe path or digest in setup payload inventory.")
        dirs.update(str(d) for d in p.parents if str(d) != ".")
    contents = {}
    for p in root.rglob("*"):
        name = p.relative_to(root).as_posix()
        mode = p.lstat().st_mode
        if stat.S_ISDIR(mode) and name in dirs:
            continue
        if not stat.S_ISREG(mode) or name not in entries:
            raise ValueError(f"Unexpected item in setup payload: {name}")
        data = p.read_bytes()
        if hashlib.sha256(data).hexdigest() != entries[name]:
            raise ValueError(f"Modified file in setup payload: {name}")
        contents[name] = data
    if set(contents) != set(entries):
        raise ValueError("Source files are missing from the setup payload.")
    launch = resources / "player-launch.sh"
    ordinary(launch, stat.S_ISREG)
    launch_bytes = launch.read_bytes()
    worker = Path(__file__).read_bytes()
    return hashlib.sha256(manifest + worker + launch_bytes).hexdigest(), contents, launch_bytes


def execute(args, cwd, env, parent=None):
    check_cancelled(parent)
    # Child, compiler pool and preprocessors share a dedicated new process group.
    p = subprocess.Popen([str(arg) for arg in args], cwd=cwd, env=env, start_new_session=True,
                         stdin=subprocess.DEVNULL)
    try:
        while p.poll() is None:
            check_cancelled(parent)
            time.sleep(0.1)
        if p.returncode:
            detail = next((Path(arg).name for arg in args[1:] if str(arg).endswith(".py")), Path(args[0]).name)
            raise ValueError(f"{detail} exited with status {p.returncode}.")
    except BaseException:
        # Do not let a failed or cancelled build leave a compiler or GPU child writing in this attempt.
        try:
            os.killpg(p.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        p.wait()
        raise


def build(resources, root, nup, tools, jobs, parent=None):
    check_cancelled(parent)
    validate_nup(nup)
    payload, files, launcher = load_payload(resources)
    if any(c in str(root) for c in '\r\n\0"\\'):
        raise ValueError("Setup cannot build through a folder containing quotes, backslashes or line breaks.")
    run = make_run(root)
    print(f"Local build folder: {run}", flush=True)
    for dirname in ("home", "tmp", "save"):
        (run / dirname).mkdir(mode=0o700)
    for name, data in files.items():
        dest = run / name
        dest.parent.mkdir(exist_ok=True, parents=True)
        with dest.open("xb") as out:
            out.write(data)
    full = run / "recomp/build/full"
    env = base_environment() | tools | {"HOME": str(run / "home"), "TMPDIR": str(run / "tmp"),
           "XDG_DATA_HOME": str(run / "home/data"), "XDG_CACHE_HOME": str(run / "home/cache"),
           "RECOMP_DATA_DIR": str(full), "RECOMP_SAVE_DIR": str(run / "save"), "RECOMP_OUTILS_DU_PC": "1"}
    # APPDATA is intentionally absent: preparer.py's legacy backup sees no existing player profile.
    # Its legacy path and the shader-survey save are beneath this fresh workspace as well.
    python = [sys.executable, "-B", "-u"]
    prepare = python + [run / "recomp/launcher/preparer.py", "--copie", nup, "--fils", str(jobs)]
    print("Verifying Star Fox update 2.0.0…", flush=True)
    execute(prepare + ["--a-refaire"], run, env, parent)
    print("Preparing renderer helpers and building your local game…", flush=True)
    execute(python + [run / "recomp/runtime/os/dlss_spirv.py"], run, env, parent)
    execute(prepare, run, env, parent)
    exe = full / "recomp_main"
    for path in (exe, full / "manifest.txt"):
        check_ancestors(path)
        if ordinary(path, stat.S_ISREG).st_size == 0:
            raise ValueError(f"Missing build data: {path.name} is empty.")
    if not os.access(exe, os.X_OK):
        raise ValueError("The built game executable is not executable.")
    app = run / PLAYER_NAME
    print("Packaging the locally generated game…", flush=True)
    execute(python + [run / "recomp/paquet_macos.py", "--out", app, "--exe", exe], run, env, parent)
    macos = app / "Contents/MacOS"
    for path in (macos / "launch", macos / "recomp_main", app / "Contents/Info.plist",
                 app / "Contents/Resources/data_path.txt"):
        check_ancestors(path)
        ordinary(path, stat.S_ISREG)
    (app / "Contents/Resources/data_path.txt").unlink()
    with (macos / "launch").open("wb") as out:
        out.write(launcher)
    (macos / "launch").chmod(0o755)
    execute([CODESIGN, "--force", "--deep", "--sign", "-", app], run, env, parent)
    execute([CODESIGN, "--verify", "--deep", "--strict", app], run, env, parent)
    check_cancelled(parent)
    pending = run / "ready.pending"
    with pending.open("x", encoding="utf-8") as out:
        json.dump({"payload": payload}, out)
    pending.rename(run / "ready.json")
    return app


def interrupted(_signal, _frame):
    global CANCEL_REQUESTED
    CANCEL_REQUESTED = True


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("mode", choices=("check", "build"))
    ap.add_argument("--root", type=Path)
    ap.add_argument("--nup", type=Path)
    ap.add_argument("--glslang", type=Path, help="explicit local arm64 glslang executable (optional)")
    ap.add_argument("--parent", type=int)
    a = ap.parse_args()
    signal.signal(signal.SIGTERM, interrupted)
    signal.signal(signal.SIGINT, interrupted)
    os.umask(0o077)
    try:
        if a.mode == "build":
            if a.root is None or a.nup is None:
                ap.error("building requires --root and --nup")
            validate_nup(a.nup)
        tools = preflight(a.glslang)
        check_cancelled(a.parent)
        if a.mode == "check":
            print("Prerequisites are ready. Choose your supported .nup to start setup.", flush=True)
        else:
            print("Prerequisites are ready.", flush=True)
            jobs = max(1, min(4, (os.cpu_count() or 2) - 1))
            build(Path(__file__).parent, a.root, a.nup, tools, jobs, a.parent)
        return 0
    except Cancelled:
        print("Build cancelled. This attempt will not be offered for play.", flush=True)
        return 130
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        print(f"Setup failed: {exc}", flush=True)
        return 1


if __name__ == "__main__":
    sys.exit(main())
