#!/usr/bin/env bash

# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# Is the package a user is about to be offered signed for distribution?
# One place for the answer, so the fetch and the gate before publishing
# cannot disagree (#340: unsigned macOS packages went out three times,
# because KDE's signing service clears branches and not tags and the tag
# pipeline's jobs pass anyway).
#
# Sourced by tools/fetch-release.sh, or run as the gate:
#
#   tools/release-signatures.sh <alpha|beta|stable> <X.Y.Z>
#
# which checks both packages in ~/Seabass/releases/<channel>/ (or
# SEABASS_RELEASES_DIR) and exits non-zero unless both are signed.
# publish-release.py must not be run before that says so.
#
# Linux is the only machine needed: 7z reads the .dmg and the NSIS
# installer, and python3 plus openssl read the Authenticode signature.
# osslsigncode is not required.

# <dmg> <channel>: the macOS package's main executable carries KDE e.V.'s
# Developer ID signature, as `grep -a -c 'Developer ID Application'` shows
# it (2 in a good one, 0 in an unsigned one). The frameworks inside are
# signed even in a package Gatekeeper refuses, so only the main executable
# counts. The team is 5433B4KXM8 unless SEABASS_SIGN_TEAM_ID says otherwise,
# as in tools/macos-bundle-check.sh.
#
# The channel is NOT checked: it is only a string constant in the binary
# (seabass_version.hpp.in), not a field anything can be read from
# reliably, so a wrong channel is caught by "Verifying a build" (Settings
# shows it), not here.
seabass_macos_dmg_signed() {
    local dmg="$1" channel="$2"
    local team="${SEABASS_SIGN_TEAM_ID:-5433B4KXM8}" tmp
    local want="Developer ID Application: <name> ($team)"
    command -v 7z >/dev/null || { echo "  macos: 7z is needed to check $dmg" >&2; return 1; }
    tmp="$(mktemp -d)" || return 1
    # shellcheck disable=SC2064
    trap "rm -rf '$tmp'; trap - RETURN" RETURN
    if ! 7z x -y -bd -o"$tmp" "$dmg" '*/seabass.app/Contents/MacOS/seabass' >/dev/null 2>&1; then
        echo "  macos: could not read $dmg" >&2
        return 1
    fi
    local exe; exe="$(find "$tmp" -type f -path '*/seabass.app/Contents/MacOS/seabass' | head -n 1)"
    if [ -z "$exe" ]; then
        echo "  macos: $dmg" >&2
        echo "         has no seabass.app/Contents/MacOS/seabass: not a Seabass package." >&2
        return 1
    fi
    # The certificate's name, "Developer ID Application: <name> (<team>)",
    # as tools/macos-bundle-check.sh reads it, so the team override is real.
    if ! grep -a -q -E "Developer ID Application: [^()]* \($team\)" "$exe"; then
        echo "  macos: $dmg" >&2
        echo "         is NOT signed for distribution (no \"$want\" in its main executable)." >&2
        echo "         Gatekeeper would refuse it on users' Macs. A tag pipeline's macos:universal" >&2
        echo "         is never signed; KDE's signing service only clears the Seabass/X.Y branches." >&2
        echo "         Fix: press macos:universal in the Seabass/X.Y branch pipeline at the tag's" >&2
        echo "         commit, with the variable SEABASS_RELEASE_CHANNEL=$channel, put that .dmg" >&2
        echo "         here as $(basename "$dmg") and run this again. A .dmg built by hand is refused" >&2
        echo "         too, unless it is signed with KDE e.V.'s Developer ID. The branch must still" >&2
        echo "         be at the tag's commit; if it has moved on, cut a new tag from the branch head." >&2
        return 1
    fi
    rm -rf "$tmp"
    return 0
}

# <pe file>: prints the subjects of the certificates in the file's
# Authenticode signature (the PE "security" directory, a PKCS#7 blob), one
# per line; nothing when the file is not signed or not a PE file.
seabass_pe_signers() {
    python3 -I - "$1" <<'PY'
import struct, subprocess, sys
d = open(sys.argv[1], "rb").read()
try:
    o = struct.unpack_from("<I", d, 0x3C)[0]
    if d[o:o + 4] != b"PE\0\0":
        sys.exit(0)
    magic = struct.unpack_from("<H", d, o + 24)[0]
    dd = o + 24 + (112 if magic == 0x20B else 96)
    off, size = struct.unpack_from("<II", d, dd + 4 * 8)
except struct.error:
    sys.exit(0)
if not off or size < 9 or off + size > len(d):
    sys.exit(0)
# WIN_CERTIFICATE: 8 bytes of header, then the PKCS#7 DER.
r = subprocess.run(["openssl", "pkcs7", "-inform", "DER", "-print_certs"],
                   input=d[off + 8:off + size], capture_output=True)
for line in r.stdout.decode("utf-8", "replace").splitlines():
    if line.startswith("subject="):
        print(line)
PY
}

# <pe file>: signed by KDE e.V. (the organisation named in the signing
# certificate; the team there is a name, not an Apple-style id).
seabass_pe_signed_by_kde() {
    seabass_pe_signers "$1" | grep -q 'O = K Desktop Environment e\.V\.'
}

# The check proves the signature, not notarisation: the branch job fails
# when notarising fails, so a signed .dmg from it has been notarised.
#
# <exe> <channel>: the Windows installer is Authenticode-signed by KDE
# e.V., and so is the seabass.exe inside it when 7z can get at it (the
# installer carries the application as one nested .7z). An installer that
# is signed while its seabass.exe is not is refused too: SmartScreen and
# the first run both look at the program.
#
# The channel is not checked, for the reason given at seabass_macos_dmg_signed.
seabass_windows_exe_signed() {
    local exe="$1" channel="$2" tmp why=""
    command -v 7z >/dev/null || { echo "  windows: 7z is needed to check $exe" >&2; return 1; }
    command -v openssl >/dev/null && command -v python3 >/dev/null ||
        { echo "  windows: openssl and python3 are needed to check $exe" >&2; return 1; }
    if ! seabass_pe_signed_by_kde "$exe"; then
        why="the installer itself carries no Authenticode signature from K Desktop Environment e.V"
    else
        tmp="$(mktemp -d)" || return 1
        local inner
        7z x -y -bd -o"$tmp/outer" "$exe" '*.7z' >/dev/null 2>&1 || true
        inner="$(find "$tmp/outer" -type f -name '*.7z' 2>/dev/null | head -n 1)"
        if [ -n "$inner" ]; then
            7z x -y -bd -o"$tmp/app" "$inner" '*seabass.exe' >/dev/null 2>&1 || true
            local app; app="$(find "$tmp/app" -type f -name seabass.exe 2>/dev/null | head -n 1)"
            if [ -n "$app" ] && ! seabass_pe_signed_by_kde "$app"; then
                why="the installer is signed but the seabass.exe inside it is not"
            fi
        fi
        rm -rf "$tmp"
    fi
    if [ -n "$why" ]; then
        echo "  windows: $exe" >&2
        echo "           is NOT signed for distribution: $why." >&2
        echo "           Windows would warn every user who starts it. KDE's signing service clears" >&2
        echo "           branches, not tags, so a tag pipeline's package is unsigned." >&2
        echo "           Fix: press craft_windows_qt6_x86_64 in the Seabass/X.Y branch pipeline at the" >&2
        echo "           tag's commit, with the variable SEABASS_RELEASE_CHANNEL=$channel, put that .exe" >&2
        echo "           here as $(basename "$exe") and run this again. The branch must still be at" >&2
        echo "           the tag's commit; if it has moved on, cut a new tag from the branch head." >&2
        return 1
    fi
    return 0
}

# <channel> <version>: both packages, in the releases directory, by name.
# A package that is not there fails the gate as well.
seabass_release_signed() {
    local channel="$1" version="$2" ok=0 dest f
    dest="${SEABASS_RELEASES_DIR:-$HOME/Seabass/releases}/$channel"
    f="$dest/$(seabass_package_name "$version" "$channel" macos dmg)"
    if [ ! -f "$f" ]; then echo "  macos: $f is not there" >&2; ok=1
    elif seabass_macos_dmg_signed "$f" "$channel"; then echo "  macos:   signed ($(basename "$f"))"
    else ok=1; fi
    f="$dest/$(seabass_package_name "$version" "$channel" windows exe)"
    if [ ! -f "$f" ]; then echo "  windows: $f is not there" >&2; ok=1
    elif seabass_windows_exe_signed "$f" "$channel"; then echo "  windows: signed ($(basename "$f"))"
    else ok=1; fi
    return "$ok"
}

# Run directly, this is the gate before publish-release.py.
if [ "${BASH_SOURCE[0]}" = "$0" ]; then
    set -euo pipefail
    here="$(cd "$(dirname "$0")" && pwd)"
    . "$here/release-version.sh"
    case "${1:-}" in alpha|beta|stable) ;; *) echo "usage: $0 <alpha|beta|stable> <X.Y.Z>" >&2; exit 2 ;; esac
    [ -n "${2:-}" ] || { echo "usage: $0 <alpha|beta|stable> <X.Y.Z>" >&2; exit 2; }
    if seabass_release_signed "$1" "$2"; then
        echo "Both packages are signed for distribution."
    else
        echo >&2
        echo "Not publishing: an unsigned package must never reach the website (#340)." >&2
        exit 1
    fi
fi
