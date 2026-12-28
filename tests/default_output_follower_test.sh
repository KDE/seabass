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
stop_server() {
    [ ${#pids[@]} -eq 0 ] || kill "${pids[@]}" 2>/dev/null || true
    # One that does not go within 5 s is not waited for.
    for _ in $(seq 50); do
        [ -n "$(jobs -rp)" ] || break
        sleep 0.1
    done
    [ ${#pids[@]} -eq 0 ] || kill -KILL "${pids[@]}" 2>/dev/null || true
    wait 2>/dev/null || true
    pids=()
}
cleanup() {
    stop_server
    rm -rf "$dir"
}
trap cleanup EXIT

unset PULSE_SERVER PIPEWIRE_REMOTE WAYLAND_DISPLAY DISPLAY QT_AUDIO_BACKEND
export XDG_RUNTIME_DIR="$dir/run" PIPEWIRE_RUNTIME_DIR="$dir/run" PULSE_RUNTIME_PATH="$dir/run/pulse"
export XDG_STATE_HOME="$dir/state" XDG_CONFIG_HOME="$dir/config" QT_QPA_PLATFORM=offscreen
# What Qt's PipeWire backend hears from the server. Shown when a run fails.
export QT_LOGGING_RULES="qt.multimedia.pipewire.registry.debug=true;qt.multimedia.pipewire.devicemonitor.debug=true"
mkdir -p "$XDG_CONFIG_HOME/wireplumber/wireplumber.conf.d"
cat > "$XDG_CONFIG_HOME/wireplumber/wireplumber.conf.d/no-hardware.conf" <<'CONF'
wireplumber.profiles = {
  main = { hardware.audio = disabled, hardware.bluetooth = disabled, hardware.video-capture = disabled }
}
CONF

wait_until() {
    for _ in $(seq 100); do
        if timeout 10 "$@" >/dev/null 2>&1; then return 0; fi
        sleep 0.1
    done
    echo "FAIL: gave up waiting for: $*"
    cat "$dir"/*.log
    return 1
}

start_server() {
    # Nothing is left of the one before, what WirePlumber remembers included.
    rm -rf "$XDG_RUNTIME_DIR" "$XDG_STATE_HOME"
    mkdir -p "$XDG_STATE_HOME"
    # The second as well: pactl and pipewire-pulse both make it when it is not
    # there, and pipewire-pulse gives up when pactl was first.
    mkdir -m 700 "$XDG_RUNTIME_DIR" "$PULSE_RUNTIME_PATH"
    pipewire > "$dir/pipewire.log" 2>&1 & pids+=($!)
    wait_until test -S "$XDG_RUNTIME_DIR/pipewire-0"
    wireplumber > "$dir/wireplumber.log" 2>&1 & pids+=($!)
    pipewire-pulse > "$dir/pipewire-pulse.log" 2>&1 & pids+=($!)
    wait_until pactl info
}

two_outputs() {
    pactl unload-module module-null-sink >/dev/null 2>&1 || true
    pactl load-module module-null-sink sink_name=one >/dev/null
    pactl load-module module-null-sink sink_name=two >/dev/null
    wait_until pactl set-default-sink one
    wait_until bash -c '[ "$(pactl get-default-sink)" = one ]'
}

# Its waits end by themselves after ten minutes. This is for a call into Qt
# that never comes back, and below ctest's own limit, which ends it all
# without a word.
run_test() {
    start_server
    two_outputs
    code=0
    timeout --foreground --kill-after=10 1000 "$1" 2> "$dir/stderr.log" || code=$?
    [ "$code" -ne 0 ] || return 0
    echo "--- what the test and Qt wrote:"
    # Of all the objects the server has, only its metadata matter here.
    grep -vE 'registry: object(Added|Removed)' "$dir/stderr.log" || true
    grep -F 'metadata.name=' "$dir/stderr.log" || true
    echo "--- the server's metadata now:"
    timeout 10 pw-metadata -n default 0 2>&1 || true
    echo "--- the server's own logs:"
    cat "$dir"/pipewire.log "$dir"/wireplumber.log "$dir"/pipewire-pulse.log
    echo "---"
}
run_test "$1"
# 75: Qt never named the new default output, though the server had it. That
# is Qt's fault, not the follower's. It lasts as long as the process, and was
# seen to last over a new process on the same server too (Qt 6.10.2 with its
# PipeWire backend): so everything is new for the next try.
for try in second third; do
    [ "$code" -eq 75 ] || break
    echo "known Qt fault: a $try try, with a new process and a new PipeWire"
    stop_server
    run_test "$1"
done
# Red all the same: a test that did not run is not green.
[ "$code" -ne 75 ] || echo "FAIL: known Qt fault, three times: FOLLOWING THE DEFAULT OUTPUT WAS NOT TESTED in this run"
[ "$code" -ne 124 ] && [ "$code" -ne 137 ] || echo "FAIL: the test hung after the last line above"
exit "$code"
