#!/bin/bash
# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#
# usage: macos_on_volume.sh exfat|fat32 [--foreign-names] <program> [arguments]
# Makes a small disk image of its own, formats and mounts it, runs the program
# with the mount point as its last argument, then detaches and deletes it.
# With --foreign-names the program runs three times: with --prepare it creates
# placeholder files, which macos_foreign_names.py then renames on the raw device;
# without, it works on those names; with --verify it looks at what is left, under
# the placeholder names again.
set -eu
fs=$1
shift
foreign=
if [ "$1" = --foreign-names ]; then foreign=1; shift; fi
work=$(mktemp -d "${TMPDIR:-/tmp}/seabass-volume.XXXXXX")
work=$(cd "$work" && pwd -P)
img=$work/volume.dmg
mnt=$work/volume
dev=
cleanup() {
    if [ -n "$dev" ]; then hdiutil detach -quiet "$dev" || hdiutil detach -force -quiet "$dev" || true; fi
    # Never past a mounted volume: rmdir refuses a mount point.
    rmdir "$mnt" 2>/dev/null || true
    rm -f "$img"
    rmdir "$work" 2>/dev/null || true
}
trap cleanup EXIT
mkdir "$mnt"
# Attached without mounting, and only ever a device that hdiutil lists under
# this very image: it is formatted and written raw.
attach_raw() {
    dev=$(hdiutil attach -nomount -nobrowse "$img" | awk 'NR==1{print $1}')
    mine=$(hdiutil info | awk -v i="$img" -v d="$dev" '/^====/{p=""} /^image-path/{p=$3} $1==d && p==i{print "yes"}')
    [ "$mine" = yes ] || { echo "$dev is not $img: nothing written"; dev=; exit 1; }
}
detach() {
    hdiutil detach -quiet "$dev"
    dev=
}
mount_volume() {
    dev=$(hdiutil attach -nobrowse -mountpoint "$mnt" "$img" | awk 'NR==1{print $1}')
    touch "$mnt/.metadata_never_index"
}
foreign_names() {
    detach
    attach_raw
    python3 "$(dirname "$0")/macos_foreign_names.py" "$1" "$fs" "${dev/disk/rdisk}"
    detach
    mount_volume
}
hdiutil create -quiet -size 200m -layout NONE -type UDIF "$img"
attach_raw
case $fs in
    exfat) newfs_exfat -v SBTEST "${dev/disk/rdisk}" >/dev/null ;;
    fat32) newfs_msdos -F 32 -c 1 -v SBTEST "${dev/disk/rdisk}" >/dev/null ;;
    *) echo "unknown filesystem $fs"; exit 1 ;;
esac
detach
mount_volume
if [ -z "$foreign" ]; then
    "$@" "$mnt"
    exit
fi
"$@" --prepare "$mnt"
foreign_names out
status=0
"$@" "$mnt" || status=1
foreign_names back
"$@" --verify "$mnt" || status=1
exit $status
