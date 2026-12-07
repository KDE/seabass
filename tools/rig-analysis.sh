#!/usr/bin/env bash

# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# Release rig checks A1 to A3 (issue #245): what a DJ typed, coloured and
# looped is still there after Seabass moved it.
#
#   tools/rig-analysis.sh
#   SEABASS_BUILD_DIR=~/builds/seabass ...   a build outside <repo>/build
#   RIG_ANALYSIS_PARTS="A1 A3" ...           only these
#
# No stick and no person: tools/rig_analysis.cpp lays a virtual stick out
# in a scratch folder, from tests/fixtures/testshark_t73. Its header says
# what each check does. Three board rows:
#   A1-analyse-again-and-restore
#   A2-analyse-again-killed
#   A3-engine-wins-conflict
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
    esac
}

parts="${RIG_ANALYSIS_PARTS:-A1 A2 A3}"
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
    rc=0
    "$build/rig_analysis" "$fixture" "$part" || rc=1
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
