#!/bin/bash
# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#
# usage: macos_on_volume.sh exfat|fat32 <program> [arguments]
# Makes a small disk image of its own, formats and mounts it, runs the program
# with the mount point as its last argument, then detaches and deletes it.
set -eu
fs=$1
shift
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
hdiutil create -quiet -size 200m -layout NONE -type UDIF "$img"
dev=$(hdiutil attach -nomount -nobrowse "$img" | awk 'NR==1{print $1}')
# Only ever a device that hdiutil lists under this very image is formatted.
mine=$(hdiutil info | awk -v i="$img" -v d="$dev" '/^====/{p=""} /^image-path/{p=$3} $1==d && p==i{print "yes"}')
[ "$mine" = yes ] || { echo "$dev is not $img: nothing formatted"; dev=; exit 1; }
case $fs in
    exfat) newfs_exfat -v SBTEST "${dev/disk/rdisk}" >/dev/null ;;
    fat32) newfs_msdos -F 32 -c 1 -v SBTEST "${dev/disk/rdisk}" >/dev/null ;;
    *) echo "unknown filesystem $fs"; exit 1 ;;
esac
hdiutil detach -quiet "$dev"
dev=$(hdiutil attach -nobrowse -mountpoint "$mnt" "$img" | awk 'NR==1{print $1}')
touch "$mnt/.metadata_never_index"
"$@" "$mnt"
