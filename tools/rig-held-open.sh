#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# The held-open round (#520), on a Windows machine, in MSYS2: whether
# Windows tells Seabass who has a library open on FAT32 and exFAT, where a
# program's write leaves the file's time as it was while it keeps the file
# open.
#
#   tools/rig-held-open.sh <build dir> <drive letter>... [--network <folder>]
#
#   e.g. tools/rig-held-open.sh builds/win R S
#
# Each drive letter is a disk that is there already (FAT32 or exFAT, an
# NTFS one for comparison): this creates, formats and mounts nothing. On
# each it makes one folder, seabass-held-open, and takes it away again.
# The build dir has the targets rig_held_open and rig_hold_library (the
# latter built as "Engine DJ.exe"). The checks are tools/rig_held_open.cpp's.
#
# Results: one TSV and one Markdown file in $RIG_RESULTS (default
# ./held-open-results), named by date. Exits non-zero if any check failed,
# a drive is missing, or a protected stick is plugged in.

set -u
# A FAIL from the checker must not end as tee's success.
set -o pipefail

here="$(cd "$(dirname "$0")" && pwd)"
# shellcheck source=tools/rig-platform.sh
. "$here/rig-platform.sh"

if [ $# -lt 2 ]; then
    echo "usage: $0 <build dir> <drive letter>... [--network <folder>]" >&2
    exit 2
fi
build="$1"
shift
drives=()
network=""
while [ $# -gt 0 ]; do
    case "$1" in
        --network) network="${2:-}"; shift 2 ;;
        [A-Za-z]|[A-Za-z]:) drives+=("$(printf '%s' "${1%:}" | tr '[:lower:]' '[:upper:]')"); shift ;;
        *) echo "REFUSED: \"$1\" is not a drive letter. Nothing was run." >&2; exit 2 ;;
    esac
done

if ! rig_is_windows; then
    echo "REFUSED: the held-open round runs on Windows only (in MSYS2): it asks Windows who has a file open." >&2
    exit 2
fi
refuse_if_protected_sticks_inserted

checker="$build/rig_held_open.exe"
holder="$build/Engine DJ.exe"
for tool in "$checker" "$holder"; do
    if [ ! -x "$tool" ]; then
        echo "REFUSED: $tool is missing. Build the targets rig_held_open and rig_hold_library first. Nothing was run." >&2
        exit 2
    fi
done

results="${RIG_RESULTS:-./held-open-results}"
mkdir -p "$results"
stamp="$(date +%Y%m%d-%H%M%S)"
tsv="$results/$stamp-windows-held-open.tsv"
report="$results/$stamp-windows-held-open.md"
printf 'drive\tmode\tcheck\tresult\tdetail\n' > "$tsv"

status=0
{
    echo "# Held-open round, $(date '+%Y-%m-%d %H:%M')"
    echo
    echo "Windows: $(cmd.exe /c ver 2>/dev/null | tr -d '\r' | grep -v '^$')"
    echo
} > "$report"
for d in "${drives[@]}"; do
    if [ ! -d "/${d,,}/" ]; then
        echo "FAIL: drive $d: is not there" | tee -a "$report"
        printf '%s:\t-\tdrive\tFAIL\tnot there\n' "$d" >> "$tsv"
        status=1
        continue
    fi
    fstype="$(fsutil fsinfo volumeinfo "${d}:" 2>/dev/null | awk -F' : ' '/^File System Name/ {print $2; exit}' | tr -d '\r')"
    echo "## $d: (${fstype:-filesystem unknown})" >> "$report"
    args=("${d}:\\" "$holder" "$tsv")
    if [ -n "$network" ]; then
        args+=(--network "$network")
        network=""  # asked once
    fi
    if ! "$checker" "${args[@]}" | tee -a "$report"; then
        status=1
    fi
    echo >> "$report"
done

echo "TSV: $tsv"
echo "Report: $report"
if [ $status -ne 0 ]; then
    echo "FAILED: see the FAIL lines above." >&2
fi
exit $status
