// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Own Recordings made into a playlist: what is asked, refused and kept
// when a recording is added to the library. The row, the menu and the Save
// As FLAC form are in tst_OwnRecordings.qml (split 2026-12-20: one file of 60
// cases took 155 s to 315 s per style lane).
TestCase {
    id: testCase
    name: "OwnRecordingsPlaylist"
    width: 1100
    height: 700
    visible: true
    when: windowShown

    PlaybackController { id: realPlayback }
    AppSettingsController { id: realAppSettings }

    Component {
        id: pageComponent
        ScanPage {}
    }

    // 2026-11-20 10:00, and a day apart each.
    readonly property double day: 24 * 3600
    readonly property double base: 1795255200

    // A path with "/" for every separator, to compare two spellings of it.
    function slashes(path) {
        return String(path).replace(/\\/g, "/");
    }

    // A local file as a URL: "file:///C:/..." on Windows, where
    // "file://" + "C:/..." would name a host C (#214).
    function fileUrl(path) {
        return path.startsWith("/") ? "file://" + path : "file:///" + path;
    }

    function cleanup() {
        EditSessionRegistry.discardAll();
        realPlayback.stop();
        realAppSettings.experimentalFeaturesEnabled = false;
        realAppSettings.lastPlaylistName = "";
        catalogGate.restore();
        browseFixture.restore();
        stickFixture.setSavesFindTheStickTight(false);
    }

    // A stick in scratch with `recordings` ([{folder, name, seconds,
    // unfinished, at}]) in its recording folders; the library has three
    // tracks with files, in "Held Playlist" (and `extraPlaylist`).
    function makeStick(recordings) {
        const root = stickFixture.scratchDirectory();
        verify(root.length > 0);
        for (const r of recordings) {
            verify(browseFixture.writeRecording(root + "/" + r.folder + "/" + r.name, r.seconds, r.unfinished === true,
                                                r.at), r.name);
        }
        return root;
    }

    function makePage(root, experimental, extraPlaylist, keep) {
        realAppSettings.experimentalFeaturesEnabled = experimental;
        browseFixture.holdCues(3, false, true, "", extraPlaylist || "");
        browseFixture.releaseCues();
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: root + "/PIONEER", enginePath: root + "/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings,
            keepController: keep === undefined ? null : keep});
        verify(page !== null);
        const scan = findChild(page, "scanController");
        tryVerify(() => scan.playlistNames.indexOf("Held Playlist") >= 0 && !scan.busy && !scan.cuesPending, 10000);
        tryCompare(findChild(page, "trackListView"), "count", 3);
        return page;
    }

    // The listing has come back: every read the page started has returned
    // and been delivered.
    function settle(page) {
        verify(browseFixture.waitForScans());
        wait(50);
    }

    function sidebar(page) {
        return findChild(page, "playlistList");
    }

    // The sidebar's rows, in their order.
    function sidebarRows(page) {
        const list = sidebar(page);
        const rows = [];
        (function walk(item) {
            if (item.fixedKind !== undefined && item.acceptsFileDrop !== undefined && item.isView !== true) {
                rows.push(item);
            }
            for (let i = 0; i < item.children.length; ++i) {
                walk(item.children[i]);
            }
        })(list.contentItem);
        rows.sort((a, b) => a.index - b.index);
        return rows;
    }

    function sidebarNames(page) {
        return sidebarRows(page).map(r => r.name + (r.isFixed ? "(" + r.fixedKind + ")" : "")).join("|");
    }

    function recordingsRow(page) {
        return sidebarRows(page).find(r => r.fixedKind === "recordings") || null;
    }

    function titles(page) {
        const tracks = findChild(page, "scanController").tracks;
        const shown = [];
        for (let i = 0; i < tracks.trackCount(); ++i) {
            shown.push(tracks.trackAt(i).title);
        }
        return shown.join("|");
    }

    function trackRows(page) {
        const list = findChild(page, "trackListView");
        const rows = [];
        for (let i = 0; i < list.count; ++i) {
            const item = list.itemAtIndex(i);
            if (item !== null) {
                rows.push(item);
            }
        }
        return rows;
    }

    readonly property var threeRecordings: [
        {folder: "Sessions", name: "Session-0001.wav", seconds: 2, at: testCase.base},
        {folder: "Sessions", name: "Session-0002.wav", seconds: 3, at: testCase.base + 2 * testCase.day},
        {folder: "PIONEER REC", name: "REC001.WAV", seconds: 1, at: testCase.base + testCase.day},
    ]

    // A stick without recordings has no Own Recordings row: "All tracks"
    // alone above the playlists.
    Component {
        id: recordingsControllerComponent
        RecordingsController {}
    }

    Component {
        id: signalSpy
        SignalSpy {}
    }

    Component {
        id: fakeScanComponent
        QtObject {
            property var playlistNames: ["Peak"]
            property var playlistTrackCounts: ({"Peak": 2})
            property var playlistThumbnails: ({})
            property int totalTrackCount: 4
            property int importAwaitingReadCount: 0
            property int recordingCount: 5
            function playlistSummary(name) { return {}; }
        }
    }
    Component {
        id: realKeepComponent
        KeepRecordingController {}
    }

    function openRecordingMenu(page, title) {
        waitForRendering(page);
        const row = trackRows(page).find(r => r.title === title);
        verify(row !== undefined, title);
        const button = findChild(row, "trackRowMenuButton");
        verify(button.enabled, "a recording's menu button is enabled");
        // As a right click does: the button's column may be squeezed out
        // at this width under another style.
        page.openTrackMenu(row, row);
        const menu = findChild(page, "recordingMenu");
        tryCompare(menu, "opened", true);
        return menu;
    }

    Component {
        id: fakeKeepComponent
        QtObject {
            id: fakeKeep
            property bool available: true
            property string stickRoot: ""
            property int revision: 0
            property bool busy: false
            property bool cancelRequested: false
            property string currentStickRoot: ""
            property string currentRecording: ""
            property string currentFileName: ""
            property string currentFolder: ""
            property string progressStep: ""
            property double progress: 0
            // path -> outcome
            property var outcomes: ({})
            property var finished: []
            // What outcomeFor() was asked, without a change signal (a
            // binding asks it).
            property var asked: []
            function localPath(path) { return path; }
            function folderUrl(folder) { return "file://" + folder; }
            property string errorMessage: ""
            property string coverPath: ""
            property string coverPreview: ""
            property string coverError: ""
            property bool coverPreparing: false
            property int coverWidth: 0
            property int coverHeight: 0
            function fileNameFor(artist, title, folder) { return title + ".flac"; }
            function suggestionsFor(name, recorded) {
                return {artist: "", title: name, album: "", genre: "", year: 0, folder: "/home/dj/Kept"};
            }
            function pickCover(path) {}
            function textProblem(field, text) { return ""; }
            function yearProblem(year) { return ""; }
            function folderProblem(folder) { return ""; }
            function targetProblem(folder, artist, title) { return ""; }
            function canKeep(path) { return path.toLowerCase().endsWith(".wav"); }
            function outcomeFor(stick, path) {
                fakeKeep.asked.push(stick + "|" + path);
                return fakeKeep.outcomes[path] ?? ({});
            }
            // path -> the FLAC it was saved as, while there
            property var flacs: ({})
            function keptFlacFor(stick, path) { return fakeKeep.flacs[path] ?? ""; }
            // path -> true: a file is at its FLAC's path that is not the one saved
            property var changed: ({})
            function keptFlacChanged(stick, path) { return fakeKeep.changed[path] === true; }
            function runsFor(stick) { return fakeKeep.busy && fakeKeep.currentStickRoot === stick; }
            function runsElsewhere(stick) { return fakeKeep.busy && fakeKeep.currentStickRoot !== stick; }
            function queuedFor(stick) { return []; }
            function finishedJobsFor(stick) { return fakeKeep.finished; }
            function hasWorkFor(stick) { return fakeKeep.runsFor(stick); }
            function cancelFor(stick) {}
            function dismissFinishedFor(stick) { fakeKeep.finished = []; fakeKeep.revision++; }
            function showInFolder(path) {}
        }
    }

    Component {
        id: fakeImportComponent
        QtObject {
            property var calls: []
            property bool busy: false
            property string progressStep: ""
            property int progressDone: 0
            property int progressTotal: 0
            property string progressFile: ""
            property var progressFiles: []
            property real progressFraction: 0
            property bool progressPlanned: false
            property string errorMessage: ""
            property string errorSource: "import"
            property int pendingRevision: 0
            property var stagedImport: ({})
            property int stagedCount: 0
            property string stagedPlaylist: ""
            property bool stagedPlaylistIsNew: false
            property var lastResult: ({})
            property string reanalysingPlaylist: ""
            property var lastReanalysis: ({})
            property var cueReview: []
            property var cueReviewTooDifferent: []
            property int cueFollowThresholdMs: 10
            property bool saveWriting: false
            signal resultReady()
            signal tracksImported()
            signal reanalysisReady()
            signal moveCuesChanged(string changeId, bool move)
            function importFiles(rekordboxPath, enginePath, files, playlist, create, atIndex) {
                calls.push([files.map(f => f.toString()), playlist, create, atIndex]);
                return true;
            }
            function importMakingPlaylistWhereMissing(rekordboxPath, enginePath, files, playlist, atIndex) {
                calls.push([files.map(f => f.toString()), playlist, "where missing", atIndex]);
                return true;
            }
            function cancel() {}
            function releaseLanded() {}
            // The tracks the batch puts into "Own Recordings", and how
            // often it was taken back.
            property int importing: 0
            property int dropped: 0
            function dropStaged() {
                dropped++;
                importing = 0;
                pendingRevision++;
            }
            function trackCountChange(playlist) { return playlist === "Own Recordings" ? importing : 0; }
            function reanalysisCount(playlist) { return 0; }
            function fileDialogFilter() { return "*.wav"; }
            function suggestedPlaylistName(files) { return ""; }
        }
    }

    Component {
        id: fakePlaylistEditComponent
        QtObject {
            property var calls: []
            property int pendingRevision: 0
            property string errorMessage: ""
            property var newPlaylists: []
            property var pendingMoves: ({})
            property var pendingAdditions: ({})
            property string lastAddPlaylist: ""
            // The playlists staged to be deleted.
            property var deleted: []
            // Whether a library lacks the playlist a where-missing create
            // is asked for, so that it stages one.
            property bool lacking: true
            signal pendingChanged()
            signal stagedWithNote(string message)
            // Why the playlist may not be made where missing for adds
            // staged into it before: "" for none.
            property string partialWhy: ""
            function partialAdditionsRefusal(name) { return partialWhy; }
            function createPlaylist(rekordboxPath, enginePath, name) {
                calls.push(["create", name]);
                newPlaylists = newPlaylists.concat([name]);
                return true;
            }
            function createPlaylistWhereMissing(rekordboxPath, enginePath, name) {
                calls.push(["create where missing", name]);
                if (lacking) {
                    newPlaylists = newPlaylists.concat([name]);
                    pendingRevision++;
                }
                return true;
            }
            function dropNewPlaylist(name) {
                calls.push(["don't create", name]);
                newPlaylists = newPlaylists.filter(n => n !== name);
                pendingRevision++;
            }
            function keepPlaylist(name) {
                calls.push(["keep", name]);
                deleted = deleted.filter(n => n !== name);
                pendingRevision++;
            }
            function addToPlaylist(rekordboxPath, enginePath, playlist, filePath, title, toIndex, moveFrom) {
                calls.push(["add", playlist, filePath, toIndex]);
                return true;
            }
            // The one call for the row's playlist: its create where a
            // library lacks it comes with the add.
            function addToPlaylistMakingItWhereMissing(rekordboxPath, enginePath, playlist, filePath, title, toIndex,
                                                       moveFrom) {
                calls.push(["add where missing", playlist, filePath, toIndex]);
                if (lacking && newPlaylists.indexOf(playlist) < 0) {
                    newPlaylists = newPlaylists.concat([playlist]);
                }
                pendingRevision++;
                return true;
            }
            // The renames staged, from the stick's name to the new.
            property var pendingRenames: ({})
            // The new playlists made only where a library lacks them.
            property var madeWhereMissing: []
            function isMadeWhereMissing(name) { return madeWhereMissing.indexOf(name) >= 0; }
            function keepPlaylistName(name) {
                calls.push(["keep name", name]);
                const kept = {};
                for (const from of Object.keys(pendingRenames)) {
                    if (from !== name && pendingRenames[from] !== name) {
                        kept[from] = pendingRenames[from];
                    }
                }
                pendingRenames = kept;
                pendingRevision++;
            }
            function isNewPlaylistStaged(name) { return newPlaylists.indexOf(name) >= 0; }
            function isPlaylistStaged(name) { return deleted.indexOf(name) >= 0; }
            // ...and of those, the ones to go with their tracks.
            property var tracksDeleted: []
            function isTracksDeleteStaged(name) { return isPlaylistStaged(name) && tracksDeleted.indexOf(name) >= 0; }
            function isRemovalStaged() { return false; }
            function isAdditionStaged() { return false; }
            function isRenameStaged() { return false; }
            function isPlaylistEdited() { return false; }
            function trackCountChange() { return 0; }
        }
    }

    function ownRecordingsMenuTexts(page) {
        recordingsRow(page).contextRequested();
        const menu = findChild(page, "ownRecordingsMenu");
        if (!menu.visible) {
            return [];
        }
        tryCompare(menu, "opened", true);
        const texts = [];
        for (let i = 0; i < menu.count; ++i) {
            if (menu.itemAt(i).visible) {
                texts.push(menu.itemAt(i).text);
            }
        }
        return texts;
    }
    function closeOwnRecordingsMenu(page) {
        const menu = findChild(page, "ownRecordingsMenu");
        menu.close();
        tryCompare(menu, "visible", false);
    }
    function closeMessage(page) {
        const message = findChild(page, "playlistEditMessage");
        const said = message.headline;
        message.close();
        tryCompare(message, "visible", false);
        return said;
    }

    function modelState(scan) {
        let recordings = 0;
        const count = scan.tracks.trackCount();
        for (let i = 0; i < count; ++i) {
            recordings += scan.tracks.trackAt(i).recording ? 1 : 0;
        }
        return {count: count, recordings: recordings, shown: scan.recordingRowsShown};
    }
    function watchModel(scan) {
        const seen = [];
        const note = () => seen.push(modelState(scan));
        scan.tracks.modelReset.connect(note);
        scan.tracks.rowsInserted.connect(note);
        scan.tracks.rowsRemoved.connect(note);
        return {seen: seen, stop: () => {
            scan.tracks.modelReset.disconnect(note);
            scan.tracks.rowsInserted.disconnect(note);
            scan.tracks.rowsRemoved.disconnect(note);
        }};
    }

    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }
    Component {
        id: scanComponent
        ScanController {}
    }
    function playlistFiles(stick, format, playlist) {
        const scan = createTemporaryObject(scanComponent, testCase);
        scan.scan(format, format === "engine" ? stick + "/Engine Library" : stick + "/PIONEER",
                  format === "engine" ? stick + "/PIONEER" : "");
        tryVerify(() => !scan.busy && scan.tracks.trackCount() > 0, 60000, format + " is read");
        scan.filterByPlaylist(playlist);
        const files = [];
        for (let i = 0; i < scan.tracks.trackCount(); ++i) {
            files.push(scan.tracks.trackAt(i).filePath);
        }
        return files;
    }

    function saveStick(stick) {
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"));
        let summary = null;
        const done = result => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        return summary;
    }
    function addToLibrary(page, title) {
        const menu = openRecordingMenu(page, title);
        const add = findChild(menu, "addToLibraryItem");
        verify(add.enabled, add.text);
        add.triggered();
        menu.close();
        tryCompare(menu, "visible", false);
        const importer = page.trackImportController;
        tryCompare(importer, "busy", false, 120000);
        compare(importer.errorMessage, "");
        const dialog = findChild(page, "importResultDialog");
        tryCompare(dialog, "opened", true);
        dialog.close();
        tryCompare(dialog, "visible", false);
    }

    Component {
        id: realEditsComponent
        PlaylistEditController {
            onAdditionNeedsLibraries: (playlist, filePath) => addAnyway(playlist, filePath)
        }
    }
    function ownStick(planted) {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const picked = stickFixture.plantPlaylist(stick, "Picked", ["rekordbox", "onelibrary"], 1);
        compare(picked.length, 1);
        if (planted.length > 0) {
            compare(stickFixture.plantPlaylist(stick, "Own Recordings", planted, 0).length, 0);
        }
        const t = {stick: stick, pioneer: stick + "/PIONEER", engine: stick + "/Engine Library", file: picked[0]};
        t.session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(t.pioneer));
        verify(t.session !== null);
        return t;
    }
    function edited(edits, accepted) {
        if (!accepted) {
            return edits.errorMessage;
        }
        tryCompare(edits, "busy", false, 60000);
        return edits.errorMessage;
    }

    function playlistCount(stick, format, name) {
        return stickFixture.playlistsIn(stick, format).filter(n => n === name).length;
    }

    Component {
        id: droppingEditsComponent
        PlaylistEditController {
            onAdditionNeedsLibraries: (playlist, filePath) => dropAddition(playlist, filePath)
        }
    }
    Component {
        id: firstAskOnlyComponent
        PlaylistEditController {
            property int asks: 0
            onAdditionNeedsLibraries: (playlist, filePath) => {
                asks++;
                if (asks === 1) {
                    addAnyway(playlist, filePath);
                }
            }
        }
    }
    function test_aStagedDeleteIsTheRows() {
        const keep = createTemporaryObject(fakeKeepComponent, testCase);
        const page = makePage(makeStick(testCase.threeRecordings), false, "Own Recordings", keep);
        const scan = findChild(page, "scanController");
        const edits = createTemporaryObject(fakePlaylistEditComponent, testCase);
        page.playlistEditController = edits;
        const importer = createTemporaryObject(fakeImportComponent, testCase);
        page.trackImportController = importer;
        edits.deleted = ["Own Recordings"];
        edits.pendingRevision++;
        verify(sidebarRows(page).find(r => r.name === "Own Recordings").pendingDelete, "precondition: the ordinary row");

        realAppSettings.experimentalFeaturesEnabled = true;
        tryCompare(scan, "recordingCount", 3);
        const row = recordingsRow(page);
        verify(row !== null);
        compare(row.pendingDelete, true, "shown as a staged delete");
        compare(row.acceptsTrackDrop, false);
        compare(row.acceptsFileDrop, false);

        const drag = findChild(page, "trackDragItem");
        drag.filePath = "/nonexistent/HELD/Contents/held-1001.mp3";
        drag.title = "Held Track 1001";
        drag.addChosen("Own Recordings");
        compare(edits.calls.length, 0, "no add into a playlist about to be deleted");
        compare(closeMessage(page), "\"Own Recordings\" is to be deleted when you Save. Keep it first (the row's menu), "
                + "then add to it.");
        page.importFiles(["file:///home/dj/a.wav"], "Own Recordings", false, -1);
        compare(importer.calls.length, 0, "no import into it");
        verify(closeMessage(page).indexOf("is to be deleted when you Save") >= 0);

        page.showOwnRecordings();
        tryCompare(findChild(page, "trackListView"), "count", 6);
        const path = scan.tracks.trackAt(3).filePath;
        keep.outcomes = {[path]: {state: "kept", fileName: "Late Set.flac", folder: "/home/dj/Kept"}};
        keep.flacs = {[path]: "/home/dj/Kept/Late Set.flac"};
        keep.revision++;
        const menu = openRecordingMenu(page, "Session-0002.wav");
        const add = findChild(menu, "addToLibraryItem");
        compare(add.enabled, false);
        compare(add.text, "Add to the library (\"Own Recordings\" is to be deleted when you Save)");
        menu.close();
        tryCompare(menu, "visible", false);

        // Staged with its tracks, Keep says it takes both back.
        edits.tracksDeleted = ["Own Recordings"];
        edits.pendingRevision++;
        compare(JSON.stringify(ownRecordingsMenuTexts(page)), JSON.stringify(["Keep this playlist and its tracks"]));
        closeOwnRecordingsMenu(page);
        edits.tracksDeleted = [];
        edits.pendingRevision++;
        compare(JSON.stringify(ownRecordingsMenuTexts(page)), JSON.stringify(["Keep this playlist"]));
        findChild(page, "ownRecordingsKeepItem").triggered();
        closeOwnRecordingsMenu(page);
        compare(JSON.stringify(edits.calls[edits.calls.length - 1]), JSON.stringify(["keep", "Own Recordings"]));
        tryCompare(recordingsRow(page), "pendingDelete", false);
        verify(recordingsRow(page).acceptsFileDrop, "kept: it takes files again");
    }

    function test_theTrackMenuAddFollowsTheRowsRule() {
        for (const experimental of [true, false]) {
            const page = makePage(makeStick(testCase.threeRecordings), experimental, "Own Recordings");
            const edits = createTemporaryObject(fakePlaylistEditComponent, testCase);
            page.playlistEditController = edits;
            const importer = createTemporaryObject(fakeImportComponent, testCase);
            page.trackImportController = importer;
            waitForRendering(page);
            const menu = findChild(page, "trackMenu");
            const addFromMenu = playlist => {
                const row = trackRows(page)[0];
                page.openTrackMenu(row, row);
                tryCompare(menu, "opened", true);
                verify(menu.addTargets.indexOf(playlist) >= 0, JSON.stringify(menu.addTargets));
                const file = menu.filePath;
                menu.toggleAdd(playlist);
                menu.close();
                tryCompare(menu, "visible", false);
                return file;
            };
            const file = addFromMenu("Own Recordings");
            addFromMenu("Held Playlist");
            compare(JSON.stringify(edits.calls), JSON.stringify(
                [[experimental ? "add where missing" : "add", "Own Recordings", file, -1],
                 ["add", "Held Playlist", file, -1]]), experimental ? "Experimental on" : "Experimental off");
            if (experimental) {
                // Refused from the menu as from a drag: the playlist made by
                // the import that waits, or to be deleted.
                edits.calls = [];
                importer.stagedPlaylist = "Own Recordings";
                importer.stagedPlaylistIsNew = true;
                importer.pendingRevision++;
                addFromMenu("Own Recordings");
                compare(edits.calls.length, 0, "nothing beside the import's create");
                compare(closeMessage(page), "\"Own Recordings\" is made by the import waiting for Save. Save first, "
                        + "then add tracks to it.");
                importer.stagedPlaylistIsNew = false;
                importer.pendingRevision++;
                edits.deleted = ["Own Recordings"];
                edits.pendingRevision++;
                addFromMenu("Own Recordings");
                compare(edits.calls.length, 0, "nothing into a playlist about to be deleted");
                compare(closeMessage(page), "\"Own Recordings\" is to be deleted when you Save. Keep it first (the "
                        + "row's menu), then add to it.");
            }
            page.destroy();
            wait(0);
            browseFixture.restore();
        }
    }

    function test_aStagedRenameIsTheRows() {
        const keep = createTemporaryObject(fakeKeepComponent, testCase);
        const page = makePage(makeStick(testCase.threeRecordings), true, "", keep);
        const scan = findChild(page, "scanController");
        tryCompare(scan, "recordingCount", 3);
        const edits = createTemporaryObject(fakePlaylistEditComponent, testCase);
        page.playlistEditController = edits;
        const importer = createTemporaryObject(fakeImportComponent, testCase);
        page.trackImportController = importer;
        page.showOwnRecordings();
        tryCompare(findChild(page, "trackListView"), "count", 3);
        const path = scan.tracks.trackAt(0).filePath;
        keep.outcomes = {[path]: {state: "kept", fileName: "Late Set.flac", folder: "/home/dj/Kept"}};
        keep.flacs = {[path]: "/home/dj/Kept/Late Set.flac"};
        keep.revision++;
        const drag = findChild(page, "trackDragItem");
        drag.filePath = "/nonexistent/HELD/Contents/held-1001.mp3";
        drag.title = "Held Track 1001";
        for (const [from, to] of [["Own Recordings", "Old Sets"], ["Sets", "Own Recordings"]]) {
            edits.calls = [];
            edits.pendingRenames = {[from]: to};
            edits.pendingRevision++;
            const why = "\"" + from + "\" is to be renamed \"" + to + "\" when you Save. Keep its name first (the "
                + "row's menu), then add to it.";
            drag.addChosen("Own Recordings");
            compare(edits.calls.length, 0, "no track into it: " + from);
            compare(closeMessage(page), why);
            page.importFiles(["file:///home/dj/a.wav"], "Own Recordings", false, -1);
            compare(importer.calls.length, 0, "no files into it: " + from);
            compare(closeMessage(page), why);
            const menu = openRecordingMenu(page, "Session-0002.wav");
            const add = findChild(menu, "addToLibraryItem");
            compare(add.enabled, false);
            compare(add.text, "Add to the library (\"Own Recordings\" is to be renamed when you Save)");
            menu.close();
            tryCompare(menu, "visible", false);

            compare(JSON.stringify(ownRecordingsMenuTexts(page)), JSON.stringify(["Keep the name \"" + from + "\""]));
            findChild(page, "ownRecordingsKeepNameItem").triggered();
            closeOwnRecordingsMenu(page);
            compare(JSON.stringify(edits.calls[edits.calls.length - 1]), JSON.stringify(["keep name", "Own Recordings"]));
            const again = openRecordingMenu(page, "Session-0002.wav");
            compare(findChild(again, "addToLibraryItem").enabled, true, "the name kept: Add to the library again");
            again.close();
            tryCompare(again, "visible", false);
        }
    }

    function test_theRowTakesBackTheImport() {
        const page = makePage(makeStick(testCase.threeRecordings), true, "");
        tryCompare(findChild(page, "scanController"), "recordingCount", 3);
        const importer = createTemporaryObject(fakeImportComponent, testCase);
        page.trackImportController = importer;
        compare(JSON.stringify(ownRecordingsMenuTexts(page)), "[]", "nothing waits: no menu");
        importer.importing = 2;
        importer.pendingRevision++;
        compare(JSON.stringify(ownRecordingsMenuTexts(page)), JSON.stringify(["Don't import the 2 tracks"]));
        findChild(page, "ownRecordingsDontImportItem").triggered();
        closeOwnRecordingsMenu(page);
        compare(importer.dropped, 1, "the batch taken back");
        compare(JSON.stringify(ownRecordingsMenuTexts(page)), "[]", "taken back: nothing waits");
    }

    function test_aNewPlaylistTheStickListsIsOneRowOnlyWhenMadeWhereMissing() {
        const page = makePage(makeStick(testCase.threeRecordings), false, "Own Recordings");
        const edits = createTemporaryObject(fakePlaylistEditComponent, testCase);
        page.playlistEditController = edits;
        edits.newPlaylists = ["Own Recordings"];
        edits.pendingRevision++;
        const rowsOf = () => sidebarRows(page).filter(r => r.name === "Own Recordings");
        tryCompare(rowsOf(), "length", 2);
        // As before Own Recordings: both rows are the staged create's.
        compare(JSON.stringify(rowsOf().map(r => r.pendingNew)), JSON.stringify([true, true]), "an ordinary one");
        edits.madeWhereMissing = ["Own Recordings"];
        edits.pendingRevision++;
        tryVerify(() => rowsOf().length === 1, 5000, "made where missing: once");
        compare(rowsOf()[0].pendingNew, false, "as the stick's");
    }

    function test_theRecordingCountComesWithItsRows() {
        const page = makePage(makeStick(testCase.threeRecordings), true, "Own Recordings");
        const scan = findChild(page, "scanController");
        tryCompare(scan, "recordingCount", 3);
        page.showOwnRecordings();
        tryCompare(findChild(page, "trackListView"), "count", 6);
        const watch = watchModel(scan);
        const search = findChild(page, "searchField");
        for (const [text, rows] of [["REC", 1], ["1001", 1], ["", 6], ["Session", 2], ["", 6]]) {
            search.text = text;
            tryCompare(findChild(page, "trackListView"), "count", rows, 5000, text);
        }
        watch.stop();
        verify(watch.seen.length >= 4, "the rows changed: " + watch.seen.length);
        const mixed = watch.seen.filter(state => state.recordings !== state.shown);
        compare(JSON.stringify(mixed), "[]", "every state with its own count");
        compare(modelState(scan).shown, 3);
    }

    function test_experimentalOffLeavesTheRecordingsAtOnce() {
        const page = makePage(makeStick(testCase.threeRecordings), true, "Own Recordings");
        const scan = findChild(page, "scanController");
        tryCompare(scan, "recordingCount", 3);
        page.showOwnRecordings();
        tryCompare(findChild(page, "trackListView"), "count", 6);
        const watch = watchModel(scan);
        realAppSettings.experimentalFeaturesEnabled = false;
        tryCompare(findChild(page, "trackListView"), "count", 3);
        compare(titles(page), "Held Track 1000|Held Track 1001|Held Track 1002");
        watch.stop();
        verify(watch.seen.length > 0, "the rows changed");
        const wrong = watch.seen.filter(state => state.count - state.recordings === 0);
        compare(JSON.stringify(wrong), "[]", "the playlist's tracks in every state on the way");

        // Whichever the page's bindings hear first: the controller told
        // there is no playlist to show the recordings with, while they are
        // still listed, leaves their view in that step.
        realAppSettings.experimentalFeaturesEnabled = true;
        tryCompare(scan, "recordingCount", 3);
        page.showOwnRecordings();
        tryCompare(findChild(page, "trackListView"), "count", 6);
        const direct = watchModel(scan);
        scan.recordingsPlaylist = "";
        direct.stop();
        compare(scan.showingRecordings, false, "left in the same step");
        compare(JSON.stringify(direct.seen.filter(state => state.count - state.recordings === 0)), "[]",
                "never the recordings alone");
        compare(titles(page), "Held Track 1000|Held Track 1001|Held Track 1002",
                "the playlist it showed them with");
    }

    function test_aSavedFlacAddedThroughSave() {
        realAppSettings.experimentalFeaturesEnabled = true;
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(browseFixture.writeRecording(stick + "/Sessions/Session-0009.wav", 3, false, testCase.base));
        const keep = createTemporaryObject(realKeepComponent, testCase);
        verify(keep.available);
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings, keepController: keep});
        const scan = findChild(page, "scanController");
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 60000, "the stick is read");
        tryCompare(scan, "recordingCount", 1, 10000);
        verify(scan.playlistNames.indexOf("Own Recordings") < 0, "precondition: no such playlist yet");
        page.showOwnRecordings();
        tryCompare(findChild(page, "trackListView"), "count", 1);
        const wav = scan.tracks.trackAt(0).filePath;

        // Saved as FLAC on "this computer", as the form starts it.
        keep.stickRoot = scan.recordingsRoot;
        const computer = stickFixture.scratchDirectory();
        const finished = signalSpy.createObject(testCase, {target: keep, signalName: "finished"});
        verify(keep.keep({wavPath: wav, recording: "Session-0009.wav", artist: "DJ Kelp", title: "Late Set",
                          album: "", genre: "", year: "", folder: computer, keepUnfinished: false}), keep.errorMessage);
        tryCompare(finished, "count", 1, 60000);
        compare(finished.signalArguments[0][0].state, "kept", JSON.stringify(finished.signalArguments[0][0]));
        finished.destroy();
        const flac = keep.keptFlacFor(scan.recordingsRoot, wav);
        verify(flac.endsWith(".flac"), flac);

        let menu = openRecordingMenu(page, "Session-0009.wav");
        const add = findChild(menu, "addToLibraryItem");
        verify(add.enabled, add.text);
        add.triggered();
        menu.close();
        const importer = page.trackImportController;
        tryCompare(importer, "busy", false, 120000);
        compare(importer.errorMessage, "");
        const dialog = findChild(page, "importResultDialog");
        tryCompare(dialog, "opened", true);
        dialog.close();
        compare(importer.stagedCount, 1);
        compare(importer.stagedPlaylist, "Own Recordings");
        compare(importer.stagedPlaylistIsNew, true);
        // Before Save: the staged track in the row, at the top, then the
        // recording; the row once in the sidebar, counting the new track.
        tryCompare(findChild(page, "trackListView"), "count", 2);
        compare(scan.tracks.trackAt(0).pendingImport, true, "the staged FLAC");
        compare(scan.tracks.trackAt(1).recording, true);
        compare(sidebar(page).model.filter(n => n === "Own Recordings").length, 1, "one row");
        compare(recordingsRow(page).countChange, 1);

        // Save, as the page's button does.
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"));
        let summary = null;
        const done = result => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));

        // Read again (the import asks for it): the playlist is on the
        // stick, the row its, with the FLAC and the WAV marked.
        tryVerify(() => !scan.busy && scan.playlistNames.indexOf("Own Recordings") >= 0, 60000, "read again");
        tryCompare(page, "showingRecordings", true);
        tryVerify(() => scan.tracks.trackCount() === 2 && scan.tracks.trackAt(1).recording
                  && scan.tracks.trackAt(1).recordingInLibraryAs.length > 0, 20000, "the WAV marked as in the library");
        const track = scan.tracks.trackAt(0);
        compare(track.recording, false);
        verify(track.filePath.endsWith(".flac"), track.filePath);
        compare(scan.tracks.trackAt(1).recordingInLibraryAs, track.title);
        compare(sidebarNames(page).split("|").filter(n => n.startsWith("Own Recordings")).length, 1, "still one row");
        compare(recordingsRow(page).count, 2);
        waitForRendering(page);
        const wavRow = trackRows(page)[1];
        compare(findChild(wavRow, "recordingBadge").children[0].text, "In the library as FLAC");
        compare(wavRow.ToolTip.text, page.recordingInLibraryText(track.title));
        menu = openRecordingMenu(page, "Session-0009.wav");
        compare(findChild(menu, "addToLibraryItem").enabled, false, "not a second time");
        compare(findChild(menu, "addToLibraryItem").text, "Add to the library (it is there as \"" + track.title + "\")");
        menu.close();
        tryCompare(menu, "visible", false);

        // The queue: the FLAC plays, and the WAV after it is not next.
        page.playRow(scan.tracks.trackAt(0));
        compare(realPlayback.currentQueueRow(), 0);
        compare(realPlayback.hasNext, false, "a recording is no row of the queue");
        page.trackPanelOpen = false;

        for (const format of ["rekordbox", "onelibrary", "engine"]) {
            compare(playlistCount(stick, format, "Own Recordings"), 1, format + " has the playlist, once");
            const files = playlistFiles(stick, format, "Own Recordings");
            compare(files.length, 1, format + ": " + files.join(", "));
            verify(files[0].endsWith(".flac"), format + ": " + files[0]);
        }
    }

    function test_addedRecordingsMakeThePlaylistWhereMissing_data() {
        return [
            {tag: "the library browsed has it", planted: ["rekordbox", "onelibrary"]},
            {tag: "only Engine DJ has it", planted: ["engine"]},
        ];
    }
    function test_addedRecordingsMakeThePlaylistWhereMissing(data) {
        realAppSettings.experimentalFeaturesEnabled = true;
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(browseFixture.writeRecording(stick + "/Sessions/Session-0011.wav", 2, false, testCase.base));
        verify(browseFixture.writeRecording(stick + "/Sessions/Session-0012.wav", 3, true, testCase.base + testCase.day));
        stickFixture.plantPlaylist(stick, "Own Recordings", data.planted, 0);
        for (const format of ["rekordbox", "onelibrary", "engine"]) {
            compare(stickFixture.playlistsIn(stick, format).indexOf("Own Recordings") >= 0,
                    data.planted.indexOf(format) >= 0, "precondition, " + format);
        }
        const keep = createTemporaryObject(realKeepComponent, testCase);
        verify(keep.available);
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings, keepController: keep});
        const scan = findChild(page, "scanController");
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 60000, "the stick is read");
        tryCompare(scan, "recordingCount", 2, 10000);
        page.showOwnRecordings();
        tryCompare(findChild(page, "trackListView"), "count", 2);
        compare(scan.tracks.trackAt(0).title, "Session-0012.wav");
        const unfinished = scan.tracks.trackAt(0).filePath;
        const finishedWav = scan.tracks.trackAt(1).filePath;

        // Both saved as FLAC, the unfinished one with the audio it holds.
        keep.stickRoot = scan.recordingsRoot;
        const computer = stickFixture.scratchDirectory();
        const ended = signalSpy.createObject(testCase, {target: keep, signalName: "finished"});
        verify(keep.keep({wavPath: finishedWav, recording: "Session-0011.wav", artist: "DJ Kelp", title: "First Set",
                          album: "", genre: "", year: "", folder: computer, keepUnfinished: false}), keep.errorMessage);
        verify(keep.keep({wavPath: unfinished, recording: "Session-0012.wav", artist: "DJ Kelp", title: "Second Set",
                          album: "", genre: "", year: "", folder: computer, keepUnfinished: true}), keep.errorMessage);
        tryCompare(ended, "count", 2, 60000);
        for (let i = 0; i < 2; ++i) {
            compare(ended.signalArguments[i][0].state, "kept", JSON.stringify(ended.signalArguments[i][0]));
        }
        ended.destroy();

        // The older first, then the newer: it goes on top of the waiting one.
        addToLibrary(page, "Session-0011.wav");
        const importer = page.trackImportController;
        compare(importer.stagedCount, 1);
        let menu = openRecordingMenu(page, "Session-0011.wav");
        compare(findChild(menu, "addToLibraryItem").enabled, false, "the FLAC waits already");
        compare(findChild(menu, "addToLibraryItem").text, "Add to the library (waits for Save)");
        menu.close();
        tryCompare(menu, "visible", false);
        addToLibrary(page, "Session-0012.wav");
        compare(importer.stagedCount, 2, "one batch");
        compare(importer.stagedPlaylist, "Own Recordings");
        const rows = importer.stagedImport.rows;
        compare(rows.length, 2);
        // The staged rows spell their files with "/", the kept FLAC as the
        // system does, with backslashes on Windows (#214).
        compare(slashes(rows[0].sourceFile), slashes(keep.keptFlacFor(scan.recordingsRoot, unfinished)),
                "the one added last on top");
        compare(slashes(rows[1].sourceFile), slashes(keep.keptFlacFor(scan.recordingsRoot, finishedWav)));

        const summary = saveStick(stick);
        compare(summary.error, "", JSON.stringify(summary));

        // Every library has the playlist, with both, the newest first.
        for (const format of ["rekordbox", "onelibrary", "engine"]) {
            compare(playlistCount(stick, format, "Own Recordings"), 1, format + " has the playlist, once");
            const files = playlistFiles(stick, format, "Own Recordings");
            compare(files.length, 2, format + ": " + files.join(", "));
            verify(files[0].indexOf("Second Set") >= 0 && files[0].endsWith(".flac"), format + ": " + files.join(", "));
            verify(files[1].indexOf("First Set") >= 0 && files[1].endsWith(".flac"), format + ": " + files.join(", "));
        }

        // Read again: both recordings are known as in the library, the
        // unfinished one too, and offer no second add.
        tryVerify(() => !scan.busy && scan.playlistNames.indexOf("Own Recordings") >= 0, 60000, "read again");
        tryCompare(page, "showingRecordings", true);
        tryVerify(() => scan.tracks.trackCount() === 4 && scan.tracks.trackAt(2).recording
                  && scan.tracks.trackAt(2).recordingInLibraryAs.length > 0
                  && scan.tracks.trackAt(3).recordingInLibraryAs.length > 0, 20000,
                  "both WAVs marked as in the library");
        compare(scan.tracks.trackAt(2).title, "Session-0012.wav");
        compare(scan.tracks.trackAt(2).recordingInLibraryAs, scan.tracks.trackAt(0).title, "the unfinished one's FLAC");
        compare(scan.tracks.trackAt(3).recordingInLibraryAs, scan.tracks.trackAt(1).title);
        menu = openRecordingMenu(page, "Session-0012.wav");
        compare(findChild(menu, "addToLibraryItem").enabled, false, "not a second time");
        menu.close();
        tryCompare(menu, "visible", false);
    }

    function test_aDraggedTrackMakesThePlaylistWhereMissing_data() {
        return [
            {tag: "the library browsed has it", planted: ["rekordbox", "onelibrary"]},
            {tag: "only Engine DJ has it", planted: ["engine"]},
        ];
    }
    function test_aDraggedTrackMakesThePlaylistWhereMissing(data) {
        realAppSettings.experimentalFeaturesEnabled = true;
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        verify(browseFixture.writeRecording(stick + "/Sessions/Session-0013.wav", 1, false, testCase.base));
        stickFixture.plantPlaylist(stick, "Own Recordings", data.planted, 0);
        for (const format of ["rekordbox", "onelibrary", "engine"]) {
            compare(stickFixture.playlistsIn(stick, format).indexOf("Own Recordings") >= 0,
                    data.planted.indexOf(format) >= 0, "precondition, " + format);
        }
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings});
        const scan = findChild(page, "scanController");
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 60000, "the stick is read");
        tryCompare(scan, "recordingCount", 1, 10000);

        // A track in every library: imported into none, and saved.
        const computer = stickFixture.scratchDirectory();
        verify(artworkFixture.writeNoiseWav(computer + "/dragged set.wav", 3, 0, 31));
        page.importFiles([fileUrl(computer + "/dragged set.wav")], "", false, -1);
        const importer = page.trackImportController;
        tryCompare(importer, "busy", false, 120000);
        compare(importer.errorMessage, "");
        const dialog = findChild(page, "importResultDialog");
        tryCompare(dialog, "opened", true);
        dialog.close();
        tryCompare(dialog, "visible", false);
        let summary = saveStick(stick);
        compare(summary.error, "", JSON.stringify(summary));
        const file = playlistFiles(stick, "engine", "").find(f => f.endsWith("dragged set.wav"));
        verify(file !== undefined, "Engine DJ lists the imported track");
        for (const format of ["rekordbox", "onelibrary"]) {
            verify(playlistFiles(stick, format, "").indexOf(file) >= 0, format + " lists it");
        }
        tryVerify(() => !scan.busy, 60000, "read again");
        verify(recordingsRow(page).acceptsTrackDrop);

        const drag = findChild(page, "trackDragItem");
        drag.filePath = file;
        drag.title = "Dragged Set";
        drag.addChosen("Own Recordings");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"));
        tryCompare(session, "pendingCount", 2, 30000);
        compare(findChild(page, "missingLibrariesDialog").opened, false, "every library has the track");
        compare(findChild(page, "playlistEditMessage").visible, false, "nothing refused");
        summary = saveStick(stick);
        compare(summary.error, "", JSON.stringify(summary));

        for (const format of ["rekordbox", "onelibrary", "engine"]) {
            compare(playlistCount(stick, format, "Own Recordings"), 1, format + " has the playlist, once");
            compare(JSON.stringify(playlistFiles(stick, format, "Own Recordings")), JSON.stringify([file]), format);
        }
    }

    function test_anAbsentLibraryIsNoUnreadableOne_data() {
        return [
            {tag: "Engine DJ only, an empty PIONEER folder", gone: ["export.pdb", "exportLibrary.db"], pioneer: true},
            {tag: "Engine DJ only, no rekordbox path", gone: ["export.pdb", "exportLibrary.db"], pioneer: false},
            {tag: "no OneLibrary", gone: ["exportLibrary.db"], pioneer: true},
        ];
    }
    function test_anAbsentLibraryIsNoUnreadableOne(data) {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        for (const name of data.gone) {
            for (const suffix of ["", "-wal", "-shm"]) {
                const file = stick + "/PIONEER/rekordbox/" + name + suffix;
                if (stickFixture.fileExists(file)) {
                    verify(browseFixture.removeFile(file), file);
                }
            }
            verify(!stickFixture.fileExists(stick + "/PIONEER/rekordbox/" + name), "precondition: " + name + " gone");
        }
        const pioneer = data.pioneer ? stick + "/PIONEER" : "";
        const engine = stick + "/Engine Library";
        const edits = createTemporaryObject(realEditsComponent, testCase);
        compare(edited(edits, edits.createPlaylist(pioneer, engine, "Fresh Picks")), "", "not refused");
        verify(edits.isNewPlaylistStaged("Fresh Picks"), "staged");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(data.pioneer ? pioneer
                                                                                                         : engine));
        verify(session !== null);
        compare(session.pendingCount, 1);
        edits.discardLeftOverEdits(pioneer, engine);
    }

    function test_theEditorMakesThePlaylistWhereMissing_data() {
        return [
            {tag: "missing in some", planted: ["rekordbox", "onelibrary"], creates: true, some: true},
            {tag: "missing in none", planted: ["rekordbox", "onelibrary", "engine"], creates: false, some: false},
            {tag: "missing in all", planted: [], creates: true, some: false},
            {tag: "in all by the restart", planted: ["rekordbox", "onelibrary"], creates: true, some: true,
             plantedMeanwhile: ["engine"]},
        ];
    }
    function test_theEditorMakesThePlaylistWhereMissing(data) {
        const t = ownStick(data.planted);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", t.file,
                                                                       "Picked")), "");
        compare(t.session.pendingCount, data.creates ? 2 : 1, JSON.stringify(t.session.pendingDescriptions));
        compare(edits.isNewPlaylistStaged("Own Recordings"), data.creates);
        compare(edits.isMadeWhereMissing("Own Recordings"), data.some);
        verify(edits.isAdditionStaged("Own Recordings", t.file));
        const descriptions = JSON.stringify(t.session.pendingDescriptions);

        // A restart: the controller gone without a discard, the session's
        // memory with it; the batch kept on this machine.
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        compare(t.session.pendingCount, 0);
        for (const library of data.plantedMeanwhile ?? []) {
            compare(stickFixture.plantPlaylist(t.stick, "Own Recordings", [library], 0).length, 0);
        }
        edits = createTemporaryObject(realEditsComponent, testCase);
        const kept = signalSpy.createObject(testCase, {target: edits, signalName: "leftOverEditsKept"});
        verify(edits.keepLeftOverEdits(t.pioneer, t.engine), edits.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const total = data.creates ? 2 : 1;
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([total, total]),
                "every edit kept: " + JSON.stringify(refusals));
        compare(edits.errorMessage, "");
        kept.destroy();
        if (data.plantedMeanwhile) {
            // Nothing to make any more: the add alone, into every library.
            compare(t.session.pendingCount, 1, JSON.stringify(t.session.pendingDescriptions));
            compare(edits.isNewPlaylistStaged("Own Recordings"), false);
        } else {
            compare(JSON.stringify(t.session.pendingDescriptions), descriptions, "the same batch");
        }
        verify(edits.isAdditionStaged("Own Recordings", t.file));

        // Saved: the playlist once in each library, the track in it where
        // the library has the track (both rekordbox libraries).
        const summary = saveStick(t.stick);
        compare(summary.error, "", JSON.stringify(summary));
        for (const format of ["rekordbox", "onelibrary", "engine"]) {
            compare(playlistCount(t.stick, format, "Own Recordings"), 1, format + " has the playlist once");
        }
        for (const format of ["rekordbox", "onelibrary"]) {
            compare(JSON.stringify(playlistFiles(t.stick, format, "Own Recordings")), JSON.stringify([t.file]), format);
        }
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    function test_anAddDroppedAtTheAskLeavesNoCreate() {
        const t = ownStick(["rekordbox", "onelibrary"]);
        const edits = createTemporaryObject(droppingEditsComponent, testCase);
        const asked = signalSpy.createObject(testCase, {target: edits, signalName: "additionNeedsLibraries"});
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", t.file,
                                                                       "Picked")), "");
        compare(asked.count, 1, "Engine DJ has no row for the track: asked");
        asked.destroy();
        compare(t.session.pendingCount, 0, "neither the add nor the create");
        compare(edits.isNewPlaylistStaged("Own Recordings"), false);
    }

    function test_aPipeInAPlaylistNameDoesNotKeepAnotherCreateAlive() {
        const t = ownStick(["rekordbox", "onelibrary"]);
        const edits = createTemporaryObject(firstAskOnlyComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        const asked = signalSpy.createObject(testCase, {target: edits, signalName: "additionNeedsLibraries"});

        // "X" made where missing, its add answered "add anyway".
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "X", t.file, "Picked")), "");
        compare(asked.count, 1);
        verify(edits.isNewPlaylistStaged("X"), "the create of X is staged with the answered add");
        compare(t.session.pendingCount, 2, "the create and the add");

        // An add to "X|Y", asked and left waiting.
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "X|Y", t.file, "Picked")), "");
        compare(asked.count, 2, "the second add is asked and left waiting");

        // Keeping the track out of "X" takes the create of "X" back: no
        // waiting add is for "X" itself, only for "X|Y".
        edits.keepOutOfPlaylist("X", t.file);
        compare(edits.isNewPlaylistStaged("X"), false, "the create of X goes with the add kept out of it");
        compare(t.session.pendingCount, 0, "nothing staged for X any more");
        asked.destroy();
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    function test_aPipeInAPlaylistNameIsSaidWhole() {
        const t = ownStick([]);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "X|Y", t.file, "Picked")), "");
        compare(t.session.pendingCount, 2, JSON.stringify(t.session.pendingDescriptions));
        const summary = saveStick(t.stick);
        compare(summary.error, "", JSON.stringify(summary));
        tryCompare(edits, "lastSavedSummary", "Playlist \"X|Y\" created, 1 track added", 10000);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    function test_theEditorRefusesWhatWouldSplitThePlaylist() {
        let t = ownStick(["rekordbox", "onelibrary"]);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", t.file,
                                                                       "Picked")), "");
        compare(t.session.pendingCount, 2);
        compare(edited(edits, edits.deletePlaylist(t.pioneer, t.engine, "Own Recordings")),
                "\"Own Recordings\" waits to be made by Save in the libraries that lack it. Save first, then delete it.");
        compare(edited(edits, edits.renamePlaylist(t.pioneer, t.engine, "Own Recordings", "Old Sets")),
                "\"Own Recordings\" is on the stick in rekordbox and OneLibrary, and waits to be made by Save in the "
                + "other libraries. Save first, then rename it.");
        compare(t.session.pendingCount, 2, "nothing staged by either");
        edits.dropNewPlaylist("Own Recordings");
        compare(t.session.pendingCount, 0, "the create taken back with its add");

        // A rename of it staged (as Experimental off allows), then an add.
        const renameWords = (from, to) => "\"" + from + "\" is to be renamed \"" + to + "\" when you Save. Keep its "
            + "name first (the row's menu), then add to it.";
        compare(edited(edits, edits.renamePlaylist(t.pioneer, t.engine, "Own Recordings", "Old Sets")), "");
        compare(t.session.pendingCount, 1);
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", t.file,
                                                                       "Picked")), renameWords("Own Recordings", "Old Sets"));
        compare(edited(edits, edits.createPlaylistWhereMissing(t.pioneer, t.engine, "Own Recordings")),
                renameWords("Own Recordings", "Old Sets"));
        compare(t.session.pendingCount, 1, "nothing beside the rename");
        edits.keepPlaylistName("Own Recordings");
        // A delete of it staged, then an add.
        compare(edited(edits, edits.deletePlaylist(t.pioneer, t.engine, "Own Recordings")), "");
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", t.file,
                                                                       "Picked")),
                "\"Own Recordings\" is to be deleted when you Save. Keep it first (the row's menu), then add to it.");
        compare(t.session.pendingCount, 1, "nothing beside the delete");
        edits.keepPlaylist("Own Recordings");
        compare(t.session.pendingCount, 0);
        EditSessionRegistry.discardAll();

        // On a stick without it: another playlist renamed to its name, and
        // the playlist made in every library, which renames as any new one.
        t = ownStick([]);
        compare(edited(edits, edits.renamePlaylist(t.pioneer, t.engine, "Picked", "Own Recordings")), "");
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", t.file,
                                                                       "Picked")), renameWords("Picked", "Own Recordings"));
        compare(t.session.pendingCount, 1, "nothing beside the rename");
        edits.keepPlaylistName("Own Recordings");
        compare(t.session.pendingCount, 0);
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", t.file,
                                                                       "Picked")), "");
        compare(t.session.pendingCount, 2);
        compare(edits.isMadeWhereMissing("Own Recordings"), false, "no library has it");
        compare(edited(edits, edits.renamePlaylist(t.pioneer, t.engine, "Own Recordings", "Fresh Sets")), "");
        compare(JSON.stringify(edits.newPlaylists), JSON.stringify(["Fresh Sets"]), "renamed in place");
        verify(edits.isAdditionStaged("Fresh Sets", t.file));
        compare(t.session.pendingCount, 2);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    function test_aFolderOfItsNameIsNotThePlaylist_data() {
        return [
            {tag: "a folder in rekordbox", planted: ["engine"], folder: "rekordbox",
             why: "\"Own Recordings\" is a folder in rekordbox, not a playlist, so it takes no tracks. Rename the "
                  + "folder first."},
            // Engine's only folder: a playlist holding others.
            {tag: "a folder in Engine DJ", planted: ["rekordbox", "onelibrary"], folder: "engine",
             why: "\"Own Recordings\" holds other playlists in Engine DJ, so it cannot be the playlist of your "
                  + "recordings. Move those playlists out of it, or rename it, in Engine DJ first."},
        ];
    }
    function test_aFolderOfItsNameIsNotThePlaylist(data) {
        realAppSettings.experimentalFeaturesEnabled = true;
        const t = ownStick(data.planted);
        verify(stickFixture.plantFolder(t.stick, "Own Recordings", data.folder));
        verify(browseFixture.writeRecording(t.stick + "/Sessions/Session-0014.wav", 1, false, testCase.base));
        const edits = createTemporaryObject(realEditsComponent, testCase);
        const why = data.why;
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", t.file,
                                                                       "Picked")), why);
        compare(edited(edits, edits.createPlaylistWhereMissing(t.pioneer, t.engine, "Own Recordings")), why);
        compare(t.session.pendingCount, 0, "nothing staged");

        if (data.folder === "rekordbox") {
            // Browsed in rekordbox: the row is the recordings alone.
            const page = createTemporaryObject(pageComponent, testCase, {
                width: 1100, height: 660, stickLabel: "TESTSTICK", rekordboxPath: t.pioneer, enginePath: t.engine,
                playbackController: realPlayback, appSettingsController: realAppSettings});
            const scan = findChild(page, "scanController");
            tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 60000, "the stick is read");
            tryCompare(scan, "recordingCount", 1, 10000);
            verify(scan.playlistNames.indexOf("Own Recordings") < 0, "the folder is no playlist of the list");
            const row = recordingsRow(page);
            compare(row.count, 1, "the recording alone");
            compare(row.hasSummary, false);
            page.showOwnRecordings();
            tryCompare(findChild(page, "trackListView"), "count", 1);
            compare(scan.tracks.trackAt(0).recording, true);
        }
    }

    function test_anEarlierAddKeepsItFromBeingMadeWhereMissing() {
        const t = ownStick(["rekordbox", "onelibrary"]);
        const files = stickFixture.plantPlaylist(t.stick, "Picked Two", ["rekordbox", "onelibrary"], 2);
        compare(files.length, 2);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        compare(edited(edits, edits.addToPlaylist(t.pioneer, t.engine, "Own Recordings", files[0], "First")), "");
        compare(t.session.pendingCount, 1, "the plain add, into rekordbox and OneLibrary");
        const why = "Tracks wait to be added to \"Own Recordings\" in the libraries that have it now only. Save them "
            + "first, then add to it.";
        compare(edits.partialAdditionsRefusal("Own Recordings"), why);
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", files[1],
                                                                       "Second")), why);
        compare(edited(edits, edits.createPlaylistWhereMissing(t.pioneer, t.engine, "Own Recordings")), why);
        compare(t.session.pendingCount, 1, "nothing beside the first add");
        compare(edits.isNewPlaylistStaged("Own Recordings"), false);

        edits.keepOutOfPlaylist("Own Recordings", files[0]);
        compare(edits.partialAdditionsRefusal("Own Recordings"), "", "taken back: nothing in the way");
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", files[1],
                                                                       "Second")), "");
        compare(t.session.pendingCount, 2, "made where missing, with the add");
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    function test_anEarlierAddKeepsTheRowsWaysShut() {
        const keep = createTemporaryObject(fakeKeepComponent, testCase);
        const page = makePage(makeStick(testCase.threeRecordings), true, "Own Recordings", keep);
        const scan = findChild(page, "scanController");
        tryCompare(scan, "recordingCount", 3);
        const edits = createTemporaryObject(fakePlaylistEditComponent, testCase);
        page.playlistEditController = edits;
        const importer = createTemporaryObject(fakeImportComponent, testCase);
        page.trackImportController = importer;
        edits.partialWhy = "Tracks wait to be added to \"Own Recordings\" in the libraries that have it now only. "
            + "Save them first, then add to it.";
        // A recording saved as FLAC, for Add to the library.
        page.showOwnRecordings();
        tryVerify(() => findChild(page, "trackListView").count >= 3);
        let path = "";
        for (let i = 0; i < scan.tracks.trackCount(); ++i) {
            const track = scan.tracks.trackAt(i);
            if (track.recording && track.filePath.endsWith("/Session-0002.wav")) {
                path = track.filePath;
            }
        }
        verify(path.length > 0, "the recording is listed");
        keep.outcomes = {[path]: {state: "kept", fileName: "Late Set.flac", folder: "/home/dj/Kept"}};
        keep.flacs = {[path]: "/home/dj/Kept/Late Set.flac"};
        keep.revision++;
        const menu = openRecordingMenu(page, "Session-0002.wav");
        const addItem = findChild(menu, "addToLibraryItem");
        compare(addItem.text, "Add to the library");
        addItem.triggered();
        menu.close();
        tryCompare(menu, "visible", false);
        compare(importer.calls.length, 0, "Add to the library imports nothing into it");
        compare(closeMessage(page), edits.partialWhy);
        const drag = findChild(page, "trackDragItem");
        drag.filePath = "/nonexistent/HELD/Contents/held-1001.mp3";
        drag.title = "Held Track 1001";
        drag.addChosen("Own Recordings");
        compare(edits.calls.length, 0, "no track into it");
        compare(closeMessage(page), edits.partialWhy);
        recordingsRow(page).filesDropped(["file:///home/dj/a.wav"]);
        compare(importer.calls.length, 0, "no files into it");
        compare(closeMessage(page), edits.partialWhy);
        edits.partialWhy = "";
        drag.addChosen("Own Recordings");
        compare(edits.calls.length, 1, "nothing waits: the row takes it");
    }

    function test_keepTheNameTakesTheRenameBack_data() {
        return [
            {tag: "from the row's name", planted: "Own Recordings", from: "Own Recordings", to: "Old Sets"},
            {tag: "to the row's name", planted: "Sets", from: "Sets", to: "Own Recordings"},
        ];
    }
    function test_keepTheNameTakesTheRenameBack(data) {
        realAppSettings.experimentalFeaturesEnabled = true;
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        compare(stickFixture.plantPlaylist(stick, data.planted, ["rekordbox", "onelibrary", "engine"], 0).length, 0);
        verify(browseFixture.writeRecording(stick + "/Sessions/Session-0017.wav", 1, false, testCase.base));
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 660, stickLabel: "TESTSTICK", rekordboxPath: pioneer, enginePath: engine,
            playbackController: realPlayback, appSettingsController: realAppSettings});
        const scan = findChild(page, "scanController");
        tryVerify(() => !scan.busy && scan.playlistNames.indexOf(data.planted) >= 0, 60000, "the stick is read");
        tryCompare(scan, "recordingCount", 1, 10000);
        const edits = page.playlistEditController;
        edits.discardLeftOverEdits(pioneer, engine);
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        compare(edited(edits, edits.renamePlaylist(pioneer, engine, data.from, data.to)), "");
        compare(session.pendingCount, 1, "the rename is staged");
        verify(edits.isRenameStaged("Own Recordings"));
        compare(JSON.stringify(ownRecordingsMenuTexts(page)), JSON.stringify(["Keep the name \"" + data.from + "\""]));
        findChild(page, "ownRecordingsKeepNameItem").triggered();
        closeOwnRecordingsMenu(page);
        compare(edits.isRenameStaged("Own Recordings"), false, "the rename is taken back");
        compare(JSON.stringify(edits.pendingRenames), "{}");
        compare(session.pendingCount, 0, "nothing of it stays staged: " + JSON.stringify(session.pendingDescriptions));
        compare(JSON.stringify(ownRecordingsMenuTexts(page)), "[]", "nothing waits: no menu");
        edits.discardLeftOverEdits(pioneer, engine);
    }

    function test_removingFromTheRowLeavesTheTrackInTheLibrary() {
        realAppSettings.experimentalFeaturesEnabled = true;
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        verify(browseFixture.writeRecording(stick + "/Sessions/Session-0010.wav", 1, false, testCase.base));
        const planted = stickFixture.plantPlaylist(stick, "Own Recordings", ["rekordbox", "onelibrary", "engine"], 2);
        compare(planted.length, 2, "the playlist is planted in every library");
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings});
        const scan = findChild(page, "scanController");
        tryVerify(() => !scan.busy && scan.playlistNames.indexOf("Own Recordings") >= 0, 60000, "the stick is read");
        tryCompare(scan, "recordingCount", 1, 10000);
        page.showOwnRecordings();
        tryCompare(findChild(page, "trackListView"), "count", 3);
        compare(scan.tracks.trackAt(2).recording, true);
        compare(findChild(page, "playlistDropGap").rowCount, 2, "the playlist's rows only");

        const removed = scan.tracks.trackAt(0).filePath;
        waitForRendering(page);
        page.openTrackMenu(trackRows(page)[0], trackRows(page)[0]);
        const menu = findChild(page, "trackMenu");
        tryCompare(menu, "opened", true);
        const item = findChild(menu, "removeFromPlaylistItem");
        verify(item.visible);
        compare(item.text, "Remove from \"Own Recordings\"");
        item.triggered();
        menu.close();
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"));
        tryCompare(session, "pendingCount", 1, 30000);
        let summary = null;
        const done = result => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));
        tryVerify(() => !scan.busy && scan.tracks.trackCount() === 2, 60000, "read again: one track and the recording");
        compare(page.showingRecordings, true);

        // The fixture's Engine library has none of these tracks: its
        // playlist is there, empty, and stays so.
        for (const format of ["rekordbox", "onelibrary"]) {
            const files = playlistFiles(stick, format, "Own Recordings");
            compare(files.length, 1, format + ": " + files.join(", "));
            verify(files.indexOf(removed) < 0, format);
            verify(playlistFiles(stick, format, "").indexOf(removed) >= 0, format + " still lists the track");
        }
        verify(stickFixture.playlistsIn(stick, "engine").indexOf("Own Recordings") >= 0, "Engine DJ keeps the playlist");
    }

    function test_noSaveAsFlacWhileADeleteRuns() {
        const keep = createTemporaryObject(realKeepComponent, testCase);
        const root = makeStick(testCase.threeRecordings);
        const page = makePage(root, true, "", keep);
        const scan = findChild(page, "scanController");
        tryCompare(scan, "recordingCount", 3);
        page.showOwnRecordings();
        tryCompare(findChild(page, "trackListView"), "count", 3);
        let menu = openRecordingMenu(page, "Session-0002.wav");
        verify(findChild(menu, "saveAsFlacItem").enabled);
        menu.close();
        tryCompare(menu, "visible", false);

        browseFixture.holdRecordingDeletes();
        const recordings = createTemporaryObject(recordingsControllerComponent, testCase, {keepController: keep});
        recordings.load("TESTSTICK", root + "/PIONEER", root + "/Engine Library");
        tryVerify(() => recordings.listed && !recordings.busy, 10000);
        recordings.setIncluded(recordings.rowOf(root + "/Sessions/Session-0001.wav"), true);
        recordings.deleteSelected();
        tryVerify(() => browseFixture.recordingDeletesWaiting() === 1, 10000, "the delete waits at its file");
        menu = openRecordingMenu(page, "Session-0002.wav");
        const item = findChild(menu, "saveAsFlacItem");
        compare(item.enabled, false, "not while the delete runs");
        compare(item.text, "Save as FLAC... (once the recordings being deleted are gone)");
        menu.close();
        tryCompare(menu, "visible", false);

        browseFixture.releaseRecordingDeletes();
        tryCompare(scan, "recordingCount", 2, 10000);
        menu = openRecordingMenu(page, "Session-0002.wav");
        tryCompare(findChild(menu, "saveAsFlacItem"), "enabled", true);
        compare(findChild(menu, "saveAsFlacItem").text, "Save as FLAC...");
        menu.close();
        tryCompare(menu, "visible", false);
    }

    function test_aSaveUnderWayShowsWithExperimentalOff() {
        const keep = createTemporaryObject(fakeKeepComponent, testCase);
        const page = makePage(makeStick(testCase.threeRecordings), false, "", keep);
        settle(page);
        const scan = findChild(page, "scanController");
        verify(scan.recordingsRoot.length > 0);
        const strip = findChild(page, "keepProgress");
        compare(strip.visible, false, "nothing runs");
        keep.busy = true;
        keep.currentStickRoot = scan.recordingsRoot;
        keep.currentRecording = "Session-0002.wav";
        keep.progressStep = "encoding";
        keep.progress = 0.2;
        keep.revision++;
        tryCompare(strip, "visible", true);
        compare(findChild(strip, "passiveProgressSummary").text, "Saving Session-0002.wav as FLAC: encoding, 20%");
        compare(sidebarNames(page), "All tracks(all)|Held Playlist", "no row");
        compare(scan.recordingCount, 0, "no recording listed");
        compare(titles(page), "Held Track 1000|Held Track 1001|Held Track 1002");
        keep.busy = false;
        keep.revision++;
        tryCompare(strip, "visible", false);
    }

    function test_theFormNeedsBrowsesStick() {
        const keep = createTemporaryObject(fakeKeepComponent, testCase);
        const page = makePage(makeStick(testCase.threeRecordings), true, "", keep);
        const scan = findChild(page, "scanController");
        tryCompare(scan, "recordingCount", 3);
        page.showOwnRecordings();
        tryCompare(findChild(page, "trackListView"), "count", 3);
        keep.stickRoot = "/elsewhere";
        findChild(page, "keepForm").stickRoot = "";
        const menu = openRecordingMenu(page, "Session-0002.wav");
        findChild(menu, "saveAsFlacItem").triggered();
        menu.close();
        wait(50);
        compare(findChild(page, "keepDialog").opened, false, "not opened");
        compare(keep.stickRoot, "/elsewhere", "nothing handed on");
        tryCompare(findChild(page, "playlistEditMessage"), "visible", true);
    }
}
