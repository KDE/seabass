#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#
# Full stick backup (BackupStick::execute) of a library copy on an exFAT image
# file, loop-mounted without root (udisksctl), into an archive on local disk.
# Each run is a first, full backup into an empty archive directory, then an
# incremental one after "backup_bench touch" changed the databases and a share
# of the other files.
#
#   tools/backup-bench.sh <backup_bench> <work-dir> [runs] [source]
#
# [source] is a library tree, by default the committed fixture
# tests/fixtures/anonymized_library (its engine/ and rekordbox/ become
# "Engine Library" and PIONEER on the image), or a stick-shaped tree such as
# a copy of a real stick's library folders. It is only read.
#
# <work-dir> must be on a real disk (never /tmp, which is RAM). It gets
#   source.img    the exFAT image the library is copied to, once
#   archive/      the backup archive, emptied before every full run
#   results.tsv   one line per backup: kind (full/incremental), run, then
#                 every figure backup_bench prints, and sync_after
# Switches:
#   BB_OLD=1      the old backup code (see backup_bench_hooks.hpp); BB_OLD=both
#                 runs each backup both ways, old first, for one table
#   MUSIC_MB=n    adds n MB of 8 MiB files to the copy, standing in for audio
#   TOUCH_PCT=n   share of the non-database files the incremental run sees
#                 changed (default 5)
#   TSV=path      the results file
# A different source or MUSIC_MB needs a fresh work dir (the image is reused).
# How cold a run is without root: the image file and the archive are
# posix_fadvise(DONTNEED)'d and the image remounted before every backup, and
# backup_bench fadvises every source file; the kernel's dentry cache and the
# loop device's own buffers are not dropped.
# Never point this at a real stick without BB_STICK_SOURCE=1: the only writes
# go to the image's mount (the copy, touch, fill) and to <work-dir>.
#
# BB_STICK_SOURCE=1 benches a mounted stick as it is, as the source, reading
# it only: no image, no copy, no remount, no touch, no fill. [source] is the
# stick's mount point and must be given; MUSIC_MB and TOUCH_PCT are refused.
# Each run is a full backup into the emptied archive directory, then an
# incremental one with nothing changed (every entry carried). Cold means
# backup_bench fadvises every file it reads on the stick and the archive is
# fadvised; nothing is unmounted. The backup reads the stick the way a real
# one does, so a stick mounted with atime updates may still get access times
# written by the kernel: mount it ro or noatime for a run that writes nothing.
set -euo pipefail
here=$(dirname "$(readlink -f "$0")")
bench=$(readlink -f "$1"); work=$2; runs=${3:-3}
source=$(readlink -f "${4:-$here/../tests/fixtures/anonymized_library}")
case "$(readlink -f "$work")" in /tmp|/tmp/*|/dev/shm/*|/run/*) echo "work dir must be on a disk" >&2; exit 2;; esac
stick=${BB_STICK_SOURCE:-0}
if [ "$stick" = 1 ]; then
    [ -n "${4:-}" ] || { echo "BB_STICK_SOURCE=1 needs the stick's mount point as [source]" >&2; exit 2; }
    [ -d "$source" ] || { echo "no such directory: $source" >&2; exit 2; }
    [ "${MUSIC_MB:-0}" = 0 ] && [ -z "${TOUCH_PCT:-}" ] || { echo "BB_STICK_SOURCE=1 writes nothing to the stick: no MUSIC_MB, no TOUCH_PCT" >&2; exit 2; }
    case "$(readlink -f "$work")/" in "$source"/*) echo "the work dir (and the archive) must not be on the stick" >&2; exit 2;; esac
    opts=$(findmnt -n -o OPTIONS --target "$source" 2>/dev/null || true)
    case ",$opts," in *,ro,*|*,noatime,*) ;; *) echo "note: $source is mounted with atime updates ($opts); reads may still update access times" >&2;; esac
else
    case "$source" in /media/*|/run/media/*) echo "source must not be a mounted stick (BB_STICK_SOURCE=1 to read one)" >&2; exit 2;; esac
fi
mkdir -p "$work/archive"
img=$work/source.img
archive=$work/archive/BENCH.zip
tsv=${TSV:-$work/results.tsv}
music=${MUSIC_MB:-0}
touchpct=${TOUCH_PCT:-5}
case "${BB_OLD:-}" in both) ways="1 0";; "") ways="0";; *) ways="1";; esac

loopdev=""
mnt=""
mount_image() {
    loopdev=$(udisksctl loop-setup -f "$img" --no-user-interaction | sed -n 's/.* as \(\/dev\/loop[0-9]*\).*/\1/p')
    mnt=$(udisksctl mount -b "$loopdev" --no-user-interaction | sed -n 's/^Mounted .* at //p' | sed 's/\.$//')
    [ -n "$mnt" ] || { echo "could not mount the image" >&2; exit 1; }
}
unmount_image() {
    [ -n "$mnt" ] && udisksctl unmount -b "$loopdev" --no-user-interaction >/dev/null
    [ -n "$loopdev" ] && udisksctl loop-delete -b "$loopdev" --no-user-interaction >/dev/null
    loopdev=""; mnt=""
}
trap 'unmount_image || true' EXIT

drop_file() { [ -f "$1" ] && python3 -I -c 'import os,sys; fd=os.open(sys.argv[1],os.O_RDONLY); os.posix_fadvise(fd,0,0,os.POSIX_FADV_DONTNEED)' "$1"; true; }
if [ "$stick" = 1 ]; then
    # The stick stays mounted; backup_bench drops its files from the cache.
    mnt=$source
    cold() { sync; drop_file "$archive"; }
    mount_image() { :; }
    unmount_image() { :; }
else
    cold() { sync; unmount_image; drop_file "$img"; drop_file "$archive"; mount_image; }
fi

if [ "$stick" != 1 ] && [ ! -f "$img" ]; then
    size=$(du -sb "$source" | cut -f1)
    # Room for the library and the music plus 10% and the exFAT bitmaps;
    # fallocate so that extent allocation of the image never lands in a run.
    fallocate -l $(( size / 100 * 110 + music * 1100000 + 512*1024*1024 )) "$img"
    mkfs.exfat -L BENCHBKP "$img" >/dev/null
    mount_image
    echo "copying $source onto the image once"
    if [ -d "$source/engine" ] && [ -d "$source/rekordbox" ]; then
        cp -r "$source/engine" "$mnt/Engine Library"
        cp -r "$source/rekordbox" "$mnt/PIONEER"
    else
        cp -r "$source/." "$mnt/"
    fi
    [ "$music" -gt 0 ] && "$bench" fill "$mnt" "$music"
    unmount_image
fi

backup() {  # kind run
    local kind=$1 run=$2 old out s0 s1
    for old in $ways; do
        if [ "$kind" = full ]; then rm -f "$work/archive/"*; fi
        cold
        echo "load before: $(cut -d' ' -f1-3 /proc/loadavg)  run $run $kind old=$old"
        if [ "$old" = 1 ]; then out=$(BB_OLD=1 "$bench" backup "$mnt" "$archive"); else out=$(env -u BB_OLD "$bench" backup "$mnt" "$archive"); fi
        # Count the time the page cache still owes the disk, too.
        s0=$(date +%s.%N); sync; s1=$(date +%s.%N)
        printf '%s\t%s\t%s sync_after=%s\n' "$kind" "$run" "$(echo "$out" | tr '\n' ' ')" "$(echo "$s1 - $s0" | bc)" >> "$tsv"
        echo "$out" | grep -E '^(status|wall|mbps)=' | tr '\n' ' '; echo
        # Both ways of an incremental run see the same changes.
        if [ "$stick" != 1 ] && [ "$kind" = incremental ] && [ "$old" = 1 ] && [ "$ways" = "1 0" ]; then
            "$bench" touch "$mnt" "$touchpct" >/dev/null
        fi
    done
}

: > "$tsv"
for run in $(seq 1 "$runs"); do
    backup full "$run"
    [ "$stick" = 1 ] || "$bench" touch "$mnt" "$touchpct" >/dev/null
    backup incremental "$run"
done
unmount_image

# Median and spread (min..max) of every figure, per kind and way.
python3 -I - "$tsv" <<'EOF'
import sys, statistics, collections
rows = collections.defaultdict(lambda: collections.defaultdict(list))
for line in open(sys.argv[1]):
    kind, run, rest = line.rstrip("\n").split("\t", 2)
    fig = dict(kv.split("=", 1) for kv in rest.split() if "=" in kv)
    for k, v in fig.items():
        try:
            value = float(v)
        except ValueError:
            continue
        rows[(kind, fig.get("old", "0"))][k].append(value)
for (kind, old), figs in sorted(rows.items()):
    print(f"== {kind} old={old} ({len(figs['wall'])} runs)")
    for k, vs in figs.items():
        if k in ("old",):
            continue
        print(f"  {k:16s} {statistics.median(vs):12.3f}   {min(vs):.3f}..{max(vs):.3f}")
EOF
