// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Own Recordings' edits that save: two saves, conflicts across
// controllers, undo, cancel, refusals at staging. The asks that wait are in
// tst_OwnRecordingsEdits.qml (split 2026-12-20: one file of 32 cases took
// 124 s to 153 s per style lane).
TestCase {
    id: testCase
    name: "OwnRecordingsSaves"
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
    function undoStick(session) {
        let summary = null;
        const done = result => { summary = result; };
        session.saveFinished.connect(done);
        session.undoLastSave();
        tryVerify(() => summary !== null, 120000, "the undo finishes");
        session.saveFinished.disconnect(done);
        return summary;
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

    function test_aNewFolderAndANewPlaylistKeepTheirLooks_data() {
        return [
            {tag: "Engine DJ only", engineOnly: true, format: "engine"},
            {tag: "every library, rekordbox shown", engineOnly: false, format: "rekordbox"},
            {tag: "every library, Engine DJ shown", engineOnly: false, format: "engine"},
        ];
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
