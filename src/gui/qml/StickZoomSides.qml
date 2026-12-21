// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import SeabassGui

// The two library sides of one track on a stick (rekordbox's and Engine's)
// for a WaveformZoomPopup, shared by every page that zooms a track both
// libraries hold: Beat Grids & Waveforms (#131) and Browse. It owns what
// the popup needs from a BeatGridsController: the track asked for, both
// sides' analysis and, for Both, each side's finer waveform; `sides` is
// what WaveformZoomPopup.sides takes. Invisible: it draws nothing.
//
// Only a stick with a rekordbox and an Engine library has a picker: a
// OneLibrary stick (exportLibrary.db) numbers its tracks apart from
// rekordbox's, so there is no id to pair them by, and its popup stays as it
// is, on purpose. A controller that cannot read the stick (its errorMessage
// is set) is no reason to show anything either: the popup then has no
// picker and the track plays as it always did.
Item {
    id: host

    // The BeatGridsController (or a test's stand-in) that has read the stick.
    property var controller: null
    // The WaveformZoomPopup these sides are for.
    property var popup: null
    // The track shown, by rekordbox id; empty while the popup is shut.
    property string zoomId: ""
    // Counts up as either side's read of that track comes in.
    property int revision: 0

    visible: false

    // Both sides as the popup takes them, on Engine's timeline as the
    // comparison lanes are: rekordbox's moved by its lead-in
    // (rowGridFacts().shiftMs). Each at the detail its own zoomed view
    // draws once read (zoomDetail()), the rows' overview until then; the
    // popup draws the side the player has from the player's.
    readonly property var sides: {
        host.revision;
        const id = host.zoomId;
        const c = host.controller;
        if (id.length === 0 || !c) {
            return [];
        }
        const rekordbox = c.rowAnalysis(id);
        const engine = c.engineAnalysis(id);
        const facts = c.rowGridFacts(id);
        const engineTrack = c.engineZoomTrack(id);
        const detail = c.zoomDetail(id);
        const detailed = (columns) => detail.ready === true && !!columns && columns.byteLength >= 3;
        const columnsOf = (side) => side.ready === true && side.columns && side.columns.byteLength >= 3
            ? side.columns : null;
        const spread = (side) => {
            const columns = columnsOf(side);
            return columns && side.durationMs > 0 ? side.durationMs / (columns.byteLength / 3) : 0;
        };
        return [{
            label: "rekordbox",
            look: detailed(detail.rekordboxColumns) ? detail.rekordboxLook || "" : rekordbox.look || "",
            track: c.zoomTrack(id),
            available: rekordbox.ready === true && rekordbox.playable === true,
            detailed: detailed(detail.rekordboxColumns),
            columns: detailed(detail.rekordboxColumns) ? detail.rekordboxColumns : columnsOf(rekordbox),
            msPerColumn: detailed(detail.rekordboxColumns)
                ? (detail.rekordboxMsPerColumn > 0 ? detail.rekordboxMsPerColumn
                   : rekordbox.durationMs > 0 ? rekordbox.durationMs / (detail.rekordboxColumns.byteLength / 3) : 0)
                : spread(rekordbox),
            startMs: facts.ready === true ? facts.shiftMs || 0 : 0,
            ticksAt: (durationMs, widthPx) => c.comparisonBeatTicks(id, widthPx),
        }, {
            label: FormatLabels.label("engine"),
            look: "engine",
            track: engineTrack,
            available: engine.ready === true && engine.hasEngineTrack === true && engine.playable === true
                && engineTrack.filePath !== undefined,
            detailed: detailed(detail.engineColumns),
            columns: detailed(detail.engineColumns) ? detail.engineColumns : columnsOf(engine),
            msPerColumn: detailed(detail.engineColumns) ? detail.engineMsPerColumn : spread(engine),
            startMs: 0,
            ticksAt: (durationMs, widthPx) => c.engineBeatTicks(id, widthPx),
        }];
    }

    // The popup has closed: a read of its detail under way stops.
    function close() {
        if (host.controller) {
            host.controller.releaseZoomDetail(host.zoomId);
        }
        host.zoomId = "";
        host.popup.wantBoth = false;
    }
    // What was read for the popup may be out of date: asked for again.
    function askAgain() {
        if (host.zoomId.length > 0 && host.controller) {
            host.controller.requestRowAnalysis(host.zoomId);
            host.controller.requestEngineAnalysis(host.zoomId);
            host.askDetail();
            ++host.revision;
        }
    }
    // Both's detail, for the side the player has not loaded: the loaded
    // one is drawn from the player's own (WaveformZoomPopup.lanes), and an
    // Engine file is not decoded twice. With Both left for one side, or
    // the player gone on to another track, a read under way stops and
    // none starts for a track no longer shown.
    function askDetail() {
        if (host.zoomId.length === 0 || !host.controller) {
            return;
        }
        if (host.popup.wantBoth && host.popup.loadedSide >= 0) {
            host.controller.requestZoomDetail(host.zoomId, host.popup.loadedSide !== 0, host.popup.loadedSide !== 1);
        } else {
            host.controller.releaseZoomDetail(host.zoomId);
        }
    }
    // Takes the track for the popup that is open already (Browse reads the
    // stick after the popup opened): both sides asked for, none reopened.
    function adopt(id) {
        host.take(id);
        host.askDetail();
    }
    // The track's two sides asked for and shown, no detail asked yet.
    function take(id) {
        if (host.zoomId !== id) {
            host.controller.requestRowAnalysis(id);
            host.controller.requestEngineAnalysis(id);
            host.zoomId = id;
        }
        ++host.revision;
    }
    // Opens the popup on a track: "rekordbox" or "engine" for that side's
    // copy, "both" for the two stacked (rekordbox's copy in the player,
    // unless the player has Engine's already).
    // Both sides are asked for, so the box can offer each.
    function open(id, view) {
        const c = host.controller;
        host.take(id);
        const rekordbox = c.zoomTrack(id);
        const engine = c.engineZoomTrack(id);
        const wanted = view === "engine" ? engine : rekordbox;
        const other = view === "engine" ? rekordbox : engine;
        // Loaded first, so Both asks only for the side the player has not.
        // The player has the track's other copy: it goes on from the same
        // place, playing if it played, as the box's switch does, and never
        // from the start (#397).
        if (!host.popup.holds(wanted) && host.popup.holds(other)) {
            host.popup.openLoaded();
            if (view !== "both") {
                host.popup.loadSide(view === "engine" ? 1 : 0);
            }
        } else {
            host.popup.openFor(wanted);
        }
        host.popup.wantBoth = view === "both";
        host.askDetail();
    }

    Connections {
        target: host.controller
        ignoreUnknownSignals: true
        function onRowAnalysisReady(id) {
            if (id === host.zoomId) {
                ++host.revision;
            }
        }
        function onEngineAnalysisReady(id) {
            if (id === host.zoomId) {
                ++host.revision;
            }
        }
        function onZoomDetailReady(id) {
            if (id === host.zoomId) {
                ++host.revision;
            }
        }
        function onRowAnalysesStale() {
            host.askAgain();
        }
        function onLibraryChanged() {
            host.askAgain();
        }
    }
    Connections {
        target: host.popup
        function onWantBothChanged() { host.askDetail(); }
        function onLoadedSideChanged() { host.askDetail(); }
    }
}
