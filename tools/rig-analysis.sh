#!/usr/bin/env bash

# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# Release rig checks A1 to A10 and FB10 to FB12 (issue #245): what a DJ
# typed, coloured and looped is still there after Seabass moved it, and
# full stick backups stay whole when something is in the way.
#
#   tools/rig-analysis.sh
#   SEABASS_BUILD_DIR=~/builds/seabass ...   a build outside <repo>/build
#   RIG_ANALYSIS_PARTS="A1 FB10" ...         only these
#
# No stick and no person: tools/rig_analysis.cpp and tools/rig_backups.cpp
# lay virtual sticks out in a scratch folder, from tests/fixtures/
# testshark_t73. Their headers say what each check does. The board rows:
#   A1-analyse-again-and-restore
#   A2-analyse-again-killed
#   A3-engine-wins-conflict
#   A4-align-and-put-back
#   A5-lost-analyses-two-sticks    (not on Windows, where two folders are one stick)
#   A6-no-tempo-jumps
#   A7-damaged-cue-lists
#   A8-early-cues-stay
#   A9-cue-one-library-lacks
#   A10-metadata-comes-back
#   FB10-two-backups-one-name
#   FB11-stick-pulled-or-swapped   (not on Windows, which will not rename a folder
#                                   with files open in it, as a pull needs here)
#   FB12-update-killed
#
# The last line is "RIG RESULT: PASS" or "RIG RESULT: FAIL".
set -u

here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/.." && pwd)"
. "$here/rig-platform.sh"
. "$here/rig-parts.sh"
build="${SEABASS_BUILD_DIR:-$root/build}"
fixture="$root/tests/fixtures/testshark_t73"
export QT_QPA_PLATFORM=offscreen
export QT_FORCE_STDERR_LOGGING=1
export SEABASS_IGNORE_REMOVABLE_MEDIA=1

row_of() {
    case "$1" in
        A1) echo A1-analyse-again-and-restore ;;
        A2) echo A2-analyse-again-killed ;;
        A3) echo A3-engine-wins-conflict ;;
        A4) echo A4-align-and-put-back ;;
        A5) echo A5-lost-analyses-two-sticks ;;
        A6) echo A6-no-tempo-jumps ;;
        A7) echo A7-damaged-cue-lists ;;
        A8) echo A8-early-cues-stay ;;
        A9) echo A9-cue-one-library-lacks ;;
        A10) echo A10-metadata-comes-back ;;
        FB10) echo FB10-two-backups-one-name ;;
        FB11) echo FB11-stick-pulled-or-swapped ;;
        FB12) echo FB12-update-killed ;;
    esac
}

all="A1 A2 A3 A4 A5 A6 A7 A8 A9 A10 FB10 FB11 FB12"
rig_is_windows && all="${all/A5 /}" && all="${all/FB11 /}"
parts="${RIG_ANALYSIS_PARTS:-$all}"
for part in $parts; do
    if [ -z "$(row_of "$part")" ]; then
        echo "RIG_ANALYSIS_PARTS names no check called $part"
        echo "RIG RESULT: FAIL"
        exit 1
    fi
    rig_parts_declare "$(row_of "$part")"
done

failed=0
for part in $parts; do
    echo "=== $(row_of "$part")"
    program=rig_analysis
    case "$part" in FB*) program=rig_backups ;; esac
    rc=0
    "$build/$program" "$fixture" "$part" || rc=1
    rig_part_rc "$(row_of "$part")" "$rc"
    [ "$rc" -eq 0 ] || failed=1
done
rig_parts_finish
if [ "$failed" -eq 0 ]; then
    echo "RIG RESULT: PASS"
else
    echo "RIG RESULT: FAIL"
fi
exit "$failed"
