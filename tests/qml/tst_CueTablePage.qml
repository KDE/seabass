// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Library Health's "OneLibrary cue tables" page (#57), driven by a
// stand-in controller, and the real controller's staging across a rescan
// on a copy of the anonymized fixture.
TestCase {
    id: testCase
    name: "CueTablePage"
    width: 1000
    height: 800
    visible: true
    when: windowShown

    Component {
        id: controllerComponent
        QtObject {
            property bool busy: false
            property bool writing: false
            property bool canUndo: false
            property bool stickReadOnly: false
            property bool cueTablesChecked: true
            property string cueTablesError: ""
            property var cueTableRows: [
                {contentId: "392", title: "Alpha", artist: "Someone", filePath: "/S/Contents/a.mp3",
                 extra: "pad B at 1:07.751, pad E at 2:15.251",
                 fileCues: "pad A at 0:00.247, pad C at 0:01.188, pad D at 0:01.657, memory cue at 0:04.399", staged: false},
                {contentId: "17", title: "", artist: "", filePath: "/S/Contents/b.mp3",
                 extra: "pad A at 0:30.000", fileCues: "none", staged: false}]
            property int cueTableRowCount: cueTableRows.length
            property int cueTableStagedCount: 0
            property int cueTableLeftAloneCount: 0
            property var calls: []
            function restage(ids, on) {
                cueTableRows = cueTableRows.map(r => Object.assign({}, r, {staged: ids.indexOf(r.contentId) >= 0 ? on : r.staged}));
                cueTableStagedCount = cueTableRows.filter(r => r.staged).length;
            }
            function repairCueTables(ids) {
                calls.push("repair " + ids.join(","));
                restage(ids.length === 0 ? cueTableRows.map(r => r.contentId) : ids, true);
            }
            function unstageCueTable(id) {
                calls.push("unstage " + id);
                restage([id], false);
            }
            function unstageCueTables() {
                calls.push("unstage all");
                restage(cueTableRows.map(r => r.contentId), false);
            }
            property string errorMessage: ""
            property string statusMessage: ""
            property string scanningFormat: ""
            property int scanCurrent: 0
            property int scanTotal: 0
            property bool scanCancellable: false
            signal scanCancelled()
            function scan(a, b, c) {}
            function cancelScan() {}
            function undoLastOperation() {}
        }
    }

    Component {
        id: realControllerComponent
        LibraryConsistencyController {}
    }
    // The anonymized fixture spells its paths differently per library, so
    // most of its tracks are in OneLibrary alone, and an add asks first
    // (additionNeedsLibraries). The tests not about that answer "add
    // anyway", as someone would who knows; askingEditComponent does not.
    Component {
        id: playlistEditComponent
        PlaylistEditController {
            onAdditionNeedsLibraries: (playlist, filePath) => addAnyway(playlist, filePath)
        }
    }
    Component {
        id: askingEditComponent
        PlaylistEditController {}
    }
    Component {
        id: scanControllerComponent
        ScanController {}
    }

    // A file on the copied stick, spelled as the scan spells it: with the
    // platform's own separator, so with '\' on Windows. Built by joining
    // the copy's path and "/Contents/...", a file read C:\x\stick/Contents/...
    // there, matched no scanned row (C:\x\stick\Contents\...), and a test
    // that stopped on it left its edits staged for every test after it.
    function fileOnStick(t, relative) {
        const joined = t.stick + "/" + relative;
        return Qt.platform.os === "windows" ? joined.replace(/\//g, "\\") : joined;
    }

    // Whatever a test staged and did not get to save or discard, a failed
    // assertion included, is not handed to the next one.
    function cleanup() {
        EditSessionRegistry.discardAll();
    }

    // A real controller on a fresh copy of the fixture, scanned. `plant`
    // runs on the copy first.
    function scannedCopy(plant) {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const planted = plant ? plant(stick) : null;
        const controller = createTemporaryObject(realControllerComponent, testCase);
        const pioneer = stick + "/PIONEER";
        controller.scan(pioneer, stick + "/Engine Library");
        tryCompare(controller, "cueTablesChecked", true, 120000);
        tryCompare(controller, "busy", false, 120000);
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        return {stick: stick, pioneer: pioneer, controller: controller, session: session, planted: planted};
    }

    // A playlist edit is looked up on the stick off the GUI thread and
    // staged when that is done: whether it was, once it is.
    function edited(browse, accepted) {
        if (!accepted) {
            return false;
        }
        tryCompare(browse, "busy", false, 60000);
        return browse.errorMessage.length === 0;
    }

    function saveAndWait(session) {
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        return summary;
    }

    // tests/qml/ -> tests/fixtures/anonymized_library (see tst_JunkCuePage).
    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    Component {
        id: pageComponent
        CueTablePage {
            width: 980
            height: 760
            stickLabel: "TESTSTICK"
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER"
            enginePath: "/nonexistent/TESTSTICK/Engine Library"
        }
    }

    // Built from character codes, so this file holds no dash literal.
    function noDashes(text) {
        return text.indexOf(String.fromCharCode(0x2014)) < 0 && text.indexOf("-".repeat(2)) < 0;
    }

    function makePage(props) {
        const controller = createTemporaryObject(controllerComponent, testCase, props || {});
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        verify(page !== null);
        waitForRendering(page);
        return {page: page, controller: controller};
    }

    // Sixty tracks with a disagreeing cue table do not fit the page: the
    // list scrolls, with room under the last row for the floating Save
    // button, and the last row can be brought on screen.
    function test_aLongListOfRowsScrolls() {
        const many = [];
        for (let i = 0; i < 60; ++i) {
            many.push({contentId: String(1000 + i), title: "Track " + i, artist: "Someone",
                       filePath: "/S/Contents/t" + i + ".mp3", extra: "pad B at 1:07.751",
                       fileCues: "pad A at 0:00.247", staged: false});
        }
        const t = makePage({cueTableRows: many});
        const page = t.page;
        const view = findChild(page, "cueTableRowsView");
        verify(view !== null, "the list is a view");
        tryVerify(() => view.contentHeight > view.height, 5000, "more than fits");
        verify(view.interactive, "and so it scrolls");
        verify(page.saveClearance > 0);
        verify(view.bottomMargin >= page.saveClearance - 0.5, "room for the Save button under the last row");
        view.contentY = view.contentHeight + view.bottomMargin - view.height;
        const rows = findChild(page, "cueTableRows");
        const last = rows.itemAt(59);
        verify(last !== null);
        const bottom = last.mapToItem(view, 0, last.height).y;
        verify(bottom <= view.height + 0.5 && bottom > 0, "the last row is on screen at the end: " + bottom);
        verify(bottom <= view.height - page.saveClearance + 0.5, "and clear of the Save button: " + bottom);
    }

    function test_oneRowStagesThatRowAndUnstagesIt() {
        const t = makePage();
        const summary = findChild(t.page, "cueTableSummary");
        compare(summary.text, "2 tracks' OneLibrary cue table holds cues its analysis file does not.");
        verify(findChild(t.page, "cueTableExplanation").visible);
        compare(findChild(t.page, "extra_392").text, "Only in the table: pad B at 1:07.751, pad E at 2:15.251");
        // Looked up again after each press: a new list of rows makes new
        // delegates.
        compare(findChild(t.page, "repair_392").text, "Repair");
        findChild(t.page, "repair_392").clicked();
        compare(t.controller.calls[0], "repair 392", "only the row pressed is staged");
        tryCompare(findChild(t.page, "repair_392"), "text", "Unstage");
        compare(findChild(t.page, "repair_17").text, "Repair", "the other row stays as it was");
        compare(findChild(t.page, "repairAllButton").text, "Repair All");
        if (screenshotDir && screenshotDir.length > 0) {
            waitForRendering(t.page);
            grabImage(t.page).save(screenshotDir + "/cue-table-page.png");
        }
        findChild(t.page, "repair_392").clicked();
        compare(t.controller.calls[1], "unstage 392");
        tryCompare(findChild(t.page, "repair_392"), "text", "Repair");
        for (const label of [summary, findChild(t.page, "cueTableExplanation"), findChild(t.page, "extra_392")]) {
            verify(noDashes(label.text), "no dashes on screen");
        }
    }

    function test_repairAllStagesEveryRowAndUnstageAllTakesThemBack() {
        const t = makePage();
        const all = findChild(t.page, "repairAllButton");
        all.clicked();
        compare(t.controller.calls[0], "repair ", "an empty list means every listed row");
        compare(t.controller.cueTableStagedCount, 2);
        compare(all.text, "Unstage All");
        tryCompare(findChild(t.page, "repair_17"), "text", "Unstage");
        all.clicked();
        compare(t.controller.calls[1], "unstage all");
        compare(t.controller.cueTableStagedCount, 0);
    }

    function test_aReadOnlyStickOffersNoRepair() {
        const t = makePage({stickReadOnly: true});
        compare(findChild(t.page, "repairAllButton").enabled, false);
        compare(findChild(t.page, "repair_392").enabled, false);
    }

    function test_nothingListedSaysSo() {
        const t = makePage({cueTableRows: []});
        compare(findChild(t.page, "cueTableSummary").text,
                "No OneLibrary cue table on this stick holds cues its analysis file does not.");
        compare(findChild(t.page, "cueTableExplanation").visible, false);
        compare(findChild(t.page, "repairAllButton").visible, false);
    }

    function test_rowsLeftAloneAreCountedNotListed() {
        const t = makePage({cueTableLeftAloneCount: 3});
        const note = findChild(t.page, "cueTableLeftAlone");
        verify(note.visible);
        compare(note.text, "3 tracks are left alone: Seabass could not read the analysis file, or the table holds "
                + "cues of a kind Seabass does not know.");
        verify(noDashes(note.text), "no dashes on screen");
        verify(findChild(t.page, "repair_392") !== null && findChild(t.page, "repair_17") !== null,
               "only the listed rows have a button");
    }

    // The fixture's one damaged row, staged through Repair All, then a
    // rescan: the rows are read again, and a staged repair must not
    // outlive its row on screen (nor stay pending in the session).
    function test_aRescanLeavesNothingStagedWithoutARow() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const controller = createTemporaryObject(realControllerComponent, testCase);
        const pioneer = stick + "/PIONEER";
        controller.scan(pioneer, stick + "/Engine Library");
        tryCompare(controller, "cueTablesChecked", true, 120000);
        tryCompare(controller, "busy", false, 120000);
        compare(controller.cueTableRowCount, 1, "content_id 392 alone");
        compare(controller.cueTableRows[0].contentId, "392");
        compare(controller.cueTableRows[0].extra, "pad B at 1:07.751, pad E at 2:15.251");
        compare(controller.cueTableLeftAloneCount, 0);
        controller.repairCueTables([]);
        compare(controller.cueTableStagedCount, 1);
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        compare(session.pendingCount, 1, "one change for every staged row");
        controller.scan(pioneer, stick + "/Engine Library");
        compare(controller.cueTableStagedCount, 0, "nothing staged while no row is listed");
        compare(session.pendingCount, 0, "the change went with its rows");
        tryCompare(controller, "cueTablesChecked", true, 120000);
        tryCompare(controller, "busy", false, 120000);
        compare(controller.cueTableRowCount, 1);
        compare(controller.cueTableRows[0].staged, false);
        compare(controller.cueTableStagedCount, 0);
        compare(session.pendingCount, 0);

        // And through to the stick: staged again and saved, the save's
        // rescan lists nothing.
        controller.repairCueTables(["392"]);
        compare(session.pendingCount, 1);
        let summary = null;
        session.saveFinished.connect((result) => { summary = result; });
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        compare(summary.error, "", "the save wrote it: " + JSON.stringify(summary));
        tryVerify(() => !controller.busy && controller.cueTablesChecked, 300000, "the rescan finishes");
        compare(controller.cueTableRowCount, 0, "the repaired row is no longer listed");
        compare(controller.cueTableStagedCount, 0);
    }

    // While a save runs nothing staged moves: taking a row back is
    // refused and said, and a rescan asked for then leaves the staged
    // repair to the save, which writes it.
    function test_aSaveRunningKeepsWhatIsStaged() {
        const t = scannedCopy(null);
        t.controller.repairCueTables(["392"]);
        compare(t.session.pendingCount, 1);
        let summary = null;
        const done = (result) => { summary = result; };
        t.session.saveFinished.connect(done);
        t.session.save();
        verify(t.session.writing, "the save is running");
        t.controller.unstageCueTable("392");
        verify(t.controller.errorMessage.length > 0, "refused, and said");
        compare(t.controller.cueTableStagedCount, 1, "still staged");
        compare(t.session.pendingCount, 1);
        t.controller.scan(t.pioneer, t.stick + "/Engine Library");
        tryVerify(() => summary !== null, 120000, "the save finishes");
        t.session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.written, 1, "the staged repair was written: " + JSON.stringify(summary));
        tryVerify(() => !t.controller.busy && t.controller.cueTablesChecked, 300000, "the rescan finishes");
        compare(t.controller.cueTableRowCount, 0);
        compare(t.controller.cueTableStagedCount, 0);
        compare(t.session.pendingCount, 0);
    }

    // Another page's edit holds the session: staging is refused, nothing
    // is marked staged, and the page says why.
    function test_aRefusedStageMarksNothingAndSaysWhy() {
        const t = scannedCopy(null);
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        verify(edited(browse, browse.deletePlaylist(t.pioneer, t.stick + "/Engine Library", "Playlist 000")),
               "Browse stages a playlist deletion: " + browse.errorMessage);
        compare(t.session.pendingCount, 1);
        t.controller.repairCueTables(["392"]);
        compare(t.session.pendingCount, 1, "only Browse's change");
        compare(t.controller.cueTableStagedCount, 0);
        verify(t.controller.errorMessage.length > 0, "the page says the repair was not staged");
        browse.keepPlaylist("Playlist 000");
        compare(t.session.pendingCount, 0);
    }

    // Browse's "New Playlist..." and "Add to" with the real
    // controller: names it refuses; the one it takes is staged, and so is
    // a track added to it, which Browse's list shows in it, flagged, before
    // anything is written; Save makes both in every library on the copy
    // (so asking again is refused, naming them), and Browse lists the
    // playlist in each library, an empty one included.
    function test_aNewPlaylistAndItsTracksShowUntilSaveWritesThem() {
        const t = scannedCopy(null);
        const engine = t.stick + "/Engine Library";
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        verify(!edited(browse, browse.createPlaylist(t.pioneer, engine, "Playlist 000")), "a name the stick has");
        verify(browse.errorMessage.indexOf("already a playlist") >= 0, browse.errorMessage);
        verify(!edited(browse, browse.createPlaylist(t.pioneer, engine, "  ")), "no name");
        verify(!edited(browse, browse.createPlaylist(t.pioneer, engine, "AC/DC")), "a folder path");
        compare(t.session.pendingCount, 0);
        verify(edited(browse, browse.createPlaylist(t.pioneer, engine, "  Fresh Picks ")), browse.errorMessage);
        verify(!t.session.writing, "nothing written before Save");
        compare(JSON.stringify(browse.newPlaylists), JSON.stringify(["Fresh Picks"]), "trimmed");
        verify(browse.isNewPlaylistStaged("Fresh Picks"));
        verify(!edited(browse, browse.createPlaylist(t.pioneer, engine, "Fresh Picks")), "asked twice");
        verify(edited(browse, browse.createPlaylist(t.pioneer, engine, "Left Empty")), browse.errorMessage);

        // A track into it, shown there by Browse's list before Save.
        const scan = createTemporaryObject(scanControllerComponent, testCase);
        scan.scan("onelibrary", t.pioneer);
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 120000, "onelibrary scanned");
        scan.filterByPlaylist("Fresh Picks");
        compare(scan.tracks.trackCount(), 0, "nothing in it yet");
        const file = fileOnStick(t, "Contents/795079.mp3");
        // A playlist with tracks that does not hold the file yet.
        scan.filterByPlaylist("");
        let fileRow = null;
        for (let i = 0; i < scan.tracks.trackCount(); ++i) {
            if (scan.tracks.trackAt(i).filePath === file) {
                fileRow = scan.tracks.trackAt(i);
            }
        }
        verify(fileRow !== null, "OneLibrary has a row for " + file);
        const full = scan.playlistNames.filter(n => scan.playlistTrackCounts[n] > 0
                                                    && fileRow.playlistNames.indexOf(n) < 0)[0];
        verify(full !== undefined, JSON.stringify(scan.playlistTrackCounts));
        scan.filterByPlaylist(full);
        const inIt = scan.tracks.trackCount();
        verify(inIt > 0);
        verify(scan.tracks.trackAt(0).pendingAddition === false);
        verify(edited(browse, browse.addToPlaylist(t.pioneer, engine, "Fresh Picks", file, "A Track")), browse.errorMessage);
        verify(edited(browse, browse.addToPlaylist(t.pioneer, engine, full, file, "A Track")), browse.errorMessage);
        compare(browse.lastAddPlaylist, full);
        compare(createTemporaryObject(playlistEditComponent, testCase).lastAddPlaylist, full,
                "remembered by a fresh controller (a restart)");
        compare(t.session.pendingCount, 4);
        compare(browse.pendingAdditions["Fresh Picks"].join(), file);
        compare(browse.trackCountChange("Fresh Picks"), 1);
        verify(browse.isPlaylistEdited(full));
        verify(!browse.isPlaylistEdited("Left Empty"));
        const other = scan.playlistNames.filter(n => n !== full && scan.playlistTrackCounts[n] > 0)[0];
        scan.filterByPlaylist(other);
        const outFile = scan.tracks.trackAt(0).filePath;
        verify(edited(browse, browse.removeFromPlaylist(t.pioneer, engine, other, outFile, "Out")), browse.errorMessage);
        compare(browse.trackCountChange(other), -1, "one staged out");
        verify(browse.isPlaylistEdited(other));
        browse.keepInPlaylist(other, outFile);
        verify(!browse.isPlaylistEdited(other));
        compare(browse.trackCountChange(other), 0);
        scan.filterByPlaylist(full);
        compare(browse.pendingAdditions[full].join(), file);
        scan.setPendingEdits(browse.pendingAdditions, browse.pendingMoves);
        compare(scan.tracks.trackCount(), inIt + 1, "added at the end of " + full);
        const added = scan.tracks.trackAt(inIt);
        compare(added.filePath, file);
        verify(added.pendingAddition === true, "flagged");
        scan.filterByPlaylist("Fresh Picks");
        compare(scan.tracks.trackCount(), 1, "and shown in the new playlist");
        verify(scan.tracks.trackAt(0).pendingAddition === true);
        scan.filterByPlaylist("");
        verify(scan.tracks.trackCount() > 1);
        for (let i = 0; i < scan.tracks.trackCount(); ++i) {
            verify(scan.tracks.trackAt(i).pendingAddition === false, "no flag outside the playlist");
        }
        browse.keepOutOfPlaylist(full, file);
        scan.setPendingEdits(browse.pendingAdditions, browse.pendingMoves);
        scan.filterByPlaylist(full);
        compare(scan.tracks.trackCount(), inIt, "taken back");

        // A new playlist dropped takes the tracks staged into it along.
        // Asked back to back: the add waits for the create's turn, and
        // sees it staged.
        verify(browse.createPlaylist(t.pioneer, engine, "Gone Again"));
        verify(browse.addToPlaylist(t.pioneer, engine, "Gone Again", file, "A Track"));
        verify(browse.busy, "looked up off the GUI thread");
        verify(edited(browse, true), browse.errorMessage);
        compare(t.session.pendingCount, 5);
        browse.dropNewPlaylist("Gone Again");
        compare(t.session.pendingCount, 3, "the create and its add both gone");
        verify(!browse.isAdditionStaged("Gone Again", file));
        compare(Object.keys(browse.pendingAdditions).join(), "Fresh Picks");

        const summary = saveAndWait(t.session);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.written, 3, JSON.stringify(summary));
        compare(JSON.stringify(browse.pendingAdditions), "{}", "written, so no longer pending");
        compare(browse.lastSavedSummary, "2 playlists saved: 2 created, 1 track added");
        compare(browse.newPlaylists.length, 0);
        // The anonymized fixture spells its paths differently per library,
        // so only OneLibrary has a row for this file: the log says why the
        // other two were left alone.
        const log = stickFixture.readText(t.stick + "/Seabass/seabass.log");
        verify(log.indexOf("playlist-create: created \"Fresh Picks\" in 3 libraries") >= 0, log);
        verify(log.indexOf("playlist-create: created \"Left Empty\" in 3 libraries") >= 0, log);
        verify(log.indexOf("to \"Fresh Picks\" in 1 libraries") >= 0, log);
        verify(log.indexOf("not added to \"Fresh Picks\" there: rekordbox has no row for the file") >= 0, log);
        verify(log.indexOf("not added to \"Fresh Picks\" there: Engine has no row for the file") >= 0, log);
        verify(!edited(browse, browse.createPlaylist(t.pioneer, engine, "Fresh Picks")), "the stick has it now");
        compare(browse.errorMessage, "There is already a playlist \"Fresh Picks\" (in rekordbox, OneLibrary, Engine).");

        // Browse lists both in every library, the empty one too.
        for (const [format, path] of [["rekordbox", t.pioneer], ["onelibrary", t.pioneer], ["engine", engine]]) {
            const again = createTemporaryObject(scanControllerComponent, testCase);
            again.scan(format, path);
            tryVerify(() => !again.busy && again.playlistNames.length > 0, 120000, format + " scanned");
            for (const name of ["Fresh Picks", "Left Empty", "Playlist 000"]) {
                verify(again.playlistNames.indexOf(name) >= 0, format + " lists " + name + ": "
                       + JSON.stringify(again.playlistNames));
            }
        }
    }

    // Browse's move within a playlist with the real controllers: staged,
    // the list shows the track at its new place, flagged, the others closed
    // up around it; moved again, the one change is replaced; taken back,
    // the old order; Save writes it, and a rescan reads the new order off
    // the stick.
    function test_aTrackMovedWithinAPlaylistShowsThereUntilSaveWritesIt() {
        const t = scannedCopy(null);
        const engine = t.stick + "/Engine Library";
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        const scan = createTemporaryObject(scanControllerComponent, testCase);
        scan.scan("onelibrary", t.pioneer);
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 120000, "onelibrary scanned");
        const order = () => {
            const files = [];
            for (let i = 0; i < scan.tracks.trackCount(); ++i) {
                files.push(scan.tracks.trackAt(i).filePath);
            }
            return files;
        };
        // A playlist of four or more different files that all three
        // libraries have (the list is in the players' order, not by name,
        // so the first one is not always in every library).
        const inRekordbox = stickFixture.playlistsIn(t.stick, "rekordbox");
        const inEngine = stickFixture.playlistsIn(t.stick, "engine");
        const playlist = scan.playlistNames.filter(n => {
            if (inRekordbox.indexOf(n) < 0 || inEngine.indexOf(n) < 0) {
                return false;
            }
            if (scan.playlistTrackCounts[n] < 4) {
                return false;
            }
            scan.filterByPlaylist(n);
            return new Set(order()).size === order().length;
        })[0];
        verify(playlist !== undefined, JSON.stringify(scan.playlistTrackCounts));
        scan.filterByPlaylist(playlist);
        const before = order();
        const moving = before[0];
        const moved = (files, from, to) => {
            const copy = files.slice();
            const file = copy.splice(from, 1)[0];
            copy.splice(to, 0, file);
            return copy;
        };
        const refresh = () => scan.setPendingEdits(browse.pendingAdditions, browse.pendingMoves);

        verify(edited(browse, browse.moveInPlaylist(t.pioneer, engine, playlist, moving, "Moving", 2)), browse.errorMessage);
        compare(t.session.pendingCount, 1);
        verify(browse.isMoveStaged(playlist, moving));
        verify(browse.isPlaylistEdited(playlist), "a move edits the playlist");
        compare(browse.trackCountChange(playlist), 0, "a move changes no count");
        compare(JSON.stringify(browse.pendingMoves[playlist]), JSON.stringify([{filePath: moving, toIndex: 2}]));
        refresh();
        compare(JSON.stringify(order()), JSON.stringify(moved(before, 0, 2)), "shown at its new place");
        for (let i = 0; i < scan.tracks.trackCount(); ++i) {
            compare(scan.tracks.trackAt(i).pendingMove, i === 2, "only the moved row is flagged: row " + i);
            verify(scan.tracks.trackAt(i).pendingAddition === false);
        }
        scan.filterByPlaylist("");
        for (let i = 0; i < scan.tracks.trackCount(); ++i) {
            verify(scan.tracks.trackAt(i).pendingMove === false, "no flag outside the playlist");
        }
        scan.filterByPlaylist(playlist);

        verify(edited(browse, browse.moveInPlaylist(t.pioneer, engine, playlist, moving, "Moving", 1)), browse.errorMessage);
        compare(t.session.pendingCount, 1, "moved again: the one change replaced");
        compare(JSON.stringify(browse.pendingMoves[playlist]), JSON.stringify([{filePath: moving, toIndex: 1}]));
        refresh();
        compare(JSON.stringify(order()), JSON.stringify(moved(before, 0, 1)));

        browse.keepPositionInPlaylist(playlist, moving);
        compare(t.session.pendingCount, 0);
        verify(!browse.isMoveStaged(playlist, moving));
        verify(!browse.isPlaylistEdited(playlist));
        refresh();
        compare(JSON.stringify(order()), JSON.stringify(before), "taken back: the old order");
        verify(scan.tracks.trackAt(0).pendingMove === false);

        verify(edited(browse, browse.moveInPlaylist(t.pioneer, engine, playlist, moving, "Moving", 2)), browse.errorMessage);
        const summary = saveAndWait(t.session);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.written, 1, JSON.stringify(summary));
        compare(JSON.stringify(browse.pendingMoves), "{}", "written, so no longer pending");

        const again = createTemporaryObject(scanControllerComponent, testCase);
        again.scan("onelibrary", t.pioneer);
        tryVerify(() => !again.busy && again.playlistNames.length > 0, 120000, "onelibrary scanned again");
        again.filterByPlaylist(playlist);
        const written = [];
        for (let i = 0; i < again.tracks.trackCount(); ++i) {
            written.push(again.tracks.trackAt(i).filePath);
            verify(again.tracks.trackAt(i).pendingMove === false);
        }
        compare(JSON.stringify(written), JSON.stringify(moved(before, 0, 2)), "the stick holds the new order");
        // All three libraries have the playlist, but the anonymized fixture
        // spells its paths differently per library, so only OneLibrary's
        // copy holds the file: it is the one written, the other two say why.
        const log = stickFixture.readText(t.stick + "/Seabass/seabass.log");
        verify(log.indexOf("playlist-move: moved \"" + moving + "\" to position 3 in \"" + playlist + "\" in 1 libraries")
               >= 0, log);
        for (const library of ["rekordbox", "Engine"]) {
            verify(log.indexOf("not moved in \"" + playlist + "\" there: " + library + "'s playlist does not hold the file")
                   >= 0, log);
        }
    }

    // A track added at a place (dropped between two rows) with the real
    // controllers: one change, previewed at its place, flagged as added
    // and not moved; Save writes it there, and a rescan reads it there.
    function test_aTrackAddedAtAPlaceShowsAndSavesThere() {
        const t = scannedCopy(null);
        const engine = t.stick + "/Engine Library";
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        const scan = createTemporaryObject(scanControllerComponent, testCase);
        scan.scan("onelibrary", t.pioneer);
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 120000, "onelibrary scanned");
        const order = (s) => {
            const files = [];
            for (let i = 0; i < s.tracks.trackCount(); ++i) {
                files.push(s.tracks.trackAt(i).filePath);
            }
            return files;
        };
        const file = fileOnStick(t, "Contents/795079.mp3");
        // A playlist of three or more that does not hold the file.
        const playlist = scan.playlistNames.filter(n => {
            if (scan.playlistTrackCounts[n] < 3) {
                return false;
            }
            scan.filterByPlaylist(n);
            return order(scan).indexOf(file) < 0;
        })[0];
        verify(playlist !== undefined, JSON.stringify(scan.playlistTrackCounts));
        scan.filterByPlaylist(playlist);
        const before = order(scan);

        verify(edited(browse, browse.addToPlaylist(t.pioneer, engine, playlist, file, "Placed", 1)), browse.errorMessage);
        compare(t.session.pendingCount, 1, "one change, not an add and a move");
        compare(t.session.playlistsEdited, 1);
        compare(browse.trackCountChange(playlist), 1);
        verify(t.session.pendingDescriptions[0].indexOf("at position 2") > 0, t.session.pendingDescriptions[0]);
        scan.setPendingEdits(browse.pendingAdditions, browse.pendingMoves);
        const wanted = before.slice();
        wanted.splice(1, 0, file);
        compare(JSON.stringify(order(scan)), JSON.stringify(wanted), "previewed at its place");
        verify(scan.tracks.trackAt(1).pendingAddition === true, "flagged as added");
        verify(scan.tracks.trackAt(1).pendingMove === false, "not as moved");

        const summary = saveAndWait(t.session);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.written, 1, JSON.stringify(summary));
        const again = createTemporaryObject(scanControllerComponent, testCase);
        again.scan("onelibrary", t.pioneer);
        tryVerify(() => !again.busy && again.playlistNames.length > 0, 120000, "onelibrary scanned again");
        again.filterByPlaylist(playlist);
        compare(JSON.stringify(order(again)), JSON.stringify(wanted), "the stick holds it at its place");
    }

    // A top-level playlist whose title holds a "/" renamed: its new name is
    // the name typed, not the name typed in a folder the "/" seems to
    // spell. Without its titles nothing tells the two apart, so the rename
    // is refused rather than guessed (#324).
    function test_aRenameOfATitleWithASlashKeepsItAtTheTop() {
        const t = scannedCopy(stick => verify(stickFixture.nameOneLibraryPlaylist(stick, "Playlist 001", "Slash/001")));
        const engine = t.stick + "/Engine Library";
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        const scan = createTemporaryObject(scanControllerComponent, testCase);
        scan.scan("onelibrary", t.pioneer);
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 120000, "onelibrary scanned");
        verify(scan.playlistNames.indexOf("Slash/001") >= 0, JSON.stringify(scan.playlistNames));

        verify(!edited(browse, browse.renamePlaylist(t.pioneer, engine, "Slash/001", "Plain")), "no titles");
        verify(browse.errorMessage.indexOf("titles") >= 0, browse.errorMessage);
        verify(browse.errorMessage.indexOf("Scan the stick again and rename it once more") >= 0, browse.errorMessage);
        compare(t.session.pendingCount, 0);
        compare(JSON.stringify(browse.pendingRenames), "{}");

        verify(edited(browse, browse.renamePlaylist(t.pioneer, engine, "Slash/001", "Plain", ["Slash/001"])),
               browse.errorMessage);
        compare(JSON.stringify(browse.pendingRenames), JSON.stringify({"Slash/001": "Plain"}));
        compare(t.session.pendingCount, 1);
    }

    // A new top-level folder "Slash" taken back takes this page's edits
    // inside it along, and nothing else: a top-level playlist whose title
    // is "Slash/001" is beside it, not in it, and its staged rename stays
    // (#324).
    function test_aNewFolderTakenBackLeavesATitleWithASlashBesideIt() {
        const t = scannedCopy(stick => verify(stickFixture.nameOneLibraryPlaylist(stick, "Playlist 001", "Slash/001")));
        const engine = t.stick + "/Engine Library";
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        verify(edited(browse, browse.renamePlaylist(t.pioneer, engine, "Slash/001", "Plain", ["Slash/001"])),
               browse.errorMessage);
        verify(edited(browse, browse.createFolder(t.pioneer, engine, "Slash")), browse.errorMessage);
        compare(t.session.pendingCount, 2);

        verify(browse.dropNewFolder("Slash"), browse.errorMessage);
        compare(t.session.pendingCount, 1, "the rename beside the folder stays");
        compare(JSON.stringify(browse.pendingRenames), JSON.stringify({"Slash/001": "Plain"}));
    }

    // The same one level down: a folder made in the new folder holds
    // nothing from the stick, so "NewF/Sub/x" titled so at the top level
    // is beside both, and its rename stays (#324).
    function test_aNewFolderTakenBackLeavesATitleBesideItsNewSubfolder() {
        const t = scannedCopy(stick => verify(stickFixture.nameOneLibraryPlaylist(stick, "Playlist 001", "NewF/Sub/x")));
        const engine = t.stick + "/Engine Library";
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        verify(edited(browse, browse.renamePlaylist(t.pioneer, engine, "NewF/Sub/x", "Plain", ["NewF/Sub/x"])),
               browse.errorMessage);
        verify(edited(browse, browse.createFolder(t.pioneer, engine, "NewF")), browse.errorMessage);
        verify(edited(browse, browse.createFolder(t.pioneer, engine, "Sub", ["NewF"])), browse.errorMessage);
        compare(t.session.pendingCount, 3);

        verify(browse.dropNewFolder("NewF"), browse.errorMessage);
        compare(t.session.pendingCount, 1, "the rename beside the folders stays");
        compare(JSON.stringify(browse.pendingRenames), JSON.stringify({"NewF/Sub/x": "Plain"}));
    }

    // The same for a new playlist: "Slash" taken back takes its own adds
    // only, never an add to the playlist titled "Slash/001" (#324).
    function test_aNewPlaylistTakenBackLeavesATitleWithASlashBesideIt() {
        const t = scannedCopy(stick => verify(stickFixture.nameOneLibraryPlaylist(stick, "Playlist 001", "Slash/001")));
        const engine = t.stick + "/Engine Library";
        const scan = createTemporaryObject(scanControllerComponent, testCase);
        scan.scan("onelibrary", t.pioneer);
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 120000, "onelibrary scanned");
        verify(scan.playlistNames.indexOf("Slash/001") >= 0, JSON.stringify(scan.playlistNames));
        scan.filterByPlaylist("");
        let file = "";
        for (let i = 0; i < scan.tracks.trackCount() && file === ""; ++i) {
            if (scan.tracks.trackAt(i).playlistNames.indexOf("Slash/001") < 0) {
                file = scan.tracks.trackAt(i).filePath;
            }
        }
        verify(file !== "", "a track \"Slash/001\" does not hold");
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        verify(edited(browse, browse.addToPlaylist(t.pioneer, engine, "Slash/001", file, "A Track")),
               browse.errorMessage);
        verify(edited(browse, browse.createPlaylist(t.pioneer, engine, "Slash")), browse.errorMessage);
        compare(t.session.pendingCount, 2);

        browse.dropNewPlaylist("Slash");
        compare(t.session.pendingCount, 1, "the add beside the playlist stays");
        verify(browse.isAdditionStaged("Slash/001", file));
    }

    // An add that makes "Slash/Inside" where it is missing (Engine has it
    // inside its folder "Slash") would create it in rekordbox and
    // OneLibrary without titles, which Save refuses after its backups: a
    // playlist inside a folder or one named "Slash/Inside" cannot be told
    // apart. It is refused when staged, saying what to do (#324).
    function test_anAddMakingASlashPlaylistWhereMissingIsRefusedWhenStaged() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        verify(stickFixture.plantFolder(stick, "Slash", "engine"), "Engine's Slash holds Slash/Inside");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        const file = playlistFilesOf(stick, "engine", "Playlist 001")[0];
        verify(file !== undefined && file.length > 0);
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        verify(!edited(browse, browse.addToPlaylistMakingItWhereMissing(pioneer, engine, "Slash/Inside", file, "Added")),
               "nothing staged");
        compare(session.pendingCount, 0, JSON.stringify(session.pendingDescriptions));
        verify(browse.errorMessage.indexOf("cannot tell a playlist inside a folder") >= 0, browse.errorMessage);
        verify(browse.errorMessage.indexOf("first, then add the track again") >= 0, browse.errorMessage);
    }

    // A rename of an Engine playlist holding others, taken back, takes
    // along the edits made inside it under the new name: an add to
    // "Dash/Inside" was staged there only because "Slash" became "Dash",
    // and kept, it would name a playlist that is not there. Renaming it
    // again with that edit staged is refused like one made on it (#324).
    function test_aRenameTakenBackTakesTheEditsInsideIt() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        verify(stickFixture.plantFolder(stick, "Slash", "engine"), "Engine's Slash holds Slash/Inside");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        const file = playlistFilesOf(stick, "engine", "Playlist 001")[0];
        verify(file !== undefined && file.length > 0);
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        verify(edited(browse, browse.renamePlaylist(pioneer, engine, "Slash", "Dash")), browse.errorMessage);
        verify(edited(browse, browse.addToPlaylist(pioneer, engine, "Dash/Inside", file, "Added")), browse.errorMessage);
        compare(session.pendingCount, 2);

        verify(!edited(browse, browse.renamePlaylist(pioneer, engine, "Dash", "Again")),
               "renamed again with an edit inside it under the new name");
        verify(browse.errorMessage.indexOf("edits staged under its new name") >= 0, browse.errorMessage);
        compare(session.pendingCount, 2);

        browse.keepPlaylistName("Dash");
        compare(session.pendingCount, 0, "the rename and the add inside it both taken back");
        verify(!browse.isAdditionStaged("Dash/Inside", file));
        browse.discardLeftOverEdits(pioneer, engine);
    }

    // "Slash" renamed "Dash" takes along what the tree holds in it, not
    // what is spelled like it: OneLibrary's own playlist "Dash/001" is
    // beside the renamed one. An add to it goes to it, and stays when the
    // rename is taken back; "Dash/Inside" is still Engine's "Slash/Inside"
    // (#324).
    function test_aPlaylistSpelledInsideARenamedOneIsNotInIt() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        verify(stickFixture.plantFolder(stick, "Slash", "engine"), "Engine's Slash holds Slash/Inside");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        const file = playlistFilesOf(stick, "engine", "Playlist 001")[0];
        verify(file !== undefined && file.length > 0);
        verify(stickFixture.nameOneLibraryPlaylist(stick, "Playlist 002", "Dash/001"));
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        verify(edited(browse, browse.renamePlaylist(pioneer, engine, "Slash", "Dash")), browse.errorMessage);
        verify(edited(browse, browse.addToPlaylist(pioneer, engine, "Dash/001", file, "Added")), browse.errorMessage);
        verify(edited(browse, browse.addToPlaylist(pioneer, engine, "Dash/Inside", file, "Added")), browse.errorMessage);
        compare(session.pendingCount, 3, JSON.stringify(session.pendingDescriptions));

        browse.keepPlaylistName("Dash");
        compare(session.pendingCount, 1, "the rename and the add inside it are taken back, the one beside it stays");
        verify(browse.isAdditionStaged("Dash/001", file));
        browse.discardLeftOverEdits(pioneer, engine);
    }

    // Engine has Inside in the folder Slash, OneLibrary a top-level
    // playlist titled "Slash/Inside": two playlists of one spelling.
    // Renamed by the titles of one, the other keeps its name, and the
    // person is told, when asked for and after the save (#324).
    function test_aRenameLeavesAnotherPlaylistOfTheSameSpellingAlone() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        verify(stickFixture.plantFolder(stick, "Slash", "engine"), "Engine's Slash holds Slash/Inside");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(stickFixture.nameOneLibraryPlaylist(stick, "Playlist 002", "Slash/Inside"));
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        const notes = createTemporaryObject(noteSpyComponent, testCase, {target: browse});
        browse.discardLeftOverEdits(pioneer, engine);
        const named = library => {
            const scan = createTemporaryObject(scanControllerComponent, testCase);
            scan.scan(library, library === "engine" ? engine : pioneer);
            tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 120000, library + " scanned");
            return scan.playlistNames.filter(n => n === "Slash/Inside" || n === "Slash/Inner" || n === "Inner").join(", ");
        };
        verify(edited(browse, browse.renamePlaylist(pioneer, engine, "Slash/Inside", "Inner", ["Slash", "Inside"])),
               browse.errorMessage);
        compare(notes.count, 1, "told what stays");
        compare(notes.signalArguments[0][0], "\"Slash/Inside\" is renamed \"Slash/Inner\" in Engine when you Save. In "
                + "OneLibrary it is another playlist, with other folders and another name that only read the same, and "
                + "it keeps its name.");
        const summary = saveAndWait(session);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.notes, "\"Slash/Inside\" was not renamed in OneLibrary: there it is another playlist, with "
                + "other folders and another name that only read the same, and it keeps its name.");
        compare(named("onelibrary"), "Slash/Inside", "OneLibrary's keeps its name");
        compare(named("engine"), "Slash/Inner");
        browse.discardLeftOverEdits(pioneer, engine);
    }

    // Renamed "Dash", Engine's "Slash/Inside" would read as "Dash/Inside",
    // which OneLibrary's own playlist is named already: no edit could tell
    // the two apart, so the rename is refused when asked for (#324).
    function test_aRenameGivingAPlaylistInsideItATakenNameIsRefused() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        verify(stickFixture.plantFolder(stick, "Slash", "engine"), "Engine's Slash holds Slash/Inside");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(stickFixture.nameOneLibraryPlaylist(stick, "Playlist 002", "Dash/Inside"));
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        verify(!edited(browse, browse.renamePlaylist(pioneer, engine, "Slash", "Dash")), "nothing staged");
        compare(session.pendingCount, 0, JSON.stringify(session.pendingDescriptions));
        verify(browse.errorMessage.indexOf("would read as \"Dash/Inside\"") >= 0, browse.errorMessage);
        browse.discardLeftOverEdits(pioneer, engine);
    }

    // Beside Engine's "Slash", renamed "Dash", OneLibrary has top-level
    // playlists titled "Dash/001" and "Slash/001", in neither. The save's
    // summary counts each as its own playlist (#324).
    function test_theSummaryCountsAPlaylistSpelledInsideARenamedOneAsItsOwn() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        verify(stickFixture.plantFolder(stick, "Slash", "engine"), "Engine's Slash holds Slash/Inside");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        const file = playlistFilesOf(stick, "engine", "Playlist 001")[0];
        verify(file !== undefined && file.length > 0);
        verify(stickFixture.nameOneLibraryPlaylist(stick, "Playlist 002", "Dash/001"));
        verify(stickFixture.nameOneLibraryPlaylist(stick, "Playlist 003", "Slash/001"));
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        verify(edited(browse, browse.renamePlaylist(pioneer, engine, "Slash", "Dash")), browse.errorMessage);
        verify(edited(browse, browse.addToPlaylist(pioneer, engine, "Slash/001", file, "Added")), browse.errorMessage);
        verify(edited(browse, browse.addToPlaylist(pioneer, engine, "Dash/001", file, "Added")), browse.errorMessage);
        verify(edited(browse, browse.addToPlaylist(pioneer, engine, "Dash/Inside", file, "Added")), browse.errorMessage);
        const summary = saveAndWait(session);
        verify(!summary.error, JSON.stringify(summary));
        tryCompare(browse, "lastSavedSummary", "4 playlists saved: 1 renamed, 3 tracks added", 10000);
    }

    // A playlist inside a renamed one waits for that rename to be saved, and
    // the other way round; one only spelled as if it were inside does not
    // (#324).
    function test_onlyAPlaylistReallyInsideARenamedOneWaitsForIt() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        verify(stickFixture.plantFolder(stick, "Slash", "engine"), "Engine's Slash holds Slash/Inside");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(stickFixture.nameOneLibraryPlaylist(stick, "Playlist 002", "Dash/001"));
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        verify(edited(browse, browse.renamePlaylist(pioneer, engine, "Slash", "Dash")), browse.errorMessage);
        verify(!edited(browse, browse.renamePlaylist(pioneer, engine, "Dash/Inside", "Inner", ["Dash", "Inside"])),
               "Inside waits for the rename around it");
        verify(browse.errorMessage.indexOf("Save that first") >= 0, browse.errorMessage);
        verify(edited(browse, browse.renamePlaylist(pioneer, engine, "Dash/001", "Other", ["Dash/001"])),
               browse.errorMessage);
        compare(session.pendingCount, 2, JSON.stringify(session.pendingDescriptions));
        browse.keepPlaylistName("Other");
        browse.keepPlaylistName("Dash");
        compare(session.pendingCount, 0, "both taken back: " + JSON.stringify(session.pendingDescriptions));

        verify(edited(browse, browse.renamePlaylist(pioneer, engine, "Slash/Inside", "Inner", ["Slash", "Inside"])),
               browse.errorMessage);
        verify(!edited(browse, browse.renamePlaylist(pioneer, engine, "Slash", "Dash")), "Slash holds a renamed one");
        verify(browse.errorMessage.indexOf("Save that first") >= 0, browse.errorMessage);
        compare(session.pendingCount, 1, JSON.stringify(session.pendingDescriptions));
        browse.discardLeftOverEdits(pioneer, engine);
    }

    // Browse's rename with the real controllers on a stick copy. Staged,
    // the list names the playlist anew and shows its tracks under the new
    // name; a track then added to it is looked up by the old name (the
    // stick's until Save) and staged under the new, so one Save writes the
    // rename first and the add after it, and a rescan finds both. A new
    // playlist renamed is renamed in place, its track staged into it along;
    // a name the stick has is refused, and taking a rename back takes the
    // edits made under the new name with it.
    function test_aRenameAndAnAddAfterItLandInOneSave() {
        const t = scannedCopy(null);
        const engine = t.stick + "/Engine Library";
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        const scan = createTemporaryObject(scanControllerComponent, testCase);
        scan.scan("onelibrary", t.pioneer);
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 120000, "onelibrary scanned");
        const oldName = "Playlist 001";
        const newName = "Renamed 001";
        verify(scan.playlistNames.indexOf(oldName) >= 0, JSON.stringify(scan.playlistNames));
        const count = scan.playlistTrackCounts[oldName];
        verify(count > 0);
        scan.filterByPlaylist(oldName);
        const before = [];
        for (let i = 0; i < scan.tracks.trackCount(); ++i) {
            before.push(scan.tracks.trackAt(i).filePath);
        }
        // A file the playlist does not hold, OneLibrary has a row for.
        scan.filterByPlaylist("");
        let file = "";
        for (let i = 0; i < scan.tracks.trackCount() && file.length === 0; ++i) {
            const row = scan.tracks.trackAt(i);
            if (row.playlistNames.indexOf(oldName) < 0 && row.streamingSource.length === 0) {
                file = row.filePath;
            }
        }
        verify(file.length > 0);

        verify(!edited(browse, browse.renamePlaylist(t.pioneer, engine, oldName, "Playlist 000")), "a name the stick has");
        verify(browse.errorMessage.indexOf("already a playlist") >= 0, browse.errorMessage);
        verify(!edited(browse, browse.renamePlaylist(t.pioneer, engine, oldName, "A/B")), "a folder path");
        compare(t.session.pendingCount, 0);

        verify(edited(browse, browse.renamePlaylist(t.pioneer, engine, oldName, "  " + newName + " ")), browse.errorMessage);
        compare(t.session.pendingCount, 1);
        compare(JSON.stringify(browse.pendingRenames), JSON.stringify({"Playlist 001": newName}), "trimmed");
        verify(browse.isRenameStaged(newName) && browse.isRenameStaged(oldName), "by either name");
        verify(browse.isPlaylistEdited(newName));
        scan.setPlaylistAliases(browse.pendingRenames);
        verify(scan.playlistNames.indexOf(newName) >= 0, "listed under the new name");
        verify(scan.playlistNames.indexOf(oldName) < 0, "and not the old");
        compare(scan.playlistTrackCounts[newName], count, "its count unchanged");
        compare(scan.currentPlaylistName(oldName), newName);
        scan.filterByPlaylist(newName);
        compare(scan.tracks.trackCount(), before.length, "the old playlist's tracks");
        verify(scan.tracks.trackAt(0).playlistNames.indexOf(newName) >= 0, "the rows name it anew");

        // Taken back, with an add made under the new name meanwhile.
        verify(edited(browse, browse.addToPlaylist(t.pioneer, engine, newName, file, "Added")), browse.errorMessage);
        compare(t.session.pendingCount, 2);
        browse.keepPlaylistName(newName);
        compare(t.session.pendingCount, 0, "the rename and the add under its name both taken back");
        compare(JSON.stringify(browse.pendingRenames), "{}");
        scan.setPlaylistAliases(browse.pendingRenames);
        verify(scan.playlistNames.indexOf(oldName) >= 0 && scan.playlistNames.indexOf(newName) < 0);
        compare(scan.currentPlaylistName(newName), oldName, "a page showing it follows it back");

        // A new playlist with a track in it, renamed in place.
        verify(edited(browse, browse.createPlaylist(t.pioneer, engine, "Fresh A")), browse.errorMessage);
        verify(edited(browse, browse.addToPlaylist(t.pioneer, engine, "Fresh A", file, "Added")), browse.errorMessage);
        verify(edited(browse, browse.renamePlaylist(t.pioneer, engine, "Fresh A", "Fresh B")), browse.errorMessage);
        compare(JSON.stringify(browse.newPlaylists), JSON.stringify(["Fresh B"]));
        compare(JSON.stringify(browse.pendingRenames), "{}", "no rename of a playlist the stick does not have");
        compare(browse.pendingAdditions["Fresh B"].join(), file, "its track along");
        verify(browse.isAdditionStaged("Fresh B", file) && !browse.isAdditionStaged("Fresh A", file));
        compare(t.session.pendingCount, 2);

        // The rename, then the add under the new name: one Save.
        verify(edited(browse, browse.renamePlaylist(t.pioneer, engine, oldName, newName)), browse.errorMessage);
        verify(edited(browse, browse.addToPlaylist(t.pioneer, engine, newName, file, "Added")), browse.errorMessage);
        verify(browse.isAdditionStaged(newName, file));
        compare(t.session.pendingCount, 4);
        verify(!edited(browse, browse.renamePlaylist(t.pioneer, engine, newName, "Again")),
               "renamed again with an edit under the new name");
        verify(browse.errorMessage.indexOf("edits staged under its new name") >= 0, browse.errorMessage);
        scan.setPendingEdits(browse.pendingAdditions, browse.pendingMoves);
        scan.setPlaylistAliases(browse.pendingRenames);
        scan.filterByPlaylist(newName);
        compare(scan.tracks.trackCount(), before.length + 1, "the add shown in it under the new name");
        compare(scan.tracks.trackAt(before.length).filePath, file);

        const summary = saveAndWait(t.session);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.written, 4, JSON.stringify(summary));
        compare(browse.lastSavedSummary, "2 playlists saved: 1 created, 1 renamed, 2 tracks added",
                "the add after the rename counted with it, as one playlist");
        compare(JSON.stringify(browse.pendingRenames), "{}", "written, so no longer pending");
        const log = stickFixture.readText(t.stick + "/Seabass/seabass.log");
        verify(log.indexOf("playlist-rename: renamed \"" + oldName + "\" to \"" + newName + "\" in 3 libraries") >= 0, log);
        // The add after it, by the new name: written after the rename.
        verify(log.indexOf("to \"" + newName + "\" in 2 libraries") > log.indexOf("playlist-rename: renamed"), log);
        verify(log.indexOf("playlist-create: created \"Fresh B\" in 3 libraries") >= 0, log);

        const again = createTemporaryObject(scanControllerComponent, testCase);
        again.scan("onelibrary", t.pioneer);
        tryVerify(() => !again.busy && again.playlistNames.length > 0, 120000, "onelibrary scanned again");
        verify(again.playlistNames.indexOf(newName) >= 0, JSON.stringify(again.playlistNames));
        verify(again.playlistNames.indexOf(oldName) < 0, "the old name is gone");
        verify(again.playlistNames.indexOf("Fresh B") >= 0 && again.playlistNames.indexOf("Fresh A") < 0);
        again.filterByPlaylist(newName);
        const written = [];
        for (let i = 0; i < again.tracks.trackCount(); ++i) {
            written.push(again.tracks.trackAt(i).filePath);
        }
        compare(JSON.stringify(written), JSON.stringify(before.concat([file])), "its tracks, and the add last");
        again.filterByPlaylist("Fresh B");
        compare(again.tracks.trackCount(), 1);

        // A rename alone, saved: said by the name it had.
        verify(edited(browse, browse.renamePlaylist(t.pioneer, engine, "Fresh B", "Fresh C")), browse.errorMessage);
        const renamedOnly = saveAndWait(t.session);
        compare(renamedOnly.error, "", JSON.stringify(renamedOnly));
        compare(browse.lastSavedSummary, "\"Fresh B\" renamed to \"Fresh C\"");
    }

    PlaybackController { id: realPlayback }
    AppSettingsController { id: realAppSettings }
    Component {
        id: browseStackComponent
        StackView {
            width: 1000
            height: 760
            initialItem: Item {}
        }
    }
    Component {
        id: browseComponent
        ScanPage { stickLabel: "TESTSTICK" }
    }

    // Playlist edits staged in Browse with the real controller are unsaved
    // changes like any other: quitting asks (the window asks when
    // EditSessionRegistry.anyDirty, see Main.qml's onClosing), and so does
    // leaving the page, whose Back goes through EditSessionHost's
    // requestLeave. Meanwhile the Save button names what Save writes: the
    // playlist, or the playlists.
    function test_stagedPlaylistEditsAreUnsavedChanges() {
        const t = scannedCopy(null);
        const engine = t.stick + "/Engine Library";
        const stack = createTemporaryObject(browseStackComponent, testCase);
        const page = stack.push(browseComponent, {rekordboxPath: t.pioneer, enginePath: engine,
                                                  playbackController: realPlayback,
                                                  appSettingsController: realAppSettings});
        tryCompare(stack, "busy", false);
        compare(stack.depth, 2);
        const browse = page.playlistEditController;
        verify(!EditSessionRegistry.anyDirty, "nothing staged yet");
        verify(edited(browse, browse.createPlaylist(t.pioneer, engine, "Dragged Here")), browse.errorMessage);
        verify(edited(browse, browse.addToPlaylist(t.pioneer, engine, "Dragged Here", fileOnStick(t, "Contents/795079.mp3"),
                                                   "A Track")), browse.errorMessage);
        // The track is in OneLibrary alone on this fixture: the page asks.
        const ask = findChild(page, "missingLibrariesDialog");
        tryCompare(ask, "opened", true);
        compare(t.session.pendingCount, 1, "the add waits for the answer");
        findChild(ask, "addAnywayButton").clicked();
        tryCompare(ask, "visible", false);
        compare(t.session.pendingCount, 2);
        compare(t.session.playlistsEdited, 1);
        verify(EditSessionRegistry.anyDirty, "quitting would ask");
        const label = findChild(page, "saveButtonLabel");
        verify(label !== null);
        tryCompare(label, "text", "Save Playlist");
        verify(edited(browse, browse.deletePlaylist(t.pioneer, engine, "Playlist 000")), browse.errorMessage);
        tryCompare(label, "text", "Save Playlists");

        mouseClick(findChild(page, "backButton"));
        const dialog = findChild(page, "unsavedDialog");
        tryCompare(dialog, "opened", true);
        compare(stack.depth, 2, "not left before the answer");
        compare(dialog.pendingCount, 3);
        findChild(dialog, "discardButton").clicked();
        tryCompare(stack, "depth", 1);
        compare(t.session.pendingCount, 0, "discarded");
        verify(!EditSessionRegistry.anyDirty);
    }

    // Browse's Cancel beside Save, with the real controllers: two playlist
    // edits staged, Cancel asks, Discard drops both, the session is clean,
    // nothing is said and Back leaves without asking.
    function test_cancelDiscardsStagedPlaylistEdits() {
        const t = scannedCopy(null);
        const engine = t.stick + "/Engine Library";
        const stack = createTemporaryObject(browseStackComponent, testCase);
        const page = stack.push(browseComponent, {rekordboxPath: t.pioneer, enginePath: engine,
                                                  playbackController: realPlayback,
                                                  appSettingsController: realAppSettings});
        tryCompare(stack, "busy", false);
        const browse = page.playlistEditController;
        verify(edited(browse, browse.createPlaylist(t.pioneer, engine, "Cancelled One")), browse.errorMessage);
        verify(edited(browse, browse.deletePlaylist(t.pioneer, engine, "Playlist 000")), browse.errorMessage);
        compare(t.session.pendingCount, 2);
        const cancel = findChild(page, "cancelOverlayButton");
        tryCompare(cancel, "visible", true);
        mouseClick(cancel);
        const dialog = findChild(page, "discardDialog");
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "Discard 2 staged changes?");
        findChild(dialog, "confirmDiscardButton").clicked();
        tryCompare(dialog, "opened", false);
        // Gone, not just closing: a style's exit transition keeps the
        // modal's dimmer over the page until it ends.
        tryCompare(dialog, "visible", false);
        compare(t.session.pendingCount, 0, "both gone");
        verify(!t.session.dirty, "the session is clean");
        verify(!EditSessionRegistry.anyDirty);
        compare(browse.newPlaylists.length, 0);
        verify(!browse.isPlaylistStaged("Playlist 000"));
        compare(cancel.visible, false);
        compare(findChild(page, "savedToast").visible, false, "nothing said");
        let asked = false;
        findChild(page, "unsavedDialog").aboutToShow.connect(() => { asked = true; });
        mouseClick(findChild(page, "backButton"));
        tryCompare(stack, "depth", 1);
        verify(!asked, "left without asking");
    }

    // Library Health's "Engine playlist entries the player cannot see",
    // with the real controller on a stick copy: a playlist's entries given
    // a library uuid their tracks do not name as their origin (as Seabass
    // wrote 120 on WHALESHARK3) are found, counted per playlist, staged,
    // and written back to the tracks' own uuid by Save; the rescan finds
    // none, and the playlist still holds its tracks in their order.
    function test_engineEntriesThePlayerCannotSeeAreRepaired() {
        const t = scannedCopy((stick) => stickFixture.plantUnresolvedEngineEntries(
            stick, "Playlist 000", "52f6b8cd-3bf1-44c9-ba8f-4b04244a3f60"));
        compare(t.planted, 100, "Playlist 000's entries planted");
        compare(stickFixture.unresolvedEngineEntries(t.stick), 100);
        compare(t.controller.unresolvedPlaylistEntryCount, 100);
        compare(t.controller.unresolvedPlaylists.length, 1);
        compare(t.controller.unresolvedPlaylists[0].playlist, "Playlist 000");
        compare(t.controller.unresolvedPlaylists[0].entries, 100);
        const scan = createTemporaryObject(scanControllerComponent, testCase);
        scan.scan("engine", t.stick + "/Engine Library");
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 120000, "engine scanned");
        scan.filterByPlaylist("Playlist 000");
        const before = [];
        for (let i = 0; i < scan.tracks.trackCount(); ++i) {
            before.push(scan.tracks.trackAt(i).sourceId);
        }
        compare(before.length, 100, "Seabass's reader lists them whatever their uuid");

        t.controller.repairUnresolvedPlaylistEntries();
        verify(t.controller.unresolvedFixStaged);
        compare(t.session.pendingCount, 1);
        t.controller.unstageUnresolvedPlaylistEntries();
        compare(t.session.pendingCount, 0);
        verify(!t.controller.unresolvedFixStaged);
        t.controller.repairUnresolvedPlaylistEntries();
        const summary = saveAndWait(t.session);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.written, 100, "counted in entries: " + JSON.stringify(summary));
        tryVerify(() => !t.controller.busy && t.controller.playlistsChecked, 300000, "the rescan finishes");
        compare(stickFixture.unresolvedEngineEntries(t.stick), 0, "every entry resolves now, on the stick");
        compare(t.controller.unresolvedPlaylistEntryCount, 0, "and the rescan says so");
        verify(!t.controller.unresolvedFixStaged);
        const log = stickFixture.readText(t.stick + "/Seabass/seabass.log");
        verify(log.indexOf("repointed 100 Engine playlist entr(ies) the player could not see") >= 0, log);

        const again = createTemporaryObject(scanControllerComponent, testCase);
        again.scan("engine", t.stick + "/Engine Library");
        tryVerify(() => !again.busy && again.playlistNames.length > 0, 120000, "engine scanned again");
        again.filterByPlaylist("Playlist 000");
        const after = [];
        for (let i = 0; i < again.tracks.trackCount(); ++i) {
            after.push(again.tracks.trackAt(i).sourceId);
        }
        compare(JSON.stringify(after), JSON.stringify(before), "the same tracks in the same order");
    }

    Component { id: addSpyComponent; SignalSpy { signalName: "additionNeedsLibraries" } }

    // An add of a track some library holding the playlist has no row for
    // (on the anonymized fixture only OneLibrary has 795079.mp3): nothing
    // is staged, the page is asked with the libraries left out and the
    // ones reached, and only "add anyway" stages the add; a move waits
    // with it, both halves or neither.
    function test_anAddToALibraryWithoutTheTrackWaitsForAnAnswer() {
        const t = scannedCopy(null);
        const engine = t.stick + "/Engine Library";
        const browse = createTemporaryObject(askingEditComponent, testCase);
        const spy = createTemporaryObject(addSpyComponent, testCase, {target: browse});
        const file = fileOnStick(t, "Contents/795079.mp3");
        verify(browse.addToPlaylist(t.pioneer, engine, "Playlist 000", file, "A Track", 3));
        tryCompare(browse, "busy", false, 60000);
        compare(spy.count, 1, "asked");
        const args = spy.signalArguments[0];
        compare(args[0], "Playlist 000");
        compare(args[1], file);
        compare(args[2], "A Track");
        compare(JSON.stringify(args[3]), JSON.stringify(["rekordbox", "Engine"]), "the libraries left out");
        compare(args[4], 3, "the place asked for");
        compare(JSON.stringify(args[5]), JSON.stringify(["OneLibrary"]), "the one it would reach");
        compare(t.session.pendingCount, 0, "nothing staged while the page asks");
        verify(!browse.isAdditionStaged("Playlist 000", file));
        browse.dropAddition("Playlist 000", file);
        browse.addAnyway("Playlist 000", file);
        compare(t.session.pendingCount, 0, "dropped: an answer after it does nothing");

        verify(browse.addToPlaylist(t.pioneer, engine, "Playlist 000", file, "A Track"));
        tryCompare(browse, "busy", false, 60000);
        compare(spy.count, 2);
        browse.addAnyway("Playlist 000", file);
        compare(t.session.pendingCount, 1, "added anyway: one add");
        verify(browse.isAdditionStaged("Playlist 000", file));
        browse.keepOutOfPlaylist("Playlist 000", file);
        compare(t.session.pendingCount, 0);

        // A move: the removal from the source waits for the answer too.
        verify(browse.addToPlaylist(t.pioneer, engine, "Playlist 000", file, "A Track", -1, "Playlist 001"));
        tryCompare(browse, "busy", false, 60000);
        compare(spy.count, 3);
        compare(t.session.pendingCount, 0, "neither half staged");
        browse.dropAddition("Playlist 000", file);
        compare(t.session.pendingCount, 0, "neither, on don't");
        verify(browse.addToPlaylist(t.pioneer, engine, "Playlist 000", file, "A Track", -1, "Playlist 001"));
        tryCompare(browse, "busy", false, 60000);
        browse.addAnyway("Playlist 000", file);
        tryCompare(browse, "busy", false, 60000);
        compare(t.session.pendingCount, 2, "both, on add anyway");
        verify(browse.isAdditionStaged("Playlist 000", file) && browse.isRemovalStaged("Playlist 001", file));
        // Left clean for the cases after this one: anyDirty is the whole
        // registry's.
        t.session.discard();
        compare(t.session.pendingCount, 0);
    }

    // The page picks its playlist again as a scan's names arrive (the one
    // it showed before the rescan a save causes): the pick stands, the
    // list shows that playlist and not every track.
    function test_aPlaylistPickedAsTheNamesArriveStaysShown() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const scan = createTemporaryObject(scanControllerComponent, testCase);
        scan.scan("onelibrary", stick + "/PIONEER");
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 120000, "scanned");
        const all = scan.tracks.trackCount();
        const pick = scan.playlistNames.filter(n => scan.playlistTrackCounts[n] > 0
                                                    && scan.playlistTrackCounts[n] < all)[0];
        verify(pick !== undefined, JSON.stringify(scan.playlistTrackCounts));
        let picked = 0;
        scan.playlistNamesChanged.connect(() => { scan.filterByPlaylist(pick); ++picked; });
        scan.scan("onelibrary", stick + "/PIONEER");
        tryVerify(() => !scan.busy && picked > 0, 120000, "scanned again, the playlist picked meanwhile");
        compare(scan.tracks.trackCount(), scan.playlistTrackCounts[pick], "the pick stands: " + pick);
        for (let i = 0; i < scan.tracks.trackCount(); ++i) {
            verify(scan.tracks.trackAt(i).playlistNames.indexOf(pick) >= 0, "every row is in " + pick);
        }
    }

    // Two rows staged; one's analysis file stops reading before the save.
    // The summary counts that row skipped and the other written.
    function test_aRowLeftAloneAtSaveTimeIsCountedSkipped() {
        const t = scannedCopy((stick) => stickFixture.plantCueTableRow(stick, -1, 3, 200000));
        verify(t.planted && t.planted.dat, "a second row was planted");
        compare(t.controller.cueTableRowCount, 2);
        t.controller.repairCueTables([]);
        compare(t.controller.cueTableStagedCount, 2);
        verify(stickFixture.replaceFileInCopy(t.planted.dat, "not an analysis file"));
        const committed = testCase.fixtureRoot + "/rekordbox" + t.planted.dat.substring((t.stick + "/PIONEER").length);
        verify(stickFixture.readText(committed) !== "not an analysis file", "the committed fixture is untouched");
        const summary = saveAndWait(t.session);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.written, 1, JSON.stringify(summary));
        compare(summary.skipped, 1, JSON.stringify(summary));
        compare(summary.total, 2, JSON.stringify(summary));
        tryVerify(() => !t.controller.busy && t.controller.cueTablesChecked, 300000, "the rescan finishes");
        compare(t.controller.cueTableRowCount, 0);
        compare(t.controller.cueTableLeftAloneCount, 1, "the row whose file stopped reading is left alone");
    }

    // A page over a scanned copy, as the hub hands it its controller.
    Component {
        id: stickPageComponent
        CueTablePage {
            width: 980
            height: 760
            stickLabel: "TESTSTICK"
        }
    }
    function pageOver(t) {
        const page = createTemporaryObject(stickPageComponent, testCase,
                                           {rekordboxPath: t.pioneer, enginePath: t.stick + "/Engine Library",
                                            sharedController: t.controller});
        verify(page !== null);
        return page;
    }

    // #82: a save that landed whole is said with the toast, as on every
    // other page that stages and saves, and opens no summary to close.
    function test_aCleanSaveIsSaidWithTheToast() {
        const t = scannedCopy();
        const page = pageOver(t);
        compare(t.controller.cueTableRowCount, 1, "precondition: the fixture's drifted row");
        t.controller.repairCueTables([]);
        const summary = saveAndWait(t.session);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.written, 1, JSON.stringify(summary));
        compare(summary.total, 1, JSON.stringify(summary));
        const toast = findChild(page, "savedToast");
        tryCompare(toast, "showing", true, 5000, "the save is said over the list");
        compare(findChild(toast, "confirmationToastLabel").text, "1 track repaired");
        wait(50);
        const dialog = findChild(page, "summaryDialog");
        verify(dialog === null || !dialog.visible, "no summary dialog over a save that landed whole");
    }

    // A save that did not land whole still opens the summary: a row was
    // skipped, which the toast would not say.
    function test_aSaveWithASkipStillOpensTheSummary() {
        const t = scannedCopy((stick) => stickFixture.plantCueTableRow(stick, -1, 3, 200000));
        verify(t.planted && t.planted.dat, "a second row was planted");
        const page = pageOver(t);
        t.controller.repairCueTables([]);
        verify(stickFixture.replaceFileInCopy(t.planted.dat, "not an analysis file"));
        const summary = saveAndWait(t.session);
        compare(summary.skipped, 1, JSON.stringify(summary));
        tryCompare(findChild(page, "summaryDialog"), "opened", true, 5000, "the skip is news: the summary says it");
        compare(findChild(page, "savedToast").showing, false, "and no toast calls it done");
        findChild(findChild(page, "summaryDialog"), "okButton").clicked();
    }

    Component {
        id: noteSpyComponent
        SignalSpy { signalName: "stagedWithNote" }
    }

    // A name that is a playlist in Engine and a folder in rekordbox and
    // OneLibrary (Browse lists it, browsing Engine): Browse's delete and
    // rename reach Engine's playlist only, and say the folders stay as
    // they are; the save leaves them. A name that is a folder alone, or
    // an Engine playlist holding another, is not deleted, saying why.
    function test_aFolderOfThePlaylistsNameIsLeftAlone() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        for (const name of ["Mixed", "Mixed R"]) {
            compare(stickFixture.plantPlaylist(stick, name, ["engine"], 0).length, 0, name);
            verify(stickFixture.plantFolder(stick, name, "rekordbox"), name);
            verify(stickFixture.plantFolder(stick, name, "onelibrary"), name);
        }
        verify(stickFixture.plantFolder(stick, "Only Folder", "rekordbox"));
        verify(stickFixture.plantFolder(stick, "Holder", "engine"));
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        const notes = createTemporaryObject(noteSpyComponent, testCase, {target: browse});

        verify(edited(browse, browse.deletePlaylist(pioneer, engine, "Mixed")), browse.errorMessage);
        compare(session.pendingCount, 1);
        compare(notes.count, 1, "told what stays");
        compare(notes.signalArguments[0][0], "\"Mixed\" is deleted from Engine when you Save. In rekordbox and "
                + "OneLibrary it is a folder, not a playlist, and it stays with everything in it.");
        verify(edited(browse, browse.renamePlaylist(pioneer, engine, "Mixed R", "Moved")), browse.errorMessage);
        compare(session.pendingCount, 2);
        compare(notes.count, 2);
        compare(notes.signalArguments[1][0], "\"Mixed R\" is renamed \"Moved\" in Engine when you Save. In "
                + "rekordbox and OneLibrary it is a folder, not a playlist, and it keeps its name.");

        verify(!edited(browse, browse.deletePlaylist(pioneer, engine, "Only Folder")));
        compare(browse.errorMessage, "\"Only Folder\" is not deleted. In rekordbox it is a folder, not a playlist, "
                + "and it stays with everything in it.");
        verify(!edited(browse, browse.renamePlaylist(pioneer, engine, "Only Folder", "Renamed Folder")));
        compare(browse.errorMessage, "\"Only Folder\" is not renamed. In rekordbox it is a folder, not a playlist, "
                + "and it keeps its name.");
        verify(!edited(browse, browse.deletePlaylist(pioneer, engine, "Holder")));
        compare(browse.errorMessage, "\"Holder\" is not deleted. In Engine it holds other playlists, and it stays "
                + "with them. To delete it there, delete or move those and Save first.");
        compare(session.pendingCount, 2, "nothing staged by the refusals");
        compare(notes.count, 2);

        const summary = saveAndWait(session);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.notes, "\"Mixed\" was not deleted in rekordbox and OneLibrary: there it is a folder, not a "
                + "playlist, and it stays with everything in it.\n\"Mixed R\" was not renamed in rekordbox and "
                + "OneLibrary: there it is a folder, not a playlist, and it keeps its name.",
                "the save's summary says what the edits left alone, as the staging did");
        for (const library of ["rekordbox", "onelibrary"]) {
            const folders = stickFixture.topLevelFoldersIn(stick, library);
            verify(folders.indexOf("Mixed") >= 0 && folders.indexOf("Mixed R") >= 0, library + ": " + folders);
        }
        const enginePlaylists = stickFixture.playlistsIn(stick, "engine");
        verify(enginePlaylists.indexOf("Mixed") < 0, "Engine's playlist deleted");
        verify(enginePlaylists.indexOf("Moved") >= 0 && enginePlaylists.indexOf("Mixed R") < 0, "Engine's renamed");
        verify(enginePlaylists.indexOf("Holder/Inside") >= 0, "the playlist inside Engine's Holder stays");
    }

    // Staging the delete of the playlists an Engine playlist holds is not
    // enough to delete it in the same Save: whether it holds others is read
    // from the stick. Deleting "Sets/Inside" and "Sets" in one session
    // leaves Engine's "Sets" as the words say, with the save's note; after
    // that Save, a second delete reaches it.
    function test_aPlaylistHoldingOthersGoesOnlyAfterASave() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        compare(stickFixture.plantPlaylist(stick, "Sets", ["rekordbox"], 1).length, 1);
        compare(stickFixture.fillEnginePlaylist(stick, "Sets", 1), 1);
        verify(stickFixture.plantFolder(stick, "Sets", "engine"), "Engine's Sets holds Sets/Inside");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        const notes = createTemporaryObject(noteSpyComponent, testCase, {target: browse});

        verify(edited(browse, browse.deletePlaylist(pioneer, engine, "Sets/Inside")), browse.errorMessage);
        compare(session.pendingCount, 1);
        verify(edited(browse, browse.deletePlaylist(pioneer, engine, "Sets")), browse.errorMessage);
        compare(session.pendingCount, 2);
        compare(notes.count, 1, "told what stays");
        compare(notes.signalArguments[0][0], "\"Sets\" is deleted from rekordbox when you Save. In Engine it holds "
                + "other playlists, and it stays with them. To delete it there, delete or move those and Save "
                + "first.");

        let summary = saveAndWait(session);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.notes, "\"Sets\" was not deleted in Engine: there it holds other playlists, which a delete "
                + "would take with it. Delete or move those, Save, then delete it again.");
        verify(stickFixture.playlistsIn(stick, "rekordbox").indexOf("Sets") < 0, "deleted from rekordbox");
        let enginePlaylists = stickFixture.playlistsIn(stick, "engine");
        verify(enginePlaylists.indexOf("Sets/Inside") < 0, "the one inside is gone: " + enginePlaylists);
        verify(enginePlaylists.indexOf("Sets") >= 0, "Engine's Sets stays after that Save: " + enginePlaylists);

        verify(edited(browse, browse.deletePlaylist(pioneer, engine, "Sets")), browse.errorMessage);
        compare(session.pendingCount, 1);
        summary = saveAndWait(session);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.notes, "", "nothing left alone this time");
        enginePlaylists = stickFixture.playlistsIn(stick, "engine");
        verify(enginePlaylists.indexOf("Sets") < 0, "the second delete reaches Engine: " + enginePlaylists);
    }

    // Kept over a restart, the delete and the rename are staged again
    // without a word (nothing pops up while edits are replayed), and the
    // save's summary still says what they left alone.
    function test_aLeftAloneNoteIsSaidAfterARestart() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        for (const name of ["Mixed", "Mixed R"]) {
            compare(stickFixture.plantPlaylist(stick, name, ["engine"], 0).length, 0, name);
            verify(stickFixture.plantFolder(stick, name, "rekordbox"), name);
        }
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        let browse = createTemporaryObject(playlistEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        verify(edited(browse, browse.deletePlaylist(pioneer, engine, "Mixed")), browse.errorMessage);
        verify(edited(browse, browse.renamePlaylist(pioneer, engine, "Mixed R", "Moved")), browse.errorMessage);
        compare(session.pendingCount, 2);
        // A restart: the controller gone without a discard, the session's
        // memory with it; the batch kept on this machine.
        browse.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        compare(session.pendingCount, 0);
        browse = createTemporaryObject(playlistEditComponent, testCase);
        const notes = createTemporaryObject(noteSpyComponent, testCase, {target: browse});
        const kept = createTemporaryObject(keptSpyComponent, testCase, {target: browse});
        verify(browse.keepLeftOverEdits(pioneer, engine), browse.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([2, 2]), JSON.stringify(refusals));
        compare(notes.count, 0, "nothing said while the edits are staged again");
        compare(session.pendingCount, 2);
        const summary = saveAndWait(session);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.notes, "\"Mixed\" was not deleted in rekordbox: there it is a folder, not a playlist, and "
                + "it stays with everything in it.\n\"Mixed R\" was not renamed in rekordbox: there it is a folder, "
                + "not a playlist, and it keeps its name.");
        verify(stickFixture.playlistsIn(stick, "engine").indexOf("Moved") >= 0, "Engine's renamed");
        browse.discardLeftOverEdits(pioneer, engine);
    }
    Component {
        id: keptSpyComponent
        SignalSpy { signalName: "leftOverEditsKept" }
    }
    Component {
        id: plannedSpyComponent
        SignalSpy { signalName: "deleteWithTracksPlanned" }
    }
    // The files `format`'s library on the stick lists in `playlist`.
    function playlistFilesOf(stick, format, playlist) {
        const scan = createTemporaryObject(scanControllerComponent, testCase);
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

    // "Delete playlist and its tracks" of a name that is a folder in
    // rekordbox and OneLibrary and a playlist in Engine: Engine's playlist
    // goes, the folders stay with what they hold, and no track goes on a
    // folder's word (the one inside it is not counted, nor struck out, and
    // is still listed after Save). Said before staging, when staged, and
    // by the save's summary. A name that is a folder alone is refused.
    function test_aDeleteWithTracksLeavesAFolderOfItsName() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        for (const library of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.plantFolder(stick, "Crate X", library), library);
        }
        const inside = stickFixture.plantPlaylist(stick, "Crate X/Inside", ["rekordbox", "onelibrary"], 1,
                                                 ["Crate X", "Inside"]);
        compare(inside.length, 1);
        compare(stickFixture.fillEnginePlaylist(stick, "Crate X", 2), 2);
        verify(stickFixture.plantFolder(stick, "Only Crate", "rekordbox"));
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const browse = createTemporaryObject(askingEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        const planned = createTemporaryObject(plannedSpyComponent, testCase, {target: browse});
        const notes = createTemporaryObject(noteSpyComponent, testCase, {target: browse});

        const onlyFolder = "\"Only Crate\" is not deleted. In rekordbox it is a folder, not a playlist, and it stays "
            + "with everything in it.";
        verify(!edited(browse, browse.planDeleteWithTracks(pioneer, engine, "Only Crate")));
        compare(browse.errorMessage, onlyFolder);
        verify(!edited(browse, browse.deletePlaylistWithTracks(pioneer, engine, "Only Crate", -1)));
        compare(browse.errorMessage, onlyFolder);
        compare(planned.count, 0, "nothing to ask about");
        compare(session.pendingCount, 0);

        verify(edited(browse, browse.planDeleteWithTracks(pioneer, engine, "Crate X")), browse.errorMessage);
        compare(planned.count, 1);
        const plan = planned.signalArguments[0][0];
        compare(JSON.stringify(plan.libraries), JSON.stringify(["Engine"]), "deleted from Engine only");
        compare(plan.leftAlone, "In rekordbox and OneLibrary it is a folder, not a playlist, and it stays with "
                + "everything in it.");
        compare(plan.going + plan.staying, 2, "Engine's two tracks, none on the folder's word: " + JSON.stringify(plan));
        compare(session.pendingCount, 0, "nothing staged by the question");

        verify(edited(browse, browse.deletePlaylistWithTracks(pioneer, engine, "Crate X", plan.going)),
               browse.errorMessage);
        compare(notes.count, 1, "told what stays");
        compare(notes.signalArguments[0][0], "\"Crate X\" is deleted from Engine when you Save. In rekordbox and "
                + "OneLibrary it is a folder, not a playlist, and it stays with everything in it.");
        verify(!browse.isTrackDeleteStaged(inside[0]), "the folder's track is not struck out");
        const summary = saveAndWait(session);
        compare(summary.error, "", JSON.stringify(summary));
        verify(summary.notes.indexOf("\"Crate X\" was not deleted in rekordbox and OneLibrary") >= 0, summary.notes);
        verify(stickFixture.playlistsIn(stick, "engine").indexOf("Crate X") < 0, "Engine's playlist is gone");
        for (const library of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.playlistsIn(stick, library).indexOf("Crate X/Inside") >= 0, "the folder's stays: " + library);
            compare(JSON.stringify(playlistFilesOf(stick, library, "Crate X/Inside")), JSON.stringify(inside),
                    "with its track: " + library);
        }
        browse.discardLeftOverEdits(pioneer, engine);
    }

    // The same for a name that is an Engine playlist holding others: it
    // stays in Engine with its own tracks, which do not count as going.
    function test_aDeleteWithTracksLeavesEnginesPlaylistHoldingOthers() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        compare(stickFixture.plantPlaylist(stick, "Holder", ["rekordbox", "onelibrary"], 1).length, 1);
        compare(stickFixture.fillEnginePlaylist(stick, "Holder", 2), 2);
        verify(stickFixture.plantFolder(stick, "Holder", "engine"), "Engine's Holder holds Holder/Inside");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        const enginesBefore = playlistFilesOf(stick, "engine", "Holder");
        compare(enginesBefore.length, 2, "precondition: Engine's Holder lists its two");
        const browse = createTemporaryObject(askingEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        const planned = createTemporaryObject(plannedSpyComponent, testCase, {target: browse});
        verify(edited(browse, browse.planDeleteWithTracks(pioneer, engine, "Holder")), browse.errorMessage);
        const plan = planned.signalArguments[0][0];
        compare(JSON.stringify(plan.libraries), JSON.stringify(["rekordbox", "OneLibrary"]));
        compare(plan.leftAlone, "In Engine it holds other playlists, and it stays with them. To delete it there, "
                + "delete or move those and Save first.");
        compare(plan.going + plan.staying, 1, "the one track of rekordbox's and OneLibrary's: " + JSON.stringify(plan));
        verify(edited(browse, browse.deletePlaylistWithTracks(pioneer, engine, "Holder", plan.going)), browse.errorMessage);
        for (const file of enginesBefore) {
            verify(!browse.isTrackDeleteStaged(file), "Engine's own tracks are not struck out");
        }
        const summary = saveAndWait(session);
        compare(summary.error, "", JSON.stringify(summary));
        verify(summary.notes.indexOf("\"Holder\" was not deleted in Engine") >= 0, summary.notes);
        verify(stickFixture.playlistsIn(stick, "rekordbox").indexOf("Holder") < 0, "rekordbox's is gone");
        verify(stickFixture.playlistsIn(stick, "engine").indexOf("Holder/Inside") >= 0, "Engine's stays");
        compare(JSON.stringify(playlistFilesOf(stick, "engine", "Holder")), JSON.stringify(enginesBefore),
                "with its own tracks");
        browse.discardLeftOverEdits(pioneer, engine);
    }

    // rekordbox and OneLibrary with a top-level playlist titled "Crate/Own",
    // Engine with Own in the folder Crate: two playlists of one spelling,
    // each with a track only it holds (#324).
    function stickWithTwoPlaylistsOfOneSpelling() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        compare(stickFixture.plantPlaylist(stick, "Crate/Own", ["rekordbox", "onelibrary"], 1, ["Crate/Own"]).length, 1);
        const engines = stickFixture.plantEnginePlaylistWithItsOwnTrack(stick, ["Crate", "Own"], "engines.mp3");
        verify(engines.length > 0, "Engine's Own in Crate");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        compare(JSON.stringify(playlistFilesOf(stick, "engine", "Crate/Own")), JSON.stringify([engines]), "precondition");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const browse = createTemporaryObject(askingEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        return {stick: stick, pioneer: pioneer, engine: engine, engines: engines, session: session, browse: browse};
    }
    readonly property string enginesCrateOwnStays: "In Engine it is another playlist, with other folders and another "
        + "name that only read the same, and it stays."

    // "Delete playlist and its tracks" of one of the two: the other stays
    // with its track, which is neither counted nor struck out, and its
    // file is on no list to delete. Said before, when staged and after.
    function test_aDeleteWithTracksLeavesAnotherPlaylistOfTheSameSpelling() {
        const t = stickWithTwoPlaylistsOfOneSpelling();
        const planned = createTemporaryObject(plannedSpyComponent, testCase, {target: t.browse});
        const notes = createTemporaryObject(noteSpyComponent, testCase, {target: t.browse});
        const titles = ["Crate/Own"];
        verify(edited(t.browse, t.browse.planDeleteWithTracks(t.pioneer, t.engine, "Crate/Own", titles)), t.browse.errorMessage);
        const plan = planned.signalArguments[0][0];
        compare(JSON.stringify(plan.libraries), JSON.stringify(["rekordbox", "OneLibrary"]));
        compare(plan.leftAlone, testCase.enginesCrateOwnStays);
        compare(plan.going + plan.staying, 1, "rekordbox's own track only: " + JSON.stringify(plan));
        verify(edited(t.browse, t.browse.deletePlaylistWithTracks(t.pioneer, t.engine, "Crate/Own", plan.going, titles)),
               t.browse.errorMessage);
        compare(notes.count, 1, "told what stays");
        compare(notes.signalArguments[0][0], "\"Crate/Own\" is deleted from rekordbox and OneLibrary when you Save. "
                + testCase.enginesCrateOwnStays);
        verify(!t.browse.isTrackDeleteStaged(t.engines), "Engine's track is not struck out");
        const summary = saveAndWait(t.session);
        compare(summary.error, "", JSON.stringify(summary));
        verify(summary.notes.indexOf("\"Crate/Own\" was not deleted in Engine: there it is another playlist") >= 0,
               summary.notes);
        for (const library of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.playlistsIn(t.stick, library).indexOf("Crate/Own") < 0, "gone from " + library);
        }
        compare(JSON.stringify(playlistFilesOf(t.stick, "engine", "Crate/Own")), JSON.stringify([t.engines]),
                "Engine's stays with its track");
        t.browse.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // The plain delete, the other way round: Engine's goes, the one
    // rekordbox and OneLibrary have stays.
    function test_aDeleteLeavesAnotherPlaylistOfTheSameSpelling() {
        const t = stickWithTwoPlaylistsOfOneSpelling();
        const notes = createTemporaryObject(noteSpyComponent, testCase, {target: t.browse});
        verify(edited(t.browse, t.browse.deletePlaylist(t.pioneer, t.engine, "Crate/Own", ["Crate", "Own"])),
               t.browse.errorMessage);
        compare(notes.count, 1, "told what stays");
        compare(notes.signalArguments[0][0], "\"Crate/Own\" is deleted from Engine when you Save. In rekordbox and "
                + "OneLibrary it is another playlist, with other folders and another name that only read the same, "
                + "and it stays.");
        const summary = saveAndWait(t.session);
        compare(summary.error, "", JSON.stringify(summary));
        verify(stickFixture.playlistsIn(t.stick, "engine").indexOf("Crate/Own") < 0, "Engine's is gone");
        for (const library of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.playlistsIn(t.stick, library).indexOf("Crate/Own") >= 0, "stays in " + library);
        }
        t.browse.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // Asked without titles, which of the two is meant is not known: neither
    // is deleted, with or without its tracks.
    function test_aDeleteThatCannotTellTwoPlaylistsOfOneSpellingIsRefused() {
        const t = stickWithTwoPlaylistsOfOneSpelling();
        const planned = createTemporaryObject(plannedSpyComponent, testCase, {target: t.browse});
        const refused = "\"Crate/Own\" is not deleted: rekordbox, OneLibrary and Engine have different playlists that "
            + "read the same, and Seabass cannot tell which one you mean. Scan the stick again, then delete it "
            + "from its row in Browse.";
        verify(!edited(t.browse, t.browse.deletePlaylist(t.pioneer, t.engine, "Crate/Own")));
        compare(t.browse.errorMessage, refused);
        verify(!edited(t.browse, t.browse.planDeleteWithTracks(t.pioneer, t.engine, "Crate/Own")));
        compare(t.browse.errorMessage, refused);
        verify(!edited(t.browse, t.browse.deletePlaylistWithTracks(t.pioneer, t.engine, "Crate/Own", -1)));
        compare(t.browse.errorMessage, refused);
        compare(planned.count, 0, "nothing to ask about");
        compare(t.session.pendingCount, 0, "nothing staged");
        t.browse.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // The same two playlists, with the same three tracks in both and a
    // fourth in no playlist of them, so an edit could land in either.
    function stickWithTwoPlaylistsOfOneSpellingSharingTracks() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        const extra = stickFixture.plantPlaylist(stick, "Spare", ["rekordbox", "onelibrary"], 4)[3];
        const inBoth = stickFixture.plantPlaylist(stick, "Crate/Own", ["rekordbox", "onelibrary"], 3, ["Crate/Own"]);
        compare(inBoth.length, 3);
        verify(extra && inBoth.indexOf(extra) < 0, "a fourth track");
        verify(stickFixture.plantEnginePlaylistOf(stick, ["Crate", "Own"], inBoth, [extra]), "Engine's Own in Crate");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            compare(JSON.stringify(playlistFilesOf(stick, library, "Crate/Own")), JSON.stringify(inBoth),
                    "precondition: " + library);
        }
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const browse = createTemporaryObject(askingEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        return {stick: stick, pioneer: pioneer, engine: engine, files: inBoth, extra: extra, session: session,
                browse: browse};
    }
    // One edit of "Crate/Own", asked of `browse`, and the files then in it.
    function trackEdit(browse, t, kind, titles) {
        const [a, b, c] = t.files;
        switch (kind) {
        case "remove":
            return {asked: edited(browse, browse.removeFromPlaylist(t.pioneer, t.engine, "Crate/Own", a, "A", titles)),
                    then: [b, c]};
        case "add":
            return {asked: edited(browse, browse.addToPlaylist(t.pioneer, t.engine, "Crate/Own", t.extra, "X", -1, "",
                                                               titles)), then: [a, b, c, t.extra]};
        case "add at a place":
            return {asked: edited(browse, browse.addToPlaylist(t.pioneer, t.engine, "Crate/Own", t.extra, "X", 0, "",
                                                               titles)), then: [t.extra, a, b, c]};
        default:
            return {asked: edited(browse, browse.moveInPlaylist(t.pioneer, t.engine, "Crate/Own", a, "A", 2, titles)),
                    then: [b, c, a]};
        }
    }

    // A track taken out, added or moved in one of two playlists of one
    // spelling leaves the other as it was, either way round, also when the
    // edit was kept over a restart.
    function test_aTrackEditLeavesAnotherPlaylistOfTheSameSpelling_data() {
        const rows = [];
        for (const kind of ["remove", "add", "add at a place", "move"]) {
            rows.push({tag: kind, kind: kind, ofEngine: false, kept: false});
        }
        rows.push({tag: "remove from Engine's", kind: "remove", ofEngine: true, kept: false});
        for (const kind of ["remove", "add at a place", "move"]) {
            rows.push({tag: kind + ", kept", kind: kind, ofEngine: false, kept: true});
        }
        return rows;
    }
    function test_aTrackEditLeavesAnotherPlaylistOfTheSameSpelling(data) {
        const t = stickWithTwoPlaylistsOfOneSpellingSharingTracks();
        const notes = createTemporaryObject(noteSpyComponent, testCase, {target: t.browse});
        const edit = trackEdit(t.browse, t, data.kind, data.ofEngine ? ["Crate", "Own"] : ["Crate/Own"]);
        verify(edit.asked, t.browse.errorMessage);
        const other = data.ofEngine ? "rekordbox and OneLibrary" : "Engine";
        const told = notes.signalArguments.map(args => args[0]);
        let browse = t.browse;
        let session = t.session;
        if (data.kept) {
            browse.destroy();
            wait(50);
            EditSessionRegistry.discardAll();
            browse = createTemporaryObject(askingEditComponent, testCase);
            const kept = createTemporaryObject(keptSpyComponent, testCase, {target: browse});
            verify(browse.keepLeftOverEdits(t.pioneer, t.engine), browse.errorMessage);
            tryCompare(kept, "count", 1, 60000);
            compare(kept.signalArguments[0][0], 1, JSON.stringify(kept.signalArguments[0][2]));
            session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(t.pioneer));
        }
        const summary = saveAndWait(session);
        compare(summary.error, "", JSON.stringify(summary));
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            const edited = (library === "engine") === data.ofEngine;
            compare(JSON.stringify(playlistFilesOf(t.stick, library, "Crate/Own")),
                    JSON.stringify(edited ? edit.then : t.files), library + (edited ? " is edited" : " stays"));
        }
        compare(JSON.stringify(told), JSON.stringify(["In " + other + " \"Crate/Own\" is another playlist, with other "
                + "folders and another name that only read the same, and it stays as it is."]), "told when staged");
        verify(summary.notes.indexOf("\"Crate/Own\" was left as it is in " + other + ": there it is another playlist") >= 0,
               summary.notes);
        browse.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // Asked without titles, which of the two is meant is not known.
    function test_aTrackEditThatCannotTellTwoPlaylistsOfOneSpellingIsRefused() {
        const t = stickWithTwoPlaylistsOfOneSpellingSharingTracks();
        for (const kind of ["remove", "add", "move"]) {
            verify(!trackEdit(t.browse, t, kind, []).asked, kind + " is refused");
            compare(t.browse.errorMessage, "\"Crate/Own\" is not changed: rekordbox, OneLibrary and Engine have different "
                    + "playlists that read the same, and Seabass cannot tell which one you mean. Rename one of them "
                    + "and Save, then try again.");
        }
        compare(t.session.pendingCount, 0, "nothing staged");
        t.browse.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // A track dragged out of one of the two into another playlist leaves
    // the one asked for only.
    function test_aTrackMovedOutLeavesAnotherPlaylistOfTheSameSpelling() {
        const t = stickWithTwoPlaylistsOfOneSpellingSharingTracks();
        stickFixture.plantPlaylist(t.stick, "Elsewhere", ["rekordbox", "onelibrary"], 0);
        verify(stickFixture.playlistsIn(t.stick, "onelibrary").indexOf("Elsewhere") >= 0, "planted");
        verify(edited(t.browse, t.browse.addToPlaylist(t.pioneer, t.engine, "Elsewhere", t.files[0], "A", -1, "Crate/Own",
                                                       ["Elsewhere"], ["Crate/Own"])), t.browse.errorMessage);
        const summary = saveAndWait(t.session);
        compare(summary.error, "", JSON.stringify(summary));
        for (const library of ["rekordbox", "onelibrary"]) {
            compare(JSON.stringify(playlistFilesOf(t.stick, library, "Elsewhere")), JSON.stringify([t.files[0]]), library);
            compare(JSON.stringify(playlistFilesOf(t.stick, library, "Crate/Own")), JSON.stringify(t.files.slice(1)), library);
        }
        compare(JSON.stringify(playlistFilesOf(t.stick, "engine", "Crate/Own")), JSON.stringify(t.files), "Engine's stays");
        t.browse.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // Kept over a restart, a delete still knows which of the two it was.
    function test_aKeptDeleteLeavesAnotherPlaylistOfTheSameSpelling_data() {
        return [{tag: "plain", withTracks: false}, {tag: "with its tracks", withTracks: true}];
    }
    function test_aKeptDeleteLeavesAnotherPlaylistOfTheSameSpelling(data) {
        const t = stickWithTwoPlaylistsOfOneSpelling();
        const titles = ["Crate/Own"];
        verify(edited(t.browse, data.withTracks
                      ? t.browse.deletePlaylistWithTracks(t.pioneer, t.engine, "Crate/Own", -1, titles)
                      : t.browse.deletePlaylist(t.pioneer, t.engine, "Crate/Own", titles)), t.browse.errorMessage);
        t.browse.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        const browse = createTemporaryObject(askingEditComponent, testCase);
        const kept = createTemporaryObject(keptSpyComponent, testCase, {target: browse});
        verify(browse.keepLeftOverEdits(t.pioneer, t.engine), browse.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([1, 1]), JSON.stringify(refusals));
        verify(!browse.isTrackDeleteStaged(t.engines), "Engine's track is not struck out");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(t.pioneer));
        const summary = saveAndWait(session);
        compare(summary.error, "", JSON.stringify(summary));
        verify(stickFixture.playlistsIn(t.stick, "rekordbox").indexOf("Crate/Own") < 0, "rekordbox's is gone");
        compare(JSON.stringify(playlistFilesOf(t.stick, "engine", "Crate/Own")), JSON.stringify([t.engines]),
                "Engine's stays with its track");
        browse.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // Renamed and deleted in one batch, asked without titles: the save goes
    // by the ones the stick has, with the new name. OneLibrary's, put in
    // the place of the one meant after the delete was staged, only reads
    // the same and stays.
    function test_aDeleteOfARenamedPlaylistStillKnowsItsTitlesAtSave_data() {
        return [{tag: "plain", withTracks: false}, {tag: "with its tracks", withTracks: true}];
    }
    function test_aDeleteOfARenamedPlaylistStillKnowsItsTitlesAtSave(data) {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        compare(stickFixture.plantPlaylist(stick, "Crate/Own", ["rekordbox", "onelibrary"], 1, ["Crate", "Own"]).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        const browse = createTemporaryObject(askingEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        verify(edited(browse, browse.renamePlaylist(pioneer, engine, "Crate/Own", "Mine", ["Crate", "Own"])),
               browse.errorMessage);
        verify(edited(browse, data.withTracks ? browse.deletePlaylistWithTracks(pioneer, engine, "Crate/Mine", -1)
                                              : browse.deletePlaylist(pioneer, engine, "Crate/Mine")), browse.errorMessage);
        verify(stickFixture.nameOneLibraryPlaylist(stick, "Own", "Elsewhere"));
        verify(stickFixture.nameOneLibraryPlaylist(stick, "Playlist 002", "Crate/Mine"));
        const summary = saveAndWait(session);
        compare(summary.error, "", JSON.stringify(summary));
        const rekordbox = stickFixture.playlistsIn(stick, "rekordbox");
        verify(rekordbox.indexOf("Crate/Mine") < 0 && rekordbox.indexOf("Crate/Own") < 0, "rekordbox's is gone");
        verify(stickFixture.playlistsIn(stick, "onelibrary").indexOf("Crate/Mine") >= 0, "OneLibrary's, another, stays");
        verify(summary.notes.indexOf("\"Crate/Mine\" was not deleted in OneLibrary: there it is another playlist") >= 0,
               summary.notes);
        browse.discardLeftOverEdits(pioneer, engine);
    }

    // Deleted under the new name its folder has in this batch, a playlist
    // is known on the stick by the old one: Engine's Slash/Inside, with
    // "Slash" renamed "Dash". OneLibrary's own "Slash/Inside" is another.
    function test_aDeleteInsideARenamedPlaylistLeavesAnotherOfTheOldSpelling() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        verify(stickFixture.plantFolder(stick, "Slash", "engine"), "Engine's Slash holds Slash/Inside");
        verify(stickFixture.nameOneLibraryPlaylist(stick, "Playlist 002", "Slash/Inside"));
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        const browse = createTemporaryObject(askingEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        const planned = createTemporaryObject(plannedSpyComponent, testCase, {target: browse});
        verify(edited(browse, browse.renamePlaylist(pioneer, engine, "Slash", "Dash")), browse.errorMessage);
        verify(edited(browse, browse.planDeleteWithTracks(pioneer, engine, "Dash/Inside", ["Dash", "Inside"])),
               browse.errorMessage);
        const plan = planned.signalArguments[0][0];
        compare(JSON.stringify(plan.libraries), JSON.stringify(["Engine"]));
        compare(plan.going + plan.staying, 0, "none of OneLibrary's: " + JSON.stringify(plan));
        verify(edited(browse, browse.deletePlaylist(pioneer, engine, "Dash/Inside", ["Dash", "Inside"])), browse.errorMessage);
        const summary = saveAndWait(session);
        compare(summary.error, "", JSON.stringify(summary));
        verify(stickFixture.playlistsIn(stick, "engine").indexOf("Dash/Inside") < 0, "Engine's is gone");
        verify(stickFixture.playlistsIn(stick, "onelibrary").indexOf("Slash/Inside") >= 0, "OneLibrary's stays");
        browse.discardLeftOverEdits(pioneer, engine);
    }

    // Kept over a restart, the delete with its tracks goes by the same
    // rule: staged while Engine's "Box Two" held none, refused when kept on
    // a stick where it holds a playlist by then.
    function test_aKeptDeleteWithTracksOfAPlaylistHoldingOthersIsRefused() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        compare(stickFixture.fillEnginePlaylist(stick, "Box Two", 1), 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        let browse = createTemporaryObject(askingEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        verify(edited(browse, browse.deletePlaylistWithTracks(pioneer, engine, "Box Two", -1)), browse.errorMessage);
        verify(session.pendingCount >= 1);
        browse.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        verify(stickFixture.plantFolder(stick, "Box Two", "engine"), "Engine's Box Two holds Box Two/Inside now");
        browse = createTemporaryObject(askingEditComponent, testCase);
        const kept = createTemporaryObject(keptSpyComponent, testCase, {target: browse});
        verify(browse.keepLeftOverEdits(pioneer, engine), browse.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([0, 1]), JSON.stringify(refusals));
        compare(JSON.stringify(refusals), JSON.stringify(["\"Box Two\" is not deleted. In Engine it holds other "
                                                          + "playlists, and it stays with them. To delete it there, "
                                                          + "delete or move those and Save first."]));
        compare(session.pendingCount, 0, "nothing staged");
        browse.discardLeftOverEdits(pioneer, engine);
    }

    // A name that is a folder in rekordbox and OneLibrary, and in Engine a
    // playlist holding others (the same folder in two formats): renamed in
    // Engine alone, the playlists inside would be split between two
    // names, so the rename is refused, saying why and what to do.
    function test_aFolderHoldingPlaylistsInTwoFormatsIsNotRenamed() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            verify(stickFixture.plantFolder(stick, "Crate", library), library);
        }
        compare(stickFixture.plantPlaylist(stick, "Crate/Inside", ["rekordbox", "onelibrary"], 0, ["Crate", "Inside"]).length, 0);
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            verify(stickFixture.playlistsIn(stick, library).indexOf("Crate/Inside") >= 0, "precondition: " + library);
        }
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        verify(!edited(browse, browse.renamePlaylist(pioneer, engine, "Crate", "Box")));
        compare(browse.errorMessage, "\"Crate\" is not renamed. In rekordbox and OneLibrary it is a folder, and in "
                + "Engine a playlist holding other playlists: renamed in Engine only, it would be \"Box\" there and "
                + "still \"Crate\" in rekordbox and OneLibrary. Rename the folder in rekordbox and the playlist in "
                + "Engine DJ instead.");
        compare(session.pendingCount, 0, "nothing staged");
    }

    // A library on the stick that cannot be read (a folder where
    // export.pdb should be) is not one without the playlist: the edit is
    // refused, naming it, instead of left out of it or making the
    // playlist there.
    function test_anUnreadableLibraryRefusesTheEdit() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        compare(stickFixture.plantPlaylist(stick, "Mixed", ["rekordbox", "onelibrary"], 0).length, 0);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        verify(browseFixture.removeFile(pioneer + "/rekordbox/export.pdb"));
        verify(stickFixture.makeDirectory(pioneer + "/rekordbox/export.pdb"));
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        const words = "Seabass could not read the playlists of rekordbox on this stick, so nothing is staged. Check "
            + "the stick (Library Health), then try again.";
        verify(!edited(browse, browse.deletePlaylist(pioneer, engine, "Mixed")));
        compare(browse.errorMessage, words);
        verify(!edited(browse, browse.createPlaylistWhereMissing(pioneer, engine, "Mixed")));
        compare(browse.errorMessage, words);
        compare(session.pendingCount, 0, "nothing staged: " + JSON.stringify(session.pendingDescriptions));
    }

    // The same refusal for a rename kept over a restart: staged while
    // Engine's "Crate" held nothing (renamed there, the empty rekordbox
    // folder keeps its name), it is refused when kept on a stick where
    // Engine's holds a playlist by then, and nothing is staged.
    function test_aKeptRenameOfAFolderInTwoFormatsIsRefused() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        verify(stickFixture.plantFolder(stick, "Crate", "rekordbox"));
        compare(stickFixture.plantPlaylist(stick, "Crate", ["engine"], 0).length, 0);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        let browse = createTemporaryObject(playlistEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        verify(edited(browse, browse.renamePlaylist(pioneer, engine, "Crate", "Box")), browse.errorMessage);
        compare(session.pendingCount, 1, "staged: Engine's Crate holds nothing yet");
        browse.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        verify(stickFixture.plantFolder(stick, "Crate", "engine"), "Engine's Crate holds Crate/Inside now");
        browse = createTemporaryObject(playlistEditComponent, testCase);
        const kept = createTemporaryObject(keptSpyComponent, testCase, {target: browse});
        verify(browse.keepLeftOverEdits(pioneer, engine), browse.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([0, 1]), JSON.stringify(refusals));
        compare(JSON.stringify(refusals), JSON.stringify([
            "\"Crate\" is not renamed. In rekordbox it is a folder, and in Engine a playlist holding other playlists: "
            + "renamed in Engine only, it would be \"Box\" there and still \"Crate\" in rekordbox. Rename the folder "
            + "in rekordbox and the playlist in Engine DJ instead."]));
        compare(session.pendingCount, 0, "nothing staged");
        browse.discardLeftOverEdits(pioneer, engine);
    }

    // An add by a name that is a playlist in OneLibrary and a folder in
    // rekordbox: the folder takes no tracks, so it is left out, and the
    // page is asked first, naming it; added anyway, the save leaves the
    // folder alone and has nothing to say of it.
    function test_anAddLeavesAFolderOfItsNameOut() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        const files = stickFixture.plantPlaylist(stick, "Source", ["rekordbox", "onelibrary"], 1);
        compare(files.length, 1);
        compare(stickFixture.plantPlaylist(stick, "Mixed A", ["onelibrary"], 0).length, 0);
        verify(stickFixture.plantFolder(stick, "Mixed A", "rekordbox"));
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        const browse = createTemporaryObject(askingEditComponent, testCase);
        const spy = createTemporaryObject(addSpyComponent, testCase, {target: browse});
        verify(browse.addToPlaylist(pioneer, engine, "Mixed A", files[0], "Source One"));
        tryCompare(browse, "busy", false, 60000);
        compare(browse.errorMessage, "");
        compare(spy.count, 1, "asked");
        const args = spy.signalArguments[0];
        compare(JSON.stringify(args[3]), "[]", "every library holding the playlist has the track");
        compare(JSON.stringify(args[5]), JSON.stringify(["OneLibrary"]), "the one it reaches");
        compare(JSON.stringify(args[6]), JSON.stringify(["rekordbox"]), "the folder, left out");
        compare(session.pendingCount, 0, "nothing staged while the page asks");
        browse.addAnyway("Mixed A", files[0]);
        compare(session.pendingCount, 1);
        const summary = saveAndWait(session);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.notes, "\"Source One\" was not added to \"Mixed A\" in rekordbox: there it is a folder, not "
                + "a playlist.", "the save's summary says the folder was left out");
        verify(stickFixture.topLevelFoldersIn(stick, "rekordbox").indexOf("Mixed A") >= 0, "the folder stays");

        // Nothing but folders of that name: refused, saying so.
        verify(stickFixture.plantFolder(stick, "Only Folder", "rekordbox"));
        verify(browse.addToPlaylist(pioneer, engine, "Only Folder", files[0], "Source One"));
        tryCompare(browse, "busy", false, 60000);
        compare(browse.errorMessage, "\"Only Folder\" is a folder in rekordbox, not a playlist, so it takes no tracks.");
        compare(spy.count, 1, "not asked");
        compare(session.pendingCount, 0);
    }

    // #361: a folder in rekordbox over an Engine playlist that holds only
    // playlists is a folder on both sides: the add leaves rekordbox out,
    // naming the folder. Once Engine's playlist holds tracks of its own,
    // rekordbox takes the add too (into the folder's "<name> tracks").
    function test_anAddToAFolderOverAnEnginePlaylistGoesByItsTracks() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        const files = stickFixture.plantPlaylist(stick, "Source", ["rekordbox", "onelibrary"], 2);
        compare(files.length, 2);
        verify(stickFixture.plantFolder(stick, "Shelf", "rekordbox"));
        verify(stickFixture.plantFolder(stick, "Shelf", "engine"));
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const browse = createTemporaryObject(askingEditComponent, testCase);
        const spy = createTemporaryObject(addSpyComponent, testCase, {target: browse});
        verify(browse.addToPlaylist(pioneer, engine, "Shelf", files[0], "Source One"));
        tryCompare(browse, "busy", false, 60000);
        compare(browse.errorMessage, "");
        compare(spy.count, 1, "asked");
        compare(JSON.stringify(spy.signalArguments[0][6]), JSON.stringify(["rekordbox"]),
                "Engine's playlist holds no tracks: rekordbox's folder is left out");

        verify(stickFixture.fillEnginePlaylist(stick, "Shelf", 1) > 0, "Engine's Shelf lists tracks");
        verify(browse.addToPlaylist(pioneer, engine, "Shelf", files[1], "Source Two"));
        tryCompare(browse, "busy", false, 60000);
        compare(browse.errorMessage, "");
        compare(spy.count, 2, "asked: Engine lacks the file");
        compare(JSON.stringify(spy.signalArguments[1][6]), "[]", "the folder takes it, by its tracks child");
    }

    // A track added at a place into a new playlist still counts in it, and
    // shows at its place, after the playlist is renamed before Save.
    function test_aPlacedAddCountsAfterItsNewPlaylistIsRenamed() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        const files = stickFixture.plantPlaylist(stick, "Source", ["rekordbox", "onelibrary"], 1);
        compare(files.length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        verify(edited(browse, browse.createPlaylist(pioneer, engine, "Fresh")), browse.errorMessage);
        verify(edited(browse, browse.addToPlaylist(pioneer, engine, "Fresh", files[0], "Source One", 0)),
               browse.errorMessage);
        compare(browse.trackCountChange("Fresh"), 1);
        verify(edited(browse, browse.renamePlaylist(pioneer, engine, "Fresh", "Fresher")), browse.errorMessage);
        compare(JSON.stringify(browse.newPlaylists), JSON.stringify(["Fresher"]));
        verify(browse.isAdditionStaged("Fresher", files[0]));
        compare(browse.trackCountChange("Fresher"), 1, "the placed add counts under the new name");
        const placed = browse.pendingMoves["Fresher"] ?? [];
        compare(placed.length, 1, "shown at its place");
        compare(JSON.stringify([placed[0].filePath, placed[0].toIndex, placed[0].addedAt]),
                JSON.stringify([files[0], 0, true]), "as added");
    }
}
