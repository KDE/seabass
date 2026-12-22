#!/bin/bash
# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#
# `seabass --justplay` opens a window with the game, and QML loads cleanly.
# Usage: justplay_start_test.sh <path to seabass>
set -u
bin="${1:?usage: justplay_start_test.sh <seabass binary>}"
[ -x "$bin" ] || { echo "FAIL: $bin is not executable"; exit 1; }
work="$(mktemp -d "${TMPDIR:-/tmp}/justplay-test-XXXXXX")"
trap 'rm -rf "$work"' EXIT

cat > "$work/inner.sh" <<'EOF'
#!/bin/bash
bin="$1"; work="$2"
export HOME="$work/home" XDG_DATA_HOME="$work/home/data" XDG_CONFIG_HOME="$work/home/config" XDG_CACHE_HOME="$work/home/cache"
mkdir -p "$HOME"
export QT_FORCE_STDERR_LOGGING=1 QT_QPA_PLATFORM=xcb QT_AUDIO_BACKEND=
"$bin" --justplay > "$work/out.log" 2>&1 &
pid=$!
found=no
for i in $(seq 1 100); do
    if xwininfo -root -tree 2>/dev/null | grep -q '"Seabass Game"'; then found=yes; break; fi
    kill -0 "$pid" 2>/dev/null || break
    sleep 0.2
done
sleep 1
alive=no
kill -0 "$pid" 2>/dev/null && alive=yes
kill "$pid" 2>/dev/null
wait "$pid" 2>/dev/null
echo "found=$found alive=$alive" > "$work/result"
EOF
chmod +x "$work/inner.sh"
xvfb-run -a "$work/inner.sh" "$bin" "$work"
result="$(cat "$work/result" 2>/dev/null)"
fail=0
case "$result" in
    *found=yes*alive=yes*) ;;
    *) echo "FAIL: no running game window ($result)"; fail=1 ;;
esac
if grep -Eq 'QML|qrc:|\.qml:[0-9]+|failed to load|ReferenceError|TypeError' "$work/out.log"; then
    echo "FAIL: QML problems in the output:"; grep -E 'QML|qrc:|\.qml:[0-9]+|failed to load|ReferenceError|TypeError' "$work/out.log" | head -10
    fail=1
fi
[ $fail = 0 ] && echo "justplay window ok"
exit $fail
