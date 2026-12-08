// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import SeabassGui
import "common/CoverUrl.js" as CoverUrl

// A whole track as a ring around its cover art: twelve o'clock is the
// start, clockwise is time, a bar's length is that moment's energy, and
// the colour is the cover's own. shaders/track_ring.frag draws all of it
// from two textures, so a frame costs two uniforms.
//
// It needs a GPU scene graph. Where there is none -- the software
// backend, or a build without Qt's shader tools -- `available` is false
// and the caller shows the plain art instead; nothing is drawn here.
Item {
    id: root

    property var waveformData: []   // [{low, mid, high}] or [number]
    property var cueData: []        // [{positionMs, color}]
    property real trackDurationMs: 0
    property string artworkSource: ""
    // Tried when artworkSource does not load: an Engine track's rekordbox
    // sibling's cover, for art its catalog names and the stick lacks.
    property string fallbackArtworkSource: ""
    property real progress: -1      // 0..1 played; below 0 for "no playhead"
    property bool playing: false
    property color fallbackColor: Theme.accent
    // The page behind the ring. What is dimmed fades toward this, so
    // the ring sits as well on a light system theme as on the dark one.
    property color backgroundColor: Theme.background
    property int bars: 200

    // The art disc's radius, in units of the ring's outer radius.
    readonly property real artRadius: 0.50

    readonly property bool available: GraphicsInfo.api !== GraphicsInfo.Software
        && GraphicsInfo.api !== GraphicsInfo.Unknown
        && ring.status !== ShaderEffect.Error

    // Clicked anywhere on the disc the ring fills.
    signal clicked()
    // Off, the ring takes no input at all and clicks go to whatever is
    // under it: for a ring that is decoration, like the watermark's.
    property bool interactive: true

    // ---- What the ring moves to ----
    //
    // WHEN a beat hits comes from the track's beat grid, as rekordbox or
    // Engine analysed it: the same grid the DJ's decks keep time by, known
    // ahead of time, so the display is on the beat rather than noticing
    // it afterwards. HOW HARD comes from the audio as it plays
    // (PlaybackController's live levels): a breakdown with no kick has a
    // grid all the same, and should not pulse as if it had one.
    //
    // A track with no grid falls back to the player's own beat detector
    // (beatCount), and a player with no live levels to the stored
    // waveform's column under the playhead, which changes about once a
    // second -- enough to breathe to, not to dance to.
    property var beatTimesMs: []
    property var beatNumbers: []
    // The player's position. It arrives in steps, several frames apart;
    // smoothPositionMs below is what the beat is reckoned from.
    property real positionMs: -1
    // The eye is a little behind the ear: a flash ON the beat looks late.
    property real visualLeadMs: 25
    property bool liveLevels: false
    property real liveLow: 0
    property real liveMid: 0
    property real liveHigh: 0
    // Goes up by one on every beat the player's detector hears. Used
    // only where there is no grid.
    property int beatCount: 0

    readonly property bool hasBeatGrid: !!root.beatTimesMs && root.beatTimesMs.length > 1

    readonly property var columnUnderPlayhead: {
        var n = root.waveformData ? root.waveformData.length : 0;
        if (root.progress < 0 || n === 0) {
            return null;
        }
        var col = root.waveformData[Math.min(n - 1, Math.floor(root.progress * n))];
        return typeof col === "number" ? {low: col, mid: col, high: col} : col;
    }
    // How loud each band is, from the best source there is. Only while
    // playing -- a paused track holds still.
    readonly property real loudLow: !root.playing ? 0 : root.liveLevels ? root.liveLow
        : (root.columnUnderPlayhead ? root.columnUnderPlayhead.low : 0)
    readonly property real mid: !root.playing ? 0 : root.liveLevels ? root.liveMid
        : (root.columnUnderPlayhead ? root.columnUnderPlayhead.mid : 0)
    readonly property real high: !root.playing ? 0 : root.liveLevels ? root.liveHigh
        : (root.columnUnderPlayhead ? root.columnUnderPlayhead.high : 0)

    // The position carried forward frame by frame between the player's
    // reports, and nudged toward each report rather than snapped to it:
    // the reports jitter, and a beat reckoned from them jitters with them.
    property real smoothPositionMs: 0
    onPositionMsChanged: {
        var error = root.positionMs - root.smoothPositionMs;
        if (!root.playing || Math.abs(error) > 120) {
            root.smoothPositionMs = root.positionMs;   // a seek, or not moving
        } else {
            root.smoothPositionMs += error * 0.15;
        }
        root.findBeat();
    }

    // Where the (smoothed, led) position is in the grid.
    property real msSinceBeat: 1e9
    property real beatLengthMs: 500
    property int beatInBar: 0
    function findBeat() {
        var times = root.beatTimesMs;
        if (!root.hasBeatGrid) {
            root.msSinceBeat = 1e9;
            return;
        }
        var at = root.smoothPositionMs + root.visualLeadMs;
        var lo = 0;
        var hi = times.length - 1;
        if (at < times[0]) {
            root.msSinceBeat = 1e9;   // before the first beat
            return;
        }
        while (lo < hi) {
            var middle = (lo + hi + 1) >> 1;
            if (times[middle] <= at) {
                lo = middle;
            } else {
                hi = middle - 1;
            }
        }
        var length = lo + 1 < times.length ? times[lo + 1] - times[lo] : times[lo] - times[lo - 1];
        if (!(length > 0)) {
            length = 500;   // the readers drop such beats; this is for a grid from anywhere else
        }
        root.beatLengthMs = length;
        // Past the last beat of the grid by more than a beat: it has ended.
        root.msSinceBeat = at - times[lo] > length * 1.5 ? 1e9 : at - times[lo];
        root.beatInBar = root.beatNumbers && lo < root.beatNumbers.length ? root.beatNumbers[lo] : 0;
    }
    onBeatTimesMsChanged: root.findBeat()

    // Asked for, the cover spins like the record it is the sleeve of, at
    // an LP's 33 1/3 rpm. Off by default: a cover is there to be
    // recognised, and that is easier upright.
    //
    // It is a platter with momentum, not an angle looked up from the
    // position, and it behaves like a Technics SL-1210:
    //  - switched on, the direct drive has it at speed in 0.7 s, the
    //    figure Technics gives;
    //  - paused, the brake stops it in half a second, as the deck's
    //    start/stop button does;
    //  - switched OFF it is the power being cut: nothing brakes, the
    //    platter runs out against its own bearing, slowing for the best
    //    part of eight seconds -- the wind-down DJs end a set with.
    // It comes to rest upright. Not by being straightened afterwards: when
    // the power is cut the run-out is reckoned ahead, and its drag made a
    // little stronger or weaker so that it ends on a whole turn. How far
    // a platter coasts is inversely proportional to its drag, exactly, so
    // that is one division.
    property bool spinning: false
    readonly property real revolutionsPerMinute: 100 / 3
    readonly property real fullSpeed: root.revolutionsPerMinute / 60     // turns a second
    readonly property real startUpSeconds: 0.7
    readonly property real brakeSeconds: 0.5
    // Run-out: a constant drag (the bearing) plus one that grows with
    // speed (air, eddy currents). From full speed these stop it in 7.7 s.
    readonly property real bearingDrag: 0.03      // turns/s^2
    readonly property real speedDrag: 0.2         // 1/s
    property real platterSpeed: 0                 // turns a second
    // A turning cover holds its size. The swell on every beat moves
    // everything near its rim out and back again while it goes round,
    // and the eye reads that as the platter changing speed. The halo and
    // the bars still move to the bass. It comes back as the platter runs
    // out, in step with it.
    readonly property real artSwell: 1 - Math.min(1, root.platterSpeed / root.fullSpeed)
    property real artTurns: 0                     // 0..1, what the shader turns the cover by
    // What the run-out's drag is multiplied by to end it upright.
    property real runOutDrag: 1

    // How far the platter would coast from `speed` with the drag as it is.
    function coastTurns(speed) {
        var turns = 0;
        var dt = 1 / 120;
        while (speed > 0) {
            speed -= (root.bearingDrag + root.speedDrag * speed) * dt;
            turns += Math.max(0, speed) * dt;
        }
        return turns;
    }
    onSpinningChanged: {
        if (root.spinning || root.platterSpeed <= 0) {
            return;
        }
        // The whole turn nearest to where it would stop by itself -- but
        // within what still looks like the same platter: between two
        // thirds and one and a half times the drag. A platter cut off
        // while barely moving cannot reach a whole turn inside that, and
        // is eased home at the end instead (see turnPlatter).
        var natural = root.coastTurns(root.platterSpeed);
        var wanted = Math.max(1, Math.round(root.artTurns + natural)) - root.artTurns;
        root.runOutDrag = Math.min(1.5, Math.max(0.67, natural / wanted));
    }

    function turnPlatter(seconds) {
        // In small steps: the drag depends on the speed it changes.
        var left = seconds;
        while (left > 0) {
            var dt = Math.min(left, 1 / 120);
            left -= dt;
            if (root.spinning && root.playing) {
                root.platterSpeed = Math.min(root.fullSpeed, root.platterSpeed + root.fullSpeed / root.startUpSeconds * dt);
            } else if (root.spinning) {
                root.platterSpeed = Math.max(0, root.platterSpeed - root.fullSpeed / root.brakeSeconds * dt);
            } else if (root.platterSpeed > 0) {
                root.platterSpeed = Math.max(0, root.platterSpeed
                    - (root.bearingDrag + root.speedDrag * root.platterSpeed) * root.runOutDrag * dt);
            } else if (root.artTurns !== 0) {
                // Stopped, the power off, and not quite upright: the
                // reckoning above is good to a hair, and this is the hair
                // -- or the rest of the way, for a platter that was cut
                // off too slow to coast there. Eased, the short way round.
                var home = root.artTurns < 0.5 ? 0 : 1;
                var next = root.artTurns + (home - root.artTurns) * Math.min(1, dt / 0.12);
                root.artTurns = Math.abs(home - next) < 0.0005 ? 0 : next;
                continue;
            } else {
                return;
            }
            root.artTurns = (root.artTurns + root.platterSpeed * dt) % 1;
        }
    }

    // How much the recent music has had in the low band: up fast, down
    // over half a second. It scales the grid's pulse, so that the ring
    // pulses hard in a drop and barely at all in a breakdown.
    property real energy: 0

    // The bass the shader swells and jumps to. With a grid: a pulse
    // struck on every beat, dying away over a third of it, as strong as
    // the music is. Without: the low band itself.
    readonly property real bass: !root.playing ? 0
        : root.hasBeatGrid ? Math.exp(-root.msSinceBeat / (root.beatLengthMs * 0.30)) * root.energy
        : root.loudLow

    // The ripple a beat sends out. With a grid it is a pure function of
    // the position -- nothing is triggered, so nothing can arrive late --
    // and it crosses the ring in most of a beat, whatever the tempo. It
    // used to take a fixed 0.67 s: at 135 BPM the next beat came after
    // 0.44 and cut it off halfway, every time. The downbeat's is stronger.
    property real rippleStart: -100
    readonly property real rippleAge: !root.playing ? 100
        : root.hasBeatGrid ? root.msSinceBeat / 1000 : root.time - root.rippleStart
    readonly property real rippleSpan: root.hasBeatGrid ? root.beatLengthMs * 0.85 / 1000 : 0.35
    readonly property real rippleStrength: !root.hasBeatGrid ? 0.8
        : (root.beatInBar === 1 ? 1.0 : 0.55) * Math.min(1, 0.25 + root.energy)
    onBeatCountChanged: {
        if (root.playing && !root.hasBeatGrid) {
            root.rippleStart = root.time;
        }
    }

    // The shader's clock, in seconds, and everything that runs by it. It
    // runs only while there is something to animate and someone to see it
    // (a ring faded out to nothing is not `visible`, and an ancestor's
    // invisibility counts); `animated` off
    // leaves advance() to whoever calls it, which is how a test steps
    // through time.
    property bool animated: true
    property real time: 0
    function advance(seconds) {
        root.time += seconds;
        root.turnPlatter(seconds);
        if (root.playing) {
            root.smoothPositionMs += seconds * 1000;
        }
        root.findBeat();
        var rate = root.loudLow > root.energy ? seconds / 0.05 : seconds / 0.5;
        root.energy += (root.loudLow - root.energy) * Math.min(1, rate);
    }
    FrameAnimation {
        objectName: "ringClock"
        // A platter still running out keeps the clock going after the music has stopped.
        // Still to do once the music has stopped: a platter running out,
        // and one that stopped short of upright being eased home. A
        // paused platter resting askew on its brake is NOT -- it waits
        // there, and counting it kept the whole window redrawing sixty
        // times a second for as long as the pause lasted.
        running: root.animated && root.available && root.visible
            && (root.playing || root.platterSpeed > 0 || (!root.spinning && root.artTurns !== 0))
        // smoothFrameTime, not frameTime. Frames reach the screen evenly,
        // one a refresh, but the moment this handler runs wanders within
        // the refresh: measured on the Radeon, frameTime averaged 16.7 ms
        // with a spread of 4.8 (10 to 20), smoothFrameTime 16.7 with 0.3.
        // Turning the cover by the raw figure turned it 10 ms' worth on
        // one evenly spaced frame and 20 on the next, and the eye reads
        // that as a platter speeding up and slowing down.
        onTriggered: root.advance(smoothFrameTime)
    }

    // rekordbox writes every cover twice, 80 px as aNN.jpg and 240 px as
    // aNN_m.jpg next to it, and the library names the small one. A disc
    // this size wants the large one; if it is not there the small one
    // will do.
    function largeArtworkFor(source) {
        return /\/Artwork\/.*\/a\d+\.jpg$/.test(source) ? source.replace(/\.jpg$/, "_m.jpg") : "";
    }
    readonly property string largeArtworkSource: root.largeArtworkFor(root.artworkSource)
    // Every cover worth asking for, best first: the track's own, large
    // then as named, then the fallback's the same way. The disc shows the
    // first that loads; the last is kept even when it fails, so what the
    // library named stays what was asked for.
    readonly property var artworkCandidates: {
        const list = [];
        for (const source of [root.artworkSource, root.fallbackArtworkSource]) {
            if (source.length === 0) {
                continue;
            }
            const large = root.largeArtworkFor(source);
            if (large.length > 0) {
                list.push(large);
            }
            list.push(source);
        }
        return list;
    }
    property int artworkAttempt: 0
    onArtworkCandidatesChanged: root.artworkAttempt = 0
    // Called after the failed assignment, not inside it: a local file
    // fails synchronously, and moving on right there is a binding loop.
    function tryNextArtwork() {
        if (artImage.status === Image.Error && root.artworkAttempt < root.artworkCandidates.length - 1) {
            root.artworkAttempt += 1;
        }
    }
    readonly property bool largeArtworkMissing: root.largeArtworkSource.length > 0 && root.artworkAttempt > 0

    implicitWidth: Theme.iconSizeLarge * 6
    implicitHeight: implicitWidth

    // The waveform as an N x 1 strip of pixels -- r, g, b are low, mid,
    // high -- which is all the shader needs of it.
    Canvas {
        id: strip
        width: Math.max(1, root.waveformData ? root.waveformData.length : 1)
        height: 1
        onPaint: {
            var ctx = getContext("2d");
            ctx.clearRect(0, 0, width, height);
            var data = root.waveformData || [];
            for (var i = 0; i < data.length; ++i) {
                var col = data[i];
                var low = typeof col === "number" ? col : col.low;
                var mid = typeof col === "number" ? col : col.mid;
                var high = typeof col === "number" ? col : col.high;
                ctx.fillStyle = Qt.rgba(low, mid, high, 1);
                ctx.fillRect(i, 0, 1, 1);
            }
        }
        Connections {
            target: root
            function onWaveformDataChanged() { strip.requestPaint(); }
        }
    }
    ShaderEffectSource {
        id: stripTexture
        sourceItem: strip
        hideSource: true
        smooth: true
        visible: false
        width: strip.width
        height: 1
        textureSize: Qt.size(strip.width, 1)
    }

    Image {
        id: artImage
        objectName: "ringArtwork"
        source: root.artworkCandidates.length > 0
            ? CoverUrl.cached(root.artworkCandidates[Math.min(root.artworkAttempt, root.artworkCandidates.length - 1)]) : ""
        visible: false
        sourceSize: Qt.size(512, 512)
        onStatusChanged: {
            if (status === Image.Error) {
                Qt.callLater(root.tryNextArtwork);
            }
        }
    }

    ShaderEffect {
        id: ring
        objectName: "ringShader"
        width: Math.min(root.width, root.height)
        height: width
        anchors.centerIn: parent
        visible: root.available
        fragmentShader: "qrc:/seabass/shaders/track_ring.frag.qsb"

        property real progress: root.progress
        property real bass: root.bass
        property real mid: root.mid
        property real high: root.high
        property real time: root.time
        property real rippleAge: root.rippleAge
        property real rippleSpan: root.rippleSpan
        property real rippleStrength: root.rippleStrength
        property real artTurns: root.artTurns
        property real artSwell: root.artSwell
        property real bars: root.bars
        property real artRadius: root.artRadius
        property real hasArt: artImage.status === Image.Ready ? 1 : 0
        property color fallbackColor: root.fallbackColor
        property color backgroundColor: root.backgroundColor
        property var wave: stripTexture
        property var art: artImage

        // From the waveform alone the bass arrives once per column, a step
        // every second or so; eased, the art breathes instead of
        // twitching. A grid's pulse and the live levels are shaped
        // already, and easing a kick again would be to miss it.
        Behavior on bass {
            enabled: !root.liveLevels && !root.hasBeatGrid
            NumberAnimation { duration: 180; easing.type: Easing.OutCubic }
        }
    }

    // Cues sit on the ring's base line, each in its own colour.
    Repeater {
        model: root.available && root.trackDurationMs > 0 ? root.cueData : []
        Item {
            id: cueMark
            objectName: "ringCueMark"
            required property var modelData
            readonly property real angle: (modelData.positionMs / root.trackDurationMs) * 2 * Math.PI
            readonly property real orbit: ring.width / 2 * (root.artRadius + 0.035)
            x: Theme.snap(root.width / 2 + Math.sin(angle) * orbit - width / 2)
            y: Theme.snap(root.height / 2 - Math.cos(angle) * orbit - height / 2)
            width: Theme.snap(Math.max(9, ring.width * 0.032))
            height: width
            Rectangle {
                anchors.fill: parent
                radius: width / 2
                color: (cueMark.modelData.color && cueMark.modelData.color.charAt(0) === "#")
                    ? cueMark.modelData.color : "#ffcc00"
                border.color: Theme.background
                border.width: 1
            }
        }
    }

    // The ring is round and its area square. The mask makes the corners
    // not the ring at all, so a click there goes to whatever is behind --
    // it used to be taken here and then ignored, a dead corner in a
    // fullscreen window whose whole point is "click anywhere to go back".
    MouseArea {
        anchors.fill: parent
        enabled: root.available && root.interactive
        visible: enabled
        cursorShape: Qt.PointingHandCursor
        containmentMask: QtObject {
            function contains(point: point): bool {
                var dx = point.x - root.width / 2;
                var dy = point.y - root.height / 2;
                return Math.sqrt(dx * dx + dy * dy) <= ring.width / 2;
            }
        }
        onClicked: root.clicked()
    }
}
