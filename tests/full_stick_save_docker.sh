#!/usr/bin/env bash

# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# full_stick_save_test (#470) on a small file system of its own, filled for
# real: a tmpfs of 96 MB inside a container that is gone when it ends. By
# hand, for ctest runs the same cases with a made-up full stick. Linux only.
#
#   tests/full_stick_save_docker.sh <build folder> [case]
#
# The case smallest-room-rig, here only, prints how little room the rig's
# save goes through with ("SMALLEST ROOM"), for tools/rig-shakedown.sh. Its
# clusters are 4 KB; exFAT's 32 KB can add one for each file written.
#
# For the clusters of a real stick, run the test itself on an exFAT image of
# at most 256 MB, mounted at FULL_STICK_ROOT, with
# FULL_STICK_CASE=many-files-large-clusters: it takes the image's own.
#
# IMAGE names the image, which has to be here already: nothing is pulled.
# It lends only its root folder: this computer's /usr is mounted over it,
# read only, so the test runs with the libraries it was built with.

set -euo pipefail

if [ $# -lt 1 ]; then
    echo "usage: $0 <build folder> [case]" >&2
    exit 2
fi
source_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)
build=$(cd "$1" && pwd -P)
image=${IMAGE:-ubuntu:26.04}
test=$(find "$build" -maxdepth 3 -type f -name full_stick_save_test -perm -u+x -print -quit)
if [ -z "$test" ]; then
    echo "no full_stick_save_test in $build: build it first" >&2
    exit 2
fi
docker image inspect "$image" >/dev/null || exit 2

mounts=(-v /usr:/usr:ro -v "$build:$build:ro")
case "$source_dir/" in
    "$build"/*) ;;
    *) mounts+=(-v "$source_dir:$source_dir:ro") ;;
esac
# Libraries from anywhere else, each at its own path.
missing=$(ldd "$test" | grep 'not found' || true)
if [ -n "$missing" ]; then
    echo "$missing" >&2
    exit 2
fi
while read -r library; do
    folder=$(dirname "$library")
    case "$folder/" in
        /usr/* | /lib/* | /lib64/* | "$build"/* | "$source_dir"/*) ;;
        *) [[ " ${mounts[*]} " == *" $folder:$folder:ro "* ]] || mounts+=(-v "$folder:$folder:ro") ;;
    esac
done < <(ldd "$test" | awk '$2 == "=>" && $3 ~ /^\// {print $3}')

# /etc/ld.so.cache and /etc/alternatives are this computer's too, for they
# are what its /usr is looked up by.
for part in /etc/ld.so.cache /etc/alternatives; do
    [ -e "$part" ] && mounts+=(-v "$part:$part:ro")
done

only=()
[ $# -gt 1 ] && only=(-e "FULL_STICK_CASE=$2")

exec docker run --rm --network none --cap-drop ALL --security-opt no-new-privileges \
    --user "$(id -u):$(id -g)" \
    --tmpfs /stick:size=96m,mode=1777 --tmpfs /scratch:size=256m,mode=1777 \
    "${mounts[@]}" "${only[@]}" \
    -e FULL_STICK_ROOT=/stick -e TMPDIR=/scratch -e HOME=/scratch/home \
    -e SEABASS_HOME=/scratch/test-home -e SEABASS_IGNORE_REMOVABLE_MEDIA=1 -e QT_QPA_PLATFORM=offscreen \
    "$image" "$test" "$source_dir/tests/fixtures/one_stick_two_catalogs" \
    "$source_dir/tests/fixtures/anonymized_library"
