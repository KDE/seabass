#!/usr/bin/env bash

# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# Proves a Seabass AppImage reads an encrypted OneLibrary with the SQLCipher
# it carries, on a system that has none of its own.
#
#   tools/linux-verify-appimage.sh seabass-0.7.10_alpha_linux.AppImage
#
# Needs docker; builds its image from ubuntu:26.04 the first time. Exits
# non-zero on any fault.
#
# Why a container and not this machine: SQLCipher is dlopen()ed by bare
# name (see src/infrastructure/onelibrary/sqlcipher_dyn.cpp), so linuxdeploy
# cannot find it through ldd, and a developer's machine usually has a
# libsqlcipher of its own. There the AppImage would load the host's copy and
# pass with nothing bundled at all, then fail on a DJ's laptop at the first
# rekordbox stick. The image is ubuntu:26.04 plus what its desktop installs
# and an AppImage leaves to the host on purpose (linuxdeploy's excludelist:
# libGL, libGLX, libEGL and X11; all in ubuntu-26.04.1-desktop-amd64.manifest),
# and Xvfb. libOpenGL.so.0 is on that excludelist too and NOT on that desktop,
# so it must not be in the image: it was, and 1.0.2 passed here and started on
# no Ubuntu 26.04. The image has no Qt, no SQLite and no SQLCipher, and this
# checks that.
#
# Three checks, and the third is what makes the first two mean anything:
#   1. seabass-cli digest reads the fixture's encrypted exportLibrary.db and
#      gives the digest a trusted build gives. The CONTENT, not just a line:
#      a reader that opened nothing and printed an empty catalog would still
#      print a line.
#   2. LD_DEBUG says libsqlcipher was loaded from inside the AppImage.
#   3. With the bundled libsqlcipher deleted, the OneLibrary line is gone.
#      If it is not, checks 1 and 2 were not measuring the bundle.
# `scan --rekordbox` is no use for any of this: it reads export.pdb and
# never loads SQLCipher, so it passes with or without it.
#
# And two about starting at all: the app opens a window and its OpenGL is the
# system's, and the AppImage is not on the old runtime, which needs libfuse2:
# Ubuntu 24.04 and later do not install that.

set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/.." && pwd)"

appimage="${1:?the .AppImage to check}"
[ -f "$appimage" ] || { echo "no such file: $appimage" >&2; exit 2; }
appimage="$(cd "$(dirname "$appimage")" && pwd)/$(basename "$appimage")"
image="${SEABASS_VERIFY_IMAGE:-seabass-appimage-host:26.04-3}"
fixture="$root/tests/fixtures/anonymized_library"
# What seabass-cli digest says about that fixture's OneLibrary: the value
# progressive_catalog_read_test pins for the same committed file, whose
# rating and comment it checks against the database's own SQL. It changes
# if the fixture, the digest's definition in application/catalog_digest or
# what the OneLibrary reader returns does
# (last: #105, the reader reads rating and comment; before it 922da1fd,
# cues from the analysis file), and then this line
# changes with it.
expected="${SEABASS_EXPECTED_ONELIBRARY_DIGEST:-5b50a751bc47bdf0fe971bd577b31aa2175c65183955a2529515e3f465f059c4}"

if ! docker image inspect "$image" >/dev/null 2>&1; then
    [ "$image" = "seabass-appimage-host:26.04-3" ] || { echo "no image $image" >&2; exit 2; }
    docker build -q -t "$image" - >/dev/null <<'DOCKER'
FROM ubuntu:26.04
RUN apt-get update && apt-get install -y --no-install-recommends libgl1 libglx0 libegl1 libx11-6 xvfb \
    && rm -rf /var/lib/apt/lists/*
DOCKER
fi
if docker run --rm "$image" sh -c 'ldconfig -p | grep -q libOpenGL'; then
    echo "$image has a libOpenGL of its own, which Ubuntu 26.04's desktop does not" >&2
    exit 2
fi
# The whole point of the container: no SQLCipher of its own to fall back to.
if docker run --rm "$image" sh -c 'ldconfig -p | grep -q -i -E "sqlcipher|sqlite"'; then
    echo "$image has SQLite or SQLCipher of its own: it cannot tell a bundled copy from its own" >&2
    exit 2
fi

work="$(mktemp -d "${TMPDIR:-/tmp}/seabass-appimage.XXXXXX")"
trap 'rm -rf "$work"' EXIT
cp "$appimage" "$work/seabass.AppImage"
chmod +x "$work/seabass.AppImage"

in_box() {  # <command...>, in the clean image, with the work dir and the fixture
    # As this user, not root: the extracted tree lands in $work, and step 3
    # and the cleanup delete from it on the host.
    docker run --rm --user "$(id -u):$(id -g)" -v "$work:/work" -v "$fixture:/fixture:ro" \
        -w /work "$image" "$@"
}

fail=0
say() { printf '%s\n' "$*"; }
bad() { say "  FAIL: $*"; fail=1; }

say "== extracting (no FUSE needed for this)"
in_box ./seabass.AppImage --appimage-extract >/dev/null
cli="squashfs-root/usr/bin/seabass-cli"
[ -x "$work/$cli" ] || { echo "no $cli in the AppImage" >&2; exit 1; }
bundled="$(cd "$work" && find squashfs-root -name 'libsqlcipher.so*' | sort)"
if [ -z "$bundled" ]; then
    bad "no libsqlcipher.so* anywhere in the AppImage"
else
    say "  bundled: $(printf '%s ' $bundled)"
fi

say "== every library the app and its window plugins need is there"
for f in bin/seabass bin/seabass-cli plugins/platforms/libqwayland.so plugins/platforms/libqxcb.so \
         plugins/platformthemes/libqxdgdesktopportal.so plugins/multimedia/libffmpegmediaplugin.so; do
    libs="$(in_box ldd "squashfs-root/usr/$f" 2>&1)" || { bad "ldd cannot read $f: $libs"; continue; }
    missing="$(printf '%s\n' "$libs" | awk '/not found/ && !seen[$1]++ { printf "%s ", $1 }')"
    [ -z "$missing" ] || bad "$f needs ${missing}and neither the AppImage nor the desktop has it"
done

say "== the app draws, with the system's OpenGL"
# A libOpenGL that does not fit the system's libGLdispatch still starts and
# draws, but answers nothing: Qt then takes OpenGL 2.0 and the basic loop.
in_box env HOME=/work/home XDG_RUNTIME_DIR=/work/run LANG=C.UTF-8 QT_QPA_PLATFORM=xcb QSG_INFO=1 sh -c '
    mkdir -p -m 700 "$HOME" "$XDG_RUNTIME_DIR"
    Xvfb :5 -screen 0 1200x800x24 -nolisten tcp >/work/xvfb.log 2>&1 &
    for i in $(seq 50); do [ -S /tmp/.X11-unix/X5 ] && break; sleep .2; done
    DISPLAY=:5 ./squashfs-root/AppRun >/work/app.log 2>&1 &
    for i in $(seq 120); do grep -q "OpenGL VENDOR" /work/app.log && break; kill -0 $! 2>/dev/null || break; sleep .5; done
    sleep 1' || true
version="$(sed -n 's/.*OpenGL VENDOR:.* VERSION: *//p' "$work/app.log" | head -1)"
if grep -q 'Unrecognized OpenGL version' "$work/app.log"; then
    bad "Qt cannot read the OpenGL version: the AppImage's libOpenGL does not fit the system's"
elif [ -z "$version" ]; then
    bad "no window with OpenGL:"
    cat "$work/xvfb.log" "$work/app.log" | tail -n 5 | sed 's/^/      /'
else
    say "  OpenGL $version, $(grep -m1 -o '[a-z]* render loop' "$work/app.log" || echo 'render loop unknown')"
fi

say "== 1. the encrypted OneLibrary, read by what the AppImage carries"
out="$(in_box "./$cli" digest --rekordbox /fixture/rekordbox 2>&1 || true)"
got="$(printf '%s\n' "$out" | sed -n 's/^onelibrary:[^\t]*\t//p')"
read_ok=0
if [ "$got" = "$expected" ]; then
    read_ok=1
    say "  digest matches: $got"
else
    bad "OneLibrary digest is '${got:-<no onelibrary line>}', expected $expected"
    printf '%s\n' "$out" | sed 's/^/      /' | head -12
fi

say "== 2. and from inside the AppImage, not from anywhere else"
from="$(in_box env LD_DEBUG=libs "./$cli" digest --rekordbox /fixture/rekordbox 2>&1 \
        | sed -n 's/.*calling init: \(.*libsqlcipher[^ ]*\).*/\1/p' | head -1 || true)"
case "$from" in
    /work/squashfs-root/*) say "  loaded $from" ;;
    "") bad "libsqlcipher was never loaded" ;;
    *) bad "libsqlcipher came from $from, outside the AppImage" ;;
esac

say "== 3. control: without the bundled copy, the OneLibrary line must go"
for lib in $bundled; do rm -f "$work/$lib"; done
out="$(in_box "./$cli" digest --rekordbox /fixture/rekordbox 2>&1 || true)"
if [ "$read_ok" -ne 1 ]; then
    # A control only means something next to a run that worked. Without
    # one, the line is "gone" for whatever stopped check 1, and reporting
    # that as a pass is exactly what this control is here to prevent.
    bad "cannot run the control: check 1 never read the OneLibrary"
elif printf '%s\n' "$out" | grep -q "^onelibrary:.*$expected"; then
    bad "still read the OneLibrary with the bundled SQLCipher removed: checks 1 and 2 did not measure the bundle"
elif ! printf '%s\n' "$out" | grep -q -i 'sqlcipher'; then
    bad "the OneLibrary line went, but not because of SQLCipher:"
    printf '%s\n' "$out" | sed 's/^/      /' | head -6
else
    say "  gone, and for the right reason: $(printf '%s\n' "$out" | grep -i -m1 sqlcipher)"
fi

say "== 4. starts unextracted on a system without libfuse2"
start="$(in_box ./seabass.AppImage --appimage-version 2>&1 || true)"
run="$(in_box ./seabass.AppImage --help 2>&1 || true)"
if printf '%s\n%s\n' "$start" "$run" | grep -q 'libfuse.so.2'; then
    bad "the AppImage runtime wants libfuse2, which current Ubuntu does not ship"
else
    # No /dev/fuse in a container, so it may still not mount. That is the
    # container, not the image: what this looks for is the one error a
    # stock Ubuntu 24.04 desktop would give too.
    say "  no libfuse2 dependency (runtime: $(printf '%s' "$start" | head -1))"
fi

echo
if [ "$fail" -ne 0 ]; then
    echo "NOT verified."
    exit 1
fi
echo "Verified: the AppImage reads an encrypted OneLibrary with its own SQLCipher."
