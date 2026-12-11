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
    # One match per architecture slice: the universal binary carries the
    # signature twice, and a slice without it is a slice Gatekeeper refuses.
    local hits
    hits="$(grep -a -o -E "Developer ID Application: [^()]* \($team\)" "$exe" | wc -l)"
    if [ "$hits" -lt 2 ]; then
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
    return 0
}

# <pe file>: prints the subject of the certificate that SIGNED the file,
# the one the PKCS#7 SignerInfo names by issuer and serial in the file's
# Authenticode signature (the PE "security" directory); nothing when the
# file is not signed, not a PE file, or the signer's certificate is not
# among the certificates the signature carries. Any other certificate in
# the blob (the chain, the timestamp authority) does not count.
#
# This reads the NAME, not the chain: nothing here verifies the signature
# or that it chains to a trusted root (the system store has no
# code-signing roots), so it catches an unsigned or wrongly signed
# package, not a forged one.
seabass_pe_signer_subject() {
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
    if not off or size < 9 or off + size > len(d):
        sys.exit(0)
    # WIN_CERTIFICATE: dwLength, wRevision, wCertificateType (2 is PKCS#7),
    # then the DER.
    length, _rev, ctype = struct.unpack_from("<IHH", d, off)
except struct.error:
    sys.exit(0)
if ctype != 2 or length < 9 or length > size:
    sys.exit(0)
r = subprocess.run(["openssl", "pkcs7", "-inform", "DER", "-print"],
                   input=d[off + 8:off + length], capture_output=True)
lines = [l.strip() for l in r.stdout.decode("utf-8", "replace").splitlines()]
certs, cur = [], {}
signer = None
for i, l in enumerate(lines):
    if l.startswith("serialNumber:") and "issuer" not in cur:
        cur = {"serial": l.split(":", 1)[1].strip()}
    elif l.startswith("issuer:") and "serial" in cur and "issuer" not in cur:
        cur["issuer"] = l.split(":", 1)[1].strip()
    elif l.startswith("subject:") and "issuer" in cur:
        cur["subject"] = l.split(":", 1)[1].strip()
        certs.append(cur)
        cur = {}
    elif l.startswith("issuer_and_serial:") and signer is None:
        signer = (lines[i + 1].split(":", 1)[1].strip(),
                  lines[i + 2].split(":", 1)[1].strip())
if signer:
    for c in certs:
        if (c["issuer"], c["serial"]) == signer:
            print(c["subject"])
            break
PY
}

# <pe file>: signed by KDE e.V.: the signer's certificate names the
# organisation, ending there (not "K Desktop Environment e.V. Fake").
seabass_pe_signed_by_kde() {
    seabass_pe_signer_subject "$1" | grep -q -E 'O ?= ?K Desktop Environment e\.V\.(,|$)'
}

# The check proves the signature, not notarisation: the branch job fails
# when notarising fails, so a signed .dmg from it has been notarised.
#
# <exe> <channel>: the Windows installer is Authenticode-signed by KDE
# e.V., and so is the seabass.exe inside it (the installer carries the
# application as one nested .7z; if that cannot be opened the check fails). An installer that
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
        # shellcheck disable=SC2064
        trap "rm -rf '$tmp'; trap - RETURN" RETURN
        local inner app
        7z x -y -bd -o"$tmp/outer" "$exe" '*.7z' >/dev/null 2>&1
        inner="$(find "$tmp/outer" -type f -name '*.7z' 2>/dev/null | head -n 1)"
        if [ -n "$inner" ]; then
            # The program is bin/seabass.exe in the nested archive. 7z
            # exits 0 when a pattern matches nothing, so the file is looked
            # for afterwards, and a miss is a failure, not a pass.
            7z x -y -bd -o"$tmp/app" "$inner" 'bin/seabass.exe' >/dev/null 2>&1
            app="$(find "$tmp/app" -type f -name seabass.exe 2>/dev/null | head -n 1)"
        fi
        if [ -z "${inner:-}" ] || [ -z "${app:-}" ]; then
            why="the installer is signed, but its nested archive or the bin/seabass.exe in it could not be read, so the program's signature is unknown"
        elif ! seabass_pe_signed_by_kde "$app"; then
            why="the installer is signed but the seabass.exe inside it is not"
        fi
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
