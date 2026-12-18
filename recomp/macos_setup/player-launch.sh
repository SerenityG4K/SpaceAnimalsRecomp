#!/bin/sh
# Installed only in the player built on this Mac. The public Setup.app uses AppKit instead.
set -eu
fail() {
    /usr/bin/osascript -e 'display alert "Local game cannot start" message "The setup files were moved, are incomplete, or contain a symbolic link. Open SpaceAnimalsRecomp Setup and build a fresh copy."' >/dev/null 2>&1 || :
    exit 1
}
HERE=$(cd -P -- "$(/usr/bin/dirname -- "$0")" && pwd -P) || fail
RUN=$(cd -P -- "$HERE/../../.." && pwd -P) || fail
FULL="$RUN/recomp/build/full"
SAVE="$RUN/save"
MVK="$HERE/../Frameworks/libMoltenVK.dylib"
case "${RUN##*/}" in build-????????-????-????-????-????????????) ;; *) fail ;; esac
[ "$HERE" = "$RUN/SpaceAnimalsRecomp.app/Contents/MacOS" ] || fail
[ -f "$RUN/ready.json" ] && [ ! -L "$RUN/ready.json" ] || fail
for directory in "$RUN/recomp" "$RUN/recomp/build" "$FULL" "$SAVE" "$RUN/home" "$RUN/tmp"; do
    [ -d "$directory" ] && [ ! -L "$directory" ] || fail
done
[ -f "$FULL/manifest.txt" ] && [ -x "$HERE/recomp_main" ] && [ -f "$MVK" ] || fail
# Do not inherit data/save overrides or accept existing writable symlink targets.
links=$(/usr/bin/find "$FULL" "$SAVE" "$RUN/home" "$RUN/tmp" -type l -print -quit) || fail
[ -z "$links" ] && [ ! -L "$HERE/recomp_main" ] && [ ! -L "$MVK" ] || fail
NUP=$(/usr/bin/sed -n 's/^nup //p' "$FULL/manifest.txt") || fail
if [ ! -f "$NUP" ] || [ ! -r "$NUP" ] || [ -L "$NUP" ]; then
    /usr/bin/osascript -e 'display alert "Game copy unavailable" message "Restore the original .nup to the path selected during setup, or open SpaceAnimalsRecomp Setup and build against its new location."' >/dev/null 2>&1 || :
    exit 1
fi
cd "$FULL" || fail
exec /usr/bin/env -i PATH=/usr/bin:/bin:/usr/sbin:/sbin LC_ALL=en_US.UTF-8 \
    HOME="$RUN/home" TMPDIR="$RUN/tmp" XDG_DATA_HOME="$RUN/home/data" XDG_CACHE_HOME="$RUN/home/cache" \
    RECOMP_DATA_DIR="$FULL" RECOMP_SAVE_DIR="$SAVE" SDL_VULKAN_LIBRARY="$MVK" \
    "$HERE/recomp_main" --manifest "$FULL/manifest.txt" "$@"
