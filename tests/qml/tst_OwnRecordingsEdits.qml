// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The playlist editor with the row Own Recordings, on copies of a real
// stick: edits answered after another one, those waiting beside an
// import's or another controller's, the saves that take both, their undo
// and cancel, and edits that would break the tree. The row itself, the
// Recordings page and what the editor makes or refuses for the row's
// playlist are in tst_OwnRecordings.qml (split 2026-12-19).
TestCase {
    id: testCase
    name: "OwnRecordingsEdits"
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

    // The listing has come back: every read the page started has returned
    // and been delivered.
    function settle(page) {
        verify(browseFixture.waitForScans());
        wait(50);
    }

    function sidebar(page) {
        return findChild(page, "playlistList");
    }

    function titles(page) {
        const tracks = findChild(page, "scanController").tracks;
        const shown = [];
        for (let i = 0; i < tracks.trackCount(); ++i) {
            shown.push(tracks.trackAt(i).title);
        }
        return shown.join("|");
    }

    Component {
        id: signalSpy
        SignalSpy {}
    }

    // tests/qml/ -> tests/fixtures/anonymized_library.
    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }
    Component {
        id: scanComponent
        ScanController {}
    }
    // The tracks of `playlist` as `format`'s library on the stick lists
    // them, read afresh.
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

    // Save, as the page's button does; the summary.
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

    // Answers "Not in every library" with "add anyway" by itself: the
    // fixture's Engine has none of the tracks.
    Component {
        id: realEditsComponent
        PlaylistEditController {
            onAdditionNeedsLibraries: (playlist, filePath) => addAnyway(playlist, filePath)
        }
    }
    // A stick copy with "Own Recordings" in the libraries named, and a
    // track both rekordbox libraries list (by its playlist "Picked").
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
    // One call of the editor's, its lookup done: its refusal, "" for none.
    function edited(edits, accepted) {
        if (!accepted) {
            return edits.errorMessage;
        }
        tryCompare(edits, "busy", false, 60000);
        return edits.errorMessage;
    }
    // A folder's delete staged the way Browse stages it: planned, then
    // asked for with what the plan found in it. The plan, null for none.
    function plannedFolderDelete(edits, pioneer, engine, titles) {
        const spy = signalSpy.createObject(testCase, {target: edits, signalName: "folderDeletePlanned"});
        const asked = edits.planFolderDelete(pioneer, engine, titles);
        tryCompare(edits, "busy", false, 60000);
        const plan = asked && spy.count === 1 ? spy.signalArguments[0][0] : null;
        spy.destroy();
        return plan;
    }

    // The page's answer to "Not in every library" decides for both: the
    // playlist is not made for an add that is dropped.
    Component {
        id: droppingEditsComponent
        PlaylistEditController {
            onAdditionNeedsLibraries: (playlist, filePath) => dropAddition(playlist, filePath)
        }
    }

    // A plain add asked about ("Not in every library") and answered after
    // the playlist was staged to be made where it is missing is looked at
    // again: it would go into the libraries it was looked up in only. It
    // is refused, saying to add it again, which then goes into every one.
    Component {
        id: askingEditsComponent
        PlaylistEditController {}
    }
    function test_aPlainAddAnsweredAfterACreateIsCheckedAgain() {
        const t = ownStick(["onelibrary", "engine"]);
        const files = stickFixture.plantPlaylist(t.stick, "Picked Two", ["rekordbox", "onelibrary"], 2);
        compare(files.length, 2);
        const edits = createTemporaryObject(askingEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        const asked = signalSpy.createObject(testCase, {target: edits, signalName: "additionNeedsLibraries"});
        compare(edited(edits, edits.addToPlaylist(t.pioneer, t.engine, "Own Recordings", files[0], "First")), "");
        compare(asked.count, 1, "Engine DJ has no row for it: asked");
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", files[1],
                                                                       "Second")), "");
        compare(asked.count, 2);
        compare(t.session.pendingCount, 0, "nothing staged while both ask");
        edits.addAnyway("Own Recordings", files[1]);
        compare(t.session.pendingCount, 2, "made in rekordbox, with the second add");
        verify(edits.isMadeWhereMissing("Own Recordings"));
        edits.addAnyway("Own Recordings", files[0]);
        compare(edits.errorMessage, "\"Own Recordings\" waits to be made by Save in the libraries that lack it now. "
                + "Add \"First\" to it again.");
        compare(t.session.pendingCount, 2, "the first add is not staged into OneLibrary and Engine DJ alone");
        compare(edited(edits, edits.addToPlaylist(t.pioneer, t.engine, "Own Recordings", files[0], "First")), "");
        compare(asked.count, 3);
        edits.addAnyway("Own Recordings", files[0]);
        compare(edits.errorMessage, "");
        compare(t.session.pendingCount, 3, "added again: into every library");
        const summary = saveStick(t.stick);
        compare(summary.error, "", JSON.stringify(summary));
        for (const format of ["rekordbox", "onelibrary"]) {
            compare(JSON.stringify(playlistFiles(t.stick, format, "Own Recordings").sort()),
                    JSON.stringify(files.slice().sort()), format + " has both");
        }
        asked.destroy();
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // The same for the import's create of the playlist staged while a
    // plain add asks: the answer is refused, as the add would be now.
    function test_aPlainAddAnsweredAfterTheImportsCreateIsRefused() {
        realAppSettings.experimentalFeaturesEnabled = true;
        const t = ownStick(["onelibrary", "engine"]);
        verify(browseFixture.writeRecording(t.stick + "/Sessions/Session-0018.wav", 1, false, testCase.base));
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 660, stickLabel: "TESTSTICK", rekordboxPath: t.pioneer, enginePath: t.engine,
            playbackController: realPlayback, appSettingsController: realAppSettings});
        const scan = findChild(page, "scanController");
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 60000, "the stick is read");
        const edits = page.playlistEditController;
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        compare(edited(edits, edits.addToPlaylist(t.pioneer, t.engine, "Own Recordings", t.file, "Picked")), "");
        const dialog = findChild(page, "missingLibrariesDialog");
        tryCompare(dialog, "opened", true, 30000);
        compare(t.session.pendingCount, 0, "nothing staged while it asks");

        const computer = stickFixture.scratchDirectory();
        verify(artworkFixture.writeNoiseWav(computer + "/late set.wav", 3, 0, 22));
        page.importFiles([fileUrl(computer + "/late set.wav")], "Own Recordings", false, -1);
        const importer = page.trackImportController;
        tryCompare(importer, "busy", false, 120000);
        compare(importer.errorMessage, "");
        compare(importer.stagedPlaylistIsNew, true, "made in rekordbox by the import");
        const waiting = t.session.pendingCount;
        verify(waiting > 0, "the import is staged");

        findChild(page, "addAnywayButton").clicked();
        tryCompare(dialog, "visible", false);
        compare(edits.errorMessage, "\"Own Recordings\" is made by the import waiting for Save. Save first, then add "
                + "tracks to it.");
        compare(t.session.pendingCount, waiting, "the add is not staged beside the import's create");
        compare(edits.isAdditionStaged("Own Recordings", t.file), false);
        importer.dropStaged();
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // "Delete playlist and its tracks" waits for the create made where
    // missing as the plain delete does: refused in its lookup when the
    // create was staged meanwhile, and at once when it is staged already.
    // Kept over a restart behind the create, it is refused the same way.
    function test_aDeleteWithTracksWaitsForTheCreate() {
        const t = ownStick(["rekordbox", "onelibrary"]);
        let edits = createTemporaryObject(askingEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        const words = "\"Own Recordings\" waits to be made by Save in the libraries that lack it. Save first, then "
            + "delete it.";
        let planned = signalSpy.createObject(testCase, {target: edits, signalName: "deleteWithTracksPlanned"});
        verify(edits.createPlaylistWhereMissing(t.pioneer, t.engine, "Own Recordings"));
        verify(edits.busy, "precondition: the create's lookup runs");
        verify(edits.planDeleteWithTracks(t.pioneer, t.engine, "Own Recordings"), "nothing staged yet to refuse");
        verify(edits.deletePlaylistWithTracks(t.pioneer, t.engine, "Own Recordings", -1));
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, words, "refused when its lookup's turn came");
        compare(planned.count, 0, "not asked about");
        compare(t.session.pendingCount, 1, "the create alone: " + JSON.stringify(t.session.pendingDescriptions));
        verify(edits.isMadeWhereMissing("Own Recordings"));

        verify(!edits.deletePlaylistWithTracks(t.pioneer, t.engine, "Own Recordings", -1), "refused at once");
        compare(edits.errorMessage, words);
        verify(!edits.planDeleteWithTracks(t.pioneer, t.engine, "Own Recordings"), "asked: refused at once");
        compare(edits.errorMessage, words);
        verify(!edits.busy, "nothing looked up");
        compare(t.session.pendingCount, 1);
        planned.destroy();

        // A kept batch with the delete behind the create, written by hand
        // (the page stages no such pair): the create is kept, the delete
        // refused.
        const file = edits.leftOverEditsFile(t.pioneer, t.engine);
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        const batch = JSON.parse(stickFixture.readText(file));
        compare(batch.edits.length, 1);
        const doomed = Object.assign({}, batch.edits[0]);
        doomed.kind = "deleteWithTracks";
        doomed.toIndex = -1;
        batch.edits.push(doomed);
        verify(stickFixture.writeText(file, JSON.stringify(batch)));
        edits = createTemporaryObject(askingEditsComponent, testCase);
        const kept = signalSpy.createObject(testCase, {target: edits, signalName: "leftOverEditsKept"});
        verify(edits.keepLeftOverEdits(t.pioneer, t.engine), edits.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        kept.destroy();
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([1, 2]), JSON.stringify(refusals));
        compare(JSON.stringify(refusals), JSON.stringify([words]));
        compare(t.session.pendingCount, 1, "the create alone: " + JSON.stringify(t.session.pendingDescriptions));
        t.session.discard();
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // A staged delete with its tracks shuts the row's ways in as a plain
    // delete does: nothing is made where missing or added to it.
    function test_aDeleteWithTracksKeepsTheRowsWaysShut() {
        const t = ownStick([]);
        compare(stickFixture.plantPlaylist(t.stick, "Own Recordings", ["rekordbox", "onelibrary"], 1).length, 1);
        const edits = createTemporaryObject(askingEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        compare(edited(edits, edits.deletePlaylistWithTracks(t.pioneer, t.engine, "Own Recordings", -1)), "");
        verify(edits.isPlaylistStaged("Own Recordings"));
        const staged = t.session.pendingCount;
        verify(staged >= 1);
        const words = "\"Own Recordings\" is to be deleted when you Save. Keep it first (the row's menu), then add to it.";
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", t.file,
                                                                       "Picked")), words);
        compare(edited(edits, edits.createPlaylistWhereMissing(t.pioneer, t.engine, "Own Recordings")), words);
        compare(t.session.pendingCount, staged, "nothing more staged: " + JSON.stringify(t.session.pendingDescriptions));
        edits.keepPlaylist("Own Recordings");
        compare(t.session.pendingCount, 0, "Keep takes it back, its tracks with it");
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // One ask, one answer: the same track asked into the same playlist
    // again while the first ask waits is not asked a second time, on
    // either way in.
    function test_theSameAddIsAskedOnce() {
        const t = ownStick(["rekordbox", "onelibrary", "engine"]);
        const edits = createTemporaryObject(askingEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        const asked = signalSpy.createObject(testCase, {target: edits, signalName: "additionNeedsLibraries"});
        compare(edited(edits, edits.addToPlaylist(t.pioneer, t.engine, "Own Recordings", t.file, "Picked")), "");
        compare(asked.count, 1, "Engine DJ has no row for it: asked");
        compare(edited(edits, edits.addToPlaylist(t.pioneer, t.engine, "Own Recordings", t.file, "Picked")), "");
        compare(asked.count, 1, "asked again while the first waits: not a second ask");
        edits.dropAddition("Own Recordings", t.file);
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", t.file,
                                                                       "Picked")), "");
        compare(asked.count, 2, "answered, it may be asked again");
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", t.file,
                                                                       "Picked")), "");
        compare(asked.count, 2, "the row's way in asks once too");
        edits.addAnyway("Own Recordings", t.file);
        compare(t.session.pendingCount, 1, "the one add");
        edits.addAnyway("Own Recordings", t.file);
        compare(t.session.pendingCount, 1, "a second answer finds nothing waiting");
        asked.destroy();
        t.session.discard();
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // An ask still out is void once the session is discarded (Discard
    // all), or the controller is used for another stick: the page hears
    // so, and an answer coming after stages nothing.
    function test_anAskOutlivesNoDiscardAndNoOtherStick() {
        const t = ownStick(["rekordbox", "onelibrary"]);
        const edits = createTemporaryObject(askingEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        const asked = signalSpy.createObject(testCase, {target: edits, signalName: "additionNeedsLibraries"});
        const dropped = signalSpy.createObject(testCase, {target: edits, signalName: "waitingAdditionsDropped"});
        compare(edited(edits, edits.createPlaylist(t.pioneer, t.engine, "Spare")), "");
        compare(t.session.pendingCount, 1, "something staged, for the discard to discard");
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", t.file,
                                                                       "Picked")), "");
        compare(asked.count, 1);
        EditSessionRegistry.discardAll();
        compare(t.session.pendingCount, 0);
        compare(dropped.count, 1, "the page is told the ask is void");
        edits.addAnyway("Own Recordings", t.file);
        compare(t.session.pendingCount, 0, "an answer after the discard stages nothing");
        compare(edits.isNewPlaylistStaged("Own Recordings"), false);

        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", t.file,
                                                                       "Picked")), "");
        compare(asked.count, 2);
        const other = ownStick([]);
        compare(edited(edits, edits.createPlaylist(other.pioneer, other.engine, "Elsewhere")), "");
        compare(dropped.count, 2, "another stick: the first stick's ask is void");
        edits.addAnyway("Own Recordings", t.file);
        compare(t.session.pendingCount, 0, "nothing staged into the first stick");
        compare(other.session.pendingCount, 1, "the other stick has its own create only");
        asked.destroy();
        dropped.destroy();
        other.session.discard();
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        edits.discardLeftOverEdits(other.pioneer, other.engine);
    }

    // "Open Sync" answers every ask waiting: dropped, the create kept for
    // them goes too, and an answer after stages nothing.
    function test_dropWaitingAdditionsLeavesNothing() {
        const t = ownStick(["rekordbox", "onelibrary"]);
        const files = stickFixture.plantPlaylist(t.stick, "Picked Two", ["rekordbox", "onelibrary"], 2);
        compare(files.length, 2);
        const edits = createTemporaryObject(askingEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        const asked = signalSpy.createObject(testCase, {target: edits, signalName: "additionNeedsLibraries"});
        for (const file of files) {
            compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", file,
                                                                           "Picked")), "");
        }
        compare(asked.count, 2);
        edits.dropWaitingAdditions();
        for (const file of files) {
            edits.addAnyway("Own Recordings", file);
        }
        compare(t.session.pendingCount, 0, "nothing staged: " + JSON.stringify(t.session.pendingDescriptions));
        compare(edits.isNewPlaylistStaged("Own Recordings"), false);
        asked.destroy();
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // A plain add into the playlist after it is staged to be made where it
    // is missing goes by the row's rule, kept over a restart by it too: on
    // a stick that has a folder of that name by then, it is refused with
    // the rest, not staged into the libraries holding the playlist alone.
    function test_aLaterAddIsKeptByTheRowsRule() {
        const t = ownStick(["engine"]);
        const files = stickFixture.plantPlaylist(t.stick, "Picked Two", ["rekordbox", "onelibrary"], 2);
        compare(files.length, 2);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", files[0],
                                                                       "First")), "");
        compare(edited(edits, edits.addToPlaylist(t.pioneer, t.engine, "Own Recordings", files[1], "Second")), "");
        compare(t.session.pendingCount, 3, "the create and both adds");

        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        verify(stickFixture.plantFolder(t.stick, "Own Recordings", "rekordbox"), "a folder of its name meanwhile");
        edits = createTemporaryObject(realEditsComponent, testCase);
        const kept = signalSpy.createObject(testCase, {target: edits, signalName: "leftOverEditsKept"});
        verify(edits.keepLeftOverEdits(t.pioneer, t.engine), edits.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        kept.destroy();
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([0, 3]), JSON.stringify(refusals));
        compare(t.session.pendingCount, 0, "nothing into Engine DJ alone: " + JSON.stringify(t.session.pendingDescriptions));
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // A rename asked for while an add's lookup still runs is checked again
    // in its own turn: the add has staged the create by then, and the
    // playlist made where missing is not renamed.
    function test_aRenameQueuedBehindTheAddIsRefused() {
        const t = ownStick(["rekordbox", "onelibrary"]);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        verify(edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", t.file, "Picked"));
        verify(edits.busy, "precondition: the add's lookup runs");
        verify(edits.renamePlaylist(t.pioneer, t.engine, "Own Recordings", "Old Sets"), "nothing staged yet to refuse");
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, "\"Own Recordings\" is on the stick in rekordbox and OneLibrary, and waits to be "
                + "made by Save in the other libraries. Save first, then rename it.");
        compare(JSON.stringify(edits.newPlaylists), JSON.stringify(["Own Recordings"]), "not renamed");
        verify(edits.isAdditionStaged("Own Recordings", t.file));
        compare(t.session.pendingCount, 2);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // The create kept over a restart is staged before its add, which may
    // ask again; answered "Don't add", the create goes too. Taking the add
    // back from the playlist does the same.
    function test_anAddNotMadeTakesItsCreateBack() {
        const t = ownStick(["rekordbox", "onelibrary"]);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", t.file,
                                                                       "Picked")), "");
        compare(t.session.pendingCount, 2);
        edits.keepOutOfPlaylist("Own Recordings", t.file);
        compare(t.session.pendingCount, 0, "the add taken back, its create with it");
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", t.file,
                                                                       "Picked")), "");
        const file = edits.leftOverEditsFile(t.pioneer, t.engine);
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        // Kept without the answer to "Not in every library", as an add the
        // stick had the track for in every library when it was asked.
        const batch = JSON.parse(stickFixture.readText(file));
        compare(batch.edits.length, 2);
        for (const e of batch.edits) {
            e.anyway = false;
        }
        verify(stickFixture.writeText(file, JSON.stringify(batch)));
        edits = createTemporaryObject(droppingEditsComponent, testCase);
        const kept = signalSpy.createObject(testCase, {target: edits, signalName: "leftOverEditsKept"});
        verify(edits.keepLeftOverEdits(t.pioneer, t.engine), edits.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        kept.destroy();
        compare(t.session.pendingCount, 0, "neither: " + JSON.stringify(t.session.pendingDescriptions));
        compare(edits.isNewPlaylistStaged("Own Recordings"), false);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // The where-missing add through the page's own "Not in every library"
    // dialog (the fixture's Engine has none of the tracks): each answer
    // decides for the create and the add together.
    function test_theRowsAskIsAnsweredOnThePage_data() {
        return [
            {tag: "Add anyway", button: "addAnywayButton", staged: 2},
            {tag: "Don't add", button: "dontAddButton", staged: 0},
        ];
    }
    function test_theRowsAskIsAnsweredOnThePage(data) {
        realAppSettings.experimentalFeaturesEnabled = true;
        const t = ownStick(["rekordbox", "onelibrary"]);
        verify(browseFixture.writeRecording(t.stick + "/Sessions/Session-0016.wav", 1, false, testCase.base));
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 660, stickLabel: "TESTSTICK", rekordboxPath: t.pioneer, enginePath: t.engine,
            playbackController: realPlayback, appSettingsController: realAppSettings});
        const scan = findChild(page, "scanController");
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 60000, "the stick is read");
        tryCompare(scan, "recordingCount", 1, 10000);
        page.playlistEditController.discardLeftOverEdits(t.pioneer, t.engine);
        const drag = findChild(page, "trackDragItem");
        drag.filePath = t.file;
        drag.title = "Picked";
        drag.addChosen("Own Recordings");
        const dialog = findChild(page, "missingLibrariesDialog");
        tryCompare(dialog, "opened", true, 30000);
        compare(findChild(page, "missingLibrariesText").text, "\"Picked\" is not in the Engine DJ library on this stick, "
                + "so it would be added to \"Own Recordings\" in rekordbox and OneLibrary only, and a Denon player "
                + "would not see it there. Run Sync after rekordbox Export first to bring the track into the Engine DJ library.");
        compare(t.session.pendingCount, 0, "nothing staged while it asks");
        findChild(page, data.button).clicked();
        tryCompare(dialog, "visible", false);
        tryCompare(t.session, "pendingCount", data.staged, 10000, JSON.stringify(t.session.pendingDescriptions));
        compare(page.playlistEditController.isNewPlaylistStaged("Own Recordings"), data.staged > 0);
        page.playlistEditController.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // While the import that makes the playlist where it is missing waits,
    // the editor adds nothing beside it, and neither deletes nor renames
    // it: either would reach the libraries that have it now only.
    function test_theEditorWaitsForTheImportsCreate() {
        realAppSettings.experimentalFeaturesEnabled = true;
        const t = ownStick(["rekordbox", "onelibrary"]);
        verify(browseFixture.writeRecording(t.stick + "/Sessions/Session-0015.wav", 1, false, testCase.base));
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 660, stickLabel: "TESTSTICK", rekordboxPath: t.pioneer, enginePath: t.engine,
            playbackController: realPlayback, appSettingsController: realAppSettings});
        const scan = findChild(page, "scanController");
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 60000, "the stick is read");
        const computer = stickFixture.scratchDirectory();
        verify(artworkFixture.writeNoiseWav(computer + "/late set.wav", 3, 0, 21));
        page.importFiles([fileUrl(computer + "/late set.wav")], "Own Recordings", false, -1);
        const importer = page.trackImportController;
        tryCompare(importer, "busy", false, 120000);
        compare(importer.errorMessage, "");
        const dialog = findChild(page, "importResultDialog");
        tryCompare(dialog, "opened", true);
        dialog.close();
        tryCompare(dialog, "visible", false);
        compare(importer.stagedPlaylistIsNew, true, "made in Engine DJ by the import");
        const waiting = t.session.pendingCount;

        const edits = page.playlistEditController;
        compare(edited(edits, edits.addToPlaylistMakingItWhereMissing(t.pioneer, t.engine, "Own Recordings", t.file,
                                                                       "Picked")),
                "\"Own Recordings\" is made by the import waiting for Save. Save first, then add tracks to it.");
        compare(edited(edits, edits.deletePlaylist(t.pioneer, t.engine, "Own Recordings")),
                "\"Own Recordings\" waits to be made by Save in the libraries that lack it. Save first, then delete it.");
        // With its tracks the same, asked or staged.
        compare(edited(edits, edits.planDeleteWithTracks(t.pioneer, t.engine, "Own Recordings")),
                "\"Own Recordings\" waits to be made by Save in the libraries that lack it. Save first, then delete it.");
        compare(edited(edits, edits.deletePlaylistWithTracks(t.pioneer, t.engine, "Own Recordings", -1)),
                "\"Own Recordings\" waits to be made by Save in the libraries that lack it. Save first, then delete it.");
        compare(edited(edits, edits.renamePlaylist(t.pioneer, t.engine, "Own Recordings", "Old Sets")),
                "\"Own Recordings\" waits to be made by Save in the libraries that lack it. Save first, then rename it.");
        // A plain add (the track menu's "Add to" with Experimental off, a
        // drag onto the ordinary row) alike: it would reach the libraries
        // that have the playlist now, and the import make it empty in the
        // others.
        compare(edited(edits, edits.addToPlaylist(t.pioneer, t.engine, "Own Recordings", t.file, "Picked")),
                "\"Own Recordings\" is made by the import waiting for Save. Save first, then add tracks to it.");
        compare(t.session.pendingCount, waiting, "nothing staged beside the import");
    }

    // A new folder is staged beside an import waiting for Save: the import
    // goes in the first save, the folder in the second. An import is still
    // not prepared beside edits that wait: it is checked against the stick
    // as it is now.
    function test_aTreeEditStagesBesideAnImport() {
        realAppSettings.experimentalFeaturesEnabled = true;
        const t = ownStick(["rekordbox", "onelibrary"]);
        verify(browseFixture.writeRecording(t.stick + "/Sessions/Session-0019.wav", 1, false, testCase.base));
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 660, stickLabel: "TESTSTICK", rekordboxPath: t.pioneer, enginePath: t.engine,
            playbackController: realPlayback, appSettingsController: realAppSettings});
        const scan = findChild(page, "scanController");
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 60000, "the stick is read");
        const edits = page.playlistEditController;
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        const computer = stickFixture.scratchDirectory();
        verify(artworkFixture.writeNoiseWav(computer + "/late set.wav", 3, 0, 23));
        page.importFiles([fileUrl(computer + "/late set.wav")], "Own Recordings", false, -1);
        const importer = page.trackImportController;
        tryCompare(importer, "busy", false, 120000);
        compare(importer.errorMessage, "");
        const dialog = findChild(page, "importResultDialog");
        tryCompare(dialog, "opened", true);
        dialog.close();
        tryCompare(dialog, "visible", false);
        const waiting = t.session.pendingCount;
        verify(waiting > 0, "the import is staged");

        compare(edited(edits, edits.createFolder(t.pioneer, t.engine, "Crate")), "");
        compare(t.session.pendingCount, waiting + 1, "the new folder waits beside the import");
        compare(edits.stagedTreeEdits().length, 1);
        t.session.discard();
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        compare(t.session.pendingCount, 0);

        // The other way round: a new folder waiting, the import refused by
        // the importer itself.
        compare(edited(edits, edits.createFolder(t.pioneer, t.engine, "Crate")), "");
        compare(t.session.pendingCount, 1);
        page.importFiles([fileUrl(computer + "/late set.wav")], "Own Recordings", false, -1);
        tryCompare(importer, "busy", false, 120000);
        compare(importer.errorMessage, "Save or discard the edits that are waiting first: an import is checked "
                + "against the stick as it is now.");
        compare(t.session.pendingCount, 1, "the import is not staged beside the new folder");
        t.session.discard();
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // One session holds the edits of every page on the stick: a move and a
    // new folder are staged beside another controller's playlist edit, and
    // one Save writes them all. An edit that would make, rename or delete
    // a name a waiting move or new folder relies on is refused: Save would
    // write it first, and leave the move nothing to move.
    function test_aTreeEditStagesBesideAnotherControllersEdits() {
        const t = ownStick(["rekordbox", "onelibrary"]);
        const mover = createTemporaryObject(realEditsComponent, testCase);
        const other = createTemporaryObject(realEditsComponent, testCase);
        mover.discardLeftOverEdits(t.pioneer, t.engine);
        compare(edited(other, other.createPlaylist(t.pioneer, t.engine, "Fresh Picks")), "");
        compare(edited(mover, mover.createFolder(t.pioneer, t.engine, "Crate")), "");
        compare(edited(mover, mover.movePlaylist(t.pioneer, t.engine, ["Fresh Picks"], ["Crate"], "")), "");
        compare(t.session.pendingCount, 3, JSON.stringify(t.session.pendingDescriptions));

        const conflict = (name) => "\"" + name + "\" cannot change now: a folder move or a new folder waiting to "
            + "be saved relies on that name. Save or discard the waiting edit first, then try again.";
        compare(edited(mover, mover.renamePlaylist(t.pioneer, t.engine, "Fresh Picks", "Late Picks")),
                conflict("Fresh Picks"));
        compare(edited(mover, mover.createPlaylist(t.pioneer, t.engine, "Crate")), conflict("Crate"));
        compare(edited(mover, mover.deletePlaylist(t.pioneer, t.engine, "Crate")), conflict("Crate"));
        compare(t.session.pendingCount, 3, "nothing staged past the conflict");
        // A name nothing waiting relies on is free.
        compare(edited(mover, mover.renamePlaylist(t.pioneer, t.engine, "Picked", "Picked Again")), "");
        compare(t.session.pendingCount, 4);

        compare(saveStick(t.stick).error, "");
        compare(t.session.pendingCount, 0, JSON.stringify(t.session.pendingDescriptions));
        for (const format of ["rekordbox", "onelibrary"]) {
            const paths = stickFixture.playlistsIn(t.stick, format);
            verify(paths.indexOf("Crate/Fresh Picks") >= 0, format + ": " + JSON.stringify(paths));
            verify(paths.indexOf("Picked Again") >= 0 && paths.indexOf("Picked") < 0, format + ": renamed");
        }
        mover.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // Moves stack: each names the playlist where the moves before it put
    // it, and two moves of the same titles are two moves, both written in
    // their order. "Picked" goes into a new folder, out to the top level,
    // and back in.
    function test_stackedMovesOfOnePlaylistAreAllKept() {
        const t = ownStick(["rekordbox", "onelibrary"]);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        compare(edited(edits, edits.createFolder(t.pioneer, t.engine, "Crate")), "");
        compare(edited(edits, edits.movePlaylist(t.pioneer, t.engine, ["Picked"], ["Crate"], "")), "");
        compare(edited(edits, edits.movePlaylist(t.pioneer, t.engine, ["Crate", "Picked"], [], "")), "");
        compare(edited(edits, edits.movePlaylist(t.pioneer, t.engine, ["Picked"], ["Crate"], "")), "");
        compare(t.session.pendingCount, 4, JSON.stringify(t.session.pendingDescriptions));
        const staged = edits.stagedTreeEdits();
        compare(JSON.stringify(staged.map(e => e.kind === "folder" ? e.name : e.titles.join("/") + ">"
                                                                     + e.parent.join("/"))),
                JSON.stringify(["Crate", "Picked>Crate", "Crate/Picked>", "Picked>Crate"]));
        const summary = saveStick(t.stick);
        compare(summary.error, "", JSON.stringify(summary));
        compare(t.session.pendingCount, 0);
        // Three moves of one playlist are one playlist moved.
        tryCompare(edits, "lastSavedSummary", "2 playlists saved: 1 folder created, 1 moved", 10000);
        for (const format of ["rekordbox", "onelibrary"]) {
            const paths = stickFixture.playlistsIn(t.stick, format);
            verify(paths.indexOf("Crate/Picked") >= 0, format + ": " + JSON.stringify(paths));
            verify(paths.indexOf("Picked") < 0, format + ": not at the top level too");
        }
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // A new folder, a new playlist moved into it and a track added to that
    // playlist all wait together, and one Save writes all of it: the
    // playlist edits first, then the moves and new folders, each with its
    // own backup.
    function test_aNewFolderAndAFilledPlaylistInItTakeOneSave() {
        const t = ownStick(["rekordbox", "onelibrary"]);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        compare(edited(edits, edits.createFolder(t.pioneer, t.engine, "Crate")), "");
        compare(edited(edits, edits.createPlaylist(t.pioneer, t.engine, "Fresh")), "");
        compare(edited(edits, edits.addToPlaylist(t.pioneer, t.engine, "Fresh", t.file, "Picked track")), "");
        compare(edited(edits, edits.movePlaylist(t.pioneer, t.engine, ["Fresh"], ["Crate"], "")), "");
        verify(t.session.pendingCount >= 4, JSON.stringify(t.session.pendingDescriptions));
        // Nothing is written before the click.
        for (const format of ["rekordbox", "onelibrary"]) {
            const paths = stickFixture.playlistsIn(t.stick, format);
            verify(paths.indexOf("Fresh") < 0 && paths.indexOf("Crate/Fresh") < 0, format + ": " + JSON.stringify(paths));
            verify(stickFixture.topLevelFoldersIn(t.stick, format).indexOf("Crate") < 0, format + ": no folder yet");
        }
        let saves = 0;
        const counted = () => { ++saves; };
        t.session.saveFinished.connect(counted);
        const summary = saveStick(t.stick);
        t.session.saveFinished.disconnect(counted);
        compare(summary.error, "", JSON.stringify(summary));
        compare(saves, 1, "one Save click, one summary");
        compare(t.session.pendingCount, 0, JSON.stringify(t.session.pendingDescriptions));
        for (const format of ["rekordbox", "onelibrary"]) {
            const paths = stickFixture.playlistsIn(t.stick, format);
            verify(paths.indexOf("Crate/Fresh") >= 0, format + ": " + JSON.stringify(paths));
            verify(paths.indexOf("Fresh") < 0, format + ": not at the top level too");
            compare(stickFixture.playlistTrackCountIn(t.stick, format, "Crate/Fresh"), 1, format + ": the track");
        }
        const engine = stickFixture.playlistsIn(t.stick, "engine");
        verify(engine.indexOf("Crate/Fresh") >= 0, "engine: " + JSON.stringify(engine));
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // When the second save (the moves and new folders) fails, the first
    // (the other playlist edits) stays saved, the second is put back and
    // its edits wait on, and the message names both halves. A folder in
    // the way of export.pdb's new copy stops the second: the first only
    // renames a playlist OneLibrary alone has, and never writes export.pdb.
    function test_aFailedSecondSaveLeavesTheFirstSaved() {
        const t = ownStick(["rekordbox", "onelibrary"]);
        compare(stickFixture.plantPlaylist(t.stick, "OL Only", ["onelibrary"], 0).length, 0);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        compare(edited(edits, edits.renamePlaylist(t.pioneer, t.engine, "OL Only", "OL Renamed")), "");
        compare(edited(edits, edits.createFolder(t.pioneer, t.engine, "Crate")), "");
        compare(t.session.pendingCount, 2, JSON.stringify(t.session.pendingDescriptions));
        const obstacle = t.pioneer + "/rekordbox/export.pdb.tmp-seabass-write";
        verify(stickFixture.makeDirectory(obstacle + "/in the way"));
        const summary = saveStick(t.stick);
        verify(stickFixture.removePath(obstacle + "/in the way") && stickFixture.removePath(obstacle));
        verify(summary.error.indexOf("Your other edits are saved. The folder moves and new folders are not") === 0,
               JSON.stringify(summary));
        verify(summary.error.indexOf("They are still waiting") > 0, summary.error);
        compare(summary.written, 1, JSON.stringify(summary));
        const oneLibrary = stickFixture.playlistsIn(t.stick, "onelibrary");
        verify(oneLibrary.indexOf("OL Renamed") >= 0 && oneLibrary.indexOf("OL Only") < 0, JSON.stringify(oneLibrary));
        for (const format of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.topLevelFoldersIn(t.stick, format).indexOf("Crate") < 0, format + ": put back");
        }
        compare(t.session.pendingCount, 1, JSON.stringify(t.session.pendingDescriptions));
        compare(edits.stagedTreeEdits().length, 1);
        // Saved again with nothing in the way, the folder is made.
        compare(saveStick(t.stick).error, "");
        compare(t.session.pendingCount, 0);
        for (const format of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.topLevelFoldersIn(t.stick, format).indexOf("Crate") >= 0, format + ": made");
        }
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // Two pages stage edits in one session: what one page's move relies
    // on cannot be deleted or renamed onto by another, and a move cannot
    // be staged over another page's delete or rename of a name it relies
    // on. Save writes the other edits first, so either would move the
    // wrong playlist or nothing.
    function test_aConflictIsSeenAcrossControllers() {
        const t = ownStick(["rekordbox", "onelibrary"]);
        compare(stickFixture.plantPlaylist(t.stick, "Spare", ["rekordbox", "onelibrary"], 0).length, 0);
        compare(stickFixture.plantPlaylist(t.stick, "Gone", ["rekordbox", "onelibrary"], 0).length, 0);
        const mover = createTemporaryObject(realEditsComponent, testCase);
        const other = createTemporaryObject(realEditsComponent, testCase);
        mover.discardLeftOverEdits(t.pioneer, t.engine);
        compare(edited(mover, mover.createFolder(t.pioneer, t.engine, "Crate")), "");
        compare(edited(mover, mover.movePlaylist(t.pioneer, t.engine, ["Picked"], ["Crate"], "")), "");
        compare(t.session.pendingCount, 2, JSON.stringify(t.session.pendingDescriptions));

        const conflict = (name) => "\"" + name + "\" cannot change now: a folder move or a new folder waiting to "
            + "be saved relies on that name. Save or discard the waiting edit first, then try again.";
        compare(edited(other, other.deletePlaylist(t.pioneer, t.engine, "Picked")), conflict("Picked"));
        compare(edited(other, other.renamePlaylist(t.pioneer, t.engine, "Spare", "Picked")), conflict("Picked"));
        compare(edited(other, other.deletePlaylist(t.pioneer, t.engine, "Crate")), conflict("Crate"));
        compare(t.session.pendingCount, 2, "nothing staged past the conflict");

        // The other way round: another page's delete waits, and a move of
        // that playlist is refused.
        compare(edited(other, other.deletePlaylist(t.pioneer, t.engine, "Gone")), "");
        compare(t.session.pendingCount, 3);
        compare(edited(mover, mover.movePlaylist(t.pioneer, t.engine, ["Gone"], ["Crate"], "")),
                "Moving \"Gone\" cannot be staged now: an edit waiting to be saved deletes or renames \"Gone\", "
                + "which it relies on. Save or discard that edit first, then try again.");
        compare(t.session.pendingCount, 3, "the move is not staged");

        compare(saveStick(t.stick).error, "");
        for (const format of ["rekordbox", "onelibrary"]) {
            const paths = stickFixture.playlistsIn(t.stick, format);
            verify(paths.indexOf("Crate/Picked") >= 0, format + ": " + JSON.stringify(paths));
            verify(paths.indexOf("Spare") >= 0 && paths.indexOf("Gone") < 0, format + ": " + JSON.stringify(paths));
        }
        mover.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // One page: a folder's delete waits, and a playlist dragged into that
    // folder is refused, as the folder is gone before the move is written.
    function test_aMoveIntoAFolderWaitingToBeDeletedIsRefused() {
        const t = engineOnlyStick();
        compare(stickFixture.plantPlaylist(t.stick, "Mover", ["engine"], 0).length, 0);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        compare(edited(edits, edits.createFolder(t.pioneer, t.engine, "F")), "");
        compare(saveStick(t.stick).error, "");
        const plan = plannedFolderDelete(edits, t.pioneer, t.engine, ["F"]);
        verify(plan !== null, edits.errorMessage);
        compare(edited(edits, edits.deleteFolder(t.pioneer, t.engine, ["F"], plan.contents)), "");
        compare(t.session.pendingCount, 1);
        compare(edited(edits, edits.movePlaylist(t.pioneer, t.engine, ["Mover"], ["F"], "")),
                "Moving \"Mover\" cannot be staged now: the folder \"F\" waits to be deleted. "
                + "Keep the folder first (its menu, Keep this folder), then try again.");
        compare(t.session.pendingCount, 1, JSON.stringify(t.session.pendingDescriptions));
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // A new playlist waiting to be made is no folder, a new folder waiting
    // beside it or not: a playlist dragged onto it is refused kindly, on
    // Engine alone too, where the move would make it a folder.
    function test_aMoveIntoANewPlaylistIsRefusedBesideANewFolder() {
        const t = engineOnlyStick();
        compare(stickFixture.plantPlaylist(t.stick, "Mover", ["engine"], 0).length, 0);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        compare(edited(edits, edits.createPlaylist(t.pioneer, t.engine, "X")), "");
        compare(edited(edits, edits.createFolder(t.pioneer, t.engine, "Y")), "");
        compare(t.session.pendingCount, 2, JSON.stringify(t.session.pendingDescriptions));
        compare(edited(edits, edits.movePlaylist(t.pioneer, t.engine, ["Mover"], ["X"], "")),
                "\"X\" is a new playlist, and a playlist holds tracks, not other playlists. To group playlists, "
                + "make a folder and move them into that.");
        compare(t.session.pendingCount, 2, "the move is not staged");
        // The new folder takes it.
        compare(edited(edits, edits.movePlaylist(t.pioneer, t.engine, ["Mover"], ["Y"], "")), "");
        compare(t.session.pendingCount, 3);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    function undoStick(session) {
        let summary = null;
        const done = result => { summary = result; };
        session.saveFinished.connect(done);
        session.undoLastSave();
        tryVerify(() => summary !== null, 120000, "the undo finishes");
        session.saveFinished.disconnect(done);
        return summary;
    }

    // Undo Last Save after one click that saved in two halves takes back
    // the click: the rename of the first half and the folder of the second.
    // On a tight stick too, where the second half releases the automatic
    // backups it may once it is in: the first half's are not among them.
    function test_undoAfterTwoHalvesTakesBackTheClick_data() {
        return [{tag: "roomy stick", tight: false}, {tag: "tight stick", tight: true}];
    }
    function test_undoAfterTwoHalvesTakesBackTheClick(data) {
        const t = ownStick(["rekordbox", "onelibrary"]);
        compare(stickFixture.plantPlaylist(t.stick, "OL Only", ["onelibrary"], 0).length, 0);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        compare(edited(edits, edits.renamePlaylist(t.pioneer, t.engine, "OL Only", "OL Renamed")), "");
        compare(edited(edits, edits.createFolder(t.pioneer, t.engine, "Crate")), "");
        stickFixture.setSavesFindTheStickTight(data.tight);
        compare(saveStick(t.stick).error, "");
        stickFixture.setSavesFindTheStickTight(false);
        verify(stickFixture.playlistsIn(t.stick, "onelibrary").indexOf("OL Renamed") >= 0, "precondition: renamed");
        for (const format of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.topLevelFoldersIn(t.stick, format).indexOf("Crate") >= 0, "precondition: " + format
                   + " has the folder");
        }
        verify(t.session.canUndo);
        const undone = undoStick(t.session);
        compare(undone.error, "", JSON.stringify(undone));
        const oneLibrary = stickFixture.playlistsIn(t.stick, "onelibrary");
        verify(oneLibrary.indexOf("OL Only") >= 0 && oneLibrary.indexOf("OL Renamed") < 0,
               "the first half taken back: " + JSON.stringify(oneLibrary));
        for (const format of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.topLevelFoldersIn(t.stick, format).indexOf("Crate") < 0, format + ": no folder");
        }
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // Cancel during the first half, or as it comes in: the moves and new
    // folders are not tried, they wait on, and the message says so.
    function test_aCancelLeavesTheTreeEditsWaiting_data() {
        return [{tag: "within the first half", between: false}, {tag: "between the halves", between: true}];
    }
    function test_aCancelLeavesTheTreeEditsWaiting(data) {
        const t = ownStick(["rekordbox", "onelibrary"]);
        compare(stickFixture.plantPlaylist(t.stick, "OL Only", ["onelibrary"], 0).length, 0);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        compare(edited(edits, edits.renamePlaylist(t.pioneer, t.engine, "OL Only", "OL Renamed")), "");
        compare(edited(edits, edits.createFolder(t.pioneer, t.engine, "Crate")), "");
        let summary = null;
        const done = result => { summary = result; };
        const firstIn = () => { t.session.cancelWrite(); };
        // Within: the cancel lands as the session starts writing, before
        // the worker that runs the first half exists, so it stops ahead of
        // its first unit every time: nothing of that half is written.
        let cancelled = false;
        const started = () => {
            if (t.session.writing && !cancelled) {
                cancelled = true;
                t.session.cancelWrite();
            }
        };
        t.session.saveFinished.connect(done);
        if (data.between) {
            t.session.changeApplied.connect(firstIn);
        } else {
            t.session.stateChanged.connect(started);
        }
        t.session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        t.session.saveFinished.disconnect(done);
        if (data.between) {
            t.session.changeApplied.disconnect(firstIn);
        } else {
            t.session.stateChanged.disconnect(started);
        }
        compare(summary.cancelled, true, JSON.stringify(summary));
        // The rename: not written and still waiting when the cancel came
        // within the first half; written, and so no longer waiting, when
        // it came as the first half went in.
        const oneLibrary = stickFixture.playlistsIn(t.stick, "onelibrary");
        if (data.between) {
            compare(summary.written, 1, JSON.stringify(summary));
            verify(oneLibrary.indexOf("OL Renamed") >= 0 && oneLibrary.indexOf("OL Only") < 0,
                   "the rename is in: " + JSON.stringify(oneLibrary));
            compare(t.session.pendingCount, 1, "only the new folder waits");
        } else {
            compare(summary.written, 0, JSON.stringify(summary));
            verify(oneLibrary.indexOf("OL Only") >= 0 && oneLibrary.indexOf("OL Renamed") < 0,
                   "the rename is not written: " + JSON.stringify(oneLibrary));
            compare(t.session.pendingCount, 2, "the rename and the new folder wait");
        }
        verify(String(summary.notes).indexOf("The folder moves and new folders were not tried, because the save was "
                                             + "stopped before them. They are still waiting: Save again to write "
                                             + "them, or discard them.") >= 0, JSON.stringify(summary));
        compare(edits.stagedTreeEdits().length, 1, "the new folder waits");
        for (const format of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.topLevelFoldersIn(t.stick, format).indexOf("Crate") < 0, format + ": not made");
        }
        t.session.discard();
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // One click, one bar (#58): the second half goes on from where the
    // first ended, never back.
    function test_twoHalvesShowOneBarThatNeverGoesBack() {
        const t = ownStick(["rekordbox", "onelibrary"]);
        compare(stickFixture.plantPlaylist(t.stick, "OL Only", ["onelibrary"], 0).length, 0);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        compare(edited(edits, edits.renamePlaylist(t.pioneer, t.engine, "OL Only", "OL Renamed")), "");
        compare(edited(edits, edits.createFolder(t.pioneer, t.engine, "Crate")), "");
        const seen = [];
        const note = () => {
            if (t.session.writing && t.session.writeTotal > 0) {
                seen.push(t.session.writeCurrent / t.session.writeTotal);
            }
        };
        t.session.writeProgressChanged.connect(note);
        const summary = saveStick(t.stick);
        t.session.writeProgressChanged.disconnect(note);
        compare(summary.error, "", JSON.stringify(summary));
        verify(seen.length > 1, JSON.stringify(seen));
        for (let i = 1; i < seen.length; ++i) {
            verify(seen[i] >= seen[i - 1], "the bar went back at step " + i + ": " + JSON.stringify(seen));
        }
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // A new folder looks like a folder and a new playlist like a playlist:
    // before Save, after it, and after the stick is read again, whichever
    // library is shown. An empty Engine folder reads back as a playlist
    // (Engine keeps no folder flag); the page remembers what it made.
    function test_aNewFolderAndANewPlaylistKeepTheirLooks_data() {
        return [
            {tag: "Engine DJ only", engineOnly: true, format: "engine"},
            {tag: "every library, rekordbox shown", engineOnly: false, format: "rekordbox"},
            {tag: "every library, Engine DJ shown", engineOnly: false, format: "engine"},
        ];
    }
    function lookOf(page, name) {
        const list = sidebar(page);
        for (let i = 0; i < list.count; ++i) {
            list.positionViewAtIndex(i, ListView.Contain);
            const row = list.itemAtIndex(i);
            if (row === null || row.isFixed || row.name !== name) {
                continue;
            }
            if (row.folderOnly) {
                return row.iconName.indexOf("folder") === 0 && !row.acceptsTrackDrop && !row.showsCount
                    ? "folder" : "folder, but " + row.iconName + "/" + row.acceptsTrackDrop;
            }
            return row.iconName === "" && row.acceptsTrackDrop ? "playlist"
                : "playlist, but " + row.iconName + "/" + row.acceptsTrackDrop;
        }
        return "missing";
    }
    function test_aNewFolderAndANewPlaylistKeepTheirLooks(data) {
        realAppSettings.experimentalFeaturesEnabled = false;
        const t = data.engineOnly ? engineOnlyStick() : ownStick([]);
        compare(stickFixture.plantPlaylist(t.stick, "Mover", ["engine"], 0).length, 0);
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 660, stickLabel: "TESTSTICK", rekordboxPath: t.pioneer, enginePath: t.engine,
            format: data.format, playbackController: realPlayback, appSettingsController: realAppSettings});
        const scan = findChild(page, "scanController");
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 60000, "the stick is read");
        const edits = page.playlistEditController;
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        compare(edited(edits, edits.createFolder(t.pioneer, t.engine, "Crate")), "");
        compare(edited(edits, edits.createPlaylist(t.pioneer, t.engine, "Fresh")), "");
        const looks = () => lookOf(page, "Crate") + " | " + lookOf(page, "Fresh");
        tryVerify(() => looks() === "folder | playlist", 5000, "before Save: " + looks());

        compare(saveStick(t.stick).error, "");
        settle(page);
        tryVerify(() => !scan.busy && looks() === "folder | playlist", 60000, "after Save: " + looks());

        page.rescan();
        settle(page);
        tryVerify(() => !scan.busy && looks() === "folder | playlist", 60000, "read again: " + looks());
        compare(looks(), "folder | playlist");
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // A folder takes playlists and folders, a playlist takes tracks, and
    // what is known at staging is refused there, not at Save: a move into
    // a playlist or into nothing, a track into a folder made as one, a
    // move into a playlist made as one.
    function test_aMoveOrAddThatBreaksTheTreeIsRefusedAtStaging() {
        const t = ownStick(["rekordbox", "onelibrary", "engine"]);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        const intoPlaylist = edited(edits, edits.movePlaylist(t.pioneer, t.engine, ["Picked"], ["Own Recordings"], ""));
        verify(intoPlaylist.indexOf("\"Own Recordings\" is a playlist in ") === 0, intoPlaylist);
        verify(intoPlaylist.indexOf("a playlist takes only tracks. Choose a folder to move into.") > 0, intoPlaylist);
        compare(edited(edits, edits.movePlaylist(t.pioneer, t.engine, ["Picked"], ["Nowhere"], "")),
                "There is no folder \"Nowhere\" on the stick. Create it first, then move into it.");
        compare(t.session.pendingCount, 0, JSON.stringify(t.session.pendingDescriptions));

        // Each saved apart here: what is made decides the checks after it.
        compare(edited(edits, edits.createFolder(t.pioneer, t.engine, "Box")), "");
        compare(saveStick(t.stick).error, "");
        compare(edited(edits, edits.createPlaylist(t.pioneer, t.engine, "Fresh")), "");
        compare(saveStick(t.stick).error, "");
        compare(edits.addToPlaylist(t.pioneer, t.engine, "Box", t.file, "Picked track"), false);
        compare(edits.errorMessage, "\"Box\" was made as a folder, and a folder takes only playlists and folders, "
                                    + "no tracks. Choose a playlist to add the track to.");
        compare(edited(edits, edits.movePlaylist(t.pioneer, t.engine, ["Picked"], ["Fresh"], "")),
                "\"Fresh\" was made as a playlist, and a playlist holds tracks, not other playlists. To group playlists, make a folder and move them into that.");
        compare(t.session.pendingCount, 0, JSON.stringify(t.session.pendingDescriptions));
        // The folder made takes the move.
        compare(edited(edits, edits.movePlaylist(t.pioneer, t.engine, ["Picked"], ["Box"], "")), "");
        compare(t.session.pendingCount, 1);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // On a stick with Engine alone, a row holding tracks is a playlist and
    // an empty row is undecided: the move into it is staged, a new folder
    // of its name is a clash, both told at staging.
    function test_anEngineOnlyRowIsToldApartAtStaging() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        // The fixture's Engine was anonymized apart from the other two
        // libraries, so its playlist takes one of Engine's own tracks.
        compare(stickFixture.fillEnginePlaylist(stick, "Full", 1), 1);
        compare(stickFixture.plantPlaylist(stick, "Empty", ["engine"], 0).length, 0);
        compare(stickFixture.plantPlaylist(stick, "Mover", ["engine"], 0).length, 0);
        verify(stickFixture.playlistsIn(stick, "engine").indexOf("Mover") >= 0, "precondition: planted in Engine DJ");
        for (const name of ["export.pdb", "exportLibrary.db"]) {
            for (const suffix of ["", "-wal", "-shm"]) {
                const file = stick + "/PIONEER/rekordbox/" + name + suffix;
                if (stickFixture.fileExists(file)) {
                    verify(browseFixture.removeFile(file), file);
                }
            }
        }
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        compare(edited(edits, edits.movePlaylist(pioneer, engine, ["Mover"], ["Full"], "")),
                "\"Full\" is a playlist with tracks in Engine, not a folder, and a playlist takes only tracks. "
                + "Choose a folder to move into.");
        compare(edited(edits, edits.createFolder(pioneer, engine, "Full")),
                "There is already a playlist \"Full\" with tracks in Engine at the top level. Rename it, or choose "
                + "another name for the folder.");
        compare(edited(edits, edits.createFolder(pioneer, engine, "Empty")),
                "Engine DJ already has \"Empty\" at the top level. Choose another name for the folder.");
        compare(session.pendingCount, 0, JSON.stringify(session.pendingDescriptions));
        compare(edited(edits, edits.movePlaylist(pioneer, engine, ["Mover"], ["Empty"], "")), "");
        compare(session.pendingCount, 1);
        compare(saveStick(stick).error, "");
        const paths = stickFixture.playlistsIn(stick, "engine");
        verify(paths.indexOf("Empty/Mover") >= 0, JSON.stringify(paths));
        verify(paths.indexOf("Mover") < 0, "not at the top level too");
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A stick with Engine alone: the fixture's rekordbox and OneLibrary
    // files go, so every row is Engine's.
    function engineOnlyStick() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        for (const name of ["export.pdb", "exportLibrary.db"]) {
            for (const suffix of ["", "-wal", "-shm"]) {
                const file = stick + "/PIONEER/rekordbox/" + name + suffix;
                if (stickFixture.fileExists(file)) {
                    verify(browseFixture.removeFile(file), file);
                }
            }
        }
        const t = {stick: stick, pioneer: stick + "/PIONEER", engine: stick + "/Engine Library"};
        t.session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(t.pioneer));
        verify(t.session !== null);
        return t;
    }

    // A new folder Seabass made keeps its name in Engine, as Browse offers
    // no rename for a folder, and still takes no track there, or the track
    // would make it a playlist.
    function test_aNewFolderKeepsItsNameAndTakesNoTrack() {
        const t = engineOnlyStick();
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        compare(edited(edits, edits.createFolder(t.pioneer, t.engine, "Box")), "");
        compare(saveStick(t.stick).error, "");
        compare(edited(edits, edits.renamePlaylist(t.pioneer, t.engine, "Box", "Crate")),
                "\"Box\" is not renamed. In Engine DJ it is a folder, not a playlist, and it keeps its name.");
        compare(edits.addToPlaylist(t.pioneer, t.engine, "Box", t.stick + "/Contents/any.mp3", "Any track"), false);
        compare(edits.errorMessage, "\"Box\" was made as a folder, and a folder takes only playlists and folders, "
                                    + "no tracks. Choose a playlist to add the track to.");
        compare(t.session.pendingCount, 0, JSON.stringify(t.session.pendingDescriptions));
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }

    // A new folder deleted and a playlist made under its name: the last
    // one made decides. The playlist takes tracks and no move.
    function test_aDeletedNewFolderIsForgotten() {
        const t = engineOnlyStick();
        compare(stickFixture.plantPlaylist(t.stick, "Mover", ["engine"], 0).length, 0);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
        compare(edited(edits, edits.createFolder(t.pioneer, t.engine, "X")), "");
        compare(saveStick(t.stick).error, "");
        const plan = plannedFolderDelete(edits, t.pioneer, t.engine, ["X"]);
        verify(plan !== null, edits.errorMessage);
        compare(edited(edits, edits.deleteFolder(t.pioneer, t.engine, ["X"], plan.contents)), "");
        compare(saveStick(t.stick).error, "");
        verify(stickFixture.playlistsIn(t.stick, "engine").indexOf("X") < 0, "precondition: deleted in Engine DJ");
        compare(edited(edits, edits.createPlaylist(t.pioneer, t.engine, "X")), "");
        compare(saveStick(t.stick).error, "");
        compare(edited(edits, edits.movePlaylist(t.pioneer, t.engine, ["Mover"], ["X"], "")),
                "\"X\" was made as a playlist, and a playlist holds tracks, not other playlists. To group playlists, make a folder and move them into that.");
        compare(t.session.pendingCount, 0, JSON.stringify(t.session.pendingDescriptions));
        const added = edits.addToPlaylist(t.pioneer, t.engine, "X", t.stick + "/Contents/any.mp3", "Any track");
        verify(edits.errorMessage.indexOf("was made as a folder") < 0, edits.errorMessage);
        verify(added, "the add goes to its lookup");
        tryCompare(edits, "busy", false, 60000);
        edits.discardLeftOverEdits(t.pioneer, t.engine);
    }
}
