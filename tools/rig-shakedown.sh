#!/usr/bin/env bash

# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# Release rig: every scripted check in one run, against two TEST sticks and
# two reference backups. See docs/testing.md and the rig's results page.
#
#   tools/rig-shakedown.sh <out dir>
#
# Configured by environment (defaults are the rig machine's):
#   SEABASS_BUILD_DIR   the build to test                    (<repo>/build)
#   RIG_STICK_A         test stick A, gets reference A        (/media/sebas/RV2; macOS /Volumes/VSTICKA)
#   RIG_STICK_B         test stick B, gets reference B        (/media/sebas/A4-128GB; macOS /Volumes/VSTICKB)
#   RIG_DEVICE_B        stick B's partition, for the pull test (/dev/sdc1; macOS: B's device node)
#   RIG_REFERENCE_A     reference backup for A (never written) (~/Seabass/e2e/backups/CORSAIR.zip)
#   RIG_REFERENCE_B     reference backup for B (never written) (~/Seabass/e2e/backups/WHALESHARK2.zip)
#   RIG_REFERENCE_PRINTS  size/mtime/manifest sha256 of both references, as check S4 recorded them
#
# On macOS the sticks may be mounted disk images (see docs/testing.md): the
# rig (tools/rig-platform.sh) sets SEABASS_ACCEPT_DISK_IMAGES=1 so the app
# lists them.
#
# Both sticks are overwritten, several times, and end as exact copies of
# their references. The references are only read. Run it with the sandbox
# profile (SEABASS_HOME, XDG_*) so nothing lands in a real profile.
#
#   RIG_HUMAN_CHECKS    "all" asks for every check that needs a person, as a
#                       release's round does; the default, "due", only for
#                       those whose code changed (tools/rig-human-gated.sh)
#
# Each check writes <out dir>/<check>.log and one line "<check> PASS|FAIL"
# to <out dir>/summary.tsv. A failed check does not stop the run, except
# when a stick could not be put into the state the next checks need.
set -u

out="${1:?output directory}"
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/.." && pwd)"
. "$here/rig-platform.sh"
. "$here/rig-parts.sh"
. "$here/rig-human-gated.sh"
. "$here/rig-small-stick.sh"
# The commit this round tests, read once: a pass is recorded for it and
# for no other, should the checkout move while the round runs.
RIG_HUMAN_ROUND_COMMIT="$(rig_human_gated_head || true)"
export RIG_HUMAN_ROUND_COMMIT

# One round at a time on one machine. The sticks are a single resource
# with no lock of their own, and two rounds sharing them do not collide
# loudly: they restore over each other, fill each other's free space and
# write each other's catalogs, and both summaries come out looking like
# ordinary results. That happened here on 2026-09-21 -- two Linux rounds
# started a minute apart against the same A1 and TESTRIG_2, and the only
# reason anybody noticed was a person reading pgrep. Both rounds had to
# be thrown away.
#
# flock, not a pid file: it is released when the process dies however it
# dies, including a kill -9 or a crash mid-fill, so a stale lock cannot
# block the next round. RIG_NO_LOCK is for running a second rig against
# DIFFERENT sticks deliberately, which is the only case this refuses
# that it should not.
rig_lock="${RIG_LOCK_FILE:-$HOME/Seabass/e2e/.rig-running.lock}"
rig_lock_dir=""
if [ -z "${RIG_NO_LOCK:-}" ]; then
    mkdir -p "$(dirname "$rig_lock")"
    # Not "is this Windows": is flock actually here. macOS has no flock(1)
    # at all -- it is util-linux, and the BSDs ship the syscall without the
    # command -- so the flock branch below died with "flock: command not
    # found", the `if !` then read that failure as "the lock is held", and
    # EVERY round on this platform refused to start with "another shakedown
    # round is already running". A lock whose failure mode is refusing all
    # work is worse than the collision it prevents.
    #
    # Asking for the command rather than the OS also means any platform
    # that lacks it gets the mkdir path automatically, instead of the next
    # one finding this the same way.
    if rig_is_windows || ! command -v flock >/dev/null 2>&1; then
        # flock needs a real fd->HANDLE mapping from the same MSYS
        # runtime it was built against. This shell (Git for Windows' own
        # bash) and the flock.exe a full MSYS2 install carries are
        # different runtimes, and handing an inherited fd number across
        # them fails outright -- confirmed directly, "flock: 9: Bad file
        # descriptor" every time, on a machine where flock.exe is right
        # there on disk. mkdir is atomic here too, the same guarantee
        # flock gives on a real fd, and a stale lock (the process that
        # made it is gone) is told apart from a live one with `kill -0`,
        # which -- also confirmed directly, across two separate bash
        # invocations -- resolves an MSYS PID correctly, unlike asking
        # tasklist for that same number: that is the WINPID/PID split
        # `ps aux` already prints two separate columns for.
        rig_lock_dir="$rig_lock.d"
        if [ -d "$rig_lock_dir" ]; then
            held_pid="$(cat "$rig_lock_dir/pid" 2>/dev/null || true)"
            if [ -z "$held_pid" ] || ! kill -0 "$held_pid" 2>/dev/null; then
                rm -rf "$rig_lock_dir"
            fi
        fi
        if ! mkdir "$rig_lock_dir" 2>/dev/null; then
            echo "another shakedown round is already running on this machine:" >&2
            cat "$rig_lock_dir/info" >&2 2>/dev/null || true
            echo >&2
            echo "Two rounds on the same sticks make both meaningless. Wait for it, or set" >&2
            echo "RIG_NO_LOCK=1 if you are deliberately running against different sticks." >&2
            exit 1
        fi
        echo "$$" > "$rig_lock_dir/pid"
        { echo "pid $$"; echo "out $out"; echo "started $(date -Iseconds)"
          echo "sticks ${RIG_STICK_A:-default} ${RIG_STICK_B:-default}"; } > "$rig_lock_dir/info"
    else
        # <> rather than >: opening for write TRUNCATES, and the process that
        # gets refused opens the file before it discovers it cannot lock it.
        # The first version of this printed "another round is already
        # running:" followed by nothing, having just erased the lines it was
        # about to read -- the refusal worked and the one useful thing about
        # it did not.
        exec 9<>"$rig_lock"
        if ! flock -n 9; then
            echo "another shakedown round is already running on this machine:" >&2
            cat "$rig_lock" >&2 2>/dev/null || true
            echo >&2
            echo "Two rounds on the same sticks make both meaningless. Wait for it, or set" >&2
            echo "RIG_NO_LOCK=1 if you are deliberately running against different sticks." >&2
            exit 1
        fi
        # Truncate now that the lock is held, then write who holds it.
        : > "$rig_lock"
        { echo "pid $$"; echo "out $out"; echo "started $(date -Iseconds)"
          echo "sticks ${RIG_STICK_A:-default} ${RIG_STICK_B:-default}"; } >> "$rig_lock"
    fi
fi
build="${SEABASS_BUILD_DIR:-$root/build}"
if [ "$rig_os" = "Darwin" ]; then
    A="${RIG_STICK_A:-/Volumes/VSTICKA}"
    B="${RIG_STICK_B:-/Volumes/VSTICKB}"
    deviceB="${RIG_DEVICE_B:-$(stick_device "$B")}"
else
    A="${RIG_STICK_A:-/media/sebas/RV2}"
    B="${RIG_STICK_B:-/media/sebas/A4-128GB}"
    deviceB="${RIG_DEVICE_B:-/dev/sdc1}"
fi
# Before anything touches a stick: no round while a working stick or a
# reference is plugged in, and never one pointed at it (rig-platform.sh).
# The reference BACKUPS below keep those names; they are zip files on
# this machine, only ever read.
refuse_if_protected_sticks_inserted
for stick in "$A" "$B"; do
    if is_protected_label "$(basename "$stick")" || is_protected_label "$(stick_label "$stick")"; then
        echo "REFUSED: $stick is a stick the rig never writes. Nothing was written." >&2
        exit 1
    fi
done
refA="${RIG_REFERENCE_A:-$HOME/Seabass/e2e/backups/CORSAIR.zip}"
refB="${RIG_REFERENCE_B:-$HOME/Seabass/e2e/backups/WHALESHARK2.zip}"
prints="${RIG_REFERENCE_PRINTS:-$HOME/Seabass/e2e/reference-fingerprints.txt}"
# rig_delete_backup refuses to delete anything at these paths or beside them.
export RIG_REFERENCE_A="$refA" RIG_REFERENCE_B="$refB"
export QT_QPA_PLATFORM=offscreen
# On Windows a GUI-subsystem process with no console attached has Qt's
# default message handler route qDebug()/qWarning()/console.log() (and
# QtQuickTest's own PASS/FAIL report) to OutputDebugString instead of
# stderr -- invisible to a pipe, a log file, or anything else short of a
# debugger. Every "this test produced no output at all" mystery tonight
# was this: the tests were genuinely failing, on a perfectly ordinary
# assertion, and there was simply nothing to read. Confirmed directly by
# setting this and immediately seeing the real failure message.
export QT_FORCE_STDERR_LOGGING=1
if rig_is_windows; then
    # Without this the offscreen platform's font backend on Windows has
    # no font directory to read and QFontDatabase::families() comes back
    # EMPTY -- confirmed directly, an assert inside Qt itself
    # ("!isEmpty()", qlist.h:652) the moment anything asks for a raw
    # font, which is exactly what F4's LiveFullStick test does before it
    # can say anything about the fill it exists to check. CMakeLists.txt
    # already sets this for seabass_qml_tests and interface_font_test;
    # the live QML binary this script calls directly needs it too, for
    # the same reason.
    export QT_QPA_FONTDIR="${SYSTEMROOT:-C:/Windows}/Fonts"
fi

mkdir -p "$out" "$out/shots"
# In a release's round F4 writes gigabytes to stick A. An interrupt between
# the fill and its removal would leave the stick full for every later check
# and for the next round; this costs nothing when there is no filler. The
# small virtual stick goes the same way.
trap 'rm -f "$A"/RIG-FILLER-*.bin "$B"/RIG-FILLER-*.bin 2>/dev/null; small_stick_remove "$out/small-stick" 2>/dev/null; rm -rf "${rig_lock_dir:-}" 2>/dev/null' EXIT
# For S3: what the everyday profile looks like before the run.
# The everyday profile, listed so that a file APPEARING counts as a change
# too: the run creating ~/.config/seabass/seabass.conf is the damage this
# looks for, and "not there" has to be recorded as plainly as a size.
# Defined here, before its first use: bash resolves a function when the
# call runs, so a definition further down would have left the baseline
# empty and failed S3 and X4 on every round.
real_profile_now() {
    # macOS keeps the settings in a property list instead.
    for path in "$HOME/.config/seabass/seabass.conf" "$HOME/Library/Preferences/com.seabass.seabass.plist" \
                "$HOME/Seabass/metadata"; do
        if [ -e "$path" ]; then
            stat -c '%n %s %Y' "$path"
        else
            echo "$path ABSENT"
        fi
    done
    # And Windows in the registry, which no file listing can see -- see
    # everyday_settings_listing() in rig-platform.sh for why that made
    # this whole comparison vacuous there.
    everyday_settings_listing
}

real_profile_now > "$out/real-profile-before.txt"
summary="$out/summary.tsv"
# A RIG_ONLY run into a round's own output folder re-runs some checks of
# that round; it used to start summary.tsv afresh and so threw the round's
# record away (Linux, round 10). The round's rows are kept aside and the
# re-run's replace them by name at the end, so the file stays the round's
# record with the re-run folded in. RIG RESULT still speaks for what ran.
summary_before=""
if [ -n "${RIG_ONLY:-}" ] && [ -s "$summary" ]; then
    summary_before="$out/summary.before-rig-only.tsv"
    cp "$summary" "$summary_before"
fi
: > "$summary"
a="$(stick_label "$A")"
b="$(stick_label "$B")"

# check NAME COMMAND... -- runs it into NAME.log; PASS when it exits 0 AND
# nothing inside it skipped. A skipped test proves nothing, and QtTest
# exits 0 for one, so a check that skips would otherwise read as green --
# the one thing this rig must never do before a release.
# RIG_ONLY="F4-stick-fills-up W8-delete-orphans" re-runs just those checks,
# after a fix say; the rest are neither run nor recorded, so the summary
# lists only what ran. Two things are never filtered: the restores that put
# a stick back at its reference (a partial run that skipped them left B off
# its reference, and the baseline would then be taken from a dirty stick),
# and the end of the run, which fails when a name matched nothing -- a typo
# must not read as a green run of zero checks.
rig_only_names() { printf '%s' "${RIG_ONLY:-}" | tr ',\t\n' '   '; }
rig_wants() {  # <check name> -> 0 when this run includes it
    [ -z "${RIG_ONLY:-}" ] && return 0
    # The restores from a REFERENCE only: FB8 also restores, from an
    # archive FB1 makes, and ran unasked against a missing one.
    [[ "$1" == B?-restore-? || "$1" == *-from-reference || "$1" == *-at-reference* ]] && return 0
    # And the restore after the format, whenever the format runs: a re-run
    # of D2 alone left the stick empty (macOS, round 16).
    [[ "$1" == D2-restore-A-after-format && " $(rig_only_names) " == *" D2-format-stick-A "* ]] && return 0
    [[ " $(rig_only_names) " == *" $1 "* ]]
}
if [ -n "${RIG_ONLY:-}" ] && [ -z "$(rig_only_names | tr -d ' ')" ]; then
    echo "RIG_ONLY is set but names no check"
    echo "RIG RESULT: FAIL"
    exit 1
fi
ran=""

# The checks that run more than one test. Each writes a result per test
# into $RIG_PARTS (tools/rig-parts.sh, tools/rig_parts.hpp) and those
# lines go into the summary in place of its own single verdict, so the
# board can say which test failed instead of reddening all of them.
RIG_BUNDLES="R1-R3-read-A R1-R3-read-B R2-R5-pages W1-W3-W4-F1-F2-F3-live W2-W5-W6-edits F6-interrupted-save FB1-FB2-backup-A C1-C5-backup-usb-stick E1-create-engine-library A1-A3-analysis"

check() {
    local name="$1"; shift
    rig_wants "$name" || return 0
    not_due "$name" && return 0
    ran="$ran $name"
    echo "$(date +%T) === $name"
    local parts=""
    case " $RIG_BUNDLES " in
        *" $name "*) parts="$out/$name.parts"; rm -f "$parts"; export RIG_PARTS="$parts" ;;
    esac
    local rc=0
    local verdict
    "$@" > "$out/$name.log" 2>&1 || rc=1
    unset RIG_PARTS
    if [ $rc -eq 0 ] && grep -aqE "^ *SKIP" "$out/$name.log"; then
        echo "$(date +%T) --- $name: FAIL (it skipped; see $out/$name.log)"
        grep -aE "^ *SKIP" "$out/$name.log" | head -5
        rc=1
        verdict=FAIL
    elif [ $rc -eq 0 ]; then
        echo "$(date +%T) --- $name: PASS"
        verdict=PASS
        # What later rounds compare with, to know whether it is due again.
        if rig_is_manual "$name"; then
            rig_human_gated_passed "$name" || echo "           (its pass could not be recorded, so the next round asks for it again)"
        fi
    elif rig_is_manual "$name" \
        && grep -qF "cancelled at the Windows permission prompt" "$out/$name.log"; then
        # A manual check whose person did not come: D2's UAC prompt timed
        # out, and Windows cancelled the format before touching the stick.
        # Nothing was tried, so nothing failed -- it is still to do.
        echo "$(date +%T) --- $name: PENDING (nobody answered the permission prompt; see $out/$name.log)"
        rc=0
        verdict=PENDING
    else
        echo "$(date +%T) --- $name: FAIL (see $out/$name.log)"
        verdict=FAIL
    fi
    if [ -z "$parts" ]; then
        rig_summary_line "$name" "$verdict" >> "$summary"
    elif [ -s "$parts" ]; then
        cat "$parts" >> "$summary"
        echo "           $(grep -c . "$parts") test results recorded"
    else
        # A bundle that reported nothing has told the board nothing, and
        # the board would then keep whatever it said last time about
        # every test in it. Loud and red, under its own name, which the
        # recorder does not know and will say so about.
        echo "$(date +%T) --- $name: wrote no test results at all"
        printf '%s\tFAIL\n' "$name" >> "$summary"
        rc=1
    fi
    return $rc
}

# A check that needs a person and that this round has no reason to ask
# for (tools/rig-human-gated.sh): written NOTDUE, and 0 for "handled".
# Never for a check a machine runs on its own.
not_due() {  # name
    local name="$1"
    rig_is_manual "$name" || return 1
    local why
    why="$(rig_human_gated_due "$name")" && { echo "$(date +%T)     $name is $why"; return 1; }
    ran="$ran $name"
    echo "$(date +%T) --- $name: NOTDUE (${why#not due: })"
    rig_summary_line "$name" NOTDUE >> "$summary"
    return 0
}

# A check that ctest proves on a virtual stick (#245): the normal round
# leaves it out and says so; a release's round, and RIG_ONLY naming
# <asked by>, run it. NOTDUE on the board, never PASS. 0 for "left out".
# A RIG_ONLY re-run naming neither writes no row: folded into the round,
# NOTDUE would replace what the round found.
left_out() {  # <check> <asked by> <what covers it>
    [ "${RIG_HUMAN_CHECKS:-due}" != all ] || return 1
    local named; named=" $(rig_only_names) "
    [[ "$named" != *" $1 "* && "$named" != *" $2 "* ]] || return 1
    [[ -z "${named// }" ]] || return 0
    ran="$ran $1"
    echo "$(date +%T) --- $1: NOTDUE (NOT RUN, left out of the normal round: $3; a release's round runs it)"
    rig_summary_line "$1" NOTDUE >> "$summary"
}

# A manual check this round does not run, on the board as still to do.
pending() {  # name, why
    local name="$1"
    rig_wants "$name" || return 0
    not_due "$name" && return 0
    ran="$ran $name"
    echo "$(date +%T) --- $name: PENDING ($2)"
    rig_summary_line "$name" PENDING >> "$summary"
}

# catalogs(), catalog_digests() and unchanged_catalogs() live in
# rig-catalogs.sh, which tools/rig-interrupted-save.sh sources too, so the
# one comparison this round trusts is also the one F6 runs standalone.
rig_catalog_baseline="$out/catalog-baseline.txt"
rig_catalog_digest_baseline="$out/catalog-digest-baseline.txt"
. "$here/rig-catalogs.sh"

# B0: both sticks cleaned of what an exact restore leaves on purpose.
#
# B1 and B3 restore each stick exactly, which removes every file the
# reference does not hold -- except two kinds it is right to leave alone
# on a user's stick and wrong to leave on a test stick:
#
# - Folders an operating system keeps on any volume it mounts:
#   .fseventsd, .Spotlight-V100, .Trashes and .TemporaryItems from macOS,
#   System Volume Information and $RECYCLE.BIN from Windows, and macOS's
#   top-level .DS_Store and ._* files. A test stick travels between the
#   three platforms' rigs and collects all of them.
# - Seabass/, the app's own state on the stick: backups, the duration
#   cache and lock files. An exact restore skips lock folders deliberately
#   (a lock may be live), and everything under Seabass/ is left from
#   whatever last opened the stick -- a save, an undo, or just the app
#   browsing it, which writes the duration cache.
#
# None of it changes the library, and every read check would still pass
# over it. It is removed because a round is meant to start from the
# reference and nothing else, and because what was in Seabass/ said
# somebody had been using the sticks: on 2026-09-24 both carried a
# duration cache written three hours before a round was due.
#
# So this also refuses while a Seabass app is running. The rig starts its
# own instances later, from the build under test; one already running at
# this point is somebody else's, and it can open the sticks mid-round --
# writing caches, taking locks -- which does not fail anything loudly, it
# just makes the round's results about two users of one stick.
#
# An operating-system folder the running OS recreates at once, or will not
# let go of (Windows keeps System Volume Information), is reported and not
# failed: nothing on this machine can keep it off a mounted volume. Seabass/
# still there afterwards is a FAIL.
seabass_app_running() {
    if rig_is_windows; then
        tasklist //FI "IMAGENAME eq seabass.exe" 2>/dev/null | grep -qi seabass.exe
    else
        pgrep -xi seabass >/dev/null 2>&1
    fi
}

clean_sticks() {
    if seabass_app_running; then
        echo "a Seabass app is running; a round needs the test sticks to itself. Quit it and run again."
        return 1
    fi
    local ok=0 stick name
    for stick in "$A" "$B"; do
        echo "== $stick"
        for name in .fseventsd .Spotlight-V100 .Trashes .TemporaryItems "System Volume Information" '$RECYCLE.BIN' \
                    .DS_Store Seabass; do
            [ -e "$stick/$name" ] || continue
            rm -rf -- "$stick/$name" 2>/dev/null
            if [ -e "$stick/$name" ]; then
                if [ "$name" = Seabass ]; then
                    echo "  could NOT remove $name"
                    ok=1
                else
                    echo "  $name is still there: the operating system holds or recreates it"
                fi
            else
                echo "  removed $name"
            fi
        done
        # AppleDouble files at the top level. Deeper ones are files the
        # reference does not hold, and B1/B3 remove those.
        for name in "$stick"/._*; do
            [ -e "$name" ] || continue
            rm -f -- "$name" && echo "  removed $(basename "$name")"
        done
    done
    return $ok
}

references_unchanged() {
    local ok=0
    for ref in "$refA" "$refB"; do
        local name; name="$(basename "$ref")"
        local line; line="$(grep "^$name " "$prints")" || { echo "no fingerprint recorded for $name"; ok=1; continue; }
        local now="$name size=$(stat -Lc %s "$ref") mtime=$(stat -Lc %Y "$ref") manifest_sha256=$(unzip -p "$ref" SEABASS-MANIFEST.tsv | sha256sum | cut -d' ' -f1)"
        echo "recorded: $line"; echo "now:      $now"
        [ "$line" = "$now" ] || ok=1
        [ ! -w "$(readlink -f "$ref")" ] || { echo "$name is writable"; ok=1; }
    done
    return $ok
}

# corpus_test runs on its own, after the rest. It is the longest test
# there is -- every matrix case copies and rescans a whole library -- and
# under -j6 it competes with five siblings for one disk. On Windows that
# tipped it past the 900 s cap while the same test, alone on the same
# machine, finishes in 511 s; on Linux it takes 27 s either way. So the
# cap stayed honest and the scheduling was what failed. Split out, each
# side of the line means one thing: S1-suite is "everything else
# passed", S1-corpus is "the long one passed", and neither can be red
# because of the other.
# RIG_GATE_GREEN=<full commit id> says a gate ran the whole suite green on
# that commit. On Linux, with exactly that checked out, S1 then runs only
# the tests that read a stick, which no gate has. Not in a release's round.
suite_was_gated() {
    [ "$(uname -s)" = Linux ] && [ "${RIG_HUMAN_CHECKS:-due}" != all ] || return 1
    [ -n "${RIG_GATE_GREEN:-}" ] && [ "$RIG_GATE_GREEN" = "$(rig_human_gated_head)" ] || return 1
    # Untracked files count too: a new test is built, and no gate has run it.
    [ -z "$(git -C "$(rig_human_gated_repo)" status --porcelain --untracked-files=normal 2>&1)" ]
}

suite() {
    local only=()
    if suite_was_gated; then
        echo "a gate was green for $RIG_GATE_GREEN: running only the tests that read a stick"
        only=(--no-tests=error -R 'stick_performance_live_test|tst_Metadata(Backup|Restore)Page')
    fi
    # A stick, so the two screenshot cases that want one photograph real
    # data instead of the anonymized fixture they use without it.
    # They and stick_performance_live_test (which reads the stick's
    # audio, and writes nothing without SEABASS_LIVE_WRITE) are the
    # tests in the non-live suite that read SEABASS_LIVE_STICK; the two
    # point the Metadata Backup and Restore pages at the stick's catalogs
    # and grab the result. Everything else in the suite ignores it.
    #
    # Not read-only: those two pages scan the stick as the app does, and
    # the scan leaves Seabass/caches (durations.jsonl, metadata.jsonl)
    # on it. FB-restore-B-from-reference and X2-B-at-reference put B back
    # and prove it at the end of the round.
    #
    # B rather than A because B is the stick this rig treats as
    # expendable. This runs after B3 has put B back to its reference, so
    # what gets read and photographed is the reference library.
    #
    # ctest alone runs them on a copy of the fixture, which checks the
    # scan but shows no real stick: these two are the only pages whose
    # screenshots show real stick data.
    # Strict: a round started over SSH must still get its real inhibitor.
    SEABASS_SLEEP_INHIBITOR_STRICT=1 SEABASS_LIVE_STICK="$B" ctest --test-dir "$build" -j6 --timeout 900 --output-on-failure -E '^corpus_test$' ${only[@]+"${only[@]}"}
}

corpus() {
    ctest --test-dir "$build" --timeout 1800 --output-on-failure -R '^corpus_test$'
}

# S2: the folder the app is pointed at holds links to the references, and
# the originals themselves cannot be written.
reference_links() {
    local ok=0
    for ref in "$refA" "$refB"; do
        local link="$(dirname "$refA")/$(basename "$ref")"
        [ -L "$link" ] || { echo "$link is not a link"; ok=1; }
        local target; target="$(readlink -f "$link" 2>/dev/null)"
        [ -f "$target" ] || { echo "$link points nowhere"; ok=1; }
        [ ! -w "$target" ] || { echo "$target is writable"; ok=1; }
        echo "$link -> $target ($(stat -Lc %A "$target"), $(stat -Lc %s "$target") bytes)"
    done
    return $ok
}

# S3: settings, metadata store and edit locks come from the throwaway
# profile. Proven by what the run wrote there, and by the everyday
# profile being untouched: the runner records it before and after.
sandbox_profile() {
    local ok=0
    # Unguarded expansions would abort the whole run under `set -u` -- and
    # XDG_DATA_HOME in particular is routinely unset.
    local home="${SEABASS_HOME:-}"
    local config="${XDG_CONFIG_HOME:-}"
    local data="${XDG_DATA_HOME:-}"
    echo "SEABASS_HOME=$home"
    echo "XDG_CONFIG_HOME=$config"
    echo "XDG_DATA_HOME=$data"
    case "$home" in "$HOME/Seabass/e2e"*) ;; *) echo "SEABASS_HOME is not the sandbox"; ok=1;; esac
    case "$config" in "$HOME/Seabass/e2e"*) ;; *) echo "XDG_CONFIG_HOME is not the sandbox"; ok=1;; esac
    case "$data" in "$HOME/Seabass/e2e"*) ;; *) echo "XDG_DATA_HOME is not the sandbox"; ok=1;; esac
    # Under SEABASS_HOME the app keeps its settings in config/seabass.ini
    # there, on every platform (gui/seabass_settings.hpp, #201): that file
    # is what the run must have written. XDG_CONFIG_HOME means nothing to
    # Qt on macOS, and Windows resolves to the registry whatever it says,
    # so a seabass.conf under it was never the proof on those two, and a
    # stale one is not the proof on Linux either. The everyday store is
    # watched below besides, which on Windows needs the tool to read the
    # key: a missing reg.exe fails here rather than silently comparing two
    # placeholders.
    [ -f "$home/config/seabass.ini" ] || { echo "no settings in the sandbox ($home/config/seabass.ini)"; ok=1; }
    if ! everyday_settings_watchable; then
        echo "reg.exe not on PATH: the everyday settings cannot be watched, so this round cannot prove it left them alone"
        ok=1
    fi
    [ -d "$home/metadata" ] || { echo "no metadata store in the sandbox"; ok=1; }
    real_profile_now > "$out/real-profile-after.txt"
    diff "$out/real-profile-before.txt" "$out/real-profile-after.txt" \
        && echo "the everyday profile is exactly as it was" \
        || { echo "THE EVERYDAY PROFILE CHANGED"; ok=1; }
    return $ok
}


# Run again at the very end of the round: S3 alone only proves the profile
# was untouched by the three checks before it.
sandbox_profile_still_clean() {
    # The same refusal S3 makes, and for the same reason: without reg.exe
    # the Windows part of the listing is a placeholder, identical before
    # and after, so this diff would agree having compared nothing. S3
    # failing does not cover it -- RIG_ONLY runs a check by name, and then
    # X4 is the only guard there is.
    if ! everyday_settings_watchable; then
        echo "reg.exe not on PATH: the everyday settings cannot be watched, so this round cannot prove it left them alone"
        return 1
    fi
    real_profile_now > "$out/real-profile-end.txt"
    diff "$out/real-profile-before.txt" "$out/real-profile-end.txt" \
        && echo "the everyday profile is still exactly as it was" \
        || { echo "THE EVERYDAY PROFILE CHANGED DURING THE ROUND"; return 1; }
}

# W8: deletes audio for good, so the stick is restored right after.
delete_orphans() {
    SEABASS_RIG_DELETE_ORPHANS=1 live_test "$B" LiveEditMode::test_13_pendingDeletionsCancelThenComplete
}

# One test function per process, by its FULL name: a bare TestCase name
# makes the QtQuickTest runner exit 0 without running a thing, which is a
# check that silently passes -- the worst kind this rig can have.
# live_test for exactly one test, with its board row. Used where a check
# runs several and each is answerable for itself.
live_one_test() {  # <board id> <stick> <full test name>
    local part="$1"; shift
    local rc=0
    live_test "$@" || rc=1
    rig_part_rc "$part" "$rc"
    return $rc
}

live_test() {  # <stick> <full test name>...
    local failed=0
    local stick="$1"; shift
    # Without this every live test skips itself ("SEABASS_LIVE_STICK is not
    # set") and, before check() learnt to fail on a skip, wrote PASS having
    # run nothing. run-live.sh and rig-edits.sh export it themselves; these
    # checks call the binary directly and must too.
    # B by default, but a caller that names a stick keeps it: F4 fills A
    # and must run against A, and an unconditional export here beat its
    # prefix -- so F4 tested the stick that was never filled.
    export SEABASS_LIVE_STICK="$stick"
    # local, or this loop overwrites check()'s own $name through bash's
    # dynamic scoping, and the summary then lists a bundle under its last
    # sub-test ("LivePages::test_03" for R2-R5) -- round 4 read that way.
    local name
    # The stick keeps its own log of what every save did, and until now
    # the rounds threw it away: the round output said PASS or FAIL with
    # no reasoning attached, and the one file that could have said WHY
    # sat on the stick until the next check overwrote the catalogs.
    # macOS round 7 is the case in point -- F4 was green there for weeks
    # because the save was refused before it ever took a backup, and
    # nobody could tell from the round which of the two refusals it was.
    # Collected per test, from the line the test started at, so each
    # check's log carries only its own.
    local stick_log="$stick/Seabass/seabass.log"
    for name in "$@"; do
        echo "=== $name"
        local log="$out/live-${name//:/_}.txt"
        local before=0
        [ -f "$stick_log" ] && before=$(wc -l < "$stick_log")
        SEABASS_LIVE_LANE=1 "$build/seabass_qml_tests" -input "$root/tests/qml-live" "$name" 2>&1 | tee "$log"
        [ "${PIPESTATUS[0]}" -eq 0 ] || failed=1
        if grep -aqE "^ *SKIP" "$log"; then
            echo "   SKIPPED, which counts as a failure here"
            failed=1
        fi
        local after_lines=0
        [ -f "$stick_log" ] && after_lines=$(wc -l < "$stick_log")
        if [ -f "$stick_log" ] && [ "$after_lines" -gt "$before" ]; then
            # The counts, not just the lines. F4's first passing run
            # collected ONE line where the save should have written four,
            # and without the numbers there was no way to tell a short log
            # from a short excerpt. The likeliest reason is worth saying
            # out loud too: on a stick filled to a couple of hundred
            # kilobytes, appending to the log needs a cluster it does not
            # have, so the save's own account of itself is the next thing
            # to fail. Which makes it evidence about the stick as much as
            # about the save.
            echo "--- $stick_log, $((after_lines - before)) new line(s) (was $before, now $after_lines):"
            tail -n +$((before + 1)) "$stick_log" | sed 's/^/    /'
            if [ "$(free_kb_of "$stick")" -lt 1024 ]; then
                echo "    (under a megabyte free: the log itself may not have been able to grow,"
                echo "     so absent lines here are not evidence that the save skipped that step)"
            fi
        elif [ -f "$stick_log" ]; then
            echo "--- $stick_log did not grow ($before line(s) before and after)"
            if [ "$(free_kb_of "$stick")" -lt 1024 ]; then
                echo "    (under a megabyte free, so it may not have been able to)"
            fi
        elif [ ! -f "$stick_log" ]; then
            # Not a failure on its own: a read-only check writes nothing.
            # Said out loud so "no log" is never mistaken for "no lines".
            echo "--- no $stick_log (this test wrote nothing to the stick)"
        fi
    done
    return $failed
}

# R2 and R5: read-only pages. R5 is pointed at the folder of links.
live_pages() {
    export SEABASS_RIG_REFERENCE_DIR="$(dirname "$refA")"
    local rc=0
    live_one_test R2-statistics "$B" LivePages::test_01_statisticsLoads || rc=1
    live_one_test R2-performance "$B" LivePages::test_02_performanceLoads || rc=1
    live_one_test R5-manage-backups "$B" LivePages::test_03_manageBackupsListsTheReferences || rc=1
    # Always, not only when the three passed: three read-only pages that
    # leave the stick changed is a different fault from any of them
    # failing, and it has its own row now.
    if unchanged_catalogs "$B"; then rig_part pages-wrote-nothing PASS; else rig_part pages-wrote-nothing FAIL; rc=1; fi
    return $rc
}

# E1: Create Engine Library, the one feature a player has already called
# corrupt on us (a Prime 4 rejected the first library it was ever given,
# RV2, 2026-09-17) and the one with no rig row until now.
#
# make_engine_library reads the stick's rekordbox export the way the app
# does, runs the creator into a folder, and then reads the result back
# with this project's own Engine reader, so a library that cannot be read
# fails here instead of on the player. Generation 3 is what current Denon
# hardware writes for itself; the tool takes 1 and 2 for the firmware
# matrix nobody has verified yet, and a round that wants one passes
# RIG_ENGINE_GENERATION.
#
# Into $out, never onto the stick: creating a candidate library must not
# touch the library it was read from, and the second row says whether it
# did. That is a different fault from the creation failing and it gets its
# own answer, the same way live_pages reports pages-wrote-nothing.
create_engine_library() {
    local dir="$out/engine-library"
    # A previous round's candidate would make the creator refuse, and a
    # refusal is not the answer this check is asking for.
    rm -rf "$dir"
    local rc=0
    "$build/make_engine_library" "$B" "$dir" "${RIG_ENGINE_GENERATION:-3}" || rc=1
    rig_part E1-engine-library-created "$([ $rc -eq 0 ] && echo PASS || echo FAIL)"
    if unchanged_catalogs "$B"; then
        rig_part engine-creation-wrote-nothing PASS
    else
        rig_part engine-creation-wrote-nothing FAIL
        rc=1
    fi
    return $rc
}

# F5: leaving with unsaved changes, both ways out.
quit_with_changes() {
    live_test "$B" LiveQuit::test_01_discardLeavesTheStickAlone LiveQuit::test_02_saveThenLeaveWritesEverything \
        && unchanged_catalogs "$B"
}

# F4: fill the stick to within a few MB, try to save, then put the space
# back whatever happened -- the filler is removed even on a failure.
#
# The stick is a disk image of a few hundred MB holding the fixture's
# libraries (tools/rig-small-stick.sh), made afresh for each check. A
# release's round (RIG_HUMAN_CHECKS=all) fills stick A itself, and so does
# Windows, which cannot attach an image.
f4_real_stick() { [ "${RIG_HUMAN_CHECKS:-due}" = all ] || ! small_stick_supported; }
if [ "${RIG_HUMAN_CHECKS:-due}" != all ] && ! small_stick_supported; then
    echo "no small virtual stick here (missing: $small_stick_missing):"
    echo "  F4 and C6 fill the round's stick A, $A, which takes about half an hour"
fi

# Puts the stick to fill in F4_STICK.
f4_stick() {
    if f4_real_stick; then
        F4_STICK="$A"
        return 0
    fi
    export SEABASS_ACCEPT_DISK_IMAGES=1
    small_stick_remove "$out/small-stick" || return 1
    if ! small_stick_make "$out/small-stick" "$root/tests/fixtures/anonymized_library"; then
        echo "the small virtual stick could not be made"
        small_stick_remove "$out/small-stick" || echo "and could not be removed: $small_stick_device"
        return 1
    fi
    F4_STICK="$small_stick_mount"
    catalogs "$F4_STICK" > "$out/catalog-baseline-small.txt"
    catalog_digests "$F4_STICK" > "$out/catalog-digest-baseline-small.txt" 2>/dev/null || true
    echo "virtual stick at $F4_STICK"
}

free_kb_of() { /bin/df -kP "$1" | awk 'NR==2 {print $4}'; }

# The filler is a set of pieces, not one file: FAT32 holds nothing over
# 4 GiB, and a single filler stopped there with "File too large" -- the
# stick kept 13 GB free and F4 proved nothing (macOS round 2). exFAT would
# take one file, but one path for both beats two.
filler_pieces() { ls -1 "$F4_STICK"/RIG-FILLER-*.bin 2>/dev/null | sort; }
filler_newest() { filler_pieces | tail -1; }

# Writes <KB>, in pieces of at most 3 GiB, continuing the numbering.
filler_grow() {  # <KB>
    local todo_kb="$1"
    local chunk_kb=3145728  # 3 GiB
    local piece; piece=$(filler_pieces | wc -l | tr -d ' ')
    while [ "$todo_kb" -gt 0 ]; do
        local now_kb=$todo_kb
        [ "$now_kb" -gt "$chunk_kb" ] && now_kb=$chunk_kb
        dd if=/dev/zero of="$(printf '%s/RIG-FILLER-%02d.bin' "$F4_STICK" "$piece")" \
            bs=1M count=$((now_kb / 1024)) status=none || true
        todo_kb=$((todo_kb - now_kb))
        piece=$((piece + 1))
    done
}

# Gives <KB> back, from the newest piece down: the same "shrink rather
# than rewrite" the single filler allowed, since rewriting 13 GB costs
# eleven minutes over USB 2 for less than a megabyte of difference.
filler_shrink() {  # <KB>
    local todo_kb="$1"
    while [ "$todo_kb" -gt 0 ]; do
        local last; last=$(filler_newest)
        [ -n "$last" ] || return 0
        local piece_kb=$(( $(stat -c %s "$last") / 1024 ))
        if [ "$piece_kb" -gt "$todo_kb" ]; then
            truncate -s -${todo_kb}K "$last" || true
            return 0
        fi
        rm -f "$last"
        todo_kb=$((todo_kb - piece_kb))
    done
}

fill_and_run() {  # <leave KB> <full test name> <records may appear: 0|1> <keep the filler for the next pass: 0|1>
    local leave_kb="$1" test="$2" records_may_appear="$3" keep_filler="$4" mode="${5:-fixed}"
    # A real stick is A, deliberately: exFAT has no fallocate, so the filler
    # is written for real, and A's spare gigabytes cost minutes where B's cost
    # the better part of an hour for exactly the same proof.
    f4_stick || return 1
    # The greps below judge these runs, so no earlier check's lines may be left.
    rm -f "$out"/live-*FullStick*.txt
    local rig_catalog_baseline="$rig_catalog_baseline" rig_catalog_digest_baseline="$rig_catalog_digest_baseline"
    if ! f4_real_stick; then
        rig_catalog_baseline="$out/catalog-baseline-small.txt"
        rig_catalog_digest_baseline="$out/catalog-digest-baseline-small.txt"
    fi
    # The newest piece, for the "records left behind" check below.
    local filler; filler=$(filler_newest)
    sync
    local free_kb; free_kb=$(free_kb_of "$F4_STICK")
    # Under a quarter megabyte, and measured rather than assumed: the
    # backup this save writes is about 460 KB (the analysis file plus
    # exportLibrary.db), so a megabyte of slack let the save succeed and
    # F4 proved the opposite of its name. Below the backup's own size the
    # save has to refuse, which is the outcome this check exists for.
    local size_kb=$((free_kb - leave_kb))
    local rc=0
    if [ "$free_kb" -le "$leave_kb" ]; then
        # The filler from the pass before, shrunk to the new margin: exFAT
        # shrinks a file in place, where writing 13 GB again costs eleven
        # minutes over USB 2 for less than a megabyte of difference. (Seen
        # before the "too little to fill" guard below, which the kept
        # filler would trip: 256 KB free IS too little to fill from.)
        #
        # "-le", not "-lt", and without requiring a filler. Two checks in a
        # row asking for the SAME margin is now the normal case -- F4
        # keeps its filler for F4-save-fails-after-its-backup, and hands it
        # over sitting at exactly 256 KB. free_kb == leave_kb then took
        # neither this branch nor the grow branch: it fell into the guard
        # below, which computes size_kb as 0 and reports "too little to
        # fill down to 256 KB" about a stick that was already exactly
        # there. The hand-off the keep was written for could not work.
        # Found on Windows, where the pair runs together in a full round;
        # the Linux runs missed it because RIG_ONLY ran the second check
        # on its own, from an empty stick.
        if [ -n "$filler" ] && [ "$free_kb" -lt "$leave_kb" ]; then
            echo "shrinking the filler from the pass before: $free_kb KB free -> leaving about $leave_kb KB"
            filler_shrink $((leave_kb - free_kb))
        else
            echo "$F4_STICK is already at $free_kb KB free, at or under the $leave_kb KB this check wants; no fill needed"
        fi
        sync
    elif [ "$size_kb" -lt 1024 ]; then
        # Under a megabyte to go, which filler_grow's bs=1M would round to
        # nothing: the cluster top-up below closes it. This used to give up
        # whenever the gap was smaller than the margin, but the pass before
        # hands its filler over within a cluster of the target, not at it.
        # macOS round 8 got 288 KB for a 256 KB margin and lost F4 to 32 KB.
        echo "$F4_STICK has $free_kb KB free, $size_kb KB over the $leave_kb KB target; topping up"
    else
        echo "filling $F4_STICK: $free_kb KB free -> leaving about $leave_kb KB"
        # Growing: a filler kept from a pass whose margin was larger gains
        # pieces rather than being cut to nothing and written again.
        filler_grow "$size_kb"
        sync
    fi
    # bs=1M rounds the filler down by up to a megabyte, and the old limit
    # of four times the margin let that through: round 4 was left with
    # 928 KB, room enough for the save's 460 KB backup, so the save fitted
    # and F4 passed having tested a stick with space on it. Top up in
    # cluster-sized steps (exFAT on these sticks: 32 KiB) to the margin,
    # then measure again; the limit is one cluster of rounding, no more.
    #
    # A loop, measured after a sync each time: space the check before
    # gave back can reach the free count only after one. macOS round 8
    # measured 272 KB, topped up nothing, and then had 944 KB free.
    local left_kb tries=0 top=0
    while :; do
        sync
        left_kb=$(free_kb_of "$F4_STICK")
        [ "$left_kb" -gt $((leave_kb + 32)) ] && [ "$tries" -lt 8 ] || break
        # Its own small piece: appending to the newest one could take it
        # over the 4 GiB a FAT32 file may hold. A new name each time, since
        # dd onto a piece the pass before kept would shrink it first.
        while [ -e "$F4_STICK/RIG-FILLER-top$top.bin" ]; do top=$((top + 1)); done
        dd if=/dev/zero of="$F4_STICK/RIG-FILLER-top$top.bin" bs=32K count=$(((left_kb - leave_kb) / 32)) status=none || true
        tries=$((tries + 1))
    done
    filler=$(filler_newest)
    /bin/df -hP "$F4_STICK" | tail -1
    echo "left on $F4_STICK after the fill: $left_kb KB (target $leave_kb KB)"
    if [ "$left_kb" -gt $((leave_kb + 32)) ]; then
        # The fill did not take, so a save that fits proves nothing about a
        # full stick. Said out loud rather than passed over: dd's own error
        # is swallowed so the filler is always removed.
        echo "the stick still has $left_kb KB free: the fill failed, F4 cannot be proven"
        rm -f "$F4_STICK"/RIG-FILLER-*.bin
        sync
        return 1
    fi
    # A save refused for lack of space must leave no backup record behind:
    # the one it started, a truncated backup.zip with no manifest, used
    # to stay, and Manage Backups listed it as an empty entry. Records are
    # directories; the save's .write.lock beside them is a file and stays.
    local records_before; records_before=$(find "$F4_STICK/Seabass/backups" -mindepth 1 -maxdepth 1 -type d 2>/dev/null | wc -l)
    SEABASS_RIG_FULL_STICK=1 live_test "$F4_STICK" "$test" || rc=1
    if [ "$mode" = search ]; then
        # Hand a cluster back at a time until the save gets PAST its
        # backup, which is the refusal this check is named for. See
        # full_stick_after_its_backup for why no fixed margin works.
        #
        # Bounded, and every way out says which it was: there is no
        # silent give-up here, because a check that quietly stops
        # searching is a check that passes without having run.
        local step_kb=32 tries=0 max_tries=24 gave_up=0
        while grep -qE "$F4_BACKUP_REFUSED" "$out"/live-*FullStick*.txt 2>/dev/null; do
            tries=$((tries + 1))
            if [ "$tries" -gt "$max_tries" ]; then
                echo "gave up after $max_tries steps of ${step_kb} KB: the save was still refused for its backup"
                echo "  at $(free_kb_of "$F4_STICK") KB free. The backup on this stick is larger than the search"
                echo "  reaches; raise max_tries or start the fill higher."
                rc=1
                gave_up=1
                break
            fi
            filler_shrink "$step_kb"
            sync
            if ! f4_real_stick && ! small_stick_remount; then
                echo "no answer: the virtual stick could not be mounted again after step $tries"
                rc=1
                gave_up=1
                break
            fi
            echo "  step $tries: the backup did not fit; $(free_kb_of "$F4_STICK") KB free now, trying again"
            rc=0
            SEABASS_RIG_FULL_STICK=1 live_test "$F4_STICK" "$test" || rc=1
        done
        if grep -q "the save FITTED" "$out"/live-*FullStick*.txt 2>/dev/null; then
            echo "the search stepped past the window: at $(free_kb_of "$F4_STICK") KB free the whole save fits."
            echo "  The gap between \"the backup does not fit\" and \"everything fits\" is under ${step_kb} KB"
            echo "  on this stick, so this check cannot be made to land on it in ${step_kb} KB steps."
            rc=1
        elif [ "$gave_up" -eq 0 ] && [ "$tries" -gt 0 ]; then
            echo "found it after $tries step(s): $(free_kb_of "$F4_STICK") KB free is enough for the backup and not"
            echo "  for putting the save back, so it is refused where discardBackupsTakenThisSave() runs."
        fi
    fi
    # WHICH refusal this was, because only one of the two can see the bug
    # this check is named after.
    #
    #  (a) the backup itself did not fit. runSaveLoop returns the moment
    #      backupAllNow() throws and never reaches
    #      discardBackupsTakenThisSave(); the store clears up its own
    #      half-written record, so nothing is left and the count below
    #      passes -- having tested nothing about the discard.
    #  (b) the backup fitted, and what is left then does not do to put the
    #      save back (#470), or the change failed to write. Only these call
    #      discardBackupsTakenThisSave(), and only here does a leftover
    #      record mean what the check says.
    #
    # Which one a machine lands on is decided by free space, not by
    # platform: the fill is the same on all three, but how much of it a
    # backup needs depends on cluster size and the catalog. macOS took
    # (a) for round after round and reported a green F4 the whole time,
    # which reads as "the discard path works" and meant no such thing.
    local refusal; refusal=$(cat "$out"/live-*FullStick*.txt 2>/dev/null)
    if printf '%s' "$refusal" | grep -qE "$F4_BACKUP_REFUSED"; then
        echo "NOTE: the save was refused because the BACKUP did not fit, so it returned before"
        echo "      discardBackupsTakenThisSave() could run. The record count below is still"
        echo "      worth having, but this pass says nothing about the discard path -- leave a"
        echo "      little more room (fill_and_run's margin) for a round that exercises it."
    elif printf '%s' "$refusal" | grep -q "Not saved: there is not enough room on the stick"; then
        echo "NOTE: the backup fitted, and the room left was too little to put the save back, so it"
        echo "      was refused before its first write and the discard path DID run: the record"
        echo "      count below is a real test of it."
    elif printf '%s' "$refusal" | grep -qE "failed to durably write|[Nn]o space left"; then
        echo "NOTE: the backup fitted and the change then failed, so the discard path DID run:"
        echo "      the record count below is a real test of it."
    fi
    # Counted twice, with a sync between: the first count runs the moment
    # the test process exits and has caught a record that was gone a
    # second later, three rounds running. A directory entry a save has
    # just removed can still be listed on these sticks, and "the rig saw
    # it for a moment" is not the same claim as "the refused save left it
    # behind" -- only the second is a bug, and the round should say which
    # it found rather than make the reader guess.
    sync
    local records_after; records_after=$(find "$F4_STICK/Seabass/backups" -mindepth 1 -maxdepth 1 -type d 2>/dev/null | wc -l)
    local records_settled; records_settled=$records_after
    if [ "$records_after" -ne "$records_before" ]; then
        sleep 2
        sync
        records_settled=$(find "$F4_STICK/Seabass/backups" -mindepth 1 -maxdepth 1 -type d 2>/dev/null | wc -l)
    fi
    # A save that FITTED keeps its record, and should: that record IS the
    # undo the user has just been offered. Saying "the refused save left a
    # backup record behind" about a save that was not refused is a second,
    # wrong answer next to the real failure -- the fill left too much room,
    # which the test itself reports. Round 8's first run of
    # F4-save-fails-after-its-backup printed both and the record line was
    # the louder one.
    local save_fitted=0
    grep -q "the save FITTED" "$out"/live-*FullStick*.txt 2>/dev/null && save_fitted=1
    if [ "$records_may_appear" -eq 0 ] && [ "$save_fitted" -eq 0 ] \
       && [ "$records_settled" -ne "$records_before" ]; then
        echo "the refused save left a backup record behind: $records_before -> $records_settled entries in $F4_STICK/Seabass/backups"
        # The record this save made, not the folder's oldest eight: a
        # stick that already holds backups would have filled the listing
        # with those and hidden the one the message is about. What is in
        # it decides how bad it is -- a record with a manifest is a
        # backup somebody can restore, one without is the truncated
        # half-record Manage Backups used to list as an empty entry.
        while read -r record; do
            [ -n "$record" ] || continue
            echo "  $record"
            find "$record" -maxdepth 1 -mindepth 1 2>/dev/null | sed 's/^/    /'
        done < <(find "$F4_STICK/Seabass/backups" -mindepth 1 -maxdepth 1 -type d -newer "$filler" 2>/dev/null)
        rc=1
    elif [ "$records_after" -ne "$records_before" ] && [ "$records_settled" -eq "$records_before" ]; then
        # Only when it really did go: F4-undo's own record is allowed to
        # appear AND to stay, and saying it had gone would be a third
        # wrong answer about the same folder.
        echo "a record was listed the moment the save ended and was gone a second later ($records_after -> $records_settled):" \
             "the removal lands after the process exits, so this is the rig looking too early, not a leftover"
    fi
    if [ "$keep_filler" -eq 1 ]; then
        echo "filler kept for the next pass; $(/bin/df -hP "$F4_STICK" | awk 'NR==2 {print $4}') free"
    else
        rm -f "$F4_STICK"/RIG-FILLER-*.bin
        sync
        echo "filler removed; $(/bin/df -hP "$F4_STICK" | awk 'NR==2 {print $4}') free again"
    fi
    # A refused undo leaves the save in place, so the pre-save baseline is
    # not what the stick should hold. The test has then compared the files
    # before and after the refusal itself, and prints this line after it.
    if grep -q "refused cleanly; the save stays" "$out/live-${test//:/_}.txt" 2>/dev/null; then
        echo "the undo was refused and left the stick as the save did (compared by the test):"
        echo "  not compared with the baseline from before the save"
    else
        unchanged_catalogs "$F4_STICK" || rc=1
    fi
    return $rc
}

# How a save says that its backup did not fit: as a full stick, or, for
# another failure of the backup, in the older words.
F4_BACKUP_REFUSED="Not saved: the stick is full\\. Nothing was changed|could not back up before saving"

# F4: fill to under a quarter megabyte and the save has to refuse -- the
# backup it writes first is about 460 KB (measured; the margin is below
# that on purpose, see fill_and_run).
full_stick() {
    local keep=0
    f4_real_stick && rig_wants F4-undo-on-a-nearly-full-stick && keep=1
    fill_and_run 256 LiveFullStick::test_saveOnAFullStickFailsCleanly 0 "$keep"
}

# Issue #27: the same stick filled to leave room for the save and little
# more. Besides its backup record (460 KB) a save now needs what putting it
# back could take: twice the largest database (330 KB), 64 KB for each file
# and 1 MB (#470), so about 2.5 MB, and 3 MB here. The undo then finds some
# 2.5 MB and needs about 1.25 MB, so it normally fits: a save that leaves
# its undo no room is what #470 refuses. The test takes either, a whole undo
# or one refused for space that says so (one that blamed the backup is what
# #27 was). Records may appear: the save's own, and the undo's copy.
# F4, the margin in between, and the only one of the three that can see
# a backup record left behind.
#
# A save on a full stick is refused in one of two places, and they are
# not interchangeable:
#
#   256 KB  the BACKUP does not fit. runSaveLoop returns the moment
#           backupAllNow() throws, before discardBackupsTakenThisSave()
#           can run at all; the store clears up its own half-written
#           record, nothing is left, and the check passes having tested
#           nothing about the discard.
#   3 MB    everything fits. The save succeeds; this is the undo's pass.
#
# Between them the backup fits (about 460 KB on these sticks) and what is
# left does not do to put the save back, so it is refused before its first
# write (#470) -- the refusal that reaches the discard path, and so the one
# that can catch the record this check is named after. Machines that ran F4
# landed on 256 KB for round after round and reported green: macOS for
# weeks, and Linux on the very round that was meant to prove the fix for
# seabass#F4. Neither was wrong about what it measured; the check simply
# could not fail.
#
# No fixed number: where the window starts moves with the catalog and the
# cluster size. Before #470 it was tens of kilobytes wide, and round 8 spent
# four fills missing it; now it is over a megabyte.
#
# So the check searches instead of guessing: fill to 256 KB, and while
# the save is refused for its BACKUP, hand back one cluster at a time and
# try again. Widening is cheap -- filler_shrink truncates the newest
# piece, no refill -- so this costs seconds per step against the
# half-hour the fill itself took. It stops at the first run that gets
# past the backup, which is the one this check is named for, and gives up
# loudly if the save starts fitting instead.
full_stick_after_its_backup() {
    fill_and_run 256 LiveFullStick::test_saveOnAFullStickFailsCleanly 0 0 search
}

full_stick_undo() {
    # Keep the filler when C6 is going to run: it is the check's only
    # chance at a target too small for the source, and refilling 28 GiB
    # over USB 2 afterwards costs twenty minutes for a state that is
    # already on the stick. C6 removes it.
    local keep=0
    f4_real_stick && rig_wants C6-target-too-small && keep=1
    fill_and_run 3072 LiveFullStick::test_undoOnANearlyFullStick 1 "$keep"
}

cli_sync_dry_run() {
    "$build/seabass-cli" sync --rekordbox "$B/PIONEER" --engine "$B/Engine Library" --dry-run && unchanged_catalogs "$B"
}

# One line per entry: every file with its size and mtime, every
# directory by name alone.
#
# Seabass/caches is left out: it holds derived data (probed durations,
# catalog mirrors) that any run may rebuild and that carries nothing of
# the library. Everything else is compared, including Seabass/backups,
# so a lock file left behind still fails this check.
#
# A directory's mtime is not compared, because it moves whenever
# anything inside it does -- including inside the caches this check
# deliberately ignores, which is how the Seabass folder itself came back
# as the only difference. The files under it are compared exactly, so
# nothing real hides behind that.
stick_tree() {  # stick -> one line per file: path, size, mtime; per directory: path
    find "$1" -mindepth 1 -path "$1/Seabass/caches" -prune -o \
        -printf '%y\t%P\t%s\t%T@\n' 2>/dev/null \
        | awk -F'\t' '$1 == "d" { print "d\t" $2; next } { print }' | sort
}

# A command that says it only reads must leave the stick exactly as it
# was -- every file, not only the catalogs unchanged_catalogs compares.
#
# `scan` took the stick's write lock before *offering* to consolidate
# duplicate cues, and taking that lock creates Seabass/backups/.write.lock
# and leaves it there. Every scan of every stick, for a write almost none
# of them made. The rig could not have caught it: unchanged_catalogs
# would not have looked at that file, and the rig never ran `scan` at
# all -- its one CLI call is R4's dry run, which returns before any lock.
# So this check exists to run the commands that claim to read, and to
# compare the whole tree rather than the files someone thought to name.
#
# Stdin is closed: a scan that does find duplicates asks before writing,
# and a rig check must never sit at a prompt.
read_only_writes_nothing() {
    local before after
    # What the caches held before, so this check can put them back. A
    # check that leaves the stick different from how it found it can hide
    # the next one's bug -- and a scan writes a duration cache, which is
    # allowed but is still state the following checks did not ask for.
    local cachesBefore; cachesBefore="$(find "$B/Seabass/caches" -mindepth 1 2>/dev/null | sort)"
    before="$(stick_tree "$B")"
    "$build/seabass-cli" scan --rekordbox "$B/PIONEER" < /dev/null || return 1
    "$build/seabass-cli" scan --engine "$B/Engine Library" < /dev/null || return 1
    after="$(stick_tree "$B")"
    # Anything under caches this check caused goes again, before the
    # verdict, so the removal happens whether it passes or fails.
    find "$B/Seabass/caches" -mindepth 1 2>/dev/null | sort | while read -r cached; do
        printf '%s\n' "$cachesBefore" | grep -qxF "$cached" || rm -rf "$cached"
    done
    if [ "$before" = "$after" ]; then
        return 0
    fi
    echo "a read-only command changed the stick:"
    diff <(printf '%s\n' "$before") <(printf '%s\n' "$after") | head -20
    return 1
}

live_edit_mode() {
    local rc=0
    "$root/tests/qml-live/run-live.sh" "$B" "$deviceB" "$out/shots" || rc=1
    # run-live.sh has written a row per test by now. This is the row for
    # the bundle's other claim: that all of it put the stick back exactly
    # as it found it. It runs whatever the tests did, because a stick
    # left changed after a failed test is worth knowing about.
    if unchanged_catalogs "$B"; then rig_part live-wrote-nothing PASS; else rig_part live-wrote-nothing FAIL; rc=1; fi
    return $rc
}

metadata_between_sticks() {
    # A difference to carry, planted first. The check takes stick B's
    # metadata onto stick A, and a round where one fixture was restored
    # to both sticks has nothing to take: round 5 saw 107 tracks seen, 5
    # proposals, 0 conflicts, on all three platforms, and the check
    # failed for want of a library difference rather than for anything
    # the code did. So B gets a cue of its own first, and is put back
    # afterwards whatever the check decides. keep_cue waits out FAT's
    # two-second mtime resolution, the same reason rig-clones.sh does.
    echo "=== planting a difference on $B for the metadata to carry"
    sleep 3
    if ! SEABASS_LIVE_LANE=1 SEABASS_LIVE_STICK="$B" SEABASS_RIG_KEEP_CUE_MS=45000 \
        "$build/seabass_qml_tests" -input "$root/tests/qml-live" LiveEditMode::test_11_rigKeepCue; then
        echo "could not plant a cue on $B, so there is nothing for W7 to carry"
        return 1
    fi
    local rc=0
    SEABASS_LIVE_LANE=1 SEABASS_LIVE_STICK="$A" SEABASS_LIVE_SECOND_STICK="$B" \
        "$build/seabass_qml_tests" -input "$root/tests/qml-live" LiveEditMode::test_12_metadataFromSecondStickSaveUndo \
        || rc=1
    unchanged_catalogs "$A" || rc=1
    # B carried the planted cue, so it is no longer at its reference:
    # put it back before the checks that assume it is.
    echo "=== putting $B back to its reference after the planted cue"
    "$build/rig_restore" "$refB" "$B" --execute || rc=1
    return $rc
}

refused_while_dj_software_runs() {
    local fake=""
    # Windows: the detector (rekordbox_process_detector.cpp) matches only
    # on the running process's exact image name ("rekordbox.exe"), so the
    # real, already-installed app satisfies it just by existing in the
    # process list -- no need to reach a usable UI state, and taskkill
    # cleans it up regardless of what it's doing when the check finishes.
    # Elsewhere there is no such install, so start_fake_dj puts the name
    # on a process the rig built for it.
    if rig_is_windows; then
        local rekordbox_exe="${RIG_REKORDBOX_EXE:-/c/Program Files/rekordbox/rekordbox 7.2.18/rekordbox.exe}"
        # The default path is version-pinned, so the next rekordbox update
        # moves it -- caught here with a clear message rather than as a
        # bash "no such file" buried inside this check's log.
        [ -x "$rekordbox_exe" ] || { echo "rekordbox.exe not found at $rekordbox_exe -- set RIG_REKORDBOX_EXE"; return 1; }
        "$rekordbox_exe" &
        sleep 3
    else
        start_fake_dj "$build" 120 || return 1
        fake=$fake_dj_pid
        sleep 1
    fi
    "$build/rig_backup" "$B" "$out/backups-fb/$b.zip" --expect-refused
    local rc=$?
    if rig_is_windows; then
        # rekordboxAgent.exe is a persistent watchdog that relaunches
        # rekordbox.exe if it's killed while the agent is still up --
        # confirmed directly: a single taskkill //IM rekordbox.exe left
        # it detected as running for 11+ seconds after, failing five
        # later checks that never got a real answer either way. Kill the
        # agent first so it stops respawning, then retry the main exe
        # until tasklist actually shows it gone rather than trusting one
        # taskkill call.
        taskkill //F //IM rekordboxAgent.exe >/dev/null 2>&1 || true
        for _ in 1 2 3 4 5; do
            taskkill //F //IM rekordbox.exe >/dev/null 2>&1 || true
            sleep 1
            tasklist //FI "IMAGENAME eq rekordbox.exe" 2>/dev/null | grep -qi rekordbox.exe || break
        done
    else
        kill "$fake" 2>/dev/null
        wait "$fake" 2>/dev/null
    fi
    return $rc
}

# FB1, with FB3's seed files put on A first so FB3 has something to
# change: part of the check body, so RIG_ONLY filters the seeding with
# the backup and a seed failure is FB1's, not FB3's.
backup_a_seeded() {
    if ! seed_fb3; then
        # Nothing seeded, so nothing is backed up and neither test ran.
        # Said out loud: unreported, the board keeps last round's green.
        rig_part FB1-backup-A FAIL
        rig_part FB2-archive-sound-A FAIL
        return 1
    fi
    env RIG_PART_SUFFIX=-A "$build/rig_backup" "$A" "$out/backups-fb/$a.zip"
}

seed_fb3() {
    mkdir -p "$A/RIG-FB3"
    head -c 1048576 /dev/urandom > "$A/RIG-FB3/change-me.bin"
    head -c 1048576 /dev/urandom > "$A/RIG-FB3/remove-me.bin"
    sync
}

change_fb3() {
    if [ ! -d "$A/RIG-FB3" ] || [ ! -f "$out/backups-fb/$a.zip" ]; then
        echo "FB3 changes FB1's seed files and increments FB1's archive: run FB1-FB2-backup-A with it"
        return 1
    fi
    sleep 2
    head -c 1048576 /dev/urandom > "$A/RIG-FB3/change-me.bin"
    rm -f "$A/RIG-FB3/remove-me.bin"
    head -c 524288 /dev/urandom > "$A/RIG-FB3/added.bin"
    sync
    "$build/rig_backup" "$A" "$out/backups-fb/$a.zip" --expect 1,1,1,1572864
}

resume_after_keep() {
    "$build/rig_backup" "$B" "$out/backups-fb/$b.zip" --cancel-at 20 keep && "$build/rig_backup" "$B" "$out/backups-fb/$b.zip"
}

# ---- setup -----------------------------------------------------------
check S2-reference-links reference_links
check S3-sandboxed-profile sandbox_profile
check S4-references-unchanged references_unchanged

# ---- the stick's own filesystem --------------------------------------
#
# On a FAT32 loopback image rig_fs_repair damages itself, not on a stick:
# the detection, the platform's repair call and the files surviving it are
# the same code either way, and a stick cannot be damaged on purpose
# without root or luck (see the ticket on damaging one from seabass-cli).
# Windows has no unprivileged way to attach an image, so the check is not
# built there and the repair stays a manual check on that platform.
if ! rig_is_windows && [ -x "$build/rig_fs_repair" ]; then
    check H1-filesystem-repair "$build/rig_fs_repair"
else
    # Still on the board, on its manual tab: left out entirely, Windows
    # rounds counted 74 checks to the other platforms' 75 and nobody could
    # tell which one was missing.
    pending H1-filesystem-repair "the repair needs administrator rights here; a person runs it (docs/manual-testing.md)"
fi

# ---- cues through Analyse again, Restore and a conflict (#245) --------
# On a virtual stick of their own; no test stick is touched.
check A1-A3-analysis "$root/tools/rig-analysis.sh"

# ---- restores onto the test sticks -----------------------------------
check B0-clean-sticks clean_sticks || { echo "the test sticks could not be cleaned; stopping"; exit 1; }
check B1-restore-A "$build/rig_restore" "$refA" "$A" --execute || { echo "stick A is not at its reference; stopping"; exit 1; }
check B3-restore-B "$build/rig_restore" "$refB" "$B" --execute || { echo "stick B is not at its reference; stopping"; exit 1; }
{ catalogs "$A"; catalogs "$B"; } > "$out/catalog-baseline.txt"
# Taken at the same moment as the byte baseline, or the two describe
# different states and comparing them answers nothing.
{ catalog_digests "$A"; catalog_digests "$B"; } > "$out/catalog-digest-baseline.txt" 2>/dev/null || true
echo "catalog digests recorded: $(grep -c . "$out/catalog-digest-baseline.txt" 2>/dev/null || echo 0) catalog(s)"

# ---- the suite -------------------------------------------------------
# After the restores, not first: the suite points its stick-reading tests
# at B (see suite()), and before B3 that is whatever the last round, or
# the last person, left on it. Round 11's Mac stick arrived empty and
# stick_performance_live_test, which asserts there is audio to measure,
# went red for it. After the baselines too, so R6 would see it if any
# of those tests ever wrote to the stick.
check S1-suite suite

# ---- reads -----------------------------------------------------------
check R1-R3-read-A env RIG_PART_SUFFIX=-A "$build/rig_read" "$A" "$refA"
check R1-R3-read-B env RIG_PART_SUFFIX=-B "$build/rig_read" "$B" "$refB"
check R2-R5-pages live_pages
check R4-sync-dry-run cli_sync_dry_run
check R7-read-only-writes-nothing read_only_writes_nothing
check R6-catalogs-after-reads bash -c "grep -F '$A/' '$out/catalog-baseline.txt' | sha256sum -c && grep -F '$B/' '$out/catalog-baseline.txt' | sha256sum -c"
check E1-create-engine-library create_engine_library

# ---- edits -----------------------------------------------------------
check W1-W3-W4-F1-F2-F3-live live_edit_mode
# W11 (the OneLibrary cue-table repair, saved and undone) runs in this
# bundle too, under its own row: like W6 it repairs stick B and undoes it.
check W2-W5-W6-edits env RIG_EDITS_PARTS="W2 W5 W6 W11" "$root/tools/rig-edits.sh" "$B" "$out/catalog-baseline.txt"
# Sync after Rekordbox Export, planted, synced, undone and put back
# (tools/rig_engine_update.cpp). Its own check, so RIG_ONLY can name it.
check W10-engine-update-sync-undo env RIG_EDITS_PARTS=W10 "$root/tools/rig-edits.sh" "$B" "$out/catalog-baseline.txt"
# Directly after the saves, and before W7. A restore to the reference
# REPLACES the stick, Seabass/backups with it, so every automatic record
# the saves left is gone afterwards -- and metadata_between_sticks ends
# with exactly such a restore, because its planted cue takes B off its
# reference. W9 used to sit after that and count what was left: two
# records, both made by W7 itself in the seconds before its restore, and
# never the three it asks for. It failed every full round for the order
# it ran in rather than for anything a save did.
#
# Measured on macOS 2026-09-21, stick B at its reference: rig-edits.sh
# alone leaves six records -- add-cue, duplicate-file-cleanup and
# consistency-repair, each with the pre-restore copy its undo takes --
# and the reference restore leaves none.
check W9-saves-left-backups "$build/rig_save_backups" "$B" --expect-at-least 3
# F6, issue #48: a save killed mid-write leaves B as a pull leaves it, a
# fresh session reads it and undoes the save, and the catalogs are the
# baseline again. After W9, because it starts by restoring B from its
# reference, which takes the records W9 counts with it; and it ends with
# that restore too, so W7 below finds B at its reference.
check F6-interrupted-save "$root/tools/rig-interrupted-save.sh" "$B" "$deviceB" "$out/shots" \
    "$out/catalog-baseline.txt" "$out/catalog-digest-baseline.txt"
check W7-metadata-between-sticks metadata_between_sticks
check F5-quit-with-unsaved-changes quit_with_changes

# ---- full stick backups ----------------------------------------------
mkdir -p "$out/backups-fb"
check FB1-FB2-backup-A backup_a_seeded
check FB3-incremental change_fb3
check FB6-compact-A "$build/rig_compact" "$out/backups-fb/$a.zip"
check FB7-refused-while-dj-software-runs refused_while_dj_software_runs
check FB5-cancel-discard "$build/rig_backup" "$B" "$out/backups-fb/$b.zip" --cancel-at 10 discard
check FB4-cancel-keep-resume resume_after_keep
check FB6-compact-B "$build/rig_compact" "$out/backups-fb/$b.zip"
check FB8-restore-A-backup-onto-B "$build/rig_restore" "$out/backups-fb/$a.zip" "$B" --execute
# The round is done with A's archive by now: deleting it is the check.
check FB9-manage-backups-delete "$build/rig_delete_backup" "$out/backups-fb" "$out/backups-fb/$a.zip"
# These two leave the stick changed on purpose -- W8 deletes audio for
# good, F4 fills the stick up -- so they run last, right before the
# restores below put both sticks back at their references.
#
# But B is not at its reference here: FB8 has just restored A's archive
# onto it. W8 cleans up duplicates on B through both catalogs, and on a
# stick carrying A's library over B's files a group's survivor has no
# Device Library Plus row -- which Clean Up deliberately refuses, so W8
# failed every full round for a reason that has nothing to do with it.
# Its first full round (round 4) is where that showed.
left_out W8-B-at-reference-first W8-delete-orphans "it only prepares W8" \
    || check W8-B-at-reference-first "$build/rig_restore" "$refB" "$B" --execute || { echo "stick B could not be put back before W8; stopping"; exit 1; }
left_out W8-delete-orphans W8-delete-orphans "ctest's clean_up_then_delete_test covers it" \
    || check W8-delete-orphans delete_orphans
check F4-stick-fills-up full_stick
check F4-save-fails-after-its-backup full_stick_after_its_backup
check F4-undo-on-a-nearly-full-stick full_stick_undo
# C6 wants a target that B's library does not fit on, and it has to be
# built rather than hoped for: with a 1.2 GiB fixture and a 29 GiB stick
# the check reported "BIG ENOUGH -- this target cannot check C6" and
# failed, having proven nothing. The small virtual stick is too small by
# construction. In a release's round it is stick A, still full from F4-undo's
# filler -- filling it again after the restores costs twenty minutes over
# USB 2 for the same state -- so C6 runs here, and the filler goes
# immediately afterwards, before the restores that would otherwise meet a
# full stick.
mkdir -p "$out/backups-c6"
# The precondition, asserted rather than assumed: a target with room
# reports "BIG ENOUGH -- this target cannot check C6", which is a verdict
# about the hardware dressed as a result. Say so instead, and fail: a check
# that cannot run has not passed.
c6_needs_a_full_stick() {
    local target="$A"
    if ! f4_real_stick; then
        f4_stick || return 1
        target="$F4_STICK"
    fi
    local free_kb; free_kb=$(free_kb_of "$target")
    if [ "$free_kb" -gt 1048576 ]; then
        echo "$target has $free_kb KB free, so no 1.2 GiB library can fail to fit: C6 needs the filler F4-undo leaves"
        echo "behind, and RIG_ONLY must name F4-undo-on-a-nearly-full-stick alongside this check."
        return 1
    fi
    "$build/rig_clone" "$B" "$target" "$out/backups-c6" --expect-too-small
}
check C6-target-too-small c6_needs_a_full_stick
small_stick_remove "$out/small-stick" || echo "the small virtual stick could not be removed: $small_stick_device"
rm -f "$A"/RIG-FILLER-*.bin
sync
echo "filler removed before the restores; $(/bin/df -hP "$A" | awk 'NR==2 {print $4}') free on $A"
check FB-restore-B-from-reference "$build/rig_restore" "$refB" "$B" --execute || { echo "stick B is not back at its reference; stopping"; exit 1; }
check FB-restore-A-from-reference "$build/rig_restore" "$refA" "$A" --execute || { echo "stick A is not back at its reference; stopping"; exit 1; }

# ---- Backup USB Stick between the two --------------------------------
mkdir -p "$out/backups-clone"
check C1-C5-backup-usb-stick "$root/tools/rig-clones.sh" "$A" "$B" "$out/backups-clone" "$refA" "$refB"
# C6 ran earlier, up where stick A was still full -- see the comment there.

# ---- both sticks back where they started -----------------------------
check X2-A-at-reference "$build/rig_restore" "$refA" "$A"
check X2-B-at-reference "$build/rig_restore" "$refB" "$B"
check X1-references-unchanged references_unchanged
# S3 again, at the end: the three checks before it prove nothing about the
# thirty that followed.
check X4-everyday-profile-untouched sandbox_profile_still_clean
# ---- Format USB Stick ------------------------------------------------
#
# The most destructive thing this app does, and until now the only write
# path with no rig row at all. It sits here, after X1/X2 have already
# said both sticks are back at their references, because a format is the
# one check whose subject does not survive it: the partition table goes,
# the filesystem UUID changes, and on a stick whose label decides its
# mount point the path every earlier check used would change too. Nothing
# may depend on stick A after this point.
#
# D1 runs every round. It detects the stick through the app's own
# RemovableMediaLocator, resolves the whole disk behind the partition,
# and proves all four refusals -- no such drive, no whole-disk path, over
# the capacity ceiling, a reference's own directory -- without erasing
# anything. That is the half a round can afford unconditionally, and it
# is a real row: a locator that stops resolving wholeDiskPath fails here.
#
# D2 is the format itself, and it runs every round. It formats stick A
# back to the filesystem and label it already had (read, never assumed:
# see stick_fstype) and then restores it, which costs a full restore on
# top of the round.
#
# It used to be opt-in behind RIG_FORMAT_EXECUTE, and no round ever set
# it: Round 7 ran on every platform and logged "D2 not run ... nothing
# was erased" each time, so the one check that erases a stick had never
# been exercised by the rig at all. Every test stick is cleared for
# wiping, and D1 above has already proved the four refusals that stop a
# format landing anywhere but stick A -- no such drive, no whole-disk
# path, over the capacity ceiling, a reference's own directory. A check
# that is always skipped is not a check.
# X3: a file that cannot be read has to become an issue somebody can act
# on. Plants a directory where a track's file should be -- the only way
# to make a read fail that behaves the same on FAT, macOS, Linux and
# Windows -- and puts the file back whatever happens. Runs on B, which is
# already at its reference here, and leaves it there.
left_out X3-file-failures-as-issues X3-file-failures-as-issues \
    "ctest's track_file_presence_test and rig_file_failure_on_folder_test cover it" \
    || check X3-file-failures-as-issues "$build/rig_file_failure" "$B"
# X5 (#103): a file moved to another folder on the stick has to be found
# again, as one high-confidence match for the one track that lost it, and
# nothing may be found once it is back. Moves one file on B and puts it
# back whatever happens, like X3; B stays at its reference.
left_out X5-moved-file-found X5-moved-file-found "ctest's rig_moved_file_on_folder tests cover it" \
    || check X5-moved-file-found "$build/rig_moved_file" "$B"

check D1-format-preflight "$build/rig_format" "$A" "$(stick_fstype "$A")" "$a"
# Its log is read below for where the stick came back. One left by an
# earlier run into this folder must not answer for a format that this
# round did not run (not due) or could not start.
rig_wants D2-format-stick-A && rm -f "$out/D2-format-stick-A.log"
check D2-format-stick-A "$build/rig_format" "$A" "$(stick_fstype "$A")" "$a" --execute
# A stick that has just been formatted is mounted again wherever the
# system puts it, and on Windows that is not where it was: Round 9's SD8
# went in as F: and came back as D:. The restore below then asked for
# F:/, found no such directory, and failed, leaving the stick empty for
# the next round -- a red that said nothing about the format or the
# restore. rig_format already reports where the stick came back ("back
# at <mount point>"), so the restore follows it there. Linux and macOS
# mount by label and report the same path, which leaves A unchanged.
formatted_at="$(sed -n 's/^back at \(.*\), label ".*"$/\1/p' "$out/D2-format-stick-A.log" 2>/dev/null | tail -n 1)"
if [ -n "$formatted_at" ]; then
    if rig_is_windows && command -v cygpath >/dev/null 2>&1; then
        formatted_at="$(cygpath -u "$formatted_at")"
    fi
    formatted_at="${formatted_at%/}"
    if [ -d "$formatted_at" ] && [ "$formatted_at" != "${A%/}" ]; then
        echo "stick A came back from the format at $formatted_at, not $A; the restore follows it there"
        A="$formatted_at"
    fi
fi
# Whatever D2 decided: a stick left empty is worse than a failed format,
# and the next round starts from the references.
check D2-restore-A-after-format "$build/rig_restore" "$refA" "$A" --execute

# Last, as its own comment promises: the longest test there is, run once
# everything that touches a stick has finished with it. It needs no stick
# and nothing needs it, so a round loses nothing by ending here.
check S1-corpus corpus

# ---- by hand ---------------------------------------------------------
#
# docs/manual-testing.md's checks, on every platform: no script can load a
# stick into a player or pull one out halfway through a save. They are on
# the board's manual tab under the ids they already had, and a person who
# has done one reports its PASS or FAIL there.
pending P1-player-hardware "a stick in a real player; see docs/manual-testing.md"
pending P3-pull-mid-save "a stick pulled during a save, by hand; see docs/manual-testing.md"
pending P4-player-first-load "the player bar on a stick, with the player made on first load (#96); see docs/manual-testing.md"

set -f  # a name like F4-* must be reported as typed, not glob-expanded
for wanted in $(rig_only_names); do
    if [[ " $ran " != *" $wanted "* ]]; then
        echo "RIG_ONLY names '$wanted', which is no check of this rig"
        printf '%s\tFAIL\n' "$wanted" >> "$summary"
    fi
done
set +f
if [ ! -s "$summary" ]; then
    echo "no check ran"
    echo "RIG RESULT: FAIL"
    exit 1
fi
echo
cat "$summary"
result=PASS
grep -q "FAIL" "$summary" && result=FAIL
if [ -n "$summary_before" ]; then
    # The round's rows in their order, each replaced by this run's row of
    # the same name; rows only this run has go at the end.
    awk -F'\t' 'NR == FNR { now[$1] = $0; order[++n] = $1; next }
                { if ($1 in now) { print now[$1]; done[$1] = 1 } else print }
                END { for (i = 1; i <= n; i++) if (!(order[i] in done)) print now[order[i]] }' \
        "$summary" "$summary_before" > "$summary.merged" && mv "$summary.merged" "$summary"
    echo "folded into the round's summary.tsv (its rows before this run: $summary_before)"
fi
echo "RIG RESULT: $result"
[ "$result" = PASS ]
