#!/bin/bash

# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# Build a Seabass.app that starts on macOS 12 Monterey -- universal, for
# Intel and Apple Silicon alike -- and wrap it in a .dmg.
#
#   QT_DIR=<Qt 6.8 macos dir> tools/macos-monterey-dmg.sh <source dir> <work dir> <out.dmg>
#
# QT_DIR is an official Qt 6.8 LTS install (aqt install-qt mac desktop 6.8.3
# clang_64 -m qtmultimedia qtshadertools), e.g. .../6.8.3/macos.
# SEABASS_RELEASE_CHANNEL is passed through to the build (dev when unset).
# SEABASS_MAC_ARCHES picks the architectures, "x86_64 arm64" (universal)
# when unset; "x86_64" makes the Intel-only package this started as.
# SEABASS_SIGN_COMMAND and SEABASS_NOTARIZE_COMMAND work as in
# tools/macos-universal-dmg.sh: the first signs the .app and then the .dmg,
# which must then carry KDE e.V.'s Developer ID; the second notarises the
# .dmg, which must then carry a stapled ticket. Ad hoc otherwise.
#
# Why this exists: the regular packages come from Craft, whose Qt (6.10 and
# later) and every library in its binary cache need macOS 13.3. The Intel
# Macs that stop at Monterey -- the 2017 MacBook Air, for one -- refuse
# them before Seabass can say anything. Qt 6.8 LTS is the last Qt that
# supports macOS 12, Seabass needs no newer, and Qt's own 6.8 binaries are
# built for 12.0. Craft can no longer use an external Qt, and building
# Qt 6.8 inside it means building FFmpeg and everything under it too, so
# this builds the libraries Seabass needs beside Qt itself, against
# 12.0, and deploys with macdeployqt.
#
# The libraries are built once into <work dir>/deps and reused, one prefix
# per set of architectures; OpenSSL, SQLCipher and FFmpeg once per
# architecture and joined with lipo, TagLib for all of them in one go:
#   - OpenSSL, static, only to be linked into SQLCipher;
#   - SQLCipher 4 (the version and options craft-blueprint/libs/sqlcipher4
#     uses), as libsqlcipher.0.dylib, which Seabass dlopen()s from the
#     bundle's Frameworks;
#   - TagLib, static;
#   - FFmpeg, static and audio only: what Seabass's own decoder reads the
#     samples of a track with for an analysis (ffmpeg_pcm_source.hpp).
#     Qt's packages carry FFmpeg's libraries for the player but neither
#     headers nor pkg-config files, so without this the build would fall
#     back to decoding through Qt Multimedia, with the start that never
#     answers and the crash in libswresample that decoder was written to
#     leave behind. The series Qt 6.8.3 itself carries (7.1), so an
#     analysis and the player decode with the same decoders' code. It is
#     linked into seabass and seabass-cli; Qt's own copy stays Qt's.
# zlib is the system's: it is in every macOS since long before 12.
# SQLite is not: the build compiles its own (the amalgamation under
# third_party/libdjinterop/ext), and links nothing from /usr/lib/libsqlite3.
#
# The versions and checksums below are pins; FFmpeg's, and what of it is
# built, are in tools/ffmpeg-audio-only.sh, shared with the Linux package.
#
# Needs on the PATH, beside Xcode's tools: cmake and ninja. Two more
# tools are used from the PATH where they are there and built here, for
# the build machine, where they are not (the CI job's Mac has neither):
# pkg-config, through which the build finds FFmpeg (pkgconf, when built
# here), and, for an Intel slice, nasm: FFmpeg's x86 assembly needs it,
# and without it the decoders are several times slower, so an Intel
# slice is never built without.
set -u
set -o pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)" || exit 1
. "$here/macos-bundle-check.sh" || { echo "cannot read $here/macos-bundle-check.sh" >&2; exit 1; }
. "$here/sdl3-pins.sh" || { echo "cannot read $here/sdl3-pins.sh" >&2; exit 1; }
. "$here/ffmpeg-audio-only.sh" || { echo "cannot read $here/ffmpeg-audio-only.sh" >&2; exit 1; }

[ "$#" -eq 3 ] || { sed -n '9,10p' "$0" | sed 's/^# //' >&2; exit 2; }
src="$(cd "$1" && pwd)" || exit 1
work="$2"
# Absolute: ci-notary-service resolves the path it is given from inside
# the file's directory (see tools/macos-universal-dmg.sh).
mkdir -p "$(dirname "$3")" || exit 1
out_dmg="$(cd "$(dirname "$3")" && pwd)/$(basename "$3")" || exit 1
qt="${QT_DIR:?set QT_DIR to a Qt 6.8 macos install}"
[ -x "$qt/bin/macdeployqt" ] || { echo "no macdeployqt under $qt/bin" >&2; exit 1; }
mkdir -p "$work" || exit 1
work="$(cd "$work" && pwd)" || exit 1

target=12.0
read -r -a arches <<< "${SEABASS_MAC_ARCHES:-x86_64 arm64}"
[ "${#arches[@]}" -gt 0 ] || { echo "SEABASS_MAC_ARCHES names no architecture" >&2; exit 1; }
for a in "${arches[@]}"; do
    case "$a" in x86_64|arm64) ;; *) echo "unknown architecture: $a" >&2; exit 1 ;; esac
done
arch_list="${arches[*]}"          # "x86_64 arm64", for messages
cmake_arches="$(IFS=';'; echo "${arches[*]}")"
openssl_version=3.5.9
sqlcipher_version=4.19.0
sqlcipher_sha256=7075f96cbabe45b4ecfc2e6b1745a625f856f695b0827a5506ce9ed85b906aa0
taglib_version=2.1.1
nasm_version=2.16.03
nasm_sha256=5bc940dd8a4245686976a8f7e96ba9340a0915f2d5b88356874890e207bdb581
pkgconf_version=2.3.0
pkgconf_sha256=a2df680578e85f609f2fa67bd3d0fc0dc71b4bf084fc49119de84cd6ed28e723

deps="$work/deps"
# One prefix per set of architectures: an Intel-only build's libraries in
# a universal build's prefix would link and then fail on Apple Silicon.
prefix="$deps/prefix-$(IFS=-; echo "${arches[*]}")"
export MACOSX_DEPLOYMENT_TARGET="$target"
# Same SDK pin as the Craft roots (a stray newer SDK's ld cannot read it).
export SDKROOT="${SDKROOT:-$(xcrun --show-sdk-path)}"
jobs="$(sysctl -n hw.ncpu)"

fetch() {  # <url> <file> [sha256]
    if [ ! -f "$deps/$2" ]; then
        curl -fsSL -o "$deps/$2.part" "$1" || { echo "could not download $1" >&2; return 1; }
        mv "$deps/$2.part" "$deps/$2" || return 1
    fi
    if [ -n "${3:-}" ]; then
        echo "$3  $deps/$2" | shasum -a 256 -c - >/dev/null || { echo "$2 does not match its checksum" >&2; return 1; }
    fi
}

mkdir -p "$deps" "$prefix" || exit 1

# Everything missing is said at once, before an hour of building.
missing=()
for tool in cmake ninja; do
    command -v "$tool" >/dev/null 2>&1 || missing+=("$tool")
done
if [ "${#missing[@]}" -gt 0 ]; then
    echo "not on the PATH:" >&2
    printf '  %s\n' "${missing[@]}" >&2
    exit 1
fi

# Tools for the build machine itself, built only where the PATH has none:
# for its own architecture, whatever the package's are, and outside the
# deployment target (they run here and go into no package).
tools="$deps/tools"
build_tool() {  # <name> <version> <url> <sha256> <configure arguments...>
    local name="$1" version="$2" url="$3" sha="$4" source
    shift 4
    source="$deps/tool-$name"
    echo "== $name $version (for this build machine)"
    fetch "$url" "$name-$version.tar.gz" "$sha" || return 1
    rm -rf "$source" && mkdir -p "$source" &&
        tar -xzf "$deps/$name-$version.tar.gz" -C "$source" --strip-components 1 || return 1
    (cd "$source" && unset MACOSX_DEPLOYMENT_TARGET &&
        ./configure --prefix="$tools" "$@" >"$deps/$name.log" 2>&1 &&
        make -j"$jobs" >>"$deps/$name.log" 2>&1 && make install >>"$deps/$name.log" 2>&1) ||
        { echo "$name failed; see $deps/$name.log" >&2; tail -n 40 "$deps/$name.log" >&2; return 1; }
}
needs_nasm=no
for a in "${arches[@]}"; do
    if [ "$a" = x86_64 ]; then needs_nasm=yes; fi
done
if [ "$needs_nasm" = yes ] && ! command -v nasm >/dev/null 2>&1 && [ ! -x "$tools/bin/nasm" ]; then
    build_tool nasm "$nasm_version" \
        "https://www.nasm.us/pub/nasm/releasebuilds/$nasm_version/nasm-$nasm_version.tar.gz" "$nasm_sha256" || exit 1
fi
if ! command -v pkg-config >/dev/null 2>&1 && [ ! -x "$tools/bin/pkg-config" ]; then
    build_tool pkgconf "$pkgconf_version" \
        "https://distfiles.ariadne.space/pkgconf/pkgconf-$pkgconf_version.tar.gz" "$pkgconf_sha256" \
        --disable-shared || exit 1
    ln -sf pkgconf "$tools/bin/pkg-config" || exit 1
fi
# After the PATH's own: a tool the machine has is the one used.
export PATH="$PATH:$tools/bin"
if [ "$needs_nasm" = yes ]; then
    command -v nasm >/dev/null 2>&1 || { echo "no nasm, on the PATH or built here" >&2; exit 1; }
fi
command -v pkg-config >/dev/null 2>&1 || { echo "no pkg-config, on the PATH or built here" >&2; exit 1; }

# Every compile below names its architecture, so nothing is built for the
# host by accident: on an Apple Silicon Mac the default is arm64.
build_openssl() {  # <arch> <prefix>
    local a="$1" p="$2" target_name
    case "$a" in x86_64) target_name=darwin64-x86_64-cc ;; arm64) target_name=darwin64-arm64-cc ;; esac
    echo "== OpenSSL $openssl_version (static, $a, macOS $target)"
    fetch "https://github.com/openssl/openssl/releases/download/openssl-$openssl_version/openssl-$openssl_version.tar.gz" \
        "openssl-$openssl_version.tar.gz" || return 1
    rm -rf "$deps/openssl-$a" && mkdir -p "$deps/openssl-$a" &&
        tar -xzf "$deps/openssl-$openssl_version.tar.gz" -C "$deps/openssl-$a" --strip-components 1 || return 1
    (cd "$deps/openssl-$a" &&
        ./Configure "$target_name" no-shared no-tests no-docs --prefix="$p" --libdir=lib \
            -mmacosx-version-min="$target" >"$deps/openssl-$a.log" 2>&1 &&
        make -j"$jobs" >>"$deps/openssl-$a.log" 2>&1 && make install_sw >>"$deps/openssl-$a.log" 2>&1) ||
        { echo "OpenSSL ($a) failed; see $deps/openssl-$a.log" >&2; return 1; }
}

build_sqlcipher() {  # <arch> <prefix>, with that arch's OpenSSL already in <prefix>
    local a="$1" p="$2" host
    case "$a" in x86_64) host=x86_64-apple-darwin ;; arm64) host=aarch64-apple-darwin ;; esac
    echo "== SQLCipher $sqlcipher_version ($a, macOS $target)"
    fetch "https://github.com/sqlcipher/sqlcipher/archive/refs/tags/v$sqlcipher_version.tar.gz" \
        "sqlcipher-$sqlcipher_version.tar.gz" "$sqlcipher_sha256" || return 1
    rm -rf "$deps/sqlcipher-$a" && mkdir -p "$deps/sqlcipher-$a" &&
        tar -xzf "$deps/sqlcipher-$sqlcipher_version.tar.gz" -C "$deps/sqlcipher-$a" --strip-components 1 || return 1
    # The feature set craft-blueprint/libs/sqlcipher4 builds with, so that
    # this package opens exactly what the regular one does.
    local features="-DSQLITE_HAS_CODEC -DSQLITE_ENABLE_JSON1 -DSQLITE_ENABLE_FTS3 -DSQLITE_ENABLE_FTS3_PARENTHESIS"
    features="$features -DSQLITE_ENABLE_FTS5 -DSQLITE_ENABLE_COLUMN_METADATA"
    features="$features -DSQLITE_EXTRA_INIT=sqlcipher_extra_init -DSQLITE_EXTRA_SHUTDOWN=sqlcipher_extra_shutdown"
    (cd "$deps/sqlcipher-$a" &&
        CC="clang -arch $a" CFLAGS="-arch $a -mmacosx-version-min=$target -O2 -I$p/include $features" \
        LDFLAGS="-arch $a -mmacosx-version-min=$target -L$p/lib -lcrypto" \
        ./configure --host="$host" --prefix="$p" --disable-tcl --disable-static \
            --with-tempstore=yes --dll-basename=libsqlcipher >"$deps/sqlcipher-$a.log" 2>&1 &&
        make -j"$jobs" TCLSH_CMD=/usr/bin/tclsh >>"$deps/sqlcipher-$a.log" 2>&1 &&
        make install TCLSH_CMD=/usr/bin/tclsh -j1 >>"$deps/sqlcipher-$a.log" 2>&1) ||
        { echo "SQLCipher ($a) failed; see $deps/sqlcipher-$a.log" >&2; return 1; }
    # Installed under libsqlite3's name, as Craft's recipe finds too.
    local f real
    for f in "$p"/lib/libsqlite3*.dylib; do
        [ -e "$f" ] || continue
        mv "$f" "$p/lib/$(basename "$f" | sed 's/sqlite3/sqlcipher/')" || return 1
    done
    real="$(cd "$p/lib" && ls libsqlcipher.*.*.dylib 2>/dev/null | head -1)"
    [ -n "$real" ] || real="$(cd "$p/lib" && ls libsqlcipher*.dylib | head -1)"
    [ -f "$p/lib/$real" ] && [ ! -L "$p/lib/$real" ] || { echo "no SQLCipher library was installed ($a)" >&2; return 1; }
    # Under a temporary name until it is finished: the name it ends up with
    # is what tells a later run to skip this build, and a run cut short
    # between here and the end must not leave that behind half done.
    local lib="$p/lib/libsqlcipher.0.dylib.part"
    cp "$p/lib/$real" "$lib" || return 1
    install_name_tool -id "@rpath/libsqlcipher.0.dylib" "$lib" || return 1
    # Its build leaves an LC_RPATH into this prefix: harmless where that
    # does not exist, but a path from the build machine has no business in
    # a package, and SQLCipher needs none (system libraries, and OpenSSL
    # linked in). Cleared here, one architecture at a time: in the joined
    # library each slice names its own prefix, and install_name_tool cannot
    # take out of all slices what only one of them has.
    local rpath
    while IFS= read -r rpath; do
        install_name_tool -delete_rpath "$rpath" "$lib" || return 1
    done < <(otool -l "$lib" | awk '/LC_RPATH/{r=1} r&&/ path /{print $2; r=0}')
    mv "$lib" "$p/lib/libsqlcipher.0.dylib" || return 1
}

# FFmpeg, for one architecture: what is built, its version and its pin
# are tools/ffmpeg-audio-only.sh's, the same as every package's; where it
# is built for is said here.
build_ffmpeg() {  # <arch> <prefix>
    local a="$1" p="$2" dir wants_x86asm=no
    if [ "$a" = x86_64 ]; then wants_x86asm=yes; fi
    echo "== FFmpeg $ffmpeg_version (static, audio only, $a, macOS $target)"
    fetch "$ffmpeg_url" "ffmpeg-$ffmpeg_version.tar.gz" "$ffmpeg_sha256" || return 1
    rm -rf "$deps/ffmpeg-$a" && mkdir -p "$deps/ffmpeg-$a" &&
        tar -xzf "$deps/ffmpeg-$ffmpeg_version.tar.gz" -C "$deps/ffmpeg-$a" --strip-components 1 || return 1
    # No header of an FFmpeg installed here before: one the new version no
    # longer has would otherwise stay.
    for dir in "${ffmpeg_lib_names[@]}"; do
        rm -rf "$p/include/$dir" || return 1
    done
    # Cross-compiling is said for both: the host may be either, and
    # configure then runs none of what it builds.
    (cd "$deps/ffmpeg-$a" &&
        ./configure --prefix="$p" --enable-cross-compile --arch="$a" --target-os=darwin \
            --cc="clang -arch $a" --sysroot="$SDKROOT" \
            --extra-cflags="-mmacosx-version-min=$target" \
            --extra-ldflags="-mmacosx-version-min=$target" \
            "${ffmpeg_build_args[@]}" \
            >"$deps/ffmpeg-$a.log" 2>&1 &&
        make -j"$jobs" >>"$deps/ffmpeg-$a.log" 2>&1 && make install >>"$deps/ffmpeg-$a.log" 2>&1) ||
        { echo "FFmpeg ($a) failed; see $deps/ffmpeg-$a.log" >&2; tail -n 40 "$deps/ffmpeg-$a.log" >&2; return 1; }
    # What was asked for is what was built ($a named, since the message
    # is the shared check's).
    ffmpeg_built_as_asked "$deps/ffmpeg-$a" "$wants_x86asm" ||
        { echo "(the FFmpeg for $a)" >&2; return 1; }
}

# SDL3, for one architecture: static, the joystick part only (video and
# audio off: the game uses neither), the pins in tools/sdl3-pins.sh, the
# same as every package's. macOS needs no SDL_UNIX_CONSOLE_BUILD (that is
# for a Linux build with no windowing system).
build_sdl3() {  # <arch> <prefix>
    local a="$1" p="$2"
    echo "== SDL3 $sdl3_version (static, joystick only, $a, macOS $target)"
    fetch "$sdl3_url" "SDL3-$sdl3_version.tar.gz" "$sdl3_sha256" || return 1
    rm -rf "$deps/sdl3-$a" && mkdir -p "$deps/sdl3-$a" &&
        tar -xzf "$deps/SDL3-$sdl3_version.tar.gz" -C "$deps/sdl3-$a" --strip-components 1 || return 1
    (cmake -S "$deps/sdl3-$a" -B "$deps/sdl3-$a/build" -G Ninja "${sdl3_build_args[@]}" \
            -DCMAKE_INSTALL_PREFIX="$p" -DCMAKE_INSTALL_LIBDIR=lib \
            -DCMAKE_OSX_ARCHITECTURES="$a" -DCMAKE_OSX_DEPLOYMENT_TARGET="$target" -DCMAKE_OSX_SYSROOT="$SDKROOT" \
            >"$deps/sdl3-$a.log" 2>&1 &&
        cmake --build "$deps/sdl3-$a/build" >>"$deps/sdl3-$a.log" 2>&1 &&
        cmake --install "$deps/sdl3-$a/build" >>"$deps/sdl3-$a.log" 2>&1) ||
        { echo "SDL3 ($a) failed; see $deps/sdl3-$a.log" >&2; tail -n 40 "$deps/sdl3-$a.log" >&2; return 1; }
    cp "$deps/sdl3-$a/LICENSE.txt" "$p/sdl3-LICENSE.txt" || return 1
    [ -f "$p/lib/libSDL3.a" ] || { echo "SDL3 ($a) made no libSDL3.a" >&2; return 1; }
}

sdl3_stamp="$prefix/lib/sdl3-$sdl3_version.built"
if [ ! -f "$sdl3_stamp" ]; then
    for a in "${arches[@]}"; do
        p="$deps/single-$a"
        [ -f "$p/lib/sdl3-$sdl3_version.built" ] || { build_sdl3 "$a" "$p" && touch "$p/lib/sdl3-$sdl3_version.built"; } || exit 1
    done
    echo "== joining SDL3: $arch_list"
    inputs=()
    for a in "${arches[@]}"; do inputs+=("$deps/single-$a/lib/libSDL3.a"); done
    lipo -create "${inputs[@]}" -output "$prefix/lib/libSDL3.a" || exit 1
    # Headers, CMake and pkg-config files are the same for every
    # architecture (the first's, moved to the joined prefix).
    first="$deps/single-${arches[0]}"
    rm -rf "$prefix/include/SDL3" "$prefix/lib/cmake/SDL3" &&
        cp -R "$first/include/SDL3" "$prefix/include/SDL3" || exit 1
    mkdir -p "$prefix/lib/cmake" "$prefix/lib/pkgconfig" &&
        cp -R "$first/lib/cmake/SDL3" "$prefix/lib/cmake/SDL3" &&
        cp "$first/lib/pkgconfig/sdl3.pc" "$prefix/lib/pkgconfig/" &&
        cp "$first/sdl3-LICENSE.txt" "$prefix/sdl3-LICENSE.txt" || exit 1
    sed -i '' "s|$first|$prefix|g" "$prefix/lib/pkgconfig/sdl3.pc" "$prefix/lib/cmake/SDL3/"*.cmake || exit 1
    touch "$sdl3_stamp" || exit 1
fi

mkdir -p "$prefix/lib" "$prefix/include" || exit 1
# Named for its version: a pin that moved builds again, and a run cut
# short before the end leaves no stamp.
ffmpeg_stamp="$prefix/lib/ffmpeg-$ffmpeg_version.built"
if [ ! -f "$ffmpeg_stamp" ]; then
    for a in "${arches[@]}"; do
        p="$deps/single-$a"
        [ -f "$p/lib/ffmpeg-$ffmpeg_version.built" ] || { build_ffmpeg "$a" "$p" && touch "$p/lib/ffmpeg-$ffmpeg_version.built"; } || exit 1
    done
    echo "== joining FFmpeg: $arch_list"
    for lib in "${ffmpeg_libs[@]}"; do
        inputs=()
        for a in "${arches[@]}"; do inputs+=("$deps/single-$a/lib/$lib"); done
        lipo -create "${inputs[@]}" -output "$prefix/lib/$lib" || exit 1
    done
    # The headers are the same for every architecture; so are the
    # pkg-config files, but for the prefix they name.
    first="$deps/single-${arches[0]}"
    for dir in "${ffmpeg_lib_names[@]}"; do
        rm -rf "$prefix/include/$dir" && cp -R "$first/include/$dir" "$prefix/include/$dir" || exit 1
    done
    # Every path in them moved to the joined prefix, or the build would
    # link the first architecture's libraries alone.
    ffmpeg_move_pkgconfig "$first" "$prefix" "$prefix/lib/pkgconfig" || exit 1
    touch "$ffmpeg_stamp" || exit 1
fi

if [ ! -f "$prefix/lib/libsqlcipher.0.dylib" ]; then
    # Each architecture on its own, then one library with every slice.
    for a in "${arches[@]}"; do
        p="$deps/single-$a"
        [ -f "$p/lib/libcrypto.a" ] || build_openssl "$a" "$p" || exit 1
        [ -f "$p/lib/libsqlcipher.0.dylib" ] || build_sqlcipher "$a" "$p" || exit 1
    done
    echo "== joining OpenSSL and SQLCipher: $arch_list"
    for lib in libcrypto.a libssl.a libsqlcipher.0.dylib; do
        inputs=()
        for a in "${arches[@]}"; do inputs+=("$deps/single-$a/lib/$lib"); done
        lipo -create "${inputs[@]}" -output "$prefix/lib/$lib" || exit 1
    done
    # The headers are the same for every architecture.
    cp -R "$deps/single-${arches[0]}/include/." "$prefix/include/" || exit 1
fi

if [ ! -f "$prefix/lib/libtag.a" ]; then
    echo "== TagLib $taglib_version (static, $arch_list, macOS $target)"
    fetch "https://taglib.org/releases/taglib-$taglib_version.tar.gz" "taglib-$taglib_version.tar.gz" || exit 1
    rm -rf "$deps/taglib-$taglib_version" "$deps/taglib-build" && tar -xzf "$deps/taglib-$taglib_version.tar.gz" -C "$deps" || exit 1
    cmake -S "$deps/taglib-$taglib_version" -B "$deps/taglib-build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_OSX_ARCHITECTURES="$cmake_arches" -DCMAKE_OSX_DEPLOYMENT_TARGET="$target" -DCMAKE_OSX_SYSROOT="$SDKROOT" \
        -DBUILD_SHARED_LIBS=OFF -DBUILD_TESTING=OFF -DBUILD_EXAMPLES=OFF -DBUILD_BINDINGS=OFF \
        -DCMAKE_INSTALL_PREFIX="$prefix" >"$deps/taglib.log" 2>&1 &&
        cmake --build "$deps/taglib-build" >>"$deps/taglib.log" 2>&1 &&
        cmake --install "$deps/taglib-build" >>"$deps/taglib.log" 2>&1 ||
        { echo "TagLib failed; see $deps/taglib.log" >&2; exit 1; }
fi

# Qt 6.8.3's FindWrapOpenGL links Apple's AGL framework, which the macOS 26
# SDK no longer has ("ld: framework 'AGL' not found"); when the SDK lacks
# it, find_library finds the running system's copy instead, which a
# linker pinned to the SDK cannot use either. Later Qt links it only when
# found. Nothing here uses AGL, so it is dropped from this Qt install.
wrap_gl="$qt/lib/cmake/Qt6/FindWrapOpenGL.cmake"
if grep -q "AGL" "$wrap_gl"; then
    echo "== dropping AGL from $wrap_gl"
    perl -0pi -e 's/        find_library\(WrapOpenGL_AGL NAMES AGL\)\n.*?        target_link_libraries\(WrapOpenGL::WrapOpenGL INTERFACE \$\{__opengl_agl_fw_path\}\)\n/        target_link_libraries(WrapOpenGL::WrapOpenGL INTERFACE \$\{__opengl_fw_path\})\n/s' "$wrap_gl" || exit 1
    ! grep -q "AGL" "$wrap_gl" || { echo "could not drop AGL from $wrap_gl" >&2; exit 1; }
fi

echo "== Seabass ($arch_list, macOS $target, Qt $(basename "$(dirname "$qt")"))"
# One per set of architectures, like the prefix: a build configured for
# another set keeps that set's library paths in its cache.
build="$work/build-$(IFS=-; echo "${arches[*]}")"
# FFmpeg is found through pkg-config: this prefix's first, so that an
# FFmpeg of the build machine's own (Homebrew's) is never the one linked.
PKG_CONFIG_PATH="$prefix/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}" \
cmake -S "$src" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_OSX_ARCHITECTURES="$cmake_arches" -DCMAKE_OSX_DEPLOYMENT_TARGET="$target" -DCMAKE_OSX_SYSROOT="$SDKROOT" \
    -DCMAKE_PREFIX_PATH="$qt;$prefix" -DCMAKE_FIND_FRAMEWORK=LAST \
    -DSEABASS_TESTS=OFF -DSEABASS_LIBDJINTEROP_TESTS=OFF -DCMAKE_DISABLE_FIND_PACKAGE_Boost=ON \
    -DSEABASS_RELEASE_CHANNEL="${SEABASS_RELEASE_CHANNEL:-dev}" -DSEABASS_PUBLISHED_BUILD=ON \
    -DSEABASS_SDL3=ON \
    >"$work/configure.log" 2>&1 ||
    { echo "configure failed; see $work/configure.log" >&2; tail -n 60 "$work/configure.log" >&2; exit 1; }
# A TagLib found anywhere but here would be the host's own, of one
# architecture only.
grep -q "TagLib_DIR:PATH=$prefix" "$build/CMakeCache.txt" ||
    { echo "the build did not find the TagLib built here" >&2; grep TagLib "$build/CMakeCache.txt" >&2; exit 1; }
# The decoder of Seabass's own, on the FFmpeg built here: a package that
# decodes through Qt Multimedia instead is not one to hand out.
grep -q "Analysis decoder: FFmpeg's libraries" "$work/configure.log" ||
    { echo "the build did not find FFmpeg; it would decode through Qt Multimedia" >&2
      grep "Analysis decoder" "$work/configure.log" >&2; exit 1; }
grep -q "SEABASS_FFMPEG_LIBRARY_DIRS:INTERNAL=$prefix/lib" "$build/CMakeCache.txt" ||
    { echo "the build did not find the FFmpeg built here" >&2
      grep "SEABASS_FFMPEG_" "$build/CMakeCache.txt" >&2; exit 1; }
# The package carries the game's joystick support: a build without it
# plays with the keyboard only and says nothing.
grep -q "Game controllers: SDL3 found, joystick support built" "$work/configure.log" ||
    { echo "the build has no joystick support: SDL3 was not found" >&2
      grep "Game controllers" "$work/configure.log" >&2; exit 1; }
grep -q "$prefix" "$build/CMakeCache.txt" && grep -q "SDL3_DIR:PATH=$prefix" "$build/CMakeCache.txt" ||
    { echo "the build did not find the SDL3 built here" >&2; grep "SDL3" "$build/CMakeCache.txt" >&2; exit 1; }
cmake --build "$build" >"$work/build.log" 2>&1 ||
    { echo "build failed; see $work/build.log" >&2; tail -n 60 "$work/build.log" >&2; exit 1; }

echo "== bundling"
# seabass.app, as the build and Craft both name it.
built_app="$(find "$build" -maxdepth 4 -iname 'seabass.app' -type d | head -1)"
[ -d "$built_app" ] || { echo "the build made no seabass.app" >&2; exit 1; }
cli="$(find "$build" -maxdepth 4 -name 'seabass-cli' -type f -perm -u+x | head -1)"
[ -f "$cli" ] || { echo "the build made no seabass-cli" >&2; exit 1; }
app="$work/$(basename "$built_app")"
rm -rf "$app" && cp -R "$built_app" "$app" || exit 1
cp "$cli" "$app/Contents/MacOS/seabass-cli" || exit 1
mkdir -p "$app/Contents/Frameworks" || exit 1
cp "$prefix/lib/libsqlcipher.0.dylib" "$app/Contents/Frameworks/" || exit 1
# SDL3 is inside the program (static); its licence (zlib) goes beside it.
mkdir -p "$app/Contents/Resources" && cp "$prefix/sdl3-LICENSE.txt" "$app/Contents/Resources/sdl3-LICENSE.txt" || exit 1
if otool -L "$app/Contents/MacOS/seabass" | grep -q libSDL3; then
    echo "bin seabass asks for libSDL3 at run time" >&2; exit 1
fi
# No rpath left into the build machine (see build_sqlcipher), in any slice.
if otool -arch all -l "$app/Contents/Frameworks/libsqlcipher.0.dylib" | grep -q LC_RPATH; then
    echo "SQLCipher still names an rpath" >&2; exit 1
fi
"$qt/bin/macdeployqt" "$app" -qmldir="$src/src/gui/qml" -executable="$app/Contents/MacOS/seabass-cli" \
    >"$work/macdeployqt.log" 2>&1 || { echo "macdeployqt failed; see $work/macdeployqt.log" >&2; exit 1; }
# macdeployqt deploys every Qt SQL driver it finds, and three of them need
# a database client nobody has: Mimer's, iODBC and PostgreSQL's libpq. Seabass
# opens no database through Qt SQL (QtSql comes in through a QML import),
# so those three drivers are dropped, and the errors about their clients are
# the only ones tolerated.
rm -f "$app"/Contents/PlugIns/sqldrivers/libqsql{mimer,odbc,psql}.dylib || exit 1
if grep -i "^ERROR" "$work/macdeployqt.log" | grep -vE 'libmimerapi|libiodbc|libpq\.' >&2; then
    echo "macdeployqt reported errors" >&2; exit 1
fi

# Every binary carries exactly the architectures asked for. Qt's are
# universal, so a one-architecture package thins them (an arm64 slice
# nobody runs would double an Intel package's size); a binary missing one
# is a package that would not start on that kind of Mac.
wanted="$(printf '%s\n' "${arches[@]}" | sort | tr '\n' ' ')"
echo "== architectures: $arch_list"
thinned=0
while IFS= read -r f; do
    archs="$(lipo -archs "$f" 2>/dev/null)" || continue
    have="$(printf '%s\n' $archs | sort | tr '\n' ' ')"
    [ "$have" = "$wanted" ] && continue
    for a in "${arches[@]}"; do
        case " $archs " in *" $a "*) ;; *) echo "  NO $a SLICE: ${f#$app/} ($archs)" >&2; exit 1 ;; esac
    done
    if [ "${#arches[@]}" -eq 1 ]; then
        lipo -thin "${arches[0]}" "$f" -output "$f.thin" && mv "$f.thin" "$f" || exit 1
    else
        extract=()
        for a in "${arches[@]}"; do extract+=(-extract "$a"); done
        lipo "$f" "${extract[@]}" -output "$f.thin" && mv "$f.thin" "$f" || exit 1
    fi
    thinned=$((thinned+1))
done < <(find "$app" -type f)
echo "  $thinned thinned"

# The check that matters: macOS refuses a binary whose minimum is newer
# than itself, and the dialog it shows is the whole failure this exists
# for. Read from every Mach-O, not assumed from the flags above.
echo "== every Mach-O runs on macOS $target"
newer=0; total=0
while IFS= read -r f; do
    lipo -archs "$f" >/dev/null 2>&1 || continue
    total=$((total+1))
    # Per slice: a universal binary whose arm64 half needs 13 does not
    # start on an M1 that stayed on 12.
    for a in "${arches[@]}"; do
        minos="$(otool -arch "$a" -l "$f" | awk '/LC_BUILD_VERSION/{b=1} b&&/minos/{print $2; exit} /LC_VERSION_MIN_MACOSX/{v=1} v&&/version/{print $2; exit}')"
        if [ -z "$minos" ] || [ "$(printf '%s\n%s\n' "$minos" "$target" | sort -V | tail -1)" != "$target" ]; then
            echo "  ${f#$app/} ($a): minimum macOS ${minos:-unknown}" >&2; newer=$((newer+1))
        fi
    done
done < <(find "$app" -type f)
echo "  $total Mach-O files, $newer needing a newer macOS"
[ "$newer" -eq 0 ] || exit 1

plist="$app/Contents/Info.plist"
/usr/libexec/PlistBuddy -c "Set :LSMinimumSystemVersion $target" "$plist" 2>/dev/null ||
    /usr/libexec/PlistBuddy -c "Add :LSMinimumSystemVersion string $target" "$plist" || exit 1

echo "== the bundle is self-contained"
seabass_clear_dyld_env
seabass_bundle_self_contained "$app" || exit 1

sign_cmd=(); notarize_cmd=()
[ -n "${SEABASS_SIGN_COMMAND:-}" ] && read -r -a sign_cmd <<< "$SEABASS_SIGN_COMMAND"
[ -n "${SEABASS_NOTARIZE_COMMAND:-}" ] && read -r -a notarize_cmd <<< "$SEABASS_NOTARIZE_COMMAND"
echo "== signing"
if [ "${#sign_cmd[@]}" -gt 0 ]; then
    "${sign_cmd[@]}" "$app" || { echo "  the signing command failed" >&2; exit 1; }
    seabass_really_signed "$app" || { echo "  the bundle is not signed for distribution after signing" >&2; exit 1; }
else
    # Innermost first: a framework's CodeResources hashes the binaries
    # thinning just replaced.
    while IFS= read -r fw; do
        codesign --force --sign - --timestamp=none "$fw" >/dev/null 2>&1 || { echo "  could not sign $fw" >&2; exit 1; }
    done < <(find "$app" -name '*.framework' -type d | sort -r)
    while IFS= read -r dylib; do
        codesign --force --sign - --timestamp=none "$dylib" >/dev/null 2>&1 || { echo "  could not sign $dylib" >&2; exit 1; }
    done < <(find "$app" -name '*.dylib' -type f)
    codesign --force --deep --sign - --timestamp=none "$app" >/dev/null 2>&1 || { echo "  could not sign the bundle" >&2; exit 1; }
fi
codesign --verify --deep --strict "$app" || { echo "  the bundle does not verify" >&2; exit 1; }
echo "  verifies"

# Every slice run, the Intel one under Rosetta on Apple Silicon: a bundle
# that loads nothing it lacks still has to start. Rosetta is asked about
# first, so that a runner without it is named as the reason.
echo "== the bundle starts"
for a in "${arches[@]}"; do
    if [ "$a" = x86_64 ] && [ "$(uname -m)" = arm64 ] && ! arch -x86_64 /usr/bin/true >/dev/null 2>&1; then
        echo "  this Mac cannot run x86_64 code (no Rosetta), so the Intel slice is unchecked: refused" >&2; exit 1
    fi
    arch -"$a" "$app/Contents/MacOS/seabass-cli" --help >/dev/null 2>&1 </dev/null ||
        { echo "  the $a slice of seabass-cli does not run" >&2; exit 1; }
    echo "  $a slice runs"
done

echo "== building $out_dmg"
rm -f "$out_dmg" || exit 1
staging="$work/dmg"
rm -rf "$staging" && mkdir -p "$staging" || exit 1
cp -R "$app" "$staging/" || exit 1
ln -s /Applications "$staging/Applications" || exit 1
hdiutil create -volname "Seabass" -srcfolder "$staging" -fs HFS+ -ov -format UDZO -quiet "$out_dmg" || exit 1
if [ "${#sign_cmd[@]}" -gt 0 ]; then
    echo "== signing the image"
    "${sign_cmd[@]}" "$out_dmg" || { echo "  the signing command failed" >&2; exit 1; }
    seabass_really_signed "$out_dmg" || { echo "  the image is not signed for distribution after signing" >&2; exit 1; }
fi
if [ "${#notarize_cmd[@]}" -gt 0 ]; then
    echo "== notarising the image"
    "${notarize_cmd[@]}" "$out_dmg" || { echo "  the notarising command failed" >&2; exit 1; }
    xcrun stapler validate "$out_dmg" || { echo "  no notarisation ticket is stapled to the image" >&2; exit 1; }
fi
# The bare filename, so `shasum -c` works wherever it is downloaded to.
( cd "$(dirname "$out_dmg")" && shasum -a 256 "$(basename "$out_dmg")" | tee "$(basename "$out_dmg").sha256" &&
    shasum -a 256 -c "$(basename "$out_dmg").sha256" >/dev/null ) ||
    { echo "  could not write a checksum that checks" >&2; exit 1; }
echo "done"
