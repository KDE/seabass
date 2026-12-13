#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#
# Issue #341: restore of a stick backup ZIP against a plain copy of the same
# files, on an exFAT image file, loop-mounted without root (udisksctl).
#
#   tools/restore-bench.sh <restore_bench> <zip> <work-dir> [runs]
#
# <work-dir> must be on a real disk (never /tmp, which is RAM). It gets
#   tree/         the zip unpacked once (the native copy's source)
#   target.img    the exFAT image the files are written to
#   results.tsv   one line per run: mode, run, then every figure (TSV=path to
#                 name another file; MODES="restore" or "copy" for one side;
#                 RB_NO_SHA=1 / RB_NO_FSYNC=1 are the what-if switches)
# The zip and the tree are only read. Between runs the target is emptied,
# unmounted, its image dropped from the page cache and mounted again. How cold
# that is without root: the source files are posix_fadvise(DONTNEED)'d, and so
# is the image file; the kernel's own caches (dentries, loop-device buffers)
# are not dropped.
# Never point this at a real stick: it only ever writes to the image's mount.
set -euo pipefail
bench=$(readlink -f "$1"); zip=$(readlink -f "$2"); work=$3; runs=${4:-3}
case "$(readlink -f "$work")" in /tmp|/tmp/*|/dev/shm/*|/run/*) echo "work dir must be on a disk" >&2; exit 2;; esac
mkdir -p "$work"
img=$work/target.img
tree=$work/tree
tsv=${TSV:-$work/results.tsv}

if [ ! -d "$tree" ] || [ -z "$(ls -A "$tree")" ]; then
    mkdir -p "$tree"
    echo "unpacking $zip once"
    unzip -q -o "$zip" -d "$tree"
fi
sync
unpacked=$(du -sb "$tree" | cut -f1)
if [ ! -f "$img" ]; then
    # Room for the files plus 5% and the exFAT bitmaps; fallocate so that
    # extent allocation of the image never lands in a timed run.
    fallocate -l $(( unpacked / 100 * 105 + 512*1024*1024 )) "$img"
    mkfs.exfat -L BENCH341 "$img" >/dev/null
fi

loopdev=""
mnt=""
mount_target() {
    loopdev=$(udisksctl loop-setup -f "$img" --no-user-interaction | sed -n 's/.* as \(\/dev\/loop[0-9]*\).*/\1/p')
    mnt=$(udisksctl mount -b "$loopdev" --no-user-interaction | sed -n 's/^Mounted .* at //p' | sed 's/\.$//')
    [ -n "$mnt" ] || { echo "could not mount the image" >&2; exit 1; }
}
unmount_target() {
    [ -n "$mnt" ] && udisksctl unmount -b "$loopdev" --no-user-interaction >/dev/null
    [ -n "$loopdev" ] && udisksctl loop-delete -b "$loopdev" --no-user-interaction >/dev/null
    loopdev=""; mnt=""
}
trap 'unmount_target || true' EXIT

drop_image() { python3 -I -c 'import os,sys; fd=os.open(sys.argv[1],os.O_RDONLY); os.posix_fadvise(fd,0,0,os.POSIX_FADV_DONTNEED)' "$img"; }

: > "$tsv"
for run in $(seq 1 "$runs"); do
    for mode in ${MODES:-restore copy}; do
        mount_target
        # Empty it, then make it cold again.
        find "$mnt" -mindepth 1 -delete
        sync; unmount_target; drop_image; mount_target
        echo "load before: $(cut -d' ' -f1-3 /proc/loadavg)  run $run $mode"
        if [ "$mode" = restore ]; then
            out=$("$bench" restore "$zip" "$mnt")
        else
            out=$("$bench" copy "$zip" "$tree" "$mnt")
        fi
        # Count the time the page cache still owes the drive, too.
        s0=$(date +%s.%N); sync; s1=$(date +%s.%N)
        echo "$out" | tr '\n' ' ' | sed "s/^/$mode\t$run\t/; s/\$/ sync_after=$(echo "$s1 - $s0" | bc)/" >> "$tsv"
        echo >> "$tsv"
        echo "$out" | grep -E '^(wall|mbps)='
        unmount_target
    done
done
cat "$tsv"
