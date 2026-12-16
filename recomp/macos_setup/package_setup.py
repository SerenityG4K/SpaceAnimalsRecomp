#!/usr/bin/env python3
"""Build the source-only Apple Silicon setup ZIP; never builds or reads game data."""
import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import plistlib
import re
import stat
import subprocess
import sys
import tempfile
import zipfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SOURCE_REV = "1c19ae148f7af843d757950043aa48f4574a7392"
APP_NAME = "SpaceAnimalsRecomp Setup.app"
EXECUTABLE = "SpaceAnimalsSetup"
MIN_OS = "13.0"
SETUP_FILES = ("Setup.swift", "setup_worker.py", "player-launch.sh", "package_setup.py", "payload.txt", "NOTICES.txt")
SOURCE_SUFFIXES = {".py", ".txt", ".md", ".cpp", ".h", ".mm", ".comp", ".json"}
TOOLS_ENV = {"PATH": "/usr/bin:/bin:/usr/sbin:/sbin", "LC_ALL": "C", "GIT_NO_REPLACE_OBJECTS": "1",
             "GIT_NO_LAZY_FETCH": "1", "GIT_TERMINAL_PROMPT": "0", "GIT_CONFIG_COUNT": "1",
             "GIT_CONFIG_KEY_0": "protocol.allow", "GIT_CONFIG_VALUE_0": "never"}
PRIVATE_TEXT = re.compile(rb"/(?:Users|Volumes)/[^\s/]+/|/(?:private/)?(?:tmp|var/folders)/[^\s/]+/|"
                          rb"[A-Za-z]:[\\/]Users[\\/][^\\/\s]+[\\/]|"
                          rb"-----BEGIN (?:[A-Z]+ )*PRIVATE KEY-----|gh[pousr]_[A-Za-z0-9]{32,}|AKIA[A-Z0-9]{16}")


def run(args, *, env=None, **kwargs):
    return subprocess.check_output(list(args), env=TOOLS_ENV | (env or {}), **kwargs)


def audit_source(name, data):
    if (b"\0" in data or data.startswith((b"NUP\x01", b"PK\x03\x04", b"\x03\x02\x23\x07"))
            or PRIVATE_TEXT.search(data)):
        raise ValueError(f"binary or private-looking content in allowlisted source: {name}")
    data.decode("utf-8")
    return data


def source_file(path):
    if not stat.S_ISREG(path.lstat().st_mode):
        raise ValueError(f"not a regular source file: {path.name}")
    return audit_source(path.name, path.read_bytes())


def allowlist():
    names = source_file(HERE / "payload.txt").decode().splitlines()
    if not names or len(names) != len(set(names)):
        raise ValueError("empty or duplicate payload allowlist")
    for name in names:
        p = PurePosixPath(name)
        if (p.is_absolute() or p.as_posix() != name or ".." in p.parts or
                any(part.startswith(".") for part in p.parts) or
                (name not in {"LICENSE", "recomp/VERSION"} and p.suffix not in SOURCE_SUFFIXES) or
                any(part in {"build", "outils", "work", "extracted", "extraits", "shader_cache", "save"}
                    for part in p.parts) or p.name == "dlss_spirv.h"):
            raise ValueError(f"unsafe payload path: {name}")
    return names


def git_payload(root, entries):
    names = list(entries)
    if not set(names) <= set(allowlist()) or len(names) != len(set(names)):
        raise ValueError("unexpected path in source payload")
    # Read named blobs from the audited revision, not the working tree, Git index or a recursive archive.
    records = run(["/usr/bin/git", "-C", root, "ls-tree", "-rz", SOURCE_REV, "--", *names]).split(b"\0")
    objects = {}
    for record in filter(None, records):
        meta, path = record.split(b"\t", 1)
        mode, kind, digest = meta.split()
        if mode not in {b"100644", b"100755"} or kind != b"blob":
            raise ValueError("unexpected non-file object in Git source payload")
        objects[path.decode("utf-8")] = digest.decode("ascii")
    if set(objects) != set(names):
        raise ValueError("source payload does not match the reviewed Git tree")
    return {name: audit_source(name, run(["/usr/bin/git", "-C", root, "cat-file", "blob", objects[name]]))
            for name in names}


def inventory(files):
    return (json.dumps({name: hashlib.sha256(data).hexdigest() for name, data in files.items()},
                       ensure_ascii=True, sort_keys=True, separators=(",", ":")) + "\n").encode("ascii")


def check_layout(app, expected):
    paths = {app / name for name in expected}
    allowed_dirs = {parent for path in paths for parent in path.parents if app in parent.parents or parent == app}
    if not stat.S_ISDIR(app.lstat().st_mode):
        raise ValueError("app is not an ordinary directory")
    for p in app.rglob("*"):
        mode = p.lstat().st_mode
        if stat.S_ISDIR(mode) and p in allowed_dirs:
            continue
        if not stat.S_ISREG(mode) or p not in paths:
            raise ValueError(f"unexpected bundle item: {p.relative_to(app)}")
        paths.remove(p)
    if paths:
        raise ValueError(f"missing bundle item: {min(paths).relative_to(app)}")


def stage(work, sources):
    app = work / APP_NAME
    contents = app / "Contents"
    rs = contents / "Resources"
    binary = contents / "MacOS" / EXECUTABLE
    binary.parent.mkdir(parents=True)
    for name, data in sources.items():
        p = rs / "payload" / name
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(data)
    meta = inventory(sources)
    (rs / "payload.json").write_bytes(meta)
    for name in SETUP_FILES:
        (rs / name).write_bytes(source_file(HERE / name))
    # Fingerprint executable behavior as well as the data payload. The Swift app and worker bind the same ID.
    identity = meta + (rs / "setup_worker.py").read_bytes() + (rs / "player-launch.sh").read_bytes()
    (rs / "setup-id.txt").write_text(hashlib.sha256(identity).hexdigest() + "\n", encoding="ascii")
    version = sources["recomp/VERSION"].decode().strip()
    if not re.fullmatch(r"[0-9]+(?:\.[0-9]+){1,2}", version):
        raise ValueError("unexpected project version")
    (contents / "Info.plist").write_bytes(plistlib.dumps({
        "CFBundleIdentifier": "com.fabzter.spaceanimalsrecomp.setup",
        "CFBundleExecutable": EXECUTABLE,
        "CFBundleName": "SpaceAnimalsRecomp Setup",
        "CFBundleDisplayName": "SpaceAnimalsRecomp Setup",
        "CFBundlePackageType": "APPL",
        "CFBundleShortVersionString": version,
        "CFBundleVersion": version,
        "LSMinimumSystemVersion": MIN_OS,
        "NSHighResolutionCapable": True,
    }))
    (work / "tmp").mkdir()
    sdk = run(["/usr/bin/xcrun", "--no-cache", "--sdk", "macosx", "--show-sdk-path"]).decode().strip()
    run(["/usr/bin/xcrun", "--no-cache", "--sdk", "macosx", "swiftc", "-O", "-module-name", EXECUTABLE,
         "-target", f"arm64-apple-macos{MIN_OS}", "-sdk", sdk, "-module-cache-path", work / "swift-cache",
         "-file-compilation-dir", ".", "-o", binary, "Setup.swift"], cwd=rs, env={"TMPDIR": str(work / "tmp")})
    run(["/usr/bin/lipo", "-verify_arch", "arm64", binary])
    run(["/usr/bin/codesign", "--force", "--timestamp=none", "--sign", "-", app])
    run(["/usr/bin/codesign", "--verify", "--deep", "--strict", app])
    b = binary.read_bytes()
    for actual in (ROOT, work, Path.home()):
        if str(actual).encode() in b:
            raise ValueError("setup executable contains a local build path")
    expected = {"Contents/Info.plist", f"Contents/MacOS/{EXECUTABLE}", "Contents/_CodeSignature/CodeResources",
                "Contents/Resources/payload.json", "Contents/Resources/setup-id.txt"}
    expected |= {f"Contents/Resources/{name}" for name in SETUP_FILES}
    expected |= {f"Contents/Resources/payload/{name}" for name in sources}
    check_layout(app, expected)
    return app, expected


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=Path, help="new .zip under an existing directory")
    args = parser.parse_args()
    output = args.output.absolute()
    if output.suffix.lower() != ".zip" or os.path.lexists(output):
        parser.error("--output must be a new .zip path")
    try:
        run(["/usr/bin/xcode-select", "-p"])
        sources = git_payload(ROOT, allowlist())
        with tempfile.TemporaryDirectory(prefix=".setup-release-", dir=output.parent) as tmp:
            app, expected = stage(Path(tmp), sources)
            candidate = Path(tmp) / "candidate.zip"
            with zipfile.ZipFile(candidate, "x", compression=zipfile.ZIP_DEFLATED) as archive:
                for name in sorted(expected):
                    archive.write(app / name, f"{app.name}/{name}")
            with zipfile.ZipFile(candidate) as archive:
                if (set(archive.namelist()) != {f"{app.name}/{name}" for name in expected}
                        or archive.testzip() is not None):
                    raise ValueError("ZIP contents or CRC verification failed")
            os.link(candidate, output)  # publish locally only, atomically, and never replace an existing file
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        parser.exit(1, f"Packaging failed: {exc}\n")
    print(f"Local ad-hoc-signed setup candidate: {output}")


if __name__ == "__main__":
    main()
