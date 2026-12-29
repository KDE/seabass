// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui
import "PlayheadClock.js" as PlayheadClock

// The loaded track's waveform zoomed in, the way a player shows it while
// it plays (#104): from the whole track down to a few bars across, with
// the ruler lane and the beat lines, the cues, and a fixed "this
// position" line at the golden-ratio point left of the middle, under
// which the waveform scrolls as the track plays.
//
// Opened from the track details pane (openFor(): the track is loaded into
// the player, paused if nothing was playing and playing if something
// was) and from the player bar (openLoaded()). Closing it changes nothing
// about playback. While open it follows the player: another track loaded
// is shown at once, at the same zoom in bars.
//
// Drawn as tiles: WaveformViews a fixed width apart, each showing its own
// stretch of the track, laid side by side on a strip that is only moved
// while the track plays. A tile repaints when the zoom or the data
// changes, or when it is handed a new stretch on scrolling into view; a
// frame of playback moves the strip and paints nothing.
SeabassDialog {
    id: root
    objectName: "waveformZoomPopup"

    required property var playbackController
    readonly property var controller: root.playbackController
    // AppSettingsController, for the zoom and the time shown, which are
    // kept between openings and runs. Optional: without it both are this
    // popup's own.
    property var settings: null
    // CuePadController, where hot cues can be set (Browse Library, #102). The
    // pads only jump without one.
    property var cuePads: null

    showBadge: false
    // Escape closes it only while it has the focus.
    focus: true
    // The title and artist are drawn in the popup's own top row, beside
    // the controls (the dialog's title bar would put them above them).
    title: ""
    readonly property string trackTitle: root.controller && root.controller.title ? root.controller.title : ""
    readonly property string trackArtist: root.controller && root.controller.artist ? root.controller.artist : ""
    parent: Overlay.overlay
    width: parent ? Math.round(parent.width * 0.92) : 1000
    // Tight around what it holds, so the waveform has the room: Theme's
    // tight spacing, not the dialog's card padding. Each side named: a
    // style can set a side of its own, which `padding` does not reach
    // (FluentWinUI3, Windows's, gives a dialog 12 at the top and 23 at
    // the bottom).
    padding: Theme.tightSpacing
    topPadding: Theme.tightSpacing
    bottomPadding: Theme.tightSpacing
    leftPadding: Theme.tightSpacing
    rightPadding: Theme.tightSpacing

    // ---- Opening ---------------------------------------------------

    // `track`: {format, libraryPath, sourceId, filePath, title, artist,
    // artworkPath, cues, fallbackArtworkPath}, a row as a page has it.
    // The track goes into the player the way a play from Browse puts it
    // there (the page's list stays the queue), playing if the player was
    // playing and paused at its start if not. The track already loaded
    // is left as it is, playing or paused, where it is.
    // The player's trace (#397): what the popup asked of the player and
    // why, beside the controller's own lines. Off unless asked for.
    LoggingCategory {
        id: playbackLog
        name: "seabass.playback"
        defaultLogLevel: LoggingCategory.Warning
    }

    function openFor(track) {
        const c = root.controller;
        console.info(playbackLog, "popup: open on", track.format, track.sourceId, root.holds(track) ? "(loaded)" : "(loads it)");
        if (!root.holds(track)) {
            c.load(track.format, track.libraryPath, track.sourceId, track.filePath, track.title, track.artist,
                   track.artworkPath || "", track.cues || [], track.fallbackArtworkPath || "", root.showsPause,
                   track.bpm || 0, track.key || "");
        }
        root.openLoaded();
    }

    // Whether the player has this copy of a track loaded.
    function holds(track) {
        const c = root.controller;
        return !!c && !!track && c.hasTrack === true && c.currentSourceId === track.sourceId
            && c.currentFormat === track.format && c.currentLibraryPath === track.libraryPath;
    }

    // The track the player has, as it is, at the zoom last used.
    function openLoaded() {
        console.info(playbackLog, "popup: open on the loaded track at", root.controller.position || 0,
                     root.pendingSideMs >= 0 ? "(an unfinished switch dropped)" : "");
        // A side switch left unfinished when it last closed is dropped:
        // no seek or zoom of it reaches this opening. Each opening starts
        // on what the library holds now, not on a side only viewed.
        root.dropSideSwitch();
        root.sideSeekLanding = false;
        root.viewedSide = -1;
        root.attached = true;
        root.spanBars = root.settings && root.settings.waveformZoomBars > 0
            ? root.settings.waveformZoomBars : root.localZoomBars;
        root.resync(root.controller.position || 0);
        root.open();
    }

    // Everything here runs from the moment open() is called, not only
    // once the dialog has finished fading in: a report of the player's
    // that arrives while it opens is taken.
    readonly property bool showing: root.visible

    onShowingChanged: {
        if (root.showing) {
            OpenWaveform.popup = root;
            root.askForDetail();
        } else {
            root.leaveOpenWaveform();
            root.stopGlide();
            root.storeZoom();
            root.releaseDetail();
            root.handSideSwitchToPlayer();
        }
    }
    function leaveOpenWaveform() {
        if (OpenWaveform.popup === root) {
            OpenWaveform.popup = null;
        }
    }
    // Where the page's Save button is while this is open.
    readonly property Item savePlace: SavePlace { popup: root }
    // Closed while the other side's copy loads: the player still goes on
    // from the place it was at, playing if it played (#397). It keeps
    // both until that copy has loaded; only the view is not restored.
    function handSideSwitchToPlayer() {
        const ms = root.pendingSideMs;
        const plays = root.pendingSidePlays;
        const switched = ms >= 0 && root.holds(root.pendingSideTrack);
        root.dropSideSwitch();
        if (!switched) {
            return;
        }
        console.info(playbackLog, "popup: closed mid-switch, the player goes on at", ms, plays ? "playing" : "paused");
        root.controller.seek(ms);
        if (plays) {
            root.controller.play();
        }
    }
    // Whether this popup asked for the detail and has not let it go: the
    // player bar and the details pane each have a popup on one player,
    // and one that never asked must not cancel the other's read.
    property bool detailAsked: false
    function askForDetail() {
        if (root.controller && typeof root.controller.requestDetailWaveform === "function") {
            root.detailAsked = true;
            root.controller.requestDetailWaveform();
        }
    }
    function releaseDetail() {
        if (root.detailAsked && root.controller && typeof root.controller.releaseDetailWaveform === "function") {
            root.controller.releaseDetailWaveform();
        }
        root.detailAsked = false;
    }

    // ---- Zoom ------------------------------------------------------

    // The loaded track's length, once the player has reported it for this
    // track: until then `duration` may still be the previous track's (see
    // durationSerial), and a grid, cues or columns laid out to it would be
    // laid out wrong. A controller without durationSerial (a test's fake)
    // is taken at its word, as PlayerBar does.
    readonly property bool lengthKnown: !!root.controller && root.controller.duration > 0
        && (root.controller.durationSerial === undefined
            || root.controller.durationSerial === root.controller.trackSerial)
    readonly property real durationMs: root.lengthKnown ? root.controller.duration : 0
    // How many tiles are drawn (for the tests).
    readonly property int tilesShown: root.showing && root.durationMs > 0 && root.pxPerMs > 0 ? root.tileCount : 0
    // A bar of this track: four beats of its grid at their median
    // spacing, or of 120 BPM where it has no grid.
    readonly property real barMs: {
        const times = root.controller ? root.controller.beatTimesMs : undefined;
        if (!times || times.length < 2) {
            return 2000;
        }
        const gaps = [];
        for (let i = 1; i < times.length; ++i) {
            gaps.push(times[i] - times[i - 1]);
        }
        gaps.sort((a, b) => a - b);
        const beat = gaps[Math.floor(gaps.length / 2)];
        return beat > 0 ? 4 * beat : 2000;
    }
    // The closest the view goes: this many bars across (my reading of "a
    // few bars"); the furthest is the whole track.
    readonly property int minimumBars: 4
    // Where it opens the first time ever.
    readonly property int openingBars: 16
    readonly property real minimumSpanMs: root.minimumBars * root.barMs
    readonly property real maximumSpanMs: Math.max(root.minimumSpanMs, root.durationMs)
    // How many bars the view shows across its width: bars, not time, so
    // that another track, faster or slower, is shown at the same zoom.
    property real spanBars: root.openingBars
    // The zoom kept without a settings controller.
    property real localZoomBars: root.openingBars
    readonly property real shownSpanMs: root.clampSpan(root.spanBars * root.barMs)
    readonly property real pxPerMs: area.width > 0 ? area.width / root.shownSpanMs : 0
    // One press of a zoom key, and one notch of the wheel.
    readonly property real zoomStep: 1.5
    // The zoom as the slider shows it: 0 is the whole track, 1 is four
    // bars across. Even on a log scale, so equal moves of the handle are
    // equal zoom factors wherever on the slider they are made.
    readonly property real zoomLevel: root.levelOfSpan(root.shownSpanMs)

    function clampSpan(span) {
        return Math.max(root.minimumSpanMs, Math.min(root.maximumSpanMs, span));
    }
    function setSpan(span) {
        root.spanBars = span / root.barMs;
        root.localZoomBars = root.spanBars;
        zoomStore.restart();
    }
    // The zoom is written to the settings once it has been left alone for
    // a moment, and when the popup closes: not at every notch of a wheel.
    function storeZoom() {
        zoomStore.stop();
        if (root.settings && root.settings.waveformZoomBars !== root.spanBars) {
            root.settings.waveformZoomBars = root.spanBars;
        }
    }
    Timer {
        id: zoomStore
        interval: 500
        onTriggered: root.storeZoom()
    }

    // Zooms by `factor` (above 1 is closer) keeping the time under
    // `anchorX` where it is. While the view follows the playhead it keeps
    // the playhead under the line instead: the line is the anchor then.
    function zoomBy(factor, anchorX) {
        const before = root.pxPerMs;
        const span = root.clampSpan(root.shownSpanMs / factor);
        if (span === root.shownSpanMs || before <= 0) {
            return;
        }
        root.stopGlide();
        if (root.attached) {
            root.setSpan(span);
            return;
        }
        const at = root.manualMs + (anchorX - root.lineX) / before;
        root.setSpan(span);
        root.manualMs = root.clampTime(at - (anchorX - root.lineX) / root.pxPerMs);
    }
    function zoomIn() {
        root.zoomBy(root.zoomStep, root.lineX);
    }
    function zoomOut() {
        root.zoomBy(1 / root.zoomStep, root.lineX);
    }
    // The span a slider level stands for.
    function spanAtLevel(level) {
        return root.maximumSpanMs * Math.pow(root.minimumSpanMs / root.maximumSpanMs, level);
    }
    function levelOfSpan(span) {
        return root.maximumSpanMs > root.minimumSpanMs
            ? Math.log(root.maximumSpanMs / span) / Math.log(root.maximumSpanMs / root.minimumSpanMs)
            : 1;
    }
    // The slider's zoom: as a key does it, around the line.
    function zoomToLevel(level) {
        root.zoomBy(root.shownSpanMs / root.spanAtLevel(level), root.lineX);
    }
    // A drag reports far more often than the view can follow: every zoom
    // redraws each tile and works out the track's beat marks again. So
    // while the handle is dragged the zoom follows it at most once per
    // interval, the first move at once and the latest one at the end of
    // it; letting go applies where the handle is.
    readonly property int zoomFollowInterval: 50
    property real pendingZoomLevel: -1
    function followSlider(level) {
        root.pendingZoomLevel = level;
        if (!zoomFollow.running) {
            root.applyPendingZoom();
        }
    }
    function applyPendingZoom() {
        if (root.pendingZoomLevel < 0) {
            return;
        }
        const level = root.pendingZoomLevel;
        root.pendingZoomLevel = -1;
        root.zoomToLevel(level);
        zoomFollow.restart();
    }
    Timer {
        id: zoomFollow
        interval: root.zoomFollowInterval
        onTriggered: root.applyPendingZoom()
    }
    // A mark on the slider at every doubling from four bars, and one at
    // the whole track unless a doubling sits next to it.
    readonly property var zoomTicks: {
        if (root.maximumSpanMs <= root.minimumSpanMs) {
            return [];
        }
        const out = [];
        for (let bars = root.minimumBars; bars * root.barMs < root.maximumSpanMs; bars *= 2) {
            out.push(root.levelOfSpan(bars * root.barMs));
        }
        if (out.length === 0 || out[out.length - 1] > 0.08) {
            out.push(0);
        }
        return out;
    }

    // ---- Position --------------------------------------------------

    // The golden-ratio point left of the middle: 1 - 1/phi of the width.
    readonly property real lineRatio: 1 - 2 / (1 + Math.sqrt(5))
    // On the device grid, so the line is sharp at a fractional scale.
    readonly property real lineX: Theme.snap(area.width * root.lineRatio)
    // Whether the view follows the playhead. Scrolling by hand lets go;
    // play, a seek, the follow button and another track take hold again.
    property bool attached: true
    // The time under the line while it does not follow.
    property real manualMs: 0
    // The playhead carried forward frame by frame between the player's
    // reports, which come a few times a second: a waveform moved only then
    // would move in steps. Each frame advances it by the real time since the
    // last, times clockRate; a report that finds it off slews that rate by
    // at most 2 percent instead of jumping (PlayheadClock.js).
    property real smoothMs: 0
    // How fast it is carried forward: 1 is the track's own speed; a report
    // that finds it off the player's position slews this by at most 2
    // percent for a while, so the speed never jumps (PlayheadClock.js).
    property real clockRate: 1
    readonly property bool playing: root.controller ? root.controller.playing === true : false
    // Playing, or about to once the audio is out of a browsed backup.
    readonly property bool showsPause: root.playing
        || (root.controller ? root.controller.playWhenExtracted === true : false)
    // The time under the line.
    readonly property real centerMs: !root.attached ? root.manualMs
        : (root.playing ? root.smoothMs : (root.controller ? root.controller.position || 0 : 0))

    function clampTime(ms) {
        return Math.max(0, Math.min(root.durationMs, ms));
    }
    function resync(ms) {
        root.smoothMs = ms;
        root.clockRate = 1;
    }
    function detach() {
        if (root.attached) {
            root.manualMs = root.centerMs;
            root.attached = false;
        }
    }
    function attach() {
        root.stopGlide();
        root.attached = true;
    }
    function follow() {
        root.resync(root.controller.position || 0);
        root.attach();
    }
    function scrollBy(px) {
        if (root.pxPerMs <= 0) {
            return;
        }
        root.stopGlide();
        root.detach();
        root.manualMs = root.clampTime(root.manualMs + px / root.pxPerMs);
    }
    // A drag by hand (and its glide) while the track plays is a seek:
    // once the waveform comes to rest by itself, the moment under the line
    // is where it plays on, and the view follows again. Paused, a drag only
    // looks around, as the wheel and the touchpad always do, and Play starts
    // at the line (onAboutToPlay). A glide
    // stopped by anything else (a press, a seek, another track, follow,
    // zoom, closing) is not a resting place and seeks nothing.
    property bool draggedByHand: false
    function stopGlide() {
        root.draggedByHand = false;
        flick.cancelFlick();
    }
    function seekWhereDragged() {
        const byHand = root.draggedByHand;
        root.draggedByHand = false;
        if (!byHand || !root.playing || root.attached || root.durationMs <= 0 || !root.controller) {
            return;
        }
        const ms = Math.round(root.clampTime(root.manualMs));
        root.controller.seek(ms);
        root.resync(ms);
        root.attach();
    }
    // A click on the waveform: that moment goes to the line.
    function seekToX(x) {
        if (root.pxPerMs <= 0 || root.durationMs <= 0) {
            return;
        }
        const ms = Math.round(root.clampTime(root.centerMs + (x - root.lineX) / root.pxPerMs));
        root.controller.seek(ms);
        root.resync(ms);
        root.attach();
    }

    // A seek from the overview strip: that moment goes to the line.
    function seekToMs(ms) {
        if (root.durationMs <= 0 || !root.controller) {
            return;
        }
        const target = Math.round(root.clampTime(ms));
        root.controller.seek(target);
        root.resync(target);
        root.attach();
    }
    // The lane the strip's cues and look come from: the side picked in
    // the box (the loaded one while both are shown).
    readonly property var minimapLane: root.lanes[root.showingBoth ? Math.max(0, root.loadedSide) : 0] || ({})

    readonly property var minimapShown: {
        const viewed = root.viewingSide >= 0 && !root.showingBoth ? root.sides[root.viewingSide] : null;
        if (viewed && viewed.waveform && viewed.waveform.length > 0) {
            return {waveform: viewed.waveform, look: viewed.look || root.minimapLane.look || root.look};
        }
        const lane = root.minimapLane;
        if (lane.waveform && lane.waveform.length > 0) {
            return {waveform: lane.waveform, look: lane.look || root.look};
        }
        const c = root.controller;
        const overview = c && c.waveform ? c.waveform : [];
        // A track with no overview of its own (Engine keeps none until
        // Engine OS has loaded the track): the strip draws the columns
        // the zoomed view draws, in the look they come with.
        if (overview.length === 0 && lane.columns && lane.columns.byteLength >= 3) {
            return {waveform: [], look: lane.look || root.look, columns: lane.columns,
                    columnMs: lane.columnMs || 0, startMs: lane.startMs || 0};
        }
        return {waveform: overview,
                look: c && c.waveformLook !== undefined && c.waveformLook !== "" ? c.waveformLook : root.look};
    }

    // The frames. frameClock false stops the clock on the wall, so that a
    // test can hand it frames of its own through advanceClock().
    property bool frameClock: true
    function advanceClock(seconds) {
        root.smoothMs = PlayheadClock.advance(root.smoothMs, root.clockRate, seconds, root.durationMs);
    }
    FrameAnimation {
        objectName: "waveformClock"
        running: root.showing && root.playing && root.frameClock
        // smoothFrameTime, for the reason the ring gives (TrackRing.qml).
        onTriggered: root.advanceClock(smoothFrameTime)
    }
    Connections {
        // Only while shown: hidden, nothing here is drawn, and
        // openLoaded() takes the position as it is then.
        target: root.showing ? root.controller : null
        ignoreUnknownSignals: true
        function onPositionChanged() {
            const reported = root.controller.position;
            const error = reported - root.smoothMs;
            if (!root.playing || PlayheadClock.mustResync(error)) {
                root.resync(reported);
            } else {
                // Small errors are the reports' jitter; bigger ones are
                // worked off by a slightly faster or slower clock.
                root.clockRate = PlayheadClock.rateFor(error, root.clockRate);
            }
        }
        // Paused, the line is where Play starts, however the view got
        // there and whatever pressed it (#544). Not while a side switch
        // takes the player back to its own place (#397).
        function onAboutToPlay() {
            if (!root.showing || root.attached || root.durationMs <= 0 || root.pendingSideMs >= 0 || root.finishingSwitch) {
                return;
            }
            root.controller.seek(Math.round(root.clampTime(root.manualMs)));
        }
        function onPlayingChanged() {
            root.resync(root.controller.position || 0);
            if (root.playing) {
                root.attach();
            }
        }
        function onSeeked(positionMs) {
            root.resync(positionMs);
            // The switch's own seek, said once it has landed: the view
            // already went there, following or held as it was.
            if (root.sideSeekLanding) {
                root.sideSeekLanding = false;
                return;
            }
            root.attach();
        }
        // Another track: shown at the zoom in bars it had, from where the
        // player is, following it, and its finer waveform asked for.
        function onTrackChanged() {
            // The same audio from the other library: only what is drawn is
            // new, the place, the clock and the view stay (#397).
            if (typeof root.controller.switchingSide === "function" && root.controller.switchingSide()) {
                root.askForDetail();
                return;
            }
            root.sideSeekLanding = false;
            root.resync(root.controller.position || 0);
            root.askForDetail();
            // The other side's copy, picked in the box: it goes back to
            // where the player was, at the zoom it had, once its length
            // is known (finishSideSwitch()). Any other track (a media key
            // before that) drops the switch. Asked of the player, not of
            // loadedSide: that follows this same signal, and where the
            // sides came after the popup opened it follows after this
            // handler, so here it still names the side before (#397).
            if (root.pendingSideMs >= 0) {
                if (root.holds(root.pendingSideTrack)) {
                    Qt.callLater(root.finishSideSwitch);
                    return;
                }
                console.info(playbackLog, "popup: another track than the side switched to, switch dropped; loaded",
                             root.controller.currentFormat, root.controller.currentSourceId, "asked side", root.pendingSide);
                root.dropSideSwitch();
            }
            root.attach();
        }
        // The load has ended: with no length (a file that did not open),
        // a switch waiting for one is given up.
        function onDurationSerialChanged() {
            root.dropSideSwitchWithoutLength();
        }
    }

    // ---- What is drawn ---------------------------------------------

    // The finest waveform the library has for the loaded track, as the
    // player hands it over once it has been read (off the GUI thread);
    // the overview until then, and where there is nothing finer.
    readonly property var detail: root.showing && root.controller && root.controller.detailWaveform
        ? root.controller.detailWaveform : ({})
    // Each library's waveform in the look of the software whose analysis
    // it is (WaveformView.look): the detail's own, else the overview's.
    readonly property string look: root.hasDetail ? root.detail.look || ""
        : root.controller && root.controller.waveformLook !== undefined ? root.controller.waveformLook : ""
    readonly property bool hasDetail: root.detail.columns !== undefined && root.detail.columns !== null
        && root.detail.columns.byteLength >= 3
    // The beats drawn at this zoom, for the whole track: the same rule as
    // every other waveform, at the width the whole track would have.
    readonly property var ticks: {
        if (!root.showing || !root.controller || root.durationMs <= 0 || root.pxPerMs <= 0
                || typeof root.controller.beatTicksAt !== "function") {
            return [];
        }
        root.controller.trackSerial;
        root.controller.analysisPending;   // read after a write
        return root.controller.beatTicksAt(root.durationMs, root.durationMs * root.pxPerMs);
    }
    // The marks a tile from `fromMs` to `toMs` draws: its own, and those a
    // little before it whose numbers reach into it.
    function ticksBetween(all, fromMs, toMs) {
        const before = Theme.scaled(40) / Math.max(root.pxPerMs, 1e-9);
        const out = [];
        for (let i = 0; i < all.length; ++i) {
            const t = all[i].timeMs;
            if (t >= fromMs - before && t <= toMs) {
                out.push(all[i]);
            }
        }
        return out;
    }

    readonly property real tileWidth: 512
    readonly property int tileCount: Math.ceil(area.width / root.tileWidth) + 1
    // The strip's left edge is 0:00; it is moved so that centerMs is
    // under the line. At rest it is on a whole device pixel, so the lines
    // are sharp; while it is carried along by the clock it is not, because
    // a position snapped every frame moves 0, 1, 0, 1 px at a slow zoom (#302).
    readonly property bool carried: root.playing && root.attached
    readonly property real stripX: root.carried ? root.lineX - root.centerMs * root.pxPerMs
                                                : Theme.snap(root.lineX - root.centerMs * root.pxPerMs)
    readonly property int firstTile: root.tileWidth > 0 ? Math.floor(-root.stripX / root.tileWidth) : 0
    // The lane's height, the same on every tile.
    readonly property real laneHeight: root.ticks.length > 0 ? Theme.beatRulerMaximumHeight : 0

    // ---- The sides of a track (#131) --------------------------------

    // Two or more analyses of one track to choose from, each a side:
    // [{label, available (there is something to show), track (as
    // openFor() takes it), look (WaveformView's look), columns,
    // msPerColumn, startMs, ticksAt(durationMs, widthPx), viewOnly,
    // waveform (the overview, drawn where there are no columns)}],
    // every one on the player's timeline. The Beat Grids & Waveforms page
    // hands over both copies of the track, rekordbox's first, each a track
    // of its own that choosing it loads into the player. The track details
    // pane hands over what the library holds now and the original analysis
    // kept of it (Experimental): that one is `viewOnly`, the same track
    // with another analysis, so choosing it loads nothing and the player
    // goes on as it was; only what is drawn changes. In Both the side the
    // player has loaded is drawn from the player's detail. Elsewhere it is
    // empty: the popup shows the track the player has, with no box.
    property var sides: []
    // Every side at once, one above the other, as the page's row waveform
    // opens it: shown only while every side has something to show.
    property bool wantBoth: false
    readonly property bool hasSides: root.sides.length >= 2
    // The sides Both stacks: the two library sides where there are two
    // (a view-only original beside them is only for viewing alone, and
    // an unavailable one must not take Both away), else every side.
    function bothIndexes() {
        const own = root.sides.map((side, i) => i).filter((i) => root.sides[i].viewOnly !== true);
        return own.length >= 2 ? own : root.sides.map((side, i) => i);
    }
    readonly property bool bothAvailable: root.hasSides
        && root.bothIndexes().every((i) => root.sides[i].available === true)
    // Only while the player has one of the copies: once it moves on to
    // another track (the queue, a media key), the popup follows it as a
    // single view, as it does anywhere else.
    readonly property bool showingBoth: root.wantBoth && root.bothAvailable && root.loadedSide >= 0
    // The side whose copy the player has, or -1. A view-only side is never
    // the loaded one: its track is the loaded side's.
    readonly property int loadedSide: {
        const c = root.controller;
        if (!c || !root.hasSides) {
            return -1;
        }
        c.trackSerial;
        return root.sides.findIndex((side) => side.viewOnly !== true && !!side.track
            && side.track.format === c.currentFormat && side.track.sourceId === c.currentSourceId
            && side.track.libraryPath === c.currentLibraryPath);
    }
    // The view-only side chosen, drawn in place of the player's own, or
    // -1; only while the player has the track it is a view of.
    property int viewedSide: -1
    readonly property int viewingSide: root.viewedSide >= 0 && root.viewedSide < root.sides.length
        && root.loadedSide >= 0 && root.sides[root.viewedSide].viewOnly === true
        && root.sides[root.viewedSide].available === true ? root.viewedSide : -1
    // The box's entries: each side, then both. The same list while the
    // entries read the same: sides handed over afresh (a detail coming in,
    // the original read again) do not give the box a new model, so its
    // index and open list are never reset for nothing. (Basic and the
    // desktop style, as tested, keep an open list open over a new model;
    // this does not lean on that.)
    property var choicesKept: ({value: []})
    readonly property var sideChoices: {
        const fresh = root.hasSides
            ? root.sides.map((side) => ({label: side.label, available: side.available === true}))
                .concat([{label: "Both", available: root.bothAvailable}])
            : [];
        const kept = root.choicesKept.value;
        if (kept.length === fresh.length
                && kept.every((choice, i) => choice.label === fresh[i].label && choice.available === fresh[i].available)) {
            return kept;
        }
        root.choicesKept.value = fresh;
        return fresh;
    }
    readonly property int sideChoice: root.showingBoth ? root.sides.length
        : root.viewingSide >= 0 ? root.viewingSide : root.loadedSide
    // What the box says it shows (for the tooltip): the page's two copies
    // unless the page names its own sides.
    property string sidesToolTip: "Show rekordbox's waveform and beat grid, Engine's, or both, one above the other"
    function chooseSide(index) {
        const choice = root.sideChoices[index];
        if (!choice || choice.available !== true) {
            return;
        }
        if (index === root.sides.length) {
            root.wantBoth = true;
            return;
        }
        root.wantBoth = false;
        // Nothing is loaded for a view of the track the player has: the
        // zoom, the place and the playhead stay exactly as they are.
        if (root.sides[index].viewOnly === true) {
            root.viewedSide = index;
            return;
        }
        root.viewedSide = -1;
        root.showSide(index);
    }
    // Loads that side's copy of the track, keeping the zoom, the place,
    // whether it plays and whether the view follows the playhead.
    property real pendingSideMs: -1
    property int pendingSide: -1
    // The copy asked for, as it was given to the player: the sides can be
    // handed over afresh while it loads.
    property var pendingSideTrack: null
    property bool pendingSideFollow: false
    property bool pendingSidePlays: false
    // finishSideSwitch()'s seek, until the player says it has landed.
    property bool sideSeekLanding: false
    // While finishSideSwitch() has the player go on from its own place.
    property bool finishingSwitch: false
    property real heldSpanMs: 0
    function dropSideSwitch() {
        root.pendingSideMs = -1;
        root.pendingSide = -1;
        root.pendingSideTrack = null;
        root.pendingSidePlays = false;
    }
    function showSide(index) {
        const side = root.sides[index];
        if (side && side.available === true) {
            root.loadSide(index);
        }
    }
    // The switch itself, also for a popup opened on the other copy of the
    // track the player has (StickZoomSides.open()): that copy's analysis
    // may not be in yet, its file is enough to play on from the place.
    function loadSide(index) {
        const side = root.sides[index];
        if (!side || !side.track || !(side.track.filePath || "").length || root.holds(side.track)) {
            return;
        }
        const c = root.controller;
        const t = side.track;
        if (root.switchInPlace(index, t)) {
            return;
        }
        root.stopGlide();
        // Picked again while the pick before still loads: the player is at
        // 0 and paused only for that, so the place, the zoom, the view and
        // the playing are still those of the first pick (#397).
        if (root.pendingSideMs < 0 || !root.holds(root.pendingSideTrack)) {
            root.pendingSideFollow = root.attached;
            root.pendingSideMs = c.position || 0;
            root.heldSpanMs = root.shownSpanMs;
            root.manualMs = root.centerMs;
            root.attached = false;
            root.pendingSidePlays = false;
        }
        root.pendingSide = index;
        root.pendingSideTrack = t;
        // Loaded paused and played on from the same place once it is
        // there: never a moment from the start in between. Play pressed
        // while the first pick loaded counts too.
        root.pendingSidePlays = root.pendingSidePlays || root.showsPause;
        console.info(playbackLog, "popup: switch to side", index, "from", root.loadedSide, "at", root.pendingSideMs,
                     root.pendingSidePlays ? "playing" : "paused");
        c.load(t.format, t.libraryPath, t.sourceId, t.filePath, t.title, t.artist, t.artworkPath || "", t.cues || [],
               t.fallbackArtworkPath || "", false, t.bpm || 0, t.key || "");
    }
    // Both libraries mostly name the same file: the player then plays on
    // untouched (PlaybackController.switchSide()). False for another file.
    function switchInPlace(index, t) {
        const c = root.controller;
        const span = root.lengthKnown ? root.shownSpanMs : 0;
        const from = root.loadedSide;
        if (typeof c.switchSide !== "function"
                || !c.switchSide(t.format, t.libraryPath, t.sourceId, t.filePath, t.title, t.artist, t.artworkPath || "",
                                 t.cues || [], t.fallbackArtworkPath || "", t.bpm || 0, t.key || "")) {
            return false;
        }
        console.info(playbackLog, "popup: side", index, "shown in place of", from, "at", c.position || 0);
        if (root.pendingSideMs >= 0) {
            // Its file is the one still loading for the pick before, whose
            // place and zoom are still to come.
            root.pendingSide = index;
            root.pendingSideTrack = t;
        } else if (span > 0) {
            // As much time across as before, in bars of this side's grid.
            root.spanBars = span / root.barMs;
        }
        return true;
    }
    function finishSideSwitch() {
        if (root.pendingSideMs < 0 || !root.lengthKnown || !root.holds(root.pendingSideTrack)) {
            return;
        }
        console.info(playbackLog, "popup: switch done, seek to", root.pendingSideMs, root.pendingSidePlays ? "and play" : "");
        const ms = root.pendingSideMs;
        const follow = root.pendingSideFollow;
        const plays = root.pendingSidePlays;
        root.dropSideSwitch();
        root.spanBars = root.heldSpanMs / root.barMs;
        root.sideSeekLanding = true;
        root.controller.seek(ms);
        if (plays) {
            root.finishingSwitch = true;
            root.controller.play();
            root.finishingSwitch = false;
        }
        root.resync(ms);
        root.attached = follow;
    }
    onLengthKnownChanged: root.finishSideSwitch()
    // The switched side's load ended without a length (a file that did
    // not open): nothing to go back to, and the view follows the player.
    function dropSideSwitchWithoutLength() {
        const c = root.controller;
        if (root.pendingSideMs >= 0 && c && c.durationSerial !== undefined && c.durationSerial === c.trackSerial
                && !(c.duration > 0)) {
            console.info(playbackLog, "popup: the side's file gave no length, switch dropped");
            root.dropSideSwitch();
            root.attach();
        }
    }

    // ---- The damage marks (#197) --------------------------------------

    // What the stick's analysis ledger says of one file, as
    // DamagedAudioMarks.marksFor() gives it: the sentence, and where in
    // ms; asked again when the read is in or a save rewrote the ledger.
    function marksOfTrack(track) {
        DamagedAudioMarks.revision;
        if (!track || !(track.filePath || "").length) {
            return ({});
        }
        return DamagedAudioMarks.marksFor(track.format || "", track.libraryPath || "", track.filePath);
    }
    // The loaded track's marks: every lane of the single view draws them,
    // and the hover over the area says the sentence.
    readonly property var damageMarks: root.controller && root.controller.hasTrack === true
        ? root.marksOfTrack({format: root.controller.currentFormat || "",
                            libraryPath: root.controller.currentLibraryPath || "",
                            filePath: root.controller.currentFilePath || ""})
        : ({})
    readonly property string damageRemark: root.damageMarks.remark || ""
    readonly property real damageAtMs: root.damageMarks.damagedAtMs !== undefined ? root.damageMarks.damagedAtMs : -1
    readonly property real damageUnreadableFromMs: root.damageMarks.unreadableFromMs !== undefined
        ? root.damageMarks.unreadableFromMs : -1
    // The lane under the pointer: with both sides, the one the pointer's
    // y falls in; the only lane otherwise, whose marks are the loaded
    // track's.
    readonly property int hoveredLane: {
        const count = Math.max(1, root.lanes.length);
        if (!root.showingBoth || count < 2) {
            return 0;
        }
        const y = damageHover.point.position.y;
        return Math.max(0, Math.min(count - 1, Math.floor(y * count / Math.max(1, area.height))));
    }
    // The marks of the lane under the pointer: each side's file has its
    // own, so the sentence said is that lane's, not the loaded track's.
    readonly property var hoveredDamageMarks: {
        const lane = root.lanes[root.hoveredLane];
        return (lane && lane.damage) || root.damageMarks;
    }
    // The remark under the pointer: the lane's marker's band a little of
    // time wide, the unreadable stretch from its point on.
    readonly property string hoveredDamageText: {
        const marks = root.hoveredDamageMarks;
        const remark = marks.remark || "";
        if (damageHover.hovered && remark.length > 0 && root.pxPerMs > 0) {
            const ms = (damageHover.point.position.x - root.stripX) / root.pxPerMs;
            const tol = 8 / root.pxPerMs;
            if (marks.unreadableFromMs !== undefined && marks.unreadableFromMs >= 0
                    && ms >= marks.unreadableFromMs - tol) {
                return remark;
            }
            if (marks.damagedAtMs !== undefined && marks.damagedAtMs >= 0
                    && Math.abs(ms - marks.damagedAtMs) <= tol) {
                return remark;
            }
        }
        return "";
    }

    // What each lane draws: the track the player has, a view of it, or
    // every side.
    readonly property var lanes: {
        if (!root.showingBoth && root.viewingSide >= 0) {
            const viewed = root.sides[root.viewingSide];
            const viewedWidthPx = root.durationMs * root.pxPerMs;
            const viewedColumns = viewed.columns && viewed.columns.byteLength >= 3 ? viewed.columns : null;
            return [{
                look: viewed.look || "",
                columns: viewedColumns,
                columnMs: viewedColumns ? viewed.msPerColumn || 0 : 0,
                startMs: viewed.startMs || 0,
                waveform: [],
                ticks: root.showing && viewedWidthPx > 0 && viewed.ticksAt
                    ? viewed.ticksAt(root.durationMs, viewedWidthPx) : [],
                // As the stick has them: an edit not saved is no part of
                // the original.
                cues: root.controller ? root.controller.stickCues || [] : [],
                damage: root.damageMarks,
            }];
        }
        if (!root.showingBoth) {
            return [{
                look: root.look,
                columns: root.hasDetail ? root.detail.columns : null,
                columnMs: root.hasDetail ? root.detail.msPerColumn || 0 : 0,
                startMs: root.hasDetail ? root.detail.startMs || 0 : 0,
                waveform: root.hasDetail || !root.controller ? [] : root.controller.waveform,
                ticks: root.ticks,
                cues: root.controller ? root.controller.cues : [],
                damage: root.damageMarks,
            }];
        }
        const widthPx = root.durationMs * root.pxPerMs;
        // The side the player has is drawn from the player's own detail,
        // as its single view draws it; the other from what the page read.
        const own = (i) => i === root.loadedSide && root.hasDetail;
        const stacked = root.bothIndexes();
        return root.sides.map((side, i) => ({
            // The player's own columns in the look they came with.
            look: own(i) ? root.detail.look || side.look || "" : side.look || "",
            columns: own(i) ? root.detail.columns : side.columns && side.columns.byteLength >= 3 ? side.columns : null,
            columnMs: own(i) ? root.detail.msPerColumn || 0 : side.msPerColumn || 0,
            startMs: own(i) ? root.detail.startMs || 0 : side.startMs || 0,
            // A side with no columns (yet) draws its overview, where it
            // hands one over, as the single view draws the player's.
            waveform: own(i) || (side.columns && side.columns.byteLength >= 3) ? [] : side.waveform || [],
            ticks: own(i) ? root.ticks
                : root.showing && widthPx > 0 && side.ticksAt ? side.ticksAt(root.durationMs, widthPx) : [],
            // A view of the loaded track has its cues too: they are the
            // track's, whatever grid is drawn under them. Without the edits
            // not saved, which are of the library as it is now.
            cues: !root.controller ? [] : i === root.loadedSide ? root.controller.cues
                : side.viewOnly === true && root.loadedSide >= 0 ? root.controller.stickCues || [] : [],
            // Each side's own file, so its own marks.
            damage: root.marksOfTrack(side.track),
        })).filter((lane, i) => stacked.indexOf(i) >= 0);
    }

    ColumnLayout {
        id: popupBody
        Layout.fillWidth: true
        spacing: Theme.tightSpacing

        // Title and artist on the left; the controls on the right, then
        // close in the corner.
        RowLayout {
            id: titleRow
            Layout.fillWidth: true
            spacing: Theme.tightSpacing

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 0
                Label {
                    textFormat: Text.PlainText
                    objectName: "zoomTitle"
                    Layout.fillWidth: true
                    text: root.trackTitle
                    font.bold: true
                    font.pointSize: Theme.fontMedium
                    color: Theme.text
                    elide: Text.ElideRight
                }
                Label {
                    textFormat: Text.PlainText
                    objectName: "zoomArtist"
                    Layout.fillWidth: true
                    visible: text.length > 0
                    text: root.trackArtist
                    color: Theme.textMuted
                    elide: Text.ElideRight
                }
            }
            // Whose waveform and grid: rekordbox's, Engine's or both, on
            // the page that has both (#131); what the library holds now,
            // the original kept, or both, from the track details.
            ComboBox {
                id: sideBox
                objectName: "zoomSideBox"
                visible: root.hasSides && root.loadedSide >= 0
                focusPolicy: Qt.NoFocus
                model: root.sideChoices
                textRole: "label"
                currentIndex: root.sideChoice
                Accessible.name: "Show"
                ToolTip.visible: hovered
                ToolTip.delay: 600
                ToolTip.text: root.sidesToolTip
                delegate: ItemDelegate {
                    required property int index
                    required property var modelData
                    objectName: "zoomSideEntry_" + index
                    width: sideBox.width
                    text: modelData.label
                    enabled: modelData.available === true
                    highlighted: sideBox.highlightedIndex === index
                }
                onActivated: (index) => {
                    root.chooseSide(index);
                    sideBox.currentIndex = Qt.binding(() => root.sideChoice);
                }
            }
            IconToolButton {
                objectName: "zoomPlayButton"
                focusPolicy: Qt.NoFocus
                text: root.showsPause ? "Pause" : "Play"
                iconName: root.showsPause ? "media-playback-pause" : "media-playback-start"
                onClicked: root.controller.togglePlay()
            }
            // Left is the whole track, right four bars across. No focus,
            // as the buttons beside it: the arrow keys stay the waveform's.
            Slider {
                id: zoomSlider
                objectName: "zoomSlider"
                Layout.preferredWidth: Theme.scaled(140)
                focusPolicy: Qt.NoFocus
                from: 0
                to: 1
                enabled: root.maximumSpanMs > root.minimumSpanMs
                // The handle moves through the slider's own C++ setter,
                // which leaves this binding in place; and the zoom a drag
                // applies is always the handle's own latest level, so it
                // never pulls the handle back.
                value: root.zoomLevel
                Accessible.name: "Zoom"
                // While dragged it says how much it shows.
                ToolTip.visible: pressed || hovered
                ToolTip.delay: pressed ? 0 : 600
                ToolTip.text: !pressed ? "Zoom, or Shift+scroll over the waveform"
                    : value <= 0.001 ? "Whole track"
                    : Math.round(root.spanAtLevel(value) / root.barMs) + " bars"
                onMoved: root.followSlider(value)
                onPressedChanged: {
                    if (!pressed) {
                        root.applyPendingZoom();
                    }
                }

                // The marks, under the groove where the handle's centre
                // passes them. Some styles draw the handle without an item
                // (org.kde.desktop): there the groove's ends are used.
                Repeater {
                    model: root.zoomTicks
                    Rectangle {
                        required property real modelData
                        objectName: "zoomTick"
                        readonly property real handleWidth: zoomSlider.handle ? zoomSlider.handle.width : 0
                        width: Math.max(1, Theme.snap(1))
                        height: Theme.scaled(4)
                        x: Theme.snap(zoomSlider.leftPadding + handleWidth / 2
                                      + modelData * (zoomSlider.availableWidth - handleWidth) - width / 2)
                        y: Theme.snap(zoomSlider.height - height)
                        color: Theme.textMuted
                    }
                }
            }
            IconToolButton {
                objectName: "followButton"
                focusPolicy: Qt.NoFocus
                visible: !root.attached
                text: "Follow the playhead"
                iconName: "go-jump"
                onClicked: root.follow()
            }
            IconToolButton {
                objectName: "zoomCloseButton"
                focusPolicy: Qt.NoFocus
                text: "Close"
                iconName: "window-close"
                onClicked: root.close()
            }
        }

        // The whole track above the zoomed view, with the stretch shown, the
        // hot cues of the side picked, and a click or drag that seeks.
        WaveformMinimap {
            id: minimap
            Layout.fillWidth: true
            // Bars and look are chosen as one pair: the side's own overview
            // with the side's look, else the lane's with the lane's, else
            // the player's with the look it hands over (the "Original" kept
            // analysis has no overview of its own).
            waveform: root.minimapShown.waveform
            look: root.minimapShown.look
            columns: root.minimapShown.columns || null
            columnMs: root.minimapShown.columnMs || 0
            columnStartMs: root.minimapShown.startMs || 0
            cues: root.minimapLane.cues || []
            durationMs: root.durationMs
            positionMs: root.controller ? root.controller.position || 0 : 0
            lineOffsetMs: root.pxPerMs > 0 ? root.lineX / root.pxPerMs : 0
            windowStartMs: root.pxPerMs > 0 ? root.centerMs - root.lineX / root.pxPerMs : 0
            windowSpanMs: root.shownSpanMs
            onSeekRequested: (ms) => root.seekToMs(ms)
        }

        Item {
            id: area
            objectName: "zoomArea"
            // A screen reader gets the damage sentence too, not only the
            // hover tooltip: while the loaded track has damage, the
            // description carries it.
            Accessible.description: root.damageRemark.length > 0 ? root.damageRemark : ""
            Layout.fillWidth: true
            // Taller with both sides, each half a lane of its own; lower in
            // a window that would otherwise cut the pads off (#102).
            readonly property real wantedHeight: root.showingBoth ? Theme.scaled(320) : Theme.scaled(200)
            // Each rounded up, as the layout does.
            readonly property real roomAboveFoot: root.bodyRoom - Math.ceil(titleRow.implicitHeight)
                - Math.ceil(minimap.implicitHeight) - Math.ceil(cuePadBar.implicitHeight) - 4 * popupBody.spacing
            readonly property real roomHeight: area.roomAboveFoot - Math.ceil(footRow.keptHeight)
            readonly property real leastHeight: Theme.scaled(64)
            // The least is well under what the smallest window leaves: a font
            // a pixel taller would push the last row over the edge.
            Layout.preferredHeight: Math.floor(Math.max(area.leastHeight, Math.min(area.wantedHeight, area.roomHeight)))
            clip: true

            // One lane, or two stacked (both sides): each strip at the
            // same place, so they scroll and zoom together.
            Repeater {
                model: root.lanes.length
                delegate: Item {
                    id: laneItem
                    required property int index
                    objectName: "zoomLane"
                    readonly property var lane: root.lanes[laneItem.index] || ({})
                    readonly property real rulerHeight: laneItem.lane.ticks && laneItem.lane.ticks.length > 0
                        ? Theme.beatRulerMaximumHeight : 0
                    readonly property real laneCount: Math.max(1, root.lanes.length)
                    y: Theme.snap(laneItem.index * area.height / laneItem.laneCount)
                    width: area.width
                    height: Theme.snap((laneItem.index + 1) * area.height / laneItem.laneCount) - laneItem.y
                    clip: true

                    Item {
                        id: strip
                        objectName: "waveformStrip"
                        x: root.stripX
                        width: 1
                        height: laneItem.height

                        Repeater {
                            // No tiles until the length is known: a tile with no
                            // length to place its columns by would spread the
                            // whole track across its own width, once per tile.
                            model: root.showing && root.durationMs > 0 && root.pxPerMs > 0 ? root.tileCount : 0
                            delegate: WaveformView {
                                id: tileView
                                required property int index
                                objectName: "zoomTile"
                                // `laneItem` can be gone already, as `root` can
                                // (see showRuler).
                                readonly property var lane: laneItem ? laneItem.lane : ({})
                                // Slot `index` shows the one tile of the visible run
                                // that falls to it: a slot keeps its tile while the
                                // strip moves, and only the slot whose tile scrolled
                                // out takes the one scrolling in.
                                readonly property int tile: root.firstTile
                                    + (((tileView.index - root.firstTile) % root.tileCount) + root.tileCount) % root.tileCount
                                x: tileView.tile * root.tileWidth
                                width: root.tileWidth
                                height: strip.height
                                enabled: false
                                viewStartMs: tileView.tile * root.tileWidth / root.pxPerMs
                                viewSpanMs: root.tileWidth / root.pxPerMs
                                trackDurationMs: root.durationMs
                                columnBytes: tileView.lane.columns || null
                                columnMs: tileView.lane.columnMs || 0
                                columnStartMs: tileView.lane.startMs || 0
                                waveformData: tileView.lane.waveform || []
                                beatsSelected: true
                                // Read once the tile is made, as showRuler is.
                                beatData: tileView.made && root
                                    ? root.ticksBetween(tileView.lane.ticks || [], tileView.viewStartMs,
                                                        tileView.viewStartMs + tileView.viewSpanMs) : []
                                gridStyle: "ruler"
                                // Evaluated once more in a tile the Repeater is
                                // dropping as the player reports the length (a
                                // real one, opened from a page), when `root` is
                                // already gone from its context. And evaluated
                                // first, as the popup opens, before `root` can be
                                // reached from a new tile: a binding that found no
                                // `root` never looks again, and the tile kept no
                                // lane (Sebastian's screenshot, 2026-11-21). So it
                                // is decided once the tile is made, and only after
                                // the change that made it has been handed out in
                                // full: a binding that starts listening while a
                                // change is still being sent misses it.
                                property bool made: false
                                function markMade() {
                                    tileView.made = true;
                                }
                                Component.onCompleted: Qt.callLater(tileView.markMade)
                                showRuler: tileView.made && tileView.lane.ticks ? tileView.lane.ticks.length > 0 : false
                                look: tileView.lane.look || ""
                                // Zoomed in: drawn as a deck scrolls it,
                                // around the centre line.
                                overview: false
                                // Played or not is shown by the dimming below, which
                                // moves with the playhead without a repaint.
                                unplayedOpacity: 1
                                cueData: tileView.lane.cues || []
                                progress: -1
                                // The damage marks of this lane's track
                                // (#197): the marker or the shaded
                                // stretch, drawn over the bars.
                                damageRemark: (tileView.lane.damage || ({})).remark || ""
                                damageAtMs: (tileView.lane.damage || ({})).damagedAtMs !== undefined
                                    ? tileView.lane.damage.damagedAtMs : -1
                                damageUnreadableFromMs: (tileView.lane.damage || ({})).unreadableFromMs !== undefined
                                    ? tileView.lane.damage.unreadableFromMs : -1
                            }
                        }
                    }

                    // The part already played, dimmed: what is ahead of the
                    // playhead is what matters on a player.
                    Rectangle {
                        objectName: "playedShade"
                        readonly property real playheadX: root.stripX
                            + (root.controller ? (root.playing && root.attached ? root.smoothMs
                                                                               : root.controller.position || 0) : 0)
                              * root.pxPerMs
                        x: Math.max(0, root.stripX)
                        y: laneItem.rulerHeight
                        width: Math.max(0, Math.min(area.width, playheadX) - x)
                        height: laneItem.height - y
                        color: Theme.background
                        opacity: Theme.waveformPlayedShade
                    }
                }
            }

            // The damage marks' tooltip (#197): hovering the marker or the
            // shaded stretch says the hovered lane's sentence -- with both
            // sides, that lane's own file's, not the loaded track's.
            HoverHandler { id: damageHover }
            ToolTip.visible: root.hoveredDamageText.length > 0
            ToolTip.delay: 400
            ToolTip.text: root.hoveredDamageText

            // The beat a hot cue would go to, with Q on: seen before a pad
            // is pressed.
            Rectangle {
                objectName: "cueSnapMark"
                visible: cuePadBar.snapMs >= 0 && root.pxPerMs > 0
                x: Theme.snap(root.stripX + cuePadBar.snapMs * root.pxPerMs - width / 2)
                width: Math.max(1, Theme.snap(1))
                height: area.height
                color: Theme.text
            }

            // "This position": fixed, the waveform moves under it.
            Rectangle {
                objectName: "positionLine"
                x: Theme.snap(root.lineX - width / 2)
                width: Theme.snap(2)
                height: area.height
                color: Theme.accent
            }
            Rectangle {
                x: root.lineX - width / 2
                width: Theme.scaled(10)
                height: width
                rotation: 45
                transformOrigin: Item.Center
                anchors.verticalCenter: parent.top
                color: Theme.accent
            }

            // Dragging and flicking scroll it with Qt's own flick physics:
            // let go with speed and it glides on and slows to a stop, at
            // the track's ends at the latest; a press stops it. The
            // Flickable is a proxy, never drawn: its contentX is the time
            // under the line in pixels, kept in step while it is still.
            Flickable {
                id: flick
                objectName: "zoomFlick"
                anchors.fill: parent
                flickableDirection: Flickable.HorizontalFlick
                boundsBehavior: Flickable.StopAtBounds
                contentWidth: root.durationMs * root.pxPerMs + width
                contentHeight: height
                pressDelay: 0
                onDraggingChanged: {
                    if (flick.dragging) {
                        root.draggedByHand = true;
                    }
                }
                onMovementEnded: {
                    root.gliding = false;
                    root.seekWhereDragged();
                }
                onContentXChanged: {
                    if (flick.moving && root.pxPerMs > 0) {
                        root.detach();
                        root.manualMs = root.clampTime(flick.contentX / root.pxPerMs);
                    }
                }
                // A press holds the waveform where it is (it no longer
                // follows the playhead under the hand, so a drag starts
                // from what was grabbed); a click seeks there, unless the
                // press only stopped a glide.
                MouseArea {
                    objectName: "zoomInput"
                    width: flick.contentWidth
                    height: flick.height
                    property bool stoppedGlide: false
                    cursorShape: flick.dragging ? Qt.ClosedHandCursor : Qt.PointingHandCursor
                    onPressed: {
                        stoppedGlide = flick.moving || root.gliding;
                        root.gliding = false;
                        root.stopGlide();
                        root.detach();
                    }
                    onClicked: (mouse) => {
                        if (!stoppedGlide) {
                            root.seekToX(mouse.x - flick.contentX);
                        }
                    }
                }
            }
            Binding {
                target: flick
                property: "contentX"
                value: root.centerMs * root.pxPerMs
                when: !flick.moving
                restoreMode: Binding.RestoreNone
            }

            // The wheel: shift or ctrl zooms, otherwise it scrolls; presses go on
            // to the Flickable underneath.
            MouseArea {
                objectName: "zoomWheel"
                anchors.fill: parent
                acceptedButtons: Qt.NoButton
                // Pixels a millisecond of the last touchpad scroll, for its
                // fling when the fingers leave.
                property real fingerVelocity: 0
                property real lastWheelTime: 0
                onWheel: (wheel) => {
                    wheel.accepted = true;
                    const pixels = wheel.pixelDelta.x !== 0 || wheel.pixelDelta.y !== 0;
                    const angles = wheel.angleDelta.x !== 0 || wheel.angleDelta.y !== 0;
                    // The phase first: the end of a touchpad scroll usually
                    // carries no delta at all.
                    // Flung only if the fingers were still moving when they
                    // left: Wayland sends nothing while they rest on the
                    // pad, then an end with no delta, and the last
                    // velocity would be a stale one.
                    if (wheel.phase === Qt.ScrollEnd) {
                        if (root.now() - lastWheelTime <= root.flingRecentMs
                                && Math.abs(fingerVelocity) > root.flingMinimumVelocity) {
                            root.flingAt(fingerVelocity * 1000);
                        }
                        fingerVelocity = 0;
                        return;
                    }
                    if (!pixels && !angles) {
                        return;   // nothing to scroll by
                    }
                    // Shift or ctrl zooms. Shift often turns a wheel
                    // sideways (macOS, some Linux setups): whichever way
                    // it comes, up or left is closer.
                    if (wheel.modifiers & (Qt.ShiftModifier | Qt.ControlModifier)) {
                        const along = (d) => Math.abs(d.x) > Math.abs(d.y) ? d.x : d.y;
                        const steps = pixels ? along(wheel.pixelDelta) / 50 : along(wheel.angleDelta) / 120;
                        root.zoomBy(Math.pow(root.zoomStep, steps), wheel.x);
                        return;
                    }
                    if (pixels) {
                        const dx = Math.abs(wheel.pixelDelta.x) >= Math.abs(wheel.pixelDelta.y)
                            ? wheel.pixelDelta.x : wheel.pixelDelta.y;
                        if (wheel.phase === Qt.ScrollMomentum) {
                            // The system's own glide (macOS): followed as it
                            // comes, with no glide of ours on top.
                            root.scrollBy(-dx);
                            return;
                        }
                        // A touchpad: the waveform follows the fingers, and
                        // flung (ScrollEnd above) glides on as a drag does.
                        const now = root.now();
                        const dt = Math.max(1, now - lastWheelTime);
                        fingerVelocity = dt < 100 ? -dx / dt : 0;
                        lastWheelTime = now;
                        root.scrollBy(-dx);
                        return;
                    }
                    // A wheel: an eighth of the view a notch, on through
                    // the track as the wheel turns down.
                    const notches = (Math.abs(wheel.angleDelta.x) > Math.abs(wheel.angleDelta.y)
                                     ? wheel.angleDelta.x : wheel.angleDelta.y) / 120;
                    root.scrollBy(-notches * area.width / 8);
                }
            }
            PinchHandler {
                objectName: "zoomPinch"
                target: null
                property real lastScale: 1
                onActiveChanged: lastScale = 1
                onActiveScaleChanged: {
                    if (activeScale > 0) {
                        root.zoomBy(activeScale / lastScale, centroid.position.x);
                        lastScale = activeScale;
                    }
                }
            }
        }

        CuePadBar {
            id: cuePadBar
            Layout.fillWidth: true
            player: root.controller
            cuePads: root.cuePads
            settings: root.settings
            active: root.showing
            lineMs: root.centerMs
            ready: root.lengthKnown && root.pendingSideMs < 0
            seeksSoon: root.draggedByHand && root.playing && !root.attached
            viewOnlyText: root.viewingSide >= 0 && !root.showingBoth
                ? "This is the original analysis, for looking only. Switch to " + root.sides[root.loadedSide].label
                  + " to set hot cues."
                : ""
        }

        // What the pads have to say, and the time at the right.
        RowLayout {
            id: footRow
            objectName: "zoomFoot"
            Layout.fillWidth: true
            spacing: Theme.tightSpacing
            // The room of a usual text, kept while there is none; of one
            // line where the waveform would have less than its least (#588).
            readonly property real besideText: Math.max(zoomTime.implicitHeight, readAgain.visible ? readAgain.implicitHeight : 0)
            readonly property bool oneLine: area.roomAboveFoot
                - Math.ceil(Math.max(statusRoom.implicitHeight, footRow.besideText)) < area.leastHeight
            readonly property real keptHeight: Math.max(footRow.besideText, footRow.oneLine
                ? statusRoom.implicitHeight / Math.max(1, statusRoom.lineCount) : statusRoom.implicitHeight)

            Label {
                id: statusLabel
                objectName: "cuePadStatus"
                Layout.fillWidth: true
                Layout.minimumHeight: footRow.keptHeight
                Layout.alignment: Qt.AlignTop
                verticalAlignment: Text.AlignTop
                wrapMode: footRow.oneLine ? Text.NoWrap : Text.Wrap
                elide: footRow.oneLine ? Text.ElideRight : Text.ElideNone
                textFormat: Text.PlainText
                text: cuePadBar.statusText
                color: cuePadBar.statusIsCalm ? Theme.textMuted : Theme.text
                Accessible.role: Accessible.StaticText
                Accessible.name: statusLabel.text
                HoverHandler { id: statusHover }
                ToolTip.visible: statusHover.hovered && statusLabel.truncated
                ToolTip.delay: 600
                ToolTip.text: statusLabel.text

                Label {
                    textFormat: Text.PlainText
                    id: statusRoom
                    objectName: "cuePadStatusRoom"
                    visible: false
                    width: statusLabel.width
                    wrapMode: Text.Wrap
                    text: cuePadBar.roomFor
                }
            }
            Button {
                id: readAgain
                objectName: "cuePadReadAgain"
                Layout.alignment: Qt.AlignTop
                visible: !!root.cuePads && root.cuePads.canReadAgain === true
                focusPolicy: Qt.TabFocus
                text: "Read Again"
                onClicked: root.cuePads.readAgain()
            }
            // Of the moment under the line, so it says where the waveform
            // is, scrolled or not.
            TrackTimeLabel {
                id: zoomTime
                objectName: "zoomTime"
                Layout.alignment: Qt.AlignRight | Qt.AlignTop
                // Following, the player's own position (the smoothed one can
                // step back a hair at a second's edge).
                positionMs: root.attached ? (root.controller ? root.controller.position || 0 : 0) : root.centerMs
                durationMs: root.durationMs
                settings: root.settings
            }
        }
    }

    // A glide of `velocity` pixels a second, positive on through the
    // track, as a flick of the waveform gives it.
    // A touchpad's lift flings only if its last motion was this recent
    // (milliseconds) and at least this fast (pixels a millisecond).
    readonly property int flingRecentMs: 80
    readonly property real flingMinimumVelocity: 0.2
    // The wall clock in milliseconds; a test sets clockNow to hand it
    // times of its own.
    property real clockNow: -1
    function now() {
        return root.clockNow >= 0 ? root.clockNow : Date.now();
    }

    // Set while a glide of flingAt() runs; a press during it stops it and
    // does not seek.
    property bool gliding: false
    function flingAt(velocity) {
        root.detach();
        flick.contentX = root.manualMs * root.pxPerMs;
        flick.flick(-velocity, 0);
        root.gliding = flick.moving;
    }

    // Gone or the app quitting: a zoom not yet written is written, and the
    // detail is no longer wanted.
    Component.onDestruction: {
        root.leaveOpenWaveform();
        root.storeZoom();
        root.releaseDetail();
    }
    Connections {
        target: Qt.application
        function onAboutToQuit() { root.storeZoom(); }
    }

    // In the popup, so that they are not refused while it is open (a
    // window shortcut is, outside a modal popup). Space is the app's
    // own (PlayPauseShortcut), which works over every dialog.
    Shortcut {
        sequences: ["+", "=", StandardKey.ZoomIn]
        enabled: root.showing
        onActivated: root.zoomIn()
    }
    Shortcut {
        sequences: ["-", StandardKey.ZoomOut]
        enabled: root.showing
        onActivated: root.zoomOut()
    }
}
