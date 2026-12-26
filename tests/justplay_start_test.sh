#!/bin/bash
# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#
# `seabass --justplay` opens the game, QML loads cleanly, and SIGTERM ends it.
# Usage: justplay_start_test.sh <path to seabass>
set -u
bin="${1:?usage: justplay_start_test.sh <seabass binary>}"
[ -x "$bin" ] || { echo "FAIL: $bin is not executable"; exit 1; }
work="$(mktemp -d "${TMPDIR:-/tmp}/justplay-test-XXXXXX")"
trap 'rm -rf "$work"' EXIT

# The offscreen platform needs no X server and no X tools, so the test runs
# the same on every CI image.
export HOME="$work/home" XDG_DATA_HOME="$work/home/data" XDG_CONFIG_HOME="$work/home/config" XDG_CACHE_HOME="$work/home/cache"
mkdir -p "$HOME"
# The game's own mute, as its settings keep it: this is the application, which
# plays its title tune for real. (On macOS and Windows Qt does not take the
# folder from these variables, and the tune is heard.)
mkdir -p "$XDG_DATA_HOME/seabass/game"
printf '{"format": 1, "muted": true}\n' > "$XDG_DATA_HOME/seabass/game/settings.json"
export QT_FORCE_STDERR_LOGGING=1 QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software QT_AUDIO_BACKEND=
"$bin" --justplay > "$work/out.log" 2>&1 &
pid=$!
sleep 3
fail=0
if ! kill -0 "$pid" 2>/dev/null; then
    echo "FAIL: seabass --justplay did not keep running"; fail=1
fi
# A plain SIGTERM must end it, game open or not: a library that takes the
# signal for itself (SDL does unless told not to) would leave it running.
kill "$pid" 2>/dev/null
for i in $(seq 1 50); do
    kill -0 "$pid" 2>/dev/null || break
    sleep 0.2
done
if kill -0 "$pid" 2>/dev/null; then
    echo "FAIL: seabass --justplay ignored SIGTERM"; fail=1
    kill -9 "$pid" 2>/dev/null
fi
wait "$pid" 2>/dev/null
if grep -Eq 'QML|qrc:|\.qml:[0-9]+|failed to load|ReferenceError|TypeError' "$work/out.log"; then
    echo "FAIL: QML problems in the output:"; grep -E 'QML|qrc:|\.qml:[0-9]+|failed to load|ReferenceError|TypeError' "$work/out.log" | head -10
    fail=1
fi
[ $fail = 0 ] && echo "justplay window ok"
exit $fail
