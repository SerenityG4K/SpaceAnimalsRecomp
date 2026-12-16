#!/usr/bin/env bash
# Build the source-only macOS setup ZIP from a clean committed checkout.
#
# Usage: recomp/macos_setup/build_release_zip.sh [output.zip]
# Default: dist/SpaceAnimalsRecomp-<version>-macos-arm64.zip
# Requires macOS with Xcode Command Line Tools and Python 3.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT"

if [[ "$(uname -s)" != "Darwin" ]]; then
    echo "error: build_release_zip.sh requires macOS" >&2
    exit 2
fi
if [[ -n "$(git status --porcelain --untracked-files=no)" ]]; then
    echo "error: commit tracked changes before building a release ZIP" >&2
    exit 1
fi
VERSION="$(<recomp/VERSION)"
OUT="${1:-dist/SpaceAnimalsRecomp-$VERSION-macos-arm64.zip}"
if [[ -e "$OUT" ]]; then
    echo "error: output already exists: $OUT" >&2
    exit 1
fi
mkdir -p "$(dirname "$OUT")"
exec python3 recomp/macos_setup/package_setup.py --output "$OUT"
