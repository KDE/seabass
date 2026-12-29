// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window
import SeabassGui

// The track details column on the Library page: a resizable, closable
// SplitView pane to the right of the track list (the same idiom as the
// Matching panel), opened by the arrow at a row's end. Holds what used to be the
// track info popup: title / artist, the waveform with its cue markers
// (click to add a cue, drag to add a loop), the add-cue form, and the
// playlists the track is in. A proper redesign of the track details is
// still to come; this is the popup's content given a home that does not
// block the list. showFor() is populated from a track delegate; the
// waveform is read on demand right there (never during the bulk scan
// that fills the list), same pattern playbackController.load() uses.
Pane {
    id: panel
    required property var addCueController
    required property var playbackController
    property string format: ""
    property string libraryPath: ""
    // Adding cues is switched off for now: one property rather than
    // deleting the UI, so turning it back on is a one-line change and the
    // code stays under the compiler and the tests meanwhile. Covers the
    // whole feature -- the waveform's click-to-add, the staging form, and
    // the hint that tells you to click.
    // Before it is switched on: the row's arrow, its menu, a double click and Enter must hold a cue being placed, as a click does.
    property bool addCueEnabled: false
    // Camelot or traditional, from AppSettingsController. Threaded
    // through by the host rather than read from Theme here, the same way
    // every other KeyBadge call site does it, so the panel stays
    // testable without a running AppSettingsController.
    property string keyNotation: "camelot"
    // For the zoomed waveform popup's kept zoom and time (#104). Optional.
    property var appSettingsController: null
    // The original analysis kept of the track the zoomed waveform was
    // opened for (Analyse again's, or the player's that Beat Grids &
    // Waveforms kept), as a side of its own beside what the library holds
    // now (Experimental, as Analyse again is). View only: choosing it
    // draws the original's waveform and grid over the same audio, the
    // player going on as it was. The library's side is called Seabass's
    // only where the restore's rule says its grid is one Seabass wrote;
    // otherwise it is what the library has now. An original that is kept
    // and cannot be shown (of the file before it changed, of another row)
    // is in the box, switched off, saying why. A property, so a test can
    // hand in its own.
    property var originalAnalysisView: OriginalAnalysisView {}
    // What Seabass said of the track's damaged audio when it analysed it,
    // kept in the stick's analysis ledger: one quiet line above the
    // waveform; nothing for an intact track, and nothing where it is not
    // known. A property, so a test can hand in its own.
    property var damagedAudioView: DamagedAudioView {}
    readonly property bool offersOriginal: panel.appSettingsController !== null
        && panel.appSettingsController.experimentalFeaturesEnabled === true
    // The track the zoomed waveform was last opened for, as openFor() took it.
    property var zoomTrack: null
    readonly property var zoomSides: {
        const view = panel.originalAnalysisView;
        if (!panel.offersOriginal || panel.zoomTrack === null || (!view.available && (view.why || "").length === 0)) {
            return [];
        }
        const c = panel.playbackController;
        const detail = c.detailWaveform || ({});
        // The original is moved onto the player's timeline as the
        // library's grid is (an MP3's lead-in).
        const shift = detail.startMs || 0;
        const engine = view.library === "engine";
        const kept = view.detail;
        const whose = engine ? "Original (Engine)" : "Original (rekordbox)";
        return [{
            label: view.nowIsSeabass ? "Seabass" : "Now",
            available: true,
            track: panel.zoomTrack,
            // The player's own, for a lane drawn before its detail is in
            // (or for a track without one): its overview and its grid.
            look: detail.look || c.waveformLook || "",
            columns: detail.columns,
            msPerColumn: detail.msPerColumn || 0,
            startMs: shift,
            waveform: c.waveform || [],
            ticksAt: (durationMs, widthPx) => typeof c.beatTicksAt === "function" ? c.beatTicksAt(durationMs, widthPx) : [],
        }, {
            label: !view.available ? whose + ": " + view.why
                : (view.note || "").length > 0 ? whose + ", " + view.note : whose,
            viewOnly: true,
            available: view.available === true,
            track: panel.zoomTrack,
            // Engine's zoomed waveform is made from the audio, the same
            // before and after: only the grid differs.
            look: engine ? detail.look || "engine" : kept.look || "",
            columns: engine ? detail.columns : kept.columns,
            msPerColumn: engine ? detail.msPerColumn || 0 : kept.msPerColumn || 0,
            startMs: shift,
            ticksAt: (durationMs, widthPx) => view.beatTicksAt(durationMs, widthPx, shift),
        }];
    }

    // The stick's two sides, and the original kept of the track as a third
    // (view only) where there is one: Experimental's Now / Original view
    // stays reachable for a track both libraries hold.
    readonly property var pairedSides: {
        const kept = panel.zoomSides;
        // The original is of one library's copy: offered only while that
        // copy is the one the player has, not drawn over the other's.
        const c = panel.playbackController;
        const ownCopy = kept.length > 1 && !!c && c.currentFormat === panel.originalAnalysisView.library;
        return ownCopy ? stickZoomSides.sides.concat([kept[1]]) : stickZoomSides.sides;
    }
    // The stick's two libraries read together, for the zoomed waveform's
    // rekordbox / Engine / both choice (the Beat Grids & Waveforms page's
    // popup, #131): only when the stick has both, and only once a waveform
    // is zoomed, as reading both catalogs is the page's own work. A
    // property, so a test can hand in its own; otherwise made on the first
    // zoom.
    property var stickController: null
    readonly property bool stickHasBoth: panel.rekordboxPath.length > 0 && panel.enginePath.length > 0
    readonly property var stick: panel.stickController !== null ? panel.stickController : stickLoader.item
    Loader {
        id: stickLoader
        visible: false
        active: false
        // Pairing only: this controller is here to say which tracks both
        // libraries have and to read their analyses for the popup, never to
        // work out the Beat Grids page's copy previews over the library.
        sourceComponent: BeatGridsController {
            pairingOnly: true
            objectName: "trackDetailStickController"
        }
    }
    // The track's id in the stick's reading (rekordbox's), or empty when
    // the stick is not read yet or only one library has the track.
    function stickPairId(track) {
        return panel.stick && panel.stickHasBoth ? panel.stick.rekordboxIdFor(track.format, track.sourceId) : "";
    }
    // Starts reading the stick the first time a waveform is zoomed, reads
    // it again when another page's save made it stale, and asks again on
    // the next zoom when a read failed or was cancelled.
    function readStick() {
        if (!panel.stickHasBoth) {
            return;
        }
        if (panel.stickController === null) {
            stickLoader.active = true;
        }
        const c = panel.stick;
        if (!c) {
            return;
        }
        const key = panel.rekordboxPath + "\n" + panel.enginePath;
        if (panel.stickReadKey === key) {
            c.reloadIfStale();
        } else if (panel.stickAskedKey !== key) {
            panel.stickAskedKey = key;
            c.load(panel.rekordboxPath, panel.enginePath);
        }
    }
    // The read asked for, and the one that landed (libraryChanged).
    property string stickAskedKey: ""
    property string stickReadKey: ""
    // Gives the open popup the stick's two sides once they can be had.
    function adoptStick() {
        if (!zoomPopup.visible || panel.zoomTrack === null || stickZoomSides.zoomId.length > 0) {
            return;
        }
        // The user chose a side of the box already (the original, or Both):
        // the sides are not swapped under that choice.
        if (zoomPopup.viewedSide >= 0 || zoomPopup.wantBoth) {
            return;
        }
        const id = panel.stickPairId(panel.zoomTrack);
        if (id.length > 0) {
            stickZoomSides.adopt(id);
        }
    }
    Connections {
        target: panel.stick
        ignoreUnknownSignals: true
        function onLibraryChanged() {
            panel.stickReadKey = panel.rekordboxPath + "\n" + panel.enginePath;
            panel.adoptStick();
        }
        // A read that failed or was cancelled is asked for again on the
        // next zoom; meanwhile the popup has no picker, nothing else.
        function onErrorMessageChanged() {
            if (panel.stick.errorMessage.length > 0) {
                panel.stickAskedKey = "";
            }
        }
        function onLoadCancelled() { panel.stickAskedKey = ""; }
    }

    // Rating and comment editing (#105): staged into the stick's edit
    // session by this controller, written by the page's Save. Optional:
    // without it both are shown read-only.
    property var trackEditController: null
    property string rekordboxPath: ""
    property string enginePath: ""
    // Analyse again for the waveform's Damaged badge (#366), staged into the
    // same session and written by the page's Save. Optional: without it the
    // badge offers nothing to do.
    property var repairer: null
    readonly property bool canEditTrack: panel.trackEditController !== null && panel.trackFilePath.length > 0
        && panel.trackStreamingSource.length === 0
    // What the pane shows: the staged value when there is one.
    readonly property bool ratingPending: panel.trackEditController !== null
        && panel.trackEditController.pendingRevision >= 0
        && panel.trackEditController.hasStagedRating(panel.trackFilePath)
    // The staged value is read from the controller, which says it changed
    // only by pendingRevision: read here, not just for "is there one", so a
    // staged 3 staged again as 4 is shown.
    readonly property int shownRating: panel.trackEditController !== null
        && panel.trackEditController.pendingRevision >= 0 && panel.ratingPending
        ? panel.trackEditController.stagedRating(panel.trackFilePath) : panel.trackRating
    readonly property bool commentPending: panel.trackEditController !== null
        && panel.trackEditController.pendingRevision >= 0
        && panel.trackEditController.hasStagedComment(panel.trackFilePath)
    // The genre the same way (#370). Asked only of a controller that has
    // genres: the pane's tests hand it one without.
    readonly property bool genrePending: panel.trackEditController !== null
        && panel.trackEditController.pendingRevision >= 0
        && typeof panel.trackEditController.hasStagedGenre === "function"
        && panel.trackEditController.hasStagedGenre(panel.trackFilePath)
    readonly property string shownGenre: panel.trackEditController !== null
        && panel.trackEditController.pendingRevision >= 0 && panel.genrePending
        ? panel.trackEditController.stagedGenre(panel.trackFilePath) : panel.trackGenre
    readonly property string genreOnStick: panel.genrePending && panel.trackEditController.pendingRevision >= 0
        && typeof panel.trackEditController.stickGenreNow === "function"
        ? panel.trackEditController.stickGenreNow(panel.trackFilePath) : ""
    readonly property bool genreEditable: panel.canEditTrack
        && typeof panel.trackEditController.setGenre === "function"
    readonly property string shownComment: panel.trackEditController !== null
        && panel.trackEditController.pendingRevision >= 0 && panel.commentPending
        ? panel.trackEditController.stagedComment(panel.trackFilePath) : panel.trackComment
    // What the stick holds now, for an edit staged again after a save left
    // it alone because the stick had changed (#425); else empty.
    readonly property string ratingOnStick: panel.ratingPending && panel.trackEditController.pendingRevision >= 0
        && typeof panel.trackEditController.stickRatingNow === "function"
        ? panel.trackEditController.stickRatingNow(panel.trackFilePath) : ""
    readonly property string commentOnStick: panel.commentPending && panel.trackEditController.pendingRevision >= 0
        && typeof panel.trackEditController.stickCommentNow === "function"
        ? panel.trackEditController.stickCommentNow(panel.trackFilePath) : ""
    readonly property var commentLimit: panel.trackEditController !== null
        && panel.trackEditController.commentLimit.filePath === panel.trackFilePath
        ? panel.trackEditController.commentLimit
        : ({known: false, reading: true, failed: false, editable: false, refusal: "", limited: false, units: 0,
            asciiOnly: false, reason: ""})
    // The track can be edited: its rows in every catalog are known and
    // none of them is ambiguous.
    // The stick's index is being read: nothing can be edited yet.
    // Whether the comment can be edited here, not only the rating. On
    // since export.pdb's track rows are rebuilt and moved to take a longer
    // comment (#108); it was off while a comment could only go into the
    // span the exported one had, which 95 to 99.9 % of tracks lack.
    property bool commentEditingEnabled: true
    readonly property bool readingStick: panel.canEditTrack && panel.commentLimit.known !== true
        && panel.commentLimit.failed !== true
    readonly property bool trackEditable: panel.canEditTrack && panel.commentLimit.known === true
        && panel.commentLimit.editable === true

    // The track's My Tags (#369), as ScanController.trackMyTags() has them;
    // asked for again after each read: whether they could be read may change
    // with no other tag found. Of the page's library only: the id is another
    // track's in the other.
    property int libraryReads: 0
    Connections {
        // A plain JS stand-in (tests) has no signals and is not a QObject.
        target: panel.scanController !== null && ("objectName" in panel.scanController) ? panel.scanController : null
        ignoreUnknownSignals: true
        function onPlaylistNamesChanged() { ++panel.libraryReads; }
    }
    readonly property var trackMyTags: panel.scanController !== null
        && typeof panel.scanController.trackMyTags === "function" && panel.libraryReads >= 0
        && panel.trackSourceId.length > 0 && panel.trackFormat === panel.format
        ? panel.scanController.trackMyTags(panel.trackSourceId) : ({state: "", categories: []})
    // A tag was clicked: its tracks are wanted, by its key among the views.
    signal myTagPicked(string key)

    signal closeRequested()
    // Supplied by ScanPage so the artist list can be built. Optional:
    // without it the section simply does not appear, which is what the
    // page-instantiation test hands it.
    property var scanController: null
    // The page's track list is refreshed after a cue is added, so it is
    // not showing stale cue counts.
    signal rescanRequested()

    padding: 0

    function formatDuration(seconds) {
        var total = Math.round(seconds);
        var m = Math.floor(total / 60);
        var s = total % 60;
        return m + ":" + (s < 10 ? "0" : "") + s;
    }

    property string trackSourceId: ""
    // The library the shown track is a row of, taken with it by showFor().
    // The id means nothing without it: rekordbox and Engine number their
    // tracks independently, so "42" is a track in each, and in each of two
    // sticks of the same format. `format` and `libraryPath` above are the
    // page's library as it is now, which the page can switch while the
    // pane still shows a row of the other one: Engine's 786 is another
    // track in export.pdb. So everything that reads, plays or writes the
    // shown track names it by these, never by the page's.
    property string trackFormat: ""
    property string trackLibraryPath: ""
    // Whether the track shown is the one the player has loaded, playing
    // or paused, also while the player shows its other library's side (#397).
    readonly property bool isLoadedTrack: panel.trackSourceId.length > 0
        && panel.playbackController.hasTrack === true
        && ((panel.playbackController.currentSourceId === panel.trackSourceId
             && panel.playbackController.currentFormat === panel.trackFormat
             && panel.playbackController.currentLibraryPath === panel.trackLibraryPath)
            || (typeof panel.playbackController.loadedIdIn === "function"
                && panel.playbackController.loadedIdIn(panel.trackFormat, panel.trackLibraryPath) === panel.trackSourceId))
    property string trackTitle: ""
    property string trackArtist: ""
    property var trackCues: []
    property double trackDurationMs: 0
    property var trackPlaylistNames: []
    property string trackStreamingSource: ""
    property string trackArtworkPath: ""
    // The row's fallbackArtworkPath: an Engine row's rekordbox sibling's
    // cover, shown when the row's own is not on the stick.
    property string trackFallbackArtworkPath: ""
    property string trackFilePath: ""
    property int trackRating: -1      // -1 is "unrated", distinct from 0 stars
    property double trackBpm: 0
    property string trackKey: ""
    property int trackBitrate: 0      // 0 means this format records none
    property string trackComment: ""
    property string trackAlbum: ""
    property string trackGenre: ""
    property int trackPlayCount: 0
    // -1 means no pending Add-Cue form; set by clicking the
    // waveform below. On that waveform's timeline, the one the user
    // picked it on: cueTimelinePosition() moves it for the writer.
    property real pendingPositionMs: -1
    // -1 means the pending add is a plain cue; a real value
    // (from dragging out a range) means it's a loop, and
    // pendingPositionMs is the loop-in.
    property real pendingLoopEndMs: -1

    // A position on the waveform below put on the timeline the cues are
    // held on and the cue writer takes (rekordbox's). An Engine MP3's
    // waveform, grid and cues are drawn on Engine's, so a click there is
    // moved by the file's lead-in, else the cue is written early (#123).
    function cueTimelinePosition(ms) {
        return panel.playbackController.positionOnCueTimeline(panel.trackFormat, panel.trackFilePath, ms);
    }

    function showFor(delegate) {
        // An edit open in the comment or genre field belongs to the track
        // shown until now: staged for it, or dropped, before this one is
        // shown.
        const droppedFor = commentEditor.endEdit();
        const droppedGenreFor = genreEditor.endEdit();
        panel.trackFormat = panel.format;
        panel.trackLibraryPath = panel.libraryPath;
        panel.trackSourceId = delegate.sourceId;
        panel.trackTitle = delegate.title;
        panel.trackArtist = delegate.artist;
        panel.trackCues = delegate.cues;
        panel.trackDurationMs = delegate.durationSeconds * 1000;
        panel.trackPlaylistNames = delegate.playlistNames;
        panel.trackStreamingSource = delegate.streamingSource;
        // Read with a fallback rather than straight off the delegate.
        // showFor() is handed whatever row the caller has, and a row from
        // a model without these roles would otherwise assign undefined
        // and throw. Every default here is also the value that hides the
        // field, so a caller that cannot supply one shows nothing rather
        // than a wrong number.
        function value(name, fallback) {
            return delegate[name] !== undefined && delegate[name] !== null ? delegate[name] : fallback;
        }
        panel.trackArtworkPath = value("artworkPath", "");
        panel.trackFallbackArtworkPath = value("fallbackArtworkPath", "");
        panel.trackFilePath = value("filePath", "");
        panel.trackRating = value("rating", -1);
        panel.trackBpm = value("bpm", 0);
        panel.trackKey = value("key", "");
        panel.trackBitrate = value("bitrate", 0);
        panel.trackComment = value("comment", "");
        panel.trackAlbum = value("album", "");
        panel.trackGenre = value("genre", "");
        panel.trackPlayCount = value("playCount", 0);
        panel.damagedAudioView.request(panel.trackFormat, panel.trackLibraryPath, panel.trackFilePath);
        if (panel.trackEditController !== null && panel.trackFilePath.length > 0) {
            panel.trackEditController.lookUpTrack(panel.rekordboxPath, panel.enginePath, panel.trackFilePath);
        } else if (panel.trackEditController !== null) {
            panel.trackEditController.clearError();
        }
        // Said under the track shown now, naming the one it was typed for:
        // the pane moved on, and the text did not go with it.
        if (panel.trackEditController !== null && droppedFor.length > 0) {
            panel.trackEditController.noteDroppedComment(droppedFor);
        }
        if (panel.trackEditController !== null && droppedGenreFor.length > 0) {
            panel.trackEditController.noteDroppedGenre(droppedGenreFor, droppedFor.length > 0);
        }
        panel.pendingPositionMs = -1;
        panel.pendingLoopEndMs = -1;
        waveformView.waveformData = playbackController.waveformFor(
            panel.trackFormat, panel.trackLibraryPath, delegate.sourceId);
        waveformView.look = typeof playbackController.waveformLookFor === "function"
            ? playbackController.waveformLookFor(panel.trackFormat, panel.trackLibraryPath, delegate.sourceId) : "";
        waveformView.format = panel.trackFormat;
        // Last, once every field above is set.
        panel.refreshArtistTracks();
    }

    // Other tracks credited to the same artist. Recomputed when the shown
    // track changes rather than bound to a function call, so it is not
    // re-run on every unrelated property change in the panel.
    // The first of them by title, and how many there are in all.
    property var artistTracks: []
    property int artistTrackCount: 0
    function refreshArtistTracks() {
        if (panel.scanController === null || typeof panel.scanController.tracksByArtist !== "function"
                || panel.trackArtist.length === 0) {
            panel.artistTracks = [];
            panel.artistTrackCount = 0;
            return;
        }
        const found = panel.scanController.tracksByArtist(panel.trackArtist, panel.trackSourceId);
        panel.artistTracks = found.tracks;
        panel.artistTrackCount = found.count;
    }
    // The artist list is refreshed at the END of showFor(), not off
    // trackSourceIdChanged: trackSourceId is assigned first, so a refresh
    // driven off its change ran while trackArtist still held the PREVIOUS
    // track's name, and the panel listed that artist's tracks under this
    // one's heading.

    // Cues staged for this track and not on the stick yet (see
    // AddCueController: adding stages, the floating Save writes).
    readonly property var pendingCues: {
        var revision = panel.addCueController.pendingRevision;  // re-evaluate when it bumps
        if (typeof panel.addCueController.pendingCuesFor !== "function" || panel.trackSourceId.length === 0) {
            return [];
        }
        return panel.addCueController.pendingCuesFor(panel.trackFormat, panel.trackLibraryPath, panel.trackSourceId);
    }

    // CuePadController, or null: the hot cue pads edited in the zoomed
    // waveform (#102) and not saved, for this track.
    property var cuePadController: null
    readonly property var pendingPads: panel.cuePadController !== null && panel.cuePadController.pendingRevision >= 0
        && panel.trackFilePath.length > 0 ? panel.cuePadController.unsavedOn(panel.trackFilePath) : []
    // Those the last save left alone, and why.
    readonly property var padsLeftAlone: panel.cuePadController !== null && panel.cuePadController.pendingRevision >= 0
        && panel.trackFilePath.length > 0 ? panel.cuePadController.leftAloneOn(panel.trackFilePath) : []
    readonly property var cuesWithPads: panel.pendingPads.length > 0
        ? panel.cuePadController.withUnsaved(panel.trackFormat, panel.trackFilePath, panel.trackCues) : panel.trackCues

    // The waveform is set when a track is shown, not bound: asked again
    // when a write ends (analysisRevision), since during one the player
    // reads nothing and a write may have replaced it.
    Connections {
        target: panel.playbackController
        ignoreUnknownSignals: true
        function onAnalysisRevisionChanged() {
            if (panel.trackSourceId.length > 0) {
                waveformView.waveformData = panel.playbackController.waveformFor(
                    panel.trackFormat, panel.trackLibraryPath, panel.trackSourceId);
                waveformView.look = typeof panel.playbackController.waveformLookFor === "function"
                    ? panel.playbackController.waveformLookFor(panel.trackFormat, panel.trackLibraryPath,
                                                               panel.trackSourceId)
                    : "";
            }
        }
    }

    // Once a cue is staged, the panel's own trackCues (a snapshot from
    // when the track was shown) is patched locally so the new marker
    // shows up on the waveform immediately; the page's track list is
    // refreshed only once a save has actually written something, so it
    // never shows cue counts the stick does not have yet.
    Connections {
        // A plain JS stand-in (tests) has no signals and is not a QObject.
        target: ("objectName" in panel.addCueController) ? panel.addCueController : null
        ignoreUnknownSignals: true
        function onCuesSaved() {
            panel.rescanRequested();
        }
        function onStatusMessageChanged() {
            if (addCueController.statusMessage.length === 0) {
                return;
            }
            var isLoopAdded = panel.pendingLoopEndMs >= 0;
            var isHot = isLoopAdded || cueKindCombo.currentIndex === 0;
            var cues = panel.trackCues.slice();
            if (isHot) {
                cues = cues.filter((c) => !(c.kind === "hot" && c.hotCueNumber === hotCueNumberSpin.value));
            }
            cues.push({
                kind: isHot ? "hot" : "memory",
                hotCueNumber: isHot ? hotCueNumberSpin.value : 0,
                positionMs: panel.cueTimelinePosition(panel.pendingPositionMs),
                isLoop: isLoopAdded,
                loopEndMs: isLoopAdded ? panel.cueTimelinePosition(panel.pendingLoopEndMs) : 0,
                color: isLoopAdded ? "#3daee9" : (isHot ? "#ffcc00" : "#00a5e3"),
                comment: cueCommentField.text,
            });
            panel.trackCues = cues;
            panel.pendingPositionMs = -1;
            panel.pendingLoopEndMs = -1;
            cueCommentField.text = "";
        }
    }

    // A saved rating or comment is the track's own value from now on:
    // the pane keeps showing it while the page reads the stick again.
    Connections {
        target: panel.trackEditController !== null && ("objectName" in panel.trackEditController)
            ? panel.trackEditController : null
        ignoreUnknownSignals: true
        // A save is starting: what is still open in the comment field is
        // staged first, so the save writes what the pane shows.
        function onSaveStarting() {
            commentEditor.commitOpenEdit();
            genreEditor.commitOpenEdit();
        }
        function onFieldSaved(filePath, field, stars, text) {
            if (filePath !== panel.trackFilePath) {
                return;
            }
            if (field === "rating") {
                panel.trackRating = stars;
            } else if (field === "genre") {
                panel.trackGenre = text;
            } else {
                panel.trackComment = text;
            }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        RowLayout {
            Layout.fillWidth: true
            Layout.margins: 8
            spacing: 8
            Label {
                textFormat: Text.PlainText
                text: "Track"
                font.family: Theme.titleFamily
                font.weight: Font.Bold
                font.pointSize: Theme.fontMedium
                Layout.fillWidth: true
            }
            IconToolButton {
                objectName: "closeTrackPanelButton"
                text: "Close track details"
                iconName: "window-close"
                onClicked: panel.closeRequested()
            }
        }
        Rectangle { Layout.fillWidth: true; implicitHeight: 1; color: Theme.borderSubtle }

        PageScrollView {
            Layout.fillWidth: true
            Layout.fillHeight: true
            padding: 12

    ColumnLayout {
        id: details
        width: parent.width
        spacing: 10


        // The track the player has loaded is shown as a ring around its
        // cover art, the playhead going round: a row of its own, since a
        // ring the size of the pane's sleeve would be mostly sleeve.
        // Wherever the ring cannot be drawn (see TrackRing.available)
        // this row stays shut and the sleeve below stays where it was.
        Item {
            id: ringRow
            objectName: "trackRingRow"
            // Not for a track that failed to load: the ring hides the sleeve,
            // and the sleeve is the pane's way to try playing it again.
            readonly property bool showsRing: panel.isLoadedTrack && ringLoader.item !== null
                && ringLoader.item.available && !(panel.playbackController.errorMessage || "").length
            // Measured against the column, not this row: while it is shut
            // the layout gives an invisible row no width to measure.
            property real side: showsRing ? Math.min(Theme.iconSizeLarge * 6, ringRow.parent.width) : 0
            Behavior on side { NumberAnimation { duration: Theme.shortTransitionDuration; easing.type: Easing.OutCubic } }
            Layout.fillWidth: true
            Layout.preferredHeight: side
            visible: side > 0

            Loader {
                id: ringLoader
                active: panel.isLoadedTrack
                width: ringRow.side
                height: ringRow.side
                anchors.horizontalCenter: parent.horizontalCenter
                sourceComponent: PlayerTrackRing {
                    objectName: "trackRing"
                    playbackController: panel.playbackController
                    onClicked: ringFullscreen.open()
                }
            }
        }

        TrackRingFullscreen {
            id: ringFullscreen
            playbackController: panel.playbackController
            hostWindow: panel.Window.window
        }

        // Title, artist and the facts in one column, with the artwork
        // beside all of it and pinned to the top. Previously the artwork
        // sat in a row with the facts alone, so its top edge lined up
        // with "Length" rather than with the track's own title.
        RowLayout {
            id: trackRow
            Layout.fillWidth: true
            spacing: 12

            ColumnLayout {
                id: trackNames
                Layout.fillWidth: true
                Layout.alignment: Qt.AlignTop
                spacing: 10

            ColumnLayout {
                spacing: 1
                Label {
                    textFormat: Text.PlainText
                    text: panel.trackTitle
                    font.bold: true
                    font.pointSize: Theme.fontMedium
                    Layout.fillWidth: true
                    elide: Text.ElideRight
                }
                Label {
                    textFormat: Text.PlainText
                    text: panel.trackArtist
                    color: Theme.textMuted
                    Layout.fillWidth: true
                    elide: Text.ElideRight
                }
                // Under the artist rather than in the facts grid: an
                // album is part of how a record is named, not a
                // measurement of it.
                Label {
                    textFormat: Text.PlainText
                    visible: panel.trackAlbum.length > 0
                    text: panel.trackAlbum
                    color: Theme.textMuted
                    font.pointSize: Theme.fontSmall
                    Layout.fillWidth: true
                    elide: Text.ElideRight
                }
            }

                GridLayout {
                    objectName: "trackFacts"
                    columns: 2
                    columnSpacing: 12
                    rowSpacing: 4

                    // Labels right-aligned against their values, both a size
                    // down from body text: this is reference data you glance
                    // at, not prose, and at body size six rows of it shouted
                    // over the track's own title.
                    component FactLabel: Label {
                        textFormat: Text.PlainText
                        color: Theme.textMuted
                        font.pointSize: Theme.fontSmall
                        horizontalAlignment: Text.AlignRight
                        Layout.alignment: Qt.AlignRight | Qt.AlignVCenter
                    }
                    // Numbers in the tabular face, so the column of them
                    // lines up digit for digit.
                    component FactValue: Label {
                        textFormat: Text.PlainText
                        font.family: Theme.dataFamily
                        font.pointSize: Theme.fontSmall
                        Layout.alignment: Qt.AlignVCenter
                    }

                    FactLabel { visible: panel.trackDurationMs > 0; text: "Length" }
                    FactValue {
                        visible: panel.trackDurationMs > 0
                        // m:ss, not Theme.humanDuration(): that rounds to
                        // "~6 min", the right answer for how long an
                        // operation takes and the wrong one for a piece of
                        // music. A DJ reads a track length to the second.
                        text: {
                            var total = Math.round(panel.trackDurationMs / 1000);
                            var minutes = Math.floor(total / 60);
                            var seconds = total % 60;
                            return minutes + ":" + (seconds < 10 ? "0" : "") + seconds;
                        }
                    }

                    // Editable where the rating is (#370); words, not a
                    // number: the body face, not the tabular one.
                    // While editing, level with the field, not with the middle
                    // of the field and its suggestions together.
                    FactLabel {
                        visible: panel.genreEditable || panel.shownGenre.length > 0
                        text: "Genre"
                        Layout.alignment: genreEditor.editing ? Qt.AlignRight | Qt.AlignTop : Qt.AlignRight | Qt.AlignVCenter
                        Layout.topMargin: genreEditor.editing ? Math.max(0, (genreEditor.fieldHeight - implicitHeight) / 2) : 0
                    }
                    RowLayout {
                        visible: panel.genreEditable || panel.shownGenre.length > 0
                        spacing: Theme.tightSpacing
                        Layout.alignment: Qt.AlignVCenter
                        Layout.fillWidth: true
                        TrackGenreEditor {
                            id: genreEditor
                            objectName: "trackGenreEditor"
                            Layout.fillWidth: true
                            text: panel.shownGenre
                            pending: panel.genrePending
                            editable: panel.genreEditable
                            info: panel.commentLimit
                            target: ({filePath: panel.trackFilePath, title: panel.trackTitle,
                                      original: panel.trackGenre, rekordboxPath: panel.rekordboxPath,
                                      enginePath: panel.enginePath})
                            commitFn: (text, target) => panel.trackEditController.setGenre(target.rekordboxPath,
                                target.enginePath, target.filePath, target.title, target.original, text)
                            reasonFn: () => panel.trackEditController.lastRefusal()
                            suggestFn: panel.genreEditable
                                && typeof panel.trackEditController.genreSuggestions === "function"
                                ? (typed) => panel.trackEditController.genreSuggestions(typed, 6) : null
                            spellingFn: panel.genreEditable
                                && typeof panel.trackEditController.genreSpelling === "function"
                                ? (typed) => panel.trackEditController.genreSpelling(typed) : null
                        }
                        PendingMark {
                            objectName: "genrePendingMark"
                            visible: panel.genrePending
                            Layout.alignment: genreEditor.editing ? Qt.AlignTop : Qt.AlignVCenter
                            Layout.topMargin: genreEditor.editing
                                ? Math.max(0, (genreEditor.fieldHeight - implicitHeight) / 2) : 0
                            what: "genre"
                            onUndo: panel.trackEditController.unstageGenre(panel.trackFilePath)
                        }
                    }
                    Item { visible: panel.genreOnStick.length > 0 }
                    Label {
                        objectName: "genreOnStick"
                        visible: panel.genreOnStick.length > 0
                        text: panel.genreOnStick
                        textFormat: Text.PlainText
                        color: Theme.warnText
                        font.pointSize: Theme.fontSmall
                        wrapMode: Text.WordWrap
                        Layout.fillWidth: true
                    }

                    FactLabel { visible: panel.trackBpm > 0; text: "BPM" }
                    FactValue { visible: panel.trackBpm > 0; text: panel.trackBpm.toFixed(1) }

                    FactLabel { visible: panel.trackBitrate > 0; text: "Bitrate" }
                    RowLayout {
                        visible: panel.trackBitrate > 0
                        spacing: 3
                        Layout.alignment: Qt.AlignVCenter
                        Label {
                            textFormat: Text.PlainText
                            text: panel.trackBitrate
                            font.family: Theme.dataFamily
                            font.pointSize: Theme.fontSmall
                        }
                        // The unit dimmer than the number: the number is what
                        // is being compared between two copies of a track,
                        // the unit is the same every time.
                        Label {
                            textFormat: Text.PlainText
                            text: "kbps"
                            color: Theme.textMuted
                            font.pointSize: Theme.fontSmall
                        }
                    }

                    // Unrated and zero stars are one value in every catalog
                    // (each stores 0 for both), so the row shows stars or
                    // none. Editable where the track has a file on the
                    // stick: a click stages it (#105).
                    FactLabel {
                        visible: panel.canEditTrack || panel.shownRating > 0
                        text: "Rating"
                    }
                    RowLayout {
                        visible: panel.canEditTrack || panel.shownRating > 0
                        spacing: Theme.tightSpacing
                        Layout.alignment: Qt.AlignVCenter
                        TrackRatingEditor {
                            id: ratingEditor
                            objectName: "trackRatingEditor"
                            value: panel.shownRating > 0 ? panel.shownRating : -1
                            editable: panel.trackEditable
                            pending: panel.ratingPending
                            // Dimmed while the stick is read, and saying so:
                            // a quiet state, not a spinner.
                            opacity: panel.readingStick ? 0.5 : 1
                            HoverHandler { id: ratingHover }
                            ToolTip.visible: ratingHover.hovered && panel.readingStick
                            ToolTip.delay: 400
                            ToolTip.text: "Reading the stick"
                            onRatingPicked: (stars) => panel.trackEditController.setRating(panel.rekordboxPath,
                                panel.enginePath, panel.trackFilePath, panel.trackTitle, panel.trackRating, stars)
                        }
                        PendingMark {
                            objectName: "ratingPendingMark"
                            visible: panel.ratingPending
                            what: "rating"
                            onUndo: panel.trackEditController.unstageRating(panel.trackFilePath)
                        }
                    }
                    Item { visible: panel.ratingOnStick.length > 0 }
                    Label {
                        objectName: "ratingOnStick"
                        visible: panel.ratingOnStick.length > 0
                        text: panel.ratingOnStick
                        textFormat: Text.PlainText
                        color: Theme.warnText
                        font.pointSize: Theme.fontSmall
                        wrapMode: Text.WordWrap
                        Layout.fillWidth: true
                    }

                    FactLabel { visible: panel.trackPlayCount > 0; text: "Plays" }
                    FactValue { visible: panel.trackPlayCount > 0; text: panel.trackPlayCount }
                }
            }

            // The key beside the sleeve rather than in the facts: it is the
            // fact a DJ picks the next track by, and a label next to the
            // artwork is found at a glance.
            KeyBadge {
                id: trackKeyBadge
                objectName: "trackKeyBadge"
                visible: panel.trackKey.length > 0
                Layout.alignment: Qt.AlignTop | Qt.AlignRight
                keyName: panel.trackKey
                notation: panel.keyNotation
            }

            Item {
                id: artwork
                objectName: "trackArtwork"
                // 1.6x the original 96: big enough to recognise a sleeve
                // at a glance, which is what artwork is for here.
                // Less in a narrow pane: a row wider than the pane took
                // everything in it over the edge (#616).
                readonly property real side: Math.max(48, Math.min(154, trackRow.parent.width - trackNames.Layout.minimumWidth
                    - trackRow.spacing - (trackKeyBadge.visible ? trackKeyBadge.implicitWidth + trackRow.spacing : 0)))
                Layout.preferredWidth: side
                Layout.preferredHeight: side
                Layout.alignment: Qt.AlignTop | Qt.AlignRight
                // The ring above carries the cover while it is showing.
                // Shown only once a cover has loaded: art the catalog
                // names but the stick does not have is no art, as it was
                // when the readers still looked for the file.
                visible: artworkImage.showing.length > 0 && !ringRow.showsRing

                // Only a track with a local file can play: a streaming
                // row's path names a cache on another machine, so it gets
                // no play button rather than one that fails.
                readonly property bool playable: panel.trackFilePath.length > 0
                    && panel.trackStreamingSource.length === 0

                ArtworkImage {
                    id: artworkImage
                    objectName: "trackArtworkImage"
                    anchors.fill: parent
                    // Assigned straight through: ArtworkPathRole already
                    // comes back as a file:// URL (toLocalFileUrl in
                    // scan_controller.cpp), so prefixing it again gave
                    // "file://file:///..." and an image that silently did
                    // not load.
                    source: panel.trackArtworkPath
                    fallbackSource: panel.trackFallbackArtworkPath
                    fillMode: Image.PreserveAspectCrop
                    // Decoded at twice the display size, so it stays
                    // sharp on a hidpi screen without holding a
                    // full-resolution sleeve in memory.
                    sourceSize: Qt.size(308, 308)
                    // Synchronous: one small image, and loading it in the
                    // background made it pop in a frame or two after the
                    // rest of the panel. It also made the panel
                    // unscreenshotable, since a grab right after
                    // showFor() caught it before the image arrived.
                    asynchronous: false
                    smooth: true
                }

                // Fades rather than snaps: the sleeve is the thing being
                // looked at, and a control appearing over it instantly
                // reads as the image itself changing.
                Rectangle {
                    anchors.fill: parent
                    color: "#80000000"
                    // The cover's own corners.
                    radius: artworkImage.radius
                    opacity: artworkHover.hovered && artwork.playable ? 1 : 0
                    visible: opacity > 0
                    Behavior on opacity { NumberAnimation { duration: 120 } }

                    Label {
                        textFormat: Text.PlainText
                        anchors.centerIn: parent
                        text: "\u25b6"
                        color: "white"
                        font.pointSize: Theme.fontLarge * 1.6
                    }
                }

                HoverHandler { id: artworkHover }

                MouseArea {
                    anchors.fill: parent
                    enabled: artwork.playable
                    cursorShape: artwork.playable ? Qt.PointingHandCursor : Qt.ArrowCursor
                    onClicked: panel.playbackController.load(panel.trackFormat, panel.trackLibraryPath,
                        panel.trackSourceId, panel.trackFilePath, panel.trackTitle, panel.trackArtist,
                        panel.trackArtworkPath, panel.trackCues, panel.trackFallbackArtworkPath)
                }
            }
        }

        // rekordbox's My Tags, by category, to read and to go by: Seabass
        // changes none. Nothing for a track without any, as with an album.
        ColumnLayout {
            objectName: "trackMyTags"
            visible: panel.trackMyTags.state === "read" || panel.trackMyTags.state === "unread"
            Layout.fillWidth: true
            spacing: Theme.tightSpacing
            Label { textFormat: Text.PlainText; text: "My Tags"; color: Theme.textMuted }
            Repeater {
                model: panel.trackMyTags.categories
                delegate: ColumnLayout {
                    id: tagCategory
                    required property var modelData
                    objectName: "trackMyTagCategory"
                    Layout.fillWidth: true
                    spacing: 2
                    Label {
                        textFormat: Text.PlainText
                        objectName: "trackMyTagCategoryName"
                        text: tagCategory.modelData.name
                        color: Theme.textMuted
                        font.pointSize: Theme.fontSmall
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                    Flow {
                        Layout.fillWidth: true
                        spacing: Theme.tightSpacing
                        Repeater {
                            model: tagCategory.modelData.tags
                            delegate: MyTagChip {
                                required property var modelData
                                objectName: "trackMyTag"
                                name: modelData.name
                                onClicked: panel.myTagPicked(modelData.key)
                            }
                        }
                    }
                }
            }
            // Never taken for a track without tags.
            Label {
                textFormat: Text.PlainText
                objectName: "trackMyTagsUnread"
                visible: panel.trackMyTags.state === "unread"
                text: panel.trackMyTags.categories.length > 0 ? qsTr("Its other tags could not be read.")
                                                              : qsTr("Could not be read.")
                color: Theme.textMuted
                font.pointSize: Theme.fontSmall
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
        }

        // The DJ's own words about the track, so it wraps rather than
        // being squeezed into the grid above. Editable in place (#105).
        component PendingMark: RowLayout {
            id: mark
            property string what: ""
            signal undo()
            spacing: 0
            Label {
                textFormat: Text.PlainText
                text: "Unsaved"
                color: Theme.warnText
                font.pointSize: Theme.fontSmall
            }
            IconToolButton {
                objectName: mark.objectName + "Undo"
                text: "Undo the " + mark.what + " change"
                Accessible.name: text
                iconName: "edit-undo"
                iconSize: Theme.scaled(16)
                iconColor: Theme.textMuted
                onClicked: mark.undo()
            }
        }
        ColumnLayout {
            visible: (panel.canEditTrack && panel.commentEditingEnabled) || panel.shownComment.length > 0
            Layout.fillWidth: true
            spacing: 2
            RowLayout {
                spacing: Theme.tightSpacing
                Label { textFormat: Text.PlainText; text: "Comment"; color: Theme.textMuted }
                PendingMark {
                    objectName: "commentPendingMark"
                    visible: panel.commentPending
                    what: "comment"
                    onUndo: panel.trackEditController.unstageComment(panel.trackFilePath)
                }
            }
            Label {
                objectName: "commentOnStick"
                visible: panel.commentOnStick.length > 0
                text: panel.commentOnStick
                textFormat: Text.PlainText
                color: Theme.warnText
                font.pointSize: Theme.fontSmall
                wrapMode: Text.Wrap
                Layout.fillWidth: true
            }
            TrackCommentEditor {
                id: commentEditor
                objectName: "trackCommentEditor"
                Layout.fillWidth: true
                text: panel.shownComment
                pending: panel.commentPending
                editable: panel.canEditTrack && panel.commentEditingEnabled
                limit: panel.commentLimit
                target: ({filePath: panel.trackFilePath, title: panel.trackTitle, original: panel.trackComment,
                          rekordboxPath: panel.rekordboxPath, enginePath: panel.enginePath})
                commitFn: (text, target) => panel.trackEditController.setComment(target.rekordboxPath,
                    target.enginePath, target.filePath, target.title, target.original, text)
                reasonFn: () => panel.trackEditController.lastRefusal()
            }
        }
        // What the edits say about this track, for every track that can be
        // edited, outside the comment block: that block is shown only for
        // a comment, while these answer for the rating too.
        ColumnLayout {
            objectName: "trackEditNotes"
            visible: panel.canEditTrack
                || (panel.trackEditController !== null && panel.trackEditController.errorMessage.length > 0)
            Layout.fillWidth: true
            spacing: 2
            // Why this track's rating and comment cannot be changed here.
            Label {
                textFormat: Text.PlainText
                objectName: "trackEditRefusal"
                visible: panel.canEditTrack && panel.commentLimit.refusal.length > 0
                    && (panel.commentLimit.known === true || panel.commentLimit.failed === true)
                text: panel.commentLimit.failed === true ? panel.commentLimit.refusal
                    : "Not editable here: " + panel.commentLimit.refusal + "."
                color: Theme.textMuted
                font.pointSize: Theme.fontSmall
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
            // A genre Seabass cannot read (#370): why, and what to do. Not
            // "no genre", and not offered for editing.
            Label {
                textFormat: Text.PlainText
                objectName: "genreUnreadableNote"
                visible: panel.genreEditable && panel.commentLimit.known === true
                    && panel.commentLimit.genreReadable === false
                text: panel.commentLimit.genreUnreadable !== undefined ? panel.commentLimit.genreUnreadable : ""
                color: Theme.textMuted
                font.pointSize: Theme.fontSmall
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
            // A failed read is tried again on a save, a rescan or the stick
            // coming back, and here, when asked: never on every track shown.
            Button {
                objectName: "readStickAgainButton"
                visible: panel.canEditTrack && panel.commentLimit.failed === true
                text: "Read Again"
                onClicked: panel.trackEditController.invalidate()
            }
            Label {
                textFormat: Text.PlainText
                objectName: "trackEditError"
                visible: panel.trackEditController !== null && panel.trackEditController.errorMessage.length > 0
                text: panel.trackEditController !== null ? panel.trackEditController.errorMessage : ""
                color: Theme.danger
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
        }

        Label {
            textFormat: Text.PlainText
            visible: panel.trackStreamingSource.length > 0
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: "Streaming source: " + panel.trackStreamingSource
                + " - no local file; playback, merging, and adding cues aren't available for this track."
            color: Theme.textMuted
        }

        Label {
            textFormat: Text.PlainText
            objectName: "trackDamagedAudioNote"
            visible: text.length > 0
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: panel.damagedAudioView.remark || ""
            color: Theme.textMuted
            font.pointSize: Theme.fontSmall
        }

        WaveformView {
            id: waveformView
            objectName: "trackDetailPanelWaveform"
            Layout.fillWidth: true
            Layout.preferredHeight: 80
            // On the timeline of the grid drawn below: an Engine MP3's cues
            // are held on rekordbox's, its grid is on Engine's (#50).
            cueData: panel.playbackController.cuesOnGridTimeline(panel.trackFormat, panel.trackFilePath, panel.cuesWithPads)
            trackDurationMs: panel.trackDurationMs
            // The same read as the waveform's (one cache entry), only the
            // beats drawn at this width.
            beatsSelected: true
            // analysisRevision: asked again when a write ends.
            beatData: panel.trackSourceId.length > 0 && panel.playbackController.analysisRevision !== -1
                ? panel.playbackController.beatTicksFor(panel.trackFormat, panel.trackLibraryPath, panel.trackSourceId,
                                                        panel.trackDurationMs, width)
                : []
            progress: -1
            // Off with the rest of the feature: without this the waveform
            // still invites a click that now leads nowhere, which is
            // worse than a waveform that is plainly read-only.
            cueEditable: panel.addCueEnabled
            // A click opens the waveform zoomed in (#104), the track loaded
            // into the player: only for a track there is a file to play.
            // And only with a length: without one the waveform takes no
            // click at all (WaveformView's area is off), so a hand would
            // promise what the click cannot do.
            readonly property bool opensZoom: !panel.addCueEnabled && panel.trackStreamingSource.length === 0
                && panel.trackFilePath.length > 0 && waveformView.trackDurationMs > 0
            pointerShape: opensZoom ? Qt.PointingHandCursor : Qt.ArrowCursor
            gridStyle: "ruler"
            // Where the track's audio is damaged, from the stick's ledger
            // read the note above and the cover's patch read (#197); asked
            // again when that read is in or a save rewrote the ledger.
            readonly property var damageMarks: (DamagedAudioMarks.revision,
                DamagedAudioMarks.marksFor(panel.trackFormat || "", panel.trackLibraryPath || "",
                                            panel.trackFilePath || ""))
            damageRemark: waveformView.damageMarks.remark || ""
            damageAtMs: waveformView.damageMarks.damagedAtMs !== undefined ? waveformView.damageMarks.damagedAtMs : -1
            damageUnreadableFromMs: waveformView.damageMarks.unreadableFromMs !== undefined
                ? waveformView.damageMarks.unreadableFromMs : -1
            onPositionClicked: (ms) => {
                if (waveformView.opensZoom) {
                    const track = {format: panel.trackFormat, libraryPath: panel.trackLibraryPath,
                                   sourceId: panel.trackSourceId, filePath: panel.trackFilePath,
                                   title: panel.trackTitle, artist: panel.trackArtist,
                                   artworkPath: panel.trackArtworkPath, cues: panel.trackCues,
                                   fallbackArtworkPath: panel.trackFallbackArtworkPath};
                    panel.zoomTrack = track;
                    // Whether an original is kept for it, read off the GUI
                    // thread: the box offers it once the answer is in.
                    if (panel.offersOriginal) {
                        panel.originalAnalysisView.request(track.format, track.libraryPath, track.sourceId, track.filePath);
                    }
                    panel.readStick();
                    const pair = panel.stickPairId(track);
                    if (pair.length > 0) {
                        // In both libraries: the box offers rekordbox, Engine or both.
                        stickZoomSides.open(pair, track.format);
                    } else {
                        zoomPopup.openFor(track);
                        // The stick not read yet: the box comes when it is.
                        panel.adoptStick();
                    }
                    return;
                }
                if (!panel.addCueEnabled || panel.trackStreamingSource.length > 0) {
                    return;
                }
                panel.pendingPositionMs = ms;
                panel.pendingLoopEndMs = -1;
            }
            onLoopRangeSelected: (startMs, endMs) => {
                if (!panel.addCueEnabled || panel.trackStreamingSource.length > 0) {
                    return;
                }
                panel.pendingPositionMs = startMs;
                panel.pendingLoopEndMs = endMs;
                // Loops always need a hot slot -- see the
                // combo's own visibility below.
                cueKindCombo.currentIndex = 0;
            }
            // The waveform's file is damaged (#366): the badge on the
            // waveform, but only where none is drawn, so a track with a
            // waveform never starts a check.
            DamagedWaveformBadge {
                objectName: "trackDetailDamagedWaveformBadge"
                anchors.right: parent.right
                anchors.top: parent.top
                damageState: {
                    DamagedAnalysisMarks.revision;
                    return !waveformView.hasWaveform && panel.trackFilePath.length > 0
                        ? DamagedAnalysisMarks.stateFor(panel.trackFormat || "", panel.trackLibraryPath || "",
                                                       panel.trackFilePath)
                        : "";
                }
                filePath: panel.trackFilePath
                rekordboxPath: panel.rekordboxPath
                enginePath: panel.enginePath
                repairer: panel.repairer
                experimental: panel.appSettingsController !== null
                    && panel.appSettingsController.experimentalFeaturesEnabled === true
            }
        }

        WaveformZoomPopup {
            id: zoomPopup
            playbackController: panel.playbackController
            settings: panel.appSettingsController
            cuePads: panel.cuePadController
            // The stick's two libraries where the track is in both; else the
            // library's analysis now against the original kept (one pair of
            // sides at a time: Both stacks every side the box has).
            sides: stickZoomSides.zoomId.length > 0 ? panel.pairedSides : panel.zoomSides
            sidesToolTip: stickZoomSides.zoomId.length > 0
                ? "Show rekordbox's waveform and beat grid, Engine's, "
                  + (panel.zoomSides.length > 1 ? "the original one Seabass kept, " : "")
                  + "or both, one above the other"
                : "Show the analysis the library holds now, the original one Seabass kept before it "
                + "analysed the track again, or both, one above the other"
            onClosed: {
                panel.originalAnalysisView.release();
                stickZoomSides.close();
            }
        }
        StickZoomSides {
            id: stickZoomSides
            objectName: "trackDetailStickZoomSides"
            controller: panel.stick
            popup: zoomPopup
        }

        Label {
            textFormat: Text.PlainText
            visible: panel.addCueEnabled && panel.pendingPositionMs < 0
                && panel.trackStreamingSource.length === 0
            text: "Click the waveform above to add a cue there, or drag to add a loop."
            color: Theme.textMuted
            font.pointSize: Theme.fontSmall
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
        }

        // Position-only for now, no beatgrid snap, see
        // AddCueController's own class comment for why.
        ColumnLayout {
            visible: panel.addCueEnabled && panel.pendingPositionMs >= 0
            Layout.fillWidth: true
            spacing: 6

            // The title above its controls, and those onto more lines, where
            // the pane has no room for one (#616). Asked of the pane: the
            // form's own width comes while it is laid out, and columns that
            // change then are not laid out again.
            GridLayout {
                id: addCueRow
                readonly property bool fits: details.width >= addCueTitle.implicitWidth + addCueChoices.oneLineWidth
                    + columnSpacing
                Layout.fillWidth: true
                columns: fits ? 2 : 1
                columnSpacing: 8
                rowSpacing: Theme.tightSpacing
                Label {
                    id: addCueTitle
                    objectName: "addCueTitle"
                    textFormat: Text.PlainText
                    font.bold: true
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    text: panel.pendingLoopEndMs >= 0
                        ? "Add loop " + panel.formatDuration(panel.pendingPositionMs / 1000)
                            + " to " + panel.formatDuration(panel.pendingLoopEndMs / 1000)
                        : "Add cue at " + panel.formatDuration(panel.pendingPositionMs / 1000)
                }
                WrappingRow {
                    id: addCueChoices
                    Layout.fillWidth: !addCueRow.fits
                    Layout.preferredWidth: oneLineWidth
                    spacing: 8
                    // Loops always occupy a hot slot -- same
                    // constraint the hardware itself has, no
                    // memory-loop equivalent exists to offer here.
                    RowLayout {
                        visible: panel.pendingLoopEndMs < 0
                        spacing: 8
                        Label { textFormat: Text.PlainText; text: "Kind:" }
                        ComboBox {
                            id: cueKindCombo
                            objectName: "addCueKind"
                            model: ["Hot", "Memory"]
                            Layout.preferredWidth: Theme.scaled(110)
                        }
                    }
                    RowLayout {
                        visible: panel.pendingLoopEndMs >= 0 || cueKindCombo.currentIndex === 0
                        spacing: 8
                        Label { textFormat: Text.PlainText; text: "Slot:" }
                        SpinBox {
                            id: hotCueNumberSpin
                            objectName: "addCueSlot"
                            from: 1
                            to: 8
                            value: 1
                        }
                    }
                }
            }
            TextField {
                id: cueCommentField
                Layout.fillWidth: true
                placeholderText: "Comment (optional)"
            }
            Label {
                textFormat: Text.PlainText
                // AddCueController refuses this too (belt and
                // suspenders), but saying so up front skips a
                // pointless rescan-then-fail round trip -- see
                // AddCueController's own class comment for why
                // rekordbox/OneLibrary loop writes are refused
                // rather than silently downgraded to a point.
                visible: panel.pendingLoopEndMs >= 0 && panel.trackFormat !== "engine"
                text: "Hot loops can only be added to Engine tracks right now."
                color: Theme.danger
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
            Label {
                textFormat: Text.PlainText
                visible: addCueController.errorMessage.length > 0
                text: addCueController.errorMessage
                color: Theme.danger
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
            Label {
                textFormat: Text.PlainText
                visible: addCueController.statusMessage.length > 0
                text: addCueController.statusMessage
                color: Theme.good
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 8
                SeabassBusyIndicator {
                    visible: addCueController.busy
                    running: visible
                    implicitWidth: 20
                    implicitHeight: 20
                }
                Label {
                    textFormat: Text.PlainText
                    visible: addCueController.busy
                    text: "Adding..."
                    color: Theme.textMuted
                }
                Item { Layout.fillWidth: true }
                Button {
                    text: "Cancel"
                    enabled: !addCueController.busy
                    onClicked: {
                        panel.pendingPositionMs = -1;
                        panel.pendingLoopEndMs = -1;
                    }
                }
                Button {
                    objectName: "addCueButton"
                    text: panel.pendingLoopEndMs >= 0 ? "Add Loop" : "Add Cue"
                    enabled: !addCueController.busy
                        && !(panel.pendingLoopEndMs >= 0 && panel.trackFormat !== "engine")
                    onClicked: {
                        var isLoop = panel.pendingLoopEndMs >= 0;
                        var isHot = isLoop || cueKindCombo.currentIndex === 0;
                        addCueController.addCue(panel.trackFormat, panel.trackLibraryPath,
                            panel.trackSourceId, panel.cueTimelinePosition(panel.pendingPositionMs),
                            isHot ? "hot" : "memory", hotCueNumberSpin.value,
                            isLoop ? "#3daee9" : (isHot ? "#ffcc00" : "#00a5e3"), cueCommentField.text,
                            isLoop, isLoop ? panel.cueTimelinePosition(panel.pendingLoopEndMs) : 0,
                            panel.trackTitle, panel.trackFilePath,
                            !panel.trackCues.some((c) => c.kind === "hot" && c.hotCueNumber === hotCueNumberSpin.value));
                    }
                }
            }
        }

        // What this track has staged and not saved yet.
        ColumnLayout {
            objectName: "unsavedCues"
            visible: panel.pendingCues.length + panel.pendingPads.length + panel.padsLeftAlone.length > 0
            Layout.fillWidth: true
            spacing: 4
            Label {
                textFormat: Text.PlainText
                objectName: "unsavedCuesTitle"
                visible: panel.pendingCues.length + panel.pendingPads.length > 0
                text: "Unsaved on this track"
                font.bold: true
                color: Theme.warnText
                font.pointSize: Theme.fontSmall
            }
            Repeater {
                model: panel.pendingCues
                delegate: RowLayout {
                    id: pendingRow
                    required property var modelData
                    Layout.fillWidth: true
                    spacing: 8
                    Label {
                        textFormat: Text.PlainText
                        Layout.fillWidth: true
                        elide: Text.ElideRight
                        color: Theme.text
                        text: (pendingRow.modelData.isLoop ? "Hot loop " + pendingRow.modelData.hotCueNumber
                            : pendingRow.modelData.kind === "hot" ? "Hot cue " + pendingRow.modelData.hotCueNumber
                            : "Memory cue")
                            + " at " + panel.formatDuration(pendingRow.modelData.positionMs / 1000)
                    }
                    ToolButton {
                        text: "Take Back"
                        enabled: !addCueController.writing
                        onClicked: addCueController.unstage(pendingRow.modelData.changeId)
                    }
                }
            }
            Repeater {
                model: panel.pendingPads
                delegate: RowLayout {
                    id: padRow
                    required property var modelData
                    objectName: "unsavedPad" + padRow.modelData.pad
                    Layout.fillWidth: true
                    spacing: 8
                    Label {
                        objectName: "unsavedPadText"
                        Layout.fillWidth: true
                        wrapMode: Text.Wrap
                        textFormat: Text.PlainText
                        color: Theme.text
                        text: padRow.modelData.change
                    }
                    ToolButton {
                        objectName: "unsavedPadTakeBack"
                        text: "Take Back"
                        enabled: !addCueController.writing
                        onClicked: panel.cuePadController.takeBackOn(panel.trackFilePath, padRow.modelData.pad)
                    }
                }
            }
            Repeater {
                model: panel.padsLeftAlone
                delegate: Label {
                    required property string modelData
                    objectName: "padLeftAlone"
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    textFormat: Text.PlainText
                    color: Theme.textMuted
                    text: modelData
                }
            }
        }


        Label {
            textFormat: Text.PlainText
            text: "Playlists"
            font.bold: true
            color: Theme.textMuted
            font.pointSize: Theme.fontSmall
        }
        Label {
            textFormat: Text.PlainText
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: panel.trackPlaylistNames.length > 0
                ? panel.trackPlaylistNames.join("\n")
                : "Not in any playlist"
        }

        ColumnLayout {
            visible: panel.artistTracks.length > 0
            Layout.fillWidth: true
            spacing: 4

            Subtitle {
                objectName: "artistTracksHeading"
                text: panel.artistTrackCount === 1
                    ? "1 more track by " + panel.trackArtist
                    : panel.artistTrackCount + " more tracks by " + panel.trackArtist
                Layout.fillWidth: true
                elide: Text.ElideRight
            }

            // To read, not to click: the list behind the panel may be
            // filtered to a playlist or a search, so a click could not
            // promise to land on the track. Where it can be found is what
            // the tooltip says instead.
            Repeater {
                model: panel.artistTracks
                delegate: Item {
                    id: artistTrackRow
                    required property var modelData
                    objectName: "artistTrackRow"
                    Layout.fillWidth: true
                    implicitHeight: artistTrackContent.implicitHeight

                    readonly property var playlists: modelData.playlistNames || []
                    readonly property string tooltipText: playlists.length > 0
                        ? "In " + playlists.join(", ")
                        : "Not in any playlist"
                    HoverHandler { id: artistTrackHover }
                    // Its own ToolTip rather than the attached one: attached
                    // ToolTips share a single popup per window, so the key
                    // badge's tooltip inside the row took it over, and the
                    // playlists did not come back until the pointer left.
                    ToolTip {
                        objectName: "artistTrackTip"
                        visible: artistTrackHover.hovered
                        delay: 400
                        text: artistTrackRow.tooltipText
                    }

                    RowLayout {
                        id: artistTrackContent
                        anchors.left: parent.left
                        anchors.right: parent.right
                        spacing: 8
                        Rectangle {
                            Layout.preferredWidth: Theme.iconSizeSmall
                            Layout.preferredHeight: Theme.iconSizeSmall
                            color: Theme.surface
                            radius: Theme.coverRadius(Math.min(width, height))
                            ArtworkImage {
                                objectName: "artistTrackArtwork"
                                anchors.fill: parent
                                source: artistTrackRow.modelData.artworkPath || ""
                                fallbackSource: artistTrackRow.modelData.fallbackArtworkPath || ""
                                sourceSize: Qt.size(64, 64)
                                // In the background: one row per track by the
                                // artist, rebuilt on every track shown.
                                asynchronous: true
                            }
                        }
                        Label {
                            textFormat: Text.PlainText
                            text: artistTrackRow.modelData.title
                            Layout.fillWidth: true
                            elide: Text.ElideRight
                        }
                        KeyBadge {
                            visible: artistTrackRow.modelData.key.length > 0
                            keyName: artistTrackRow.modelData.key
                            notation: panel.keyNotation
                        }
                        // m:ss, to the second, like the track's own length.
                        Label {
                            textFormat: Text.PlainText
                            objectName: "artistTrackDuration"
                            visible: artistTrackRow.modelData.durationSeconds > 0
                            text: panel.formatDuration(artistTrackRow.modelData.durationSeconds)
                            color: Theme.textMuted
                            font.family: Theme.dataFamily
                        }
                    }
                }
            }

            Label {
                textFormat: Text.PlainText
                objectName: "artistTracksMore"
                readonly property int more: panel.artistTrackCount - panel.artistTracks.length
                visible: more > 0
                text: more === 1 ? "and 1 more" : "and " + more + " more"
                color: Theme.textMuted
                font.pointSize: Theme.fontSmall
            }
        }
    }
        }
    }
}
