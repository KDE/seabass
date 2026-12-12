#!/bin/bash

# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# tools/release-version.sh: which channel a build gets from the ref it is
# built on, with no CI variable. Each case runs in a subshell against a
# throwaway CMakeLists.txt that only says project(seabass VERSION ...).
#
# SEABASS_RELEASE_VERSION_SH names the file to test, tools/release-version.sh
# beside this one by default.
set -u

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
script="${SEABASS_RELEASE_VERSION_SH:-$here/../tools/release-version.sh}"
[ -f "$script" ] || { echo "no such file: $script" >&2; exit 1; }

work="$(mktemp -d "${TMPDIR:-/tmp}/seabass-release-channel.XXXXXX")" || exit 1
trap 'rm -rf "${work:?}"' EXIT

failed=0
# case <name> <declared version> <tag> <branch> <explicit channel> <want channel> <want version>
check() {
    local name="$1" declared="$2" tag="$3" branch="$4" explicit="$5" want="$6" wantversion="$7"
    mkdir -p "$work/tree"
    printf 'project(seabass VERSION %s LANGUAGES CXX C)\n' "$declared" > "$work/tree/CMakeLists.txt"
    local got
    got="$(
        unset SEABASS_RELEASE_CHANNEL
        [ -z "$explicit" ] || export SEABASS_RELEASE_CHANNEL="$explicit"
        . "$script"
        seabass_release_from_tag "$work/tree" "$tag" "$branch" 2>/dev/null || { echo "refused"; exit 0; }
        echo "$SEABASS_CHANNEL $SEABASS_VERSION"
    )"
    local expected="$want${wantversion:+ $wantversion}"
    if [ "$got" = "$expected" ]; then
        echo "ok   $name"
    else
        echo "FAIL $name: wanted '$expected', got '$got'"
        failed=1
    fi
}

check "tag wins on a branch"            1.0.5 releases/beta/1.0.5 Seabass/1.0 ""     beta   1.0.5
check "tag wins over the variable"      1.0.5 releases/stable/1.0.5 Seabass/1.0 beta stable 1.0.5
check "tag still checked against cmake" 1.0.5 releases/stable/1.0.6 Seabass/1.0 ""   refused ""
check "Seabass/1.0 at 1.0.5 is stable"  1.0.5 ""   Seabass/1.0 ""     stable 1.0.5
check "Seabass/1.0 at 1.0.0 is stable"  1.0.0 ""   Seabass/1.0 ""     stable 1.0.0
check "Seabass/1.0 at 1.0.8 is stable"  1.0.8 ""   Seabass/1.0 ""     stable 1.0.8
check "Seabass/1.1 at 1.0.9 is beta"    1.0.9 ""   Seabass/1.1 ""     beta   1.0.9
check "Seabass/1.1 at 1.0.12 is beta"   1.0.12 ""  Seabass/1.1 ""     beta   1.0.12
check "Seabass/1.2 at 1.1.9 is beta"    1.1.9 ""   Seabass/1.2 ""     beta   1.1.9
check "Seabass/1.1 at 1.1.0 is stable"  1.1.0 ""   Seabass/1.1 ""     stable 1.1.0
check "master is dev"                   1.1.8 ""   master      ""     dev    1.1.8
check "no ref at all is dev"            1.1.8 ""   ""          ""     dev    1.1.8
check "a merge request is dev"          1.0.9 ""   "" ""              dev    1.0.9
check "variable overrides on a branch"  1.0.5 ""   Seabass/1.0 dev   dev    1.0.5
check "variable can say beta"           1.0.5 ""   Seabass/1.0 beta  beta   1.0.5
check "variable wins off a branch"      1.0.5 ""   master      beta   beta   1.0.5
check "bad variable, a tag still wins"  1.0.5 releases/stable/1.0.5 Seabass/1.0 gold stable 1.0.5
check "an unknown variable is refused"  1.0.5 ""   Seabass/1.0 gold  refused ""

exit "$failed"
