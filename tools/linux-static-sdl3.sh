#!/bin/bash

# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# Build the SDL3 a Linux package of Seabass links into its own programs
# (tools/sdl3-pins.sh says what it is and why), and say where:
#
#   tools/linux-static-sdl3.sh <work dir>
#
# builds once into <work dir>/prefix and prints, as its last line,
#
#   CMAKE_PREFIX_PATH=<work dir>/prefix
#
# which put in front of the build's CMAKE_PREFIX_PATH makes CMake find this
# SDL3 before the distribution's (miro, like many desktops, has one). A
# second run with the same pinned version finds its stamp and builds
# nothing. The caller checks the finished program does not ask for a
# libSDL3 at run time (linux:package does).
#
# Needs: a C compiler, cmake, ninja or make, curl, sha256sum, and libudev's
# headers (without them SDL3 reads devices through inotify only, and the
# script refuses to build that, as a quiet loss of hotplug).
set -u
set -o pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)" || exit 1
. "$here/sdl3-pins.sh" || { echo "cannot read $here/sdl3-pins.sh" >&2; exit 1; }

[ "$#" -eq 1 ] || { echo "usage: $0 <work dir>" >&2; exit 2; }
mkdir -p "$1" || exit 1
work="$(cd "$1" && pwd)" || exit 1
prefix="$work/prefix"
stamp="$prefix/lib/sdl3-$sdl3_version.built"

missing=()
for tool in cc cmake curl sha256sum; do
    command -v "$tool" >/dev/null 2>&1 || missing+=("$tool")
done
if [ "${#missing[@]}" -gt 0 ]; then
    echo "not on the PATH:" >&2
    printf '  %s\n' "${missing[@]}" >&2
    exit 1
fi

if [ ! -f "$stamp" ]; then
    echo "== SDL3 $sdl3_version (static, joystick only, $(uname -m))" >&2
    tarball="$work/sdl3-$sdl3_version.tar.gz"
    if [ ! -f "$tarball" ]; then
        curl -fsSL -o "$tarball.part" "$sdl3_url" || { echo "could not download $sdl3_url" >&2; exit 1; }
        mv "$tarball.part" "$tarball" || exit 1
    fi
    echo "$sdl3_sha256  $tarball" | sha256sum -c - >/dev/null ||
        { echo "$tarball does not match its checksum" >&2; rm -f "$tarball"; exit 1; }
    source="$work/sdl3-$sdl3_version-src"
    rm -rf "$source" "$prefix" "$work/sdl3-build" && mkdir -p "$source" "$prefix" &&
        tar -xzf "$tarball" -C "$source" --strip-components 1 || exit 1
    # SDL_UNIX_CONSOLE_BUILD: SDL3 refuses to configure without X11 or
    # Wayland headers unless told no window will ever be opened, which is
    # the case here (no video subsystem).
    # Symbols hidden for the same reason as FFmpeg's: nothing of SDL3 is
    # offered to the rest of the process.
    cmake -S "$source" -B "$work/sdl3-build" -DCMAKE_INSTALL_PREFIX="$prefix" -DCMAKE_INSTALL_LIBDIR=lib \
        -DCMAKE_C_FLAGS="-fvisibility=hidden" -DSDL_UNIX_CONSOLE_BUILD=ON "${sdl3_build_args[@]}" >"$work/sdl3.log" 2>&1 &&
        cmake --build "$work/sdl3-build" -j"${CMAKE_BUILD_PARALLEL_LEVEL:-$(nproc)}" >>"$work/sdl3.log" 2>&1 &&
        cmake --install "$work/sdl3-build" >>"$work/sdl3.log" 2>&1 ||
        { echo "SDL3 failed; see $work/sdl3.log" >&2; tail -n 40 "$work/sdl3.log" >&2; exit 1; }
    # Built as asked: libudev found (loaded at run time), no video or audio
    # driver compiled in, the library static and present.
    grep -q "dynamic libudev" "$work/sdl3.log" ||
        { echo "SDL3 was built without libudev (install libudev-dev); see $work/sdl3.log" >&2; exit 1; }
    [ -f "$prefix/lib/libSDL3.a" ] || { echo "SDL3 made no libSDL3.a" >&2; exit 1; }
    if ls "$prefix"/lib/libSDL3.so* >/dev/null 2>&1; then
        echo "SDL3 made a shared library, which the package would have to carry" >&2; exit 1
    fi
    # Its licence, for the package to carry beside the program.
    cp "$source/LICENSE.txt" "$prefix/sdl3-LICENSE.txt" || exit 1
    touch "$stamp" || exit 1
fi

echo "CMAKE_PREFIX_PATH=$prefix"
