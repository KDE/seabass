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

# When it says no, small_stick_missing names what this computer lacks.
small_stick_supported() {
    small_stick_missing=""
    if rig_is_windows; then
        small_stick_missing="a way to attach a disk image on Windows"
        return 1
    fi
    local tool tools="sqlite3 udisksctl mkfs.exfat"
    [ "$rig_os" = "Darwin" ] && tools="sqlite3 hdiutil newfs_exfat"
    for tool in $tools; do
        command -v "$tool" >/dev/null || small_stick_missing="$small_stick_missing $tool"
    done
    small_stick_missing="${small_stick_missing# }"
    [ -z "$small_stick_missing" ]
}

# udisks2 lets a desktop session attach and mount its own image unasked;
# from elsewhere it wants a password, which is refused rather than asked for.
small_stick_refused() {  # what udisksctl said
    echo "$1"
    case "$1" in
        *NotAuthorized*)
            echo "udisks2 wants a password for this, which a round does not give:"
            echo "run the round from this computer's desktop session, not over ssh" ;;
    esac
}

# macOS: whether <device> is a whole disk that hdiutil has attached from <image>.
small_stick_is_ours() {  # <device> <image>
    [[ "$1" =~ ^/dev/disk[0-9]+$ ]] || return 1
    hdiutil info | awk -v device="$1" -v image="$2" '
        /^=+$/ { mine = 0 }
        /^image-path/ { sub(/^image-path[ \t]*:[ \t]*/, ""); mine = ($0 == image) }
        mine && $1 == device { found = 1 }
        END { exit !found }'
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
        # The one line here that formats a device: it has to be our image's.
        if ! small_stick_is_ours "$small_stick_device" "$(cd "$folder" && pwd -P)/rigsmall.sparseimage"; then
            echo "$small_stick_device is not shown as $folder/rigsmall.sparseimage: not formatting it"
            small_stick_device=""  # nor detaching what may not be ours
            return 1
        fi
        newfs_exfat -b 32768 -v "$small_stick_label" "$small_stick_device" >/dev/null || return 1
        diskutil mount "$small_stick_device" >/dev/null || return 1
    else
        rm -f "$folder/rigsmall.img"
        truncate -s "${mb}M" "$folder/rigsmall.img" || return 1
        mkfs.exfat -c 32K -L "$small_stick_label" "$folder/rigsmall.img" >/dev/null || return 1
        local said
        said=$(udisksctl loop-setup --no-user-interaction -f "$folder/rigsmall.img" 2>&1) \
            || { small_stick_refused "$said"; return 1; }
        small_stick_device=$(printf '%s' "$said" | grep -o '/dev/loop[0-9]*')
        [ -n "$small_stick_device" ] || { echo "$said"; return 1; }
        # A desktop may mount it by itself first; what counts is below.
        said=$(udisksctl mount --no-user-interaction -b "$small_stick_device" 2>&1) || true
    fi
    small_stick_mount=$(device_mount_point "$small_stick_device")
    [ -n "$small_stick_mount" ] || { small_stick_refused "${said:-the image did not mount}"; return 1; }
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

# Unmounts the stick and mounts it again at the same place. Linux's exFAT
# driver needs it after a write that found the stick full: until then it
# refuses the smallest new file, with 2 MB free (measured on 7.0.0-44).
small_stick_remount() {
    [ "$rig_os" = "Darwin" ] && return 0
    local said
    sync
    said=$(udisksctl unmount --no-user-interaction -b "$small_stick_device" 2>&1) || { small_stick_refused "$said"; return 1; }
    said=$(udisksctl mount --no-user-interaction -b "$small_stick_device" 2>&1) || true
    [ "$(device_mount_point "$small_stick_device")" = "$small_stick_mount" ] && return 0
    small_stick_refused "$said"
    return 1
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
            && { udisksctl unmount --no-user-interaction -b "$small_stick_device" >/dev/null || return 1; }
        udisksctl loop-delete --no-user-interaction -b "$small_stick_device" >/dev/null || return 1
        rm -f "$1/rigsmall.img"
    fi
    small_stick_device=""
}
