#!/usr/bin/env bash

# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# Brings a release's packages down from Invent CI so they can be checked
# on real machines before anybody is offered them.
#
#   tools/fetch-release.sh beta 0.2.1 --watch    # wait for CI, then fetch
#   tools/fetch-release.sh beta 0.2.1            # fetch what is there now
#
# They land in ~/Seabass/releases/<channel>/ as
#   seabass-<version>_<channel>_<linux|windows|macos>.<extension>
# which is the same name and shape the website serves them under, so
# publishing is a copy and not a rename.
#
# Invent is public and so are its artifacts: no token for the ordinary
# case. Set SEABASS_INVENT_TOKEN for a job whose artifacts are not.

set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/.." && pwd)"
. "$here/release-version.sh"

API="https://invent.kde.org/api/v4"
PROJECT="multimedia%2Fseabass"
DEST_ROOT="${SEABASS_RELEASES_DIR:-$HOME/Seabass/releases}"

channel="${1:-}"
version="${2:-}"
watch=0
[ "${3:-}" = "--watch" ] && watch=1

case "$channel" in
    alpha|beta|stable) ;;
    *) echo "usage: $0 <alpha|beta|stable> <X.Y.Z> [--watch]" >&2; exit 2 ;;
esac
[ -n "$version" ] || { echo "usage: $0 <alpha|beta|stable> <X.Y.Z> [--watch]" >&2; exit 2; }

tag="releases/$channel/$version"
dest="$DEST_ROOT/$channel"
mkdir -p "$dest"

auth=()
[ -z "${SEABASS_INVENT_TOKEN:-}" ] || auth=(--header "PRIVATE-TOKEN: $SEABASS_INVENT_TOKEN")

api() { curl -fsS "${auth[@]}" "$@"; }

pipeline_id() {
    api "$API/projects/$PROJECT/pipelines?ref=$(printf '%s' "$tag" | jq -sRr @uri)&per_page=1" \
        | jq -r '.[0].id // empty'
}

pipeline_status() {  # <id>
    api "$API/projects/$PROJECT/pipelines/$1" | jq -r '.status'
}

# <dmg> <channel>: the macOS package's main executable carries KDE e.V.'s
# Developer ID signature. Checked on Linux, without a Mac: only the main
# executable is pulled out of the image (7z reads a .dmg) and searched for
# the certificate's name, as `grep -a -c 'Developer ID Application'` shows
# it (2 in a good one, 0 in an unsigned one). The frameworks inside are
# signed even in a package Gatekeeper refuses, so they prove nothing; the
# main executable is the one that counts. The team is 5433B4KXM8 unless
# SEABASS_SIGN_TEAM_ID says otherwise, as in tools/macos-bundle-check.sh.
#
# The channel is NOT checked: it is only a string constant in the binary
# (seabass_version.hpp.in), not a field anything can be read from
# reliably, so a wrong channel is caught by "Verifying a build" (Settings
# shows it), not here.
seabass_macos_dmg_signed() {
    local dmg="$1" channel="$2"
    local team="${SEABASS_SIGN_TEAM_ID:-5433B4KXM8}" tmp
    local want="Developer ID Application: K Desktop Environment e.V. ($team)"
    command -v 7z >/dev/null || { echo "  macos: 7z is needed to check $dmg" >&2; return 1; }
    tmp="$(mktemp -d)"
    if ! 7z x -y -bd -o"$tmp" "$dmg" '*/seabass.app/Contents/MacOS/seabass' >/dev/null 2>&1; then
        echo "  macos: could not read $dmg" >&2
        rm -rf "$tmp"
        return 1
    fi
    local exe; exe="$(find "$tmp" -type f -path '*/seabass.app/Contents/MacOS/seabass' | head -n 1)"
    if [ -z "$exe" ] || ! grep -a -q -F "$want" "$exe"; then
        rm -rf "$tmp"
        echo "  macos: $dmg" >&2
        echo "         is NOT signed for distribution (no \"$want\" in its main executable)." >&2
        echo "         Gatekeeper would refuse it on users' Macs. A tag pipeline's macos:universal" >&2
        echo "         is never signed; KDE's signing service only clears the Seabass/X.Y branches." >&2
        echo "         Fix: press macos:universal in the Seabass/X.Y branch pipeline at the tag's" >&2
        echo "         commit, with the variable SEABASS_RELEASE_CHANNEL=$channel, put that .dmg" >&2
        echo "         here as $(basename "$dmg") and run this again." >&2
        return 1
    fi
    rm -rf "$tmp"
    return 0
}

id="$(pipeline_id || true)"
if [ -z "$id" ]; then
    echo "no pipeline for $tag yet." >&2
    echo "Invent starts one when the tag is pushed; tools/release.sh does that." >&2
    exit 1
fi
echo "pipeline $id for $tag: https://invent.kde.org/multimedia/seabass/-/pipelines/$id"

if [ "$watch" -eq 1 ]; then
    # Slowly. A full lane is tens of minutes and there is nothing to do
    # but wait; a tight loop only annoys the server.
    while :; do
        state="$(pipeline_status "$id")"
        printf '%s  %s\n' "$(date +%H:%M:%S)" "$state"
        case "$state" in
            success|failed|canceled|skipped) break ;;
        esac
        sleep 60
    done
    if [ "$state" != "success" ]; then
        echo "pipeline $state: nothing worth downloading. Read the jobs before re-tagging." >&2
        exit 1
    fi
fi

# Which job carries which platform's package. A job that is not there --
# no Windows runner registered, say -- is reported, not silently skipped:
# a release missing a platform must be a decision, never an oversight.
#
# The names are Invent's, exactly. Two of the three here were wrong for
# as long as this script existed and nobody found out, because it had
# never been run against a real tag: "windows:package" is the MSYS2 job
# that no runner picks up, and the macOS job is craft_macos_qt6_arm64,
# not craft_macos_arm64_qt6. Both reported the platform missing, which
# reads exactly like a job that did not run.
want_linux="linux:package"
# The Craft job, not the MSYS2 windows:package: that chain has no runner
# (docs/releasing.md, "Packages before the tag").
want_windows="craft_windows_qt6_x86_64"
# One universal package on Qt 6.8, macOS 12 and later, since 2026-10-09;
# the Craft halves it was merged from are parked. On a tag it is signed ad
# hoc, so what this fetches is refused by seabass_macos_dmg_signed below;
# the publishable one comes from the branch pipeline (docs/releasing.md,
# "Signing depends on the ref").
want_macos_universal="macos:universal"

jobs="$(api "$API/projects/$PROJECT/pipelines/$id/jobs?per_page=100")"

fetch_job() {  # <job name> <os> <extension>
    local name="$1" os="$2" ext="$3"
    local job_id status
    job_id="$(printf '%s' "$jobs" | jq -r --arg n "$name" '[.[] | select(.name == $n)] | .[0].id // empty')"
    status="$(printf '%s' "$jobs" | jq -r --arg n "$name" '[.[] | select(.name == $n)] | .[0].status // "missing"')"
    if [ -z "$job_id" ]; then
        echo "  $os: no job named $name in this pipeline"
        return 1
    fi
    if [ "$status" != "success" ]; then
        echo "  $os: $name is $status, so there is no package to take"
        return 1
    fi
    local target; target="$dest/$(seabass_package_name "$version" "$channel" "$os" "$ext")"
    local tmp; tmp="$(mktemp -d)"
    if ! curl -fsSL "${auth[@]}" "$API/projects/$PROJECT/jobs/$job_id/artifacts" -o "$tmp/artifacts.zip"; then
        echo "  $os: $name has no artifacts archive"
        rm -rf "$tmp"
        return 1
    fi
    ( cd "$tmp" && unzip -q artifacts.zip )
    # The one file of that kind in the archive. More than one is not a
    # thing to guess at: say so and let a person look.
    local found; found="$(find "$tmp" -type f -name "*.$ext" ! -name "artifacts.zip" | sort)"
    local count; count="$(printf '%s\n' "$found" | grep -c . || true)"
    if [ "$count" != "1" ]; then
        echo "  $os: expected one .$ext in $name's artifacts, found $count"
        printf '%s\n' "$found" | sed 's/^/      /'
        rm -rf "$tmp"
        return 1
    fi
    mv "$found" "$target"
    rm -rf "$tmp"
    printf '  %-8s %s\n' "$os:" "$target"
    printf '           %s\n' "$(sha256sum "$target" | cut -d" " -f1)"
    return 0
}

echo "into $dest:"
missing=0
fetch_job "$want_linux" linux tar.gz || missing=1
fetch_job "$want_windows" windows exe || missing=1
universal="$dest/$(seabass_package_name "$version" "$channel" macos dmg)"
# A universal package already in place (built by hand on a Mac with
# tools/macos-monterey-dmg.sh, or taken on an earlier run) is kept.
if [ ! -f "$universal" ]; then
    if ! fetch_job "$want_macos_universal" macos dmg; then
        missing=1
        echo "         press $want_macos_universal in the Seabass/X.Y branch pipeline at the tag's"
        echo "         commit with SEABASS_RELEASE_CHANNEL=$channel (signed; the tag's job is not),"
        echo "         or build it on a Mac (docs/releasing.md, \"A universal macOS package\")"
        echo "         and put it here as:"
        echo "           $(seabass_package_name "$version" "$channel" macos dmg)"
    fi
else
    echo "  macos:   $universal (already here, kept)"
    echo "           $(sha256sum "$universal" | cut -d" " -f1)"
fi
# Whatever its source, a macOS package that is not signed for distribution
# is never complete. The tag pipeline's dmg fails here, on purpose.
if [ -f "$universal" ] && ! seabass_macos_dmg_signed "$universal" "$channel"; then
    missing=1
fi

echo
if [ "$missing" -eq 1 ]; then
    echo "Not every platform has a package yet. Publishing a release that is missing"
    echo "one is a decision to take deliberately, not by not noticing."
    exit 1
fi
echo "All three are here. Install and run each one before publishing:"
echo "  docs/releasing.md, \"Verifying a build\""
