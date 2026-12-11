// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

.pragma library

// The playhead's clock between the player's position reports (#302). The
// reports come every 20 to 100 ms, jittering; a waveform that is moved only
// by them moves in steps, so every frame advances the playhead by the real
// time since the last frame, times a rate. The rate is 1 (the track's own
// speed) unless the playhead has drifted from the reports; then it is
// slewed by at most maxSlew off nominal, so the scroll speed never changes
// by more than that, however far off the playhead is.

// An error smaller than this is the reports' own jitter: ignored, until the
// clock is already slewing.
const deadZoneMs = 40;
// Once slewing, it goes on until the error is down to this, so the clock
// does not stop at the edge of the dead zone.
const settledMs = 5;
// An error larger than this is a seek or a stall: jumped to, not slewed.
const resyncMs = 200;
// The most the speed may differ from nominal: 2 percent.
const maxSlew = 0.02;
// The slew is proportional to the error below deadZoneMs and the full
// maxSlew above it: the error over settleMs, which is deadZoneMs / maxSlew
// (2000 ms) so the two meet exactly at the edge of the dead zone.
const settleMs = deadZoneMs / maxSlew;

// The time the playhead has reached after `seconds` of frame time.
function advance(ms, rate, seconds, durationMs) {
    const at = ms + seconds * 1000 * rate;
    return durationMs > 0 ? Math.min(durationMs, at) : at;
}

// The speed for the error (reported minus the playhead) at a report, in
// units of nominal speed; `previousRate` is the speed it had, which says
// whether it is slewing already (hysteresis: start beyond deadZoneMs, stop
// below settledMs).
function rateFor(errorMs, previousRate) {
    const size = Math.abs(errorMs);
    const slewing = previousRate !== 1;
    if (!(size <= resyncMs) || size < (slewing ? settledMs : deadZoneMs)) {
        return 1;
    }
    const slew = Math.min(maxSlew, size / settleMs);
    return errorMs > 0 ? 1 + slew : 1 - slew;
}

// Whether the error is too big to slew (or not a number) and the playhead
// jumps instead.
function mustResync(errorMs) {
    return !isFinite(errorMs) || Math.abs(errorMs) > resyncMs;
}
