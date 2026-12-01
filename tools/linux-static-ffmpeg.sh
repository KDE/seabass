#!/bin/bash

# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# Build the FFmpeg a Linux package of Seabass links into its own programs
# (tools/ffmpeg-audio-only.sh says what it is and why), and say where:
#
#   tools/linux-static-ffmpeg.sh <work dir>
#
# builds once into <work dir>/prefix and prints, as its last line,
#
#   PKG_CONFIG_PATH=<work dir>/prefix/lib/pkgconfig
#
# which put in front of the build's own makes CMake find this FFmpeg
# before the distribution's. A second run with the same pinned version
# finds its stamp and builds nothing.
#
# The Linux .tar.gz runs on the libraries of whatever distribution it is
# unpacked on. FFmpeg's shared libraries change their names with every
# major version (libavformat.so.60 on Ubuntu 24.04, another on 26.04), so
# a program linked to the build image's would not start elsewhere; linked
# in, there is nothing to find at run time.
#
# Its symbols are hidden (-fvisibility=hidden), which on Linux is not a
# nicety: the player's FFmpeg is the distribution's, loaded by Qt's
# multimedia plugin into the same process, and a program that exported an
# avcodec_open2 of its own would have the plugin's calls land in it. The
# caller checks the finished program exports none (linux:package does).
#
# Needs: a C compiler, make, nasm (FFmpeg's x86 assembly; without it the
# decoders are several times slower, so its absence is an error and never
# a quiet slow build), zlib's headers, curl, sha256sum.
set -u
set -o pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)" || exit 1
. "$here/ffmpeg-audio-only.sh" || { echo "cannot read $here/ffmpeg-audio-only.sh" >&2; exit 1; }

[ "$#" -eq 1 ] || { echo "usage: $0 <work dir>" >&2; exit 2; }
mkdir -p "$1" || exit 1
work="$(cd "$1" && pwd)" || exit 1
prefix="$work/prefix"
stamp="$prefix/lib/ffmpeg-$ffmpeg_version.built"

missing=()
for tool in cc make curl sha256sum; do
    command -v "$tool" >/dev/null 2>&1 || missing+=("$tool")
done
machine="$(uname -m)"
wants_x86asm=no
case "$machine" in
    x86_64|i?86)
        wants_x86asm=yes
        command -v nasm >/dev/null 2>&1 || missing+=("nasm (FFmpeg's x86 assembly)")
        ;;
esac
if [ "${#missing[@]}" -gt 0 ]; then
    echo "not on the PATH:" >&2
    printf '  %s\n' "${missing[@]}" >&2
    exit 1
fi

if [ ! -f "$stamp" ]; then
    echo "== FFmpeg $ffmpeg_version (static, audio only, $machine)" >&2
    tarball="$work/ffmpeg-$ffmpeg_version.tar.gz"
    if [ ! -f "$tarball" ]; then
        curl -fsSL -o "$tarball.part" "$ffmpeg_url" || { echo "could not download $ffmpeg_url" >&2; exit 1; }
        mv "$tarball.part" "$tarball" || exit 1
    fi
    echo "$ffmpeg_sha256  $tarball" | sha256sum -c - >/dev/null ||
        { echo "$tarball does not match its checksum" >&2; exit 1; }
    # A source folder and a prefix of this version's own: nothing of an
    # earlier pin, and nothing of a run cut short, is built on.
    source="$work/ffmpeg-$ffmpeg_version-src"
    rm -rf "$source" "$prefix" && mkdir -p "$source" "$prefix" &&
        tar -xzf "$tarball" -C "$source" --strip-components 1 || exit 1
    (cd "$source" &&
        ./configure --prefix="$prefix" --extra-cflags="-fvisibility=hidden" "${ffmpeg_build_args[@]}" \
            >"$work/ffmpeg.log" 2>&1 &&
        make -j"$(nproc)" >>"$work/ffmpeg.log" 2>&1 && make install >>"$work/ffmpeg.log" 2>&1) ||
        { echo "FFmpeg failed; see $work/ffmpeg.log" >&2; tail -n 40 "$work/ffmpeg.log" >&2; exit 1; }
    ffmpeg_built_as_asked "$source" "$wants_x86asm" || exit 1
    for lib in "${ffmpeg_libs[@]}"; do
        [ -f "$prefix/lib/$lib" ] || { echo "FFmpeg made no $lib" >&2; exit 1; }
    done
    # Its licence, for the package to carry beside the program.
    cp "$source/COPYING.LGPLv2.1" "$prefix/ffmpeg-COPYING.LGPLv2.1" || exit 1
    touch "$stamp" || exit 1
fi

echo "PKG_CONFIG_PATH=$prefix/lib/pkgconfig"
