#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#
# Runs default_output_follower_test on a PipeWire of its own: own runtime
# directory, own D-Bus session, no hardware, two null sinks. The desktop's
# sound and its default output are not touched.
#
#   default_output_follower_test.sh <test binary>
set -euo pipefail

if [ "${SEABASS_PRIVATE_PIPEWIRE:-}" != 1 ]; then
    SEABASS_PRIVATE_PIPEWIRE=1 exec dbus-run-session -- bash "$0" "$@"
fi

# Short: a socket's path is limited to 107 characters.
dir=$(mktemp -d "${TMPDIR:-/tmp}/sbpw.XXXXXX")
pids=()
cleanup() {
    [ ${#pids[@]} -eq 0 ] || kill "${pids[@]}" 2>/dev/null || true
    wait 2>/dev/null || true
    rm -rf "$dir"
}
trap cleanup EXIT

unset PULSE_SERVER PIPEWIRE_REMOTE WAYLAND_DISPLAY DISPLAY QT_AUDIO_BACKEND
export XDG_RUNTIME_DIR="$dir/run" PIPEWIRE_RUNTIME_DIR="$dir/run" PULSE_RUNTIME_PATH="$dir/run/pulse"
export XDG_STATE_HOME="$dir/state" XDG_CONFIG_HOME="$dir/config" QT_QPA_PLATFORM=offscreen
mkdir -p "$XDG_STATE_HOME" "$XDG_CONFIG_HOME/wireplumber/wireplumber.conf.d"
mkdir -m 700 "$XDG_RUNTIME_DIR"
cat > "$XDG_CONFIG_HOME/wireplumber/wireplumber.conf.d/no-hardware.conf" <<'CONF'
wireplumber.profiles = {
  main = { hardware.audio = disabled, hardware.bluetooth = disabled, hardware.video-capture = disabled }
}
CONF

wait_until() {
    for _ in $(seq 100); do
        if "$@" >/dev/null 2>&1; then return 0; fi
        sleep 0.1
    done
    echo "FAIL: gave up waiting for: $*"
    cat "$dir"/*.log
    return 1
}
default_is_one() { [ "$(pactl get-default-sink)" = one ]; }

pipewire > "$dir/pipewire.log" 2>&1 & pids+=($!)
wait_until test -S "$XDG_RUNTIME_DIR/pipewire-0"
wireplumber > "$dir/wireplumber.log" 2>&1 & pids+=($!)
pipewire-pulse > "$dir/pipewire-pulse.log" 2>&1 & pids+=($!)
wait_until pactl info
pactl load-module module-null-sink sink_name=one >/dev/null
pactl load-module module-null-sink sink_name=two >/dev/null
wait_until pactl set-default-sink one
wait_until default_is_one

"$1"
