#!/usr/bin/env bash

# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# A stick of a few hundred MB in a disk image, holding the fixture's
# libraries, for the checks that need a full stick: filling it takes
# seconds, where filling a real one takes half an hour.
#
# Linux attaches the image through udisks2, macOS through hdiutil; Windows
# has no unprivileged way to attach one. Sourced after rig-platform.sh.

small_stick_label=RIGSMALL
small_stick_device=""

small_stick_supported() {
    rig_is_windows && return 1
    command -v sqlite3 >/dev/null || return 1
    if [ "$rig_os" = "Darwin" ]; then
        command -v hdiutil >/dev/null && command -v newfs_exfat >/dev/null
    else
        command -v udisksctl >/dev/null && command -v mkfs.exfat >/dev/null
    fi
}

# Makes and mounts the stick; its mount point is left in small_stick_mount.
# Clusters of 32 KiB, as on the real sticks.
small_stick_make() {  # <folder for the image> <fixture> [MB, default 400]
    local folder="$1" fixture="$2" mb="${3:-400}"
    small_stick_mount=""
    mkdir -p "$folder" || return 1
    if [ "$rig_os" = "Darwin" ]; then
        rm -f "$folder/rigsmall.sparseimage"
        hdiutil create -size "${mb}m" -type SPARSE -layout NONE "$folder/rigsmall" >/dev/null || return 1
        small_stick_device=$(hdiutil attach -nomount "$folder/rigsmall.sparseimage" | awk 'NR==1 {print $1}')
        [ -n "$small_stick_device" ] || return 1
        newfs_exfat -b 32768 -v "$small_stick_label" "$small_stick_device" >/dev/null || return 1
        diskutil mount "$small_stick_device" >/dev/null || return 1
    else
        rm -f "$folder/rigsmall.img"
        truncate -s "${mb}M" "$folder/rigsmall.img" || return 1
        mkfs.exfat -c 32K -L "$small_stick_label" "$folder/rigsmall.img" >/dev/null || return 1
        small_stick_device=$(udisksctl loop-setup -f "$folder/rigsmall.img" | grep -o '/dev/loop[0-9]*')
        [ -n "$small_stick_device" ] || return 1
        # A desktop may mount it by itself first; what counts is below.
        udisksctl mount -b "$small_stick_device" >/dev/null 2>&1 || true
    fi
    small_stick_mount=$(device_mount_point "$small_stick_device")
    [ -n "$small_stick_mount" ] || return 1
    mkdir -p "$small_stick_mount/PIONEER" "$small_stick_mount/Engine Library" || return 1
    cp -R "$fixture/rekordbox/." "$small_stick_mount/PIONEER/" || return 1
    cp -R "$fixture/engine/." "$small_stick_mount/Engine Library/" || return 1
    # The fixture may be checked out read-only, and the saves write these.
    chmod -R u+w "$small_stick_mount/PIONEER" "$small_stick_mount/Engine Library" 2>/dev/null
    # The fixture's Engine library is behind its export.pdb. Level them, as
    # on a stick in use: saves and undos level them, so from behind, a whole
    # undo would not come back to the baseline.
    local sequence
    sequence=$(od -A n -t u4 -j 20 -N 4 "$small_stick_mount/PIONEER/rekordbox/export.pdb" | tr -d ' ')
    sqlite3 "$small_stick_mount/Engine Library/Database2/m.db" \
        "UPDATE Information SET lastRekordBoxLibraryImportReadCounter = $sequence;" || return 1
    sync
}

# Takes the stick away again; does nothing when there is none.
small_stick_remove() {  # <folder for the image>
    [ -n "$small_stick_device" ] || return 0
    sync
    if [ "$rig_os" = "Darwin" ]; then
        hdiutil detach "$small_stick_device" >/dev/null 2>&1 \
            || hdiutil detach "$small_stick_device" -force >/dev/null || return 1
        rm -f "$1/rigsmall.sparseimage"
    else
        [ -n "$(device_mount_point "$small_stick_device")" ] \
            && { udisksctl unmount -b "$small_stick_device" >/dev/null || return 1; }
        udisksctl loop-delete -b "$small_stick_device" >/dev/null || return 1
        rm -f "$1/rigsmall.img"
    fi
    small_stick_device=""
}
