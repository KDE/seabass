#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#
# An exact restore onto a drive that starts to fail half way (#524): does
# Seabass say so, and leave what only the drive has? Linux.
#
#   tools/restore-failing-drive.sh <restore_failing_drive> [log]    run it, not with sudo
#   tools/restore-failing-drive.sh --plan                           only say what it would do
#
# The drive is an image file in memory (/dev/shm). A device-mapper device lies
# on top of it, the one thing that can start to fail on demand. That needs
# root: sudo is called for the steps named below and asks for the password
# itself. No other drive is read, written or mounted.
#
# Exit 0: every round came out as it should. 1: one did not. 2: it did not run.
set -uo pipefail
export LC_ALL=C.UTF-8
# Set in ctest's environment only: it takes the flushes out of the tests.
unset SEABASS_TESTS_NO_SYNCS

name=seabass-failing-drive
work=/dev/shm/$name
img=$work/drive.img
mnt=$work/mount
dev=/dev/mapper/$name
mib=512
sectors=$((mib * 2048))

plan() {
    cat <<TEXT
This tests a restore onto a drive that starts to fail half way.
The "drive" is a file of $mib MiB in memory: $img
No real drive is used, and nothing outside $work is written, but the log.

With sudo, and only these:
  modprobe dm-flakey            load the kernel's module for a failing device
  losetup                       one new loop device for that file, and its removal
  dmsetup                       one new device, $name, and its removal
  mount, umount                 that device, on $mnt

It takes a few minutes. The kernel writes I/O errors for "dm-..." and "FAT-fs"
into its log: they belong to this test. A file manager may show the drive for a
moment: please leave it alone.
At the end, also after an error or Ctrl-C, everything above is taken away again.
TEXT
}

if [ "${1:-}" = --plan ]; then plan; exit 0; fi
refuse() { echo "Not started: $*" >&2; exit 2; }

[ "$(uname -s)" = Linux ] || refuse "this needs Linux."
[ "$(id -u)" != 0 ] || refuse "run it as yourself, without sudo. It calls sudo where it needs to."
[ $# -ge 1 ] || refuse "name the restore_failing_drive program, see the top of this script."
bin=$(readlink -f -- "$1") && [ -x "$bin" ] || refuse "no program at $1."
log=${2:-$PWD/restore-failing-drive.log}
PATH=$PATH:/usr/sbin:/sbin
for tool in sudo losetup dmsetup modprobe mountpoint mkfs.vfat; do
    command -v "$tool" >/dev/null || refuse "$tool is not installed."
done
[ "$(stat -f -c %T /dev/shm)" = tmpfs ] || refuse "/dev/shm is not in memory."
[ "$(df -m --output=avail /dev/shm | tail -1)" -gt 2048 ] || refuse "less than 2 GB free in /dev/shm."
# Another run's, or one that could not clean up: never taken over.
[ ! -e "$dev" ] && [ ! -e "/sys/class/block/$name" ] || refuse "a device named $name is there already."
for held in /sys/block/dm-*/dm/name; do
    [ ! -e "$held" ] || [ "$(cat "$held")" != "$name" ] || refuse "a device named $name is there already."
done
mkdir -m 700 -- "$work" 2>/dev/null || refuse "$work is there already, from another run or one that could not clean up."

loop=""
made=no
mounted=no
child=""

# Only what this run made. The device answers again first: an unmount waits
# for a device that does not.
cleanup() {
    trap '' INT TERM HUP
    local left=no
    if [ "$made" = yes ]; then
        sudo dmsetup resume "$name" >/dev/null 2>&1
    fi
    if [ -n "$child" ]; then
        kill "$child" 2>/dev/null
        wait "$child" 2>/dev/null
        child=""
    fi
    if [ "$mounted" = yes ] && mountpoint -q -- "$mnt"; then
        take_off || left=yes
    fi
    if [ "$made" = yes ]; then
        sudo dmsetup remove --retry "$name" && made=no || left=yes
    fi
    if [ -n "$loop" ] && [ "$made" = no ]; then
        sudo losetup -d "$loop" && loop="" || left=yes
    fi
    if [ "$left" = no ] && ! mountpoint -q -- "$mnt"; then
        rm -rf --one-file-system -- "$work"
        echo "Cleaned up: the mount, the device, the loop device and the file are gone."
    else
        echo "NOT cleaned up. Left behind:" >&2
        ! mountpoint -q -- "$mnt" || echo "  sudo umount $mnt" >&2
        [ "$made" = no ] || echo "  sudo dmsetup remove $name" >&2
        [ -z "$loop" ] || echo "  sudo losetup -d $loop" >&2
        echo "  rm -r $work" >&2
        echo "Those commands, in this order, take it away. A restart does too." >&2
    fi
}

take_off() {
    local i
    for i in $(seq 1 20); do
        if sudo umount -- "$mnt" 2>"$work/umount.txt"; then mounted=no; return 0; fi
        sleep 0.5
    done
    cat "$work/umount.txt" >&2
    return 1
}

trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM HUP
stop() { echo "STOPPED: $*" >&2; exit 2; }

plan
echo
read -r -p "Enter starts it, Ctrl-C stops here. " _ || stop "nobody is there to say yes."
# Ctrl-C or a closed window ends the test, not the log of the cleaning up; and
# without the log the cleaning up is done all the same.
trap '' PIPE
exec > >(trap '' INT HUP TERM; exec tee -- "$log") 2>&1
echo "$(date '+%F %T')  $(uname -r)  $bin"

mkdir -- "$mnt" || stop "no folder for the mount."
"$bin" prepare "$work" || stop "the backup to restore was not made."
truncate -s "${mib}M" "$img" && mkfs.vfat -F 32 -n S3TEST "$img" >/dev/null || stop "the image was not made."
[ "$(stat -c %s "$img")" = $((sectors * 512)) ] || stop "the image has the wrong size."

sudo -v || stop "no sudo."
sudo modprobe dm-flakey || stop "this kernel has no dm-flakey."
loop=$(sudo losetup --find --show -- "$img") || { loop=""; stop "no loop device."; }
# Never on anything but the file above.
[[ $loop =~ ^/dev/loop[0-9]+$ ]] || { loop=""; stop "losetup answered something else than a loop device."; }
[ "$(cat "/sys/block/${loop#/dev/}/loop/backing_file")" = "$img" ] || { loop=""; stop "$(losetup -j "$img") is not the image's loop device, please look."; }

table() {
    case $1 in
    works) echo "0 $sectors linear $loop 0" ;;
    writes-fail) echo "0 $sectors flakey $loop 0 0 86400 1 error_writes" ;;
    gone) echo "0 $sectors error" ;;
    esac
}
sudo dmsetup create "$name" --table "$(table works)" || stop "the device was not made."
made=yes

# Neither flushed nor frozen first: what waits to be written has to meet the fault.
switch_to() {
    sudo dmsetup suspend --noflush --nolockfs "$name" && sudo dmsetup load "$name" --table "$(table "$1")"
    local loaded=$?
    sudo dmsetup resume "$name" && [ $loaded = 0 ] || stop "the device could not be switched to: $1."
    echo "  the drive: $1"
}
put_on() { # options
    sudo mount -t vfat -o "uid=$(id -u),gid=$(id -g),umask=022,utf8,shortname=mixed,nosuid,nodev,noexec$1" "$dev" "$mnt" || stop "the drive was not mounted."
    mounted=yes
}
pull_and_plug_in() { # options: what is read next comes from the drive, not from memory
    take_off || stop "the drive was not unmounted."
    [ "$state" = works ] || { switch_to works; state=works; }
    put_on "$1"
}
value() { sed -n "s/^$2=//p" "$1" | head -1; }

bad=0
wrong() { echo "  WRONG: $*"; bad=$((bad + 1)); }
state=works

round() { # title, when, fault, mount options
    local title=$1 when=$2 fault=$3 options=$4 out=$work/out.txt now=$work/now.txt i code
    echo
    echo "== $title"
    [ "$mounted" = no ] || take_off || stop "the drive was not unmounted."
    mkfs.vfat -F 32 -n S3TEST "$img" >/dev/null || stop "the image was not made anew."
    put_on "$options"
    "$bin" target "$mnt" || stop "the drive was not filled."
    pull_and_plug_in "$options"
    "$bin" check "$work" "$mnt" >"$now" || stop "the drive could not be read."
    [ "$(value "$now" extras_kept)" = 6 ] && [ "$(value "$now" older_song)" = older ] || stop "the drive does not hold what was put on it."
    rm -f -- "$work/ask" "$work/ask-back" "$work/failing" "$work/works-again"

    timeout -k 10 600 "$bin" restore "$work" "$mnt" "$when" >"$out" 2>&1 &
    child=$!
    while kill -0 "$child" 2>/dev/null; do
        if [ -e "$work/ask" ] && [ ! -e "$work/failing" ]; then
            state=$fault; switch_to "$fault"; touch "$work/failing"
        fi
        if [ -e "$work/ask-back" ] && [ ! -e "$work/works-again" ]; then
            switch_to works; state=works; touch "$work/works-again"
        fi
        sleep 0.05
    done
    wait "$child"; code=$?
    child=""
    sed 's/^/  | /' "$out"
    [ $code = 0 ] || wrong "the restore ended with exit $code (124 or 137: it did not come to an end)"
    if [ "$when" != never ]; then
        [ "$(value "$out" asked)" = 1 ] && [ "$(value "$out" heard)" = 1 ] || wrong "the fault never came: this round shows nothing"
    fi
    if [ "$when" = middle ] || [ "$when" = blip ]; then
        [ "$(value "$out" waiting_to_be_closed)" -gt 0 ] 2>/dev/null || wrong "no file was waiting to be closed"
    fi

    pull_and_plug_in "$options"
    "$bin" check "$work" "$mnt" >"$now" 2>&1 || wrong "the drive could not be read afterwards"
    echo "  what the drive really holds:"
    sed 's/^/  | /' "$now"
    local status said files whole kept
    status=$(value "$out" status); said=$(value "$out" said_whole); files=$(value "$now" files); whole=$(value "$now" whole); kept=$(value "$now" extras_kept)
    if [ "$when" = never ]; then
        [ "$whole" = "$files" ] && [ "$(value "$now" extras_gone)" = 6 ] && [ "$said" = 1 ] || wrong "without a fault the restore has to come out whole"
        return
    fi
    # The two promises: never "all restored" with a file missing, and nothing taken
    # off the drive before all of the backup is on it.
    if [ "$whole" != "$files" ]; then
        if [ "$said" = 0 ]; then
            echo "  right: $((files - whole)) files are not on the drive, and the restore says so ($status)"
        else
            wrong "$((files - whole)) files are not on the drive, and the restore says it is whole"
        fi
        [ "$kept" = 6 ] && echo "  right: all that only the drive had is still there" || wrong "files that only the drive had are gone, and the backup is not whole on it"
    else
        echo "  NOTE: every file reached the drive, the fault took none"
        [ "$when" = last ] || wrong "the fault lost nothing: this round shows nothing"
    fi

    "$bin" again "$work" "$mnt" >"$out" 2>&1 || wrong "the restore asked again did not run"
    pull_and_plug_in "$options"
    "$bin" check "$work" "$mnt" >"$now" 2>&1
    if [ "$(value "$now" whole)" = "$files" ]; then
        echo "  asked again: $(value "$out" status), every file is there"
    else
        echo "  NOTE: asked again: $(value "$out" status), $(value "$now" whole) of $files files are there. The fault may have"
        echo "  damaged the drive's own lists; not one of the two promises, but worth a look:"
        sed 's/^/  | /' "$out"
    fi
}

round "1. No fault" never works ",flush"
round "2. Writes fail from the middle on, reading works" middle writes-fail ",flush"
round "3. The drive is gone from the middle on" middle gone ",flush"
round "4. Writes fail for a moment, then the drive works again" blip writes-fail ",flush"
round "5. Writes fail when all files are written and not yet confirmed" last writes-fail ""

echo
if [ $bad = 0 ]; then echo "ALL AS IT SHOULD BE: 5 rounds."; else echo "WRONG: $bad, see above."; fi
echo "The log: $log"
[ $bad = 0 ]
