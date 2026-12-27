// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Browse's playlist edits where a name is not enough: a title with a "/",
// a playlist of the same spelling or a folder of that name in another
// library, what lies inside a renamed one, and deletes. The real
// controllers on copies of the anonymized fixture; the other playlist
// edits are in tst_CueTablePage.qml (split 2026-12-19).
TestCase {
    id: testCase
    name: "PlaylistNames"
    width: 1000
    height: 800
    visible: true
    when: windowShown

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
        verify(browse.errorMessage.indexOf("Open Browse Library again and rename it once more") >= 0, browse.errorMessage);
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
        verify(stickFixture.plantFolder(stick, "Slash", "engine"), "Engine DJ's Slash holds Slash/Inside");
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
        verify(stickFixture.plantFolder(stick, "Slash", "engine"), "Engine DJ's Slash holds Slash/Inside");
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
        verify(stickFixture.plantFolder(stick, "Slash", "engine"), "Engine DJ's Slash holds Slash/Inside");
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
        verify(stickFixture.plantFolder(stick, "Slash", "engine"), "Engine DJ's Slash holds Slash/Inside");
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
        compare(notes.signalArguments[0][0], "\"Slash/Inside\" is renamed \"Slash/Inner\" in Engine DJ when you Save. In "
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
        verify(stickFixture.plantFolder(stick, "Slash", "engine"), "Engine DJ's Slash holds Slash/Inside");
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
        verify(stickFixture.plantFolder(stick, "Slash", "engine"), "Engine DJ's Slash holds Slash/Inside");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        const file = playlistFilesOf(stick, "engine", "Playlist 001")[0];
        verify(file !== undefined && file.length > 0);
        // The two named in OneLibrary alone take a file OneLibrary has a
        // row for, and holds in neither: an add that adds nothing is no
        // "track added" (#410), and each of them has to count.
        const held = playlistFilesOf(stick, "onelibrary", "Playlist 002")
            .concat(playlistFilesOf(stick, "onelibrary", "Playlist 003"));
        const oneLibraryFile = playlistFilesOf(stick, "onelibrary", "Playlist 001").filter(f => held.indexOf(f) < 0)[0];
        verify(oneLibraryFile !== undefined && oneLibraryFile.length > 0);
        verify(stickFixture.nameOneLibraryPlaylist(stick, "Playlist 002", "Dash/001"));
        verify(stickFixture.nameOneLibraryPlaylist(stick, "Playlist 003", "Slash/001"));
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        verify(edited(browse, browse.renamePlaylist(pioneer, engine, "Slash", "Dash")), browse.errorMessage);
        verify(edited(browse, browse.addToPlaylist(pioneer, engine, "Slash/001", oneLibraryFile, "Added")),
               browse.errorMessage);
        verify(edited(browse, browse.addToPlaylist(pioneer, engine, "Dash/001", oneLibraryFile, "Added")),
               browse.errorMessage);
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
        verify(stickFixture.plantFolder(stick, "Slash", "engine"), "Engine DJ's Slash holds Slash/Inside");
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

    Component { id: addSpyComponent; SignalSpy { signalName: "additionNeedsLibraries" } }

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
        compare(notes.signalArguments[0][0], "\"Mixed\" is deleted from Engine DJ when you Save. In rekordbox and "
                + "OneLibrary it is a folder, not a playlist, and it stays with everything in it.");
        verify(edited(browse, browse.renamePlaylist(pioneer, engine, "Mixed R", "Moved")), browse.errorMessage);
        compare(session.pendingCount, 2);
        compare(notes.count, 2);
        compare(notes.signalArguments[1][0], "\"Mixed R\" is renamed \"Moved\" in Engine DJ when you Save. In "
                + "rekordbox and OneLibrary it is a folder, not a playlist, and it keeps its name.");

        verify(!edited(browse, browse.deletePlaylist(pioneer, engine, "Only Folder")));
        compare(browse.errorMessage, "\"Only Folder\" is not deleted. In rekordbox it is a folder, not a playlist, "
                + "and it stays with everything in it.");
        verify(!edited(browse, browse.renamePlaylist(pioneer, engine, "Only Folder", "Renamed Folder")));
        compare(browse.errorMessage, "\"Only Folder\" is not renamed. In rekordbox it is a folder, not a playlist, "
                + "and it keeps its name.");
        verify(!edited(browse, browse.deletePlaylist(pioneer, engine, "Holder")));
        compare(browse.errorMessage, "\"Holder\" is not deleted. In Engine DJ it holds other playlists, and it stays "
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
        verify(enginePlaylists.indexOf("Mixed") < 0, "Engine DJ's playlist deleted");
        verify(enginePlaylists.indexOf("Moved") >= 0 && enginePlaylists.indexOf("Mixed R") < 0, "Engine DJ's renamed");
        verify(enginePlaylists.indexOf("Holder/Inside") >= 0, "the playlist inside Engine DJ's Holder stays");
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
        verify(stickFixture.plantFolder(stick, "Sets", "engine"), "Engine DJ's Sets holds Sets/Inside");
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
        compare(notes.signalArguments[0][0], "\"Sets\" is deleted from rekordbox when you Save. In Engine DJ it holds "
                + "other playlists, and it stays with them. To delete it there, delete or move those and Save "
                + "first.");

        let summary = saveAndWait(session);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.notes, "\"Sets\" was not deleted in Engine DJ: there it holds other playlists, which a delete "
                + "would take with it. Delete or move those, Save, then delete it again.");
        verify(stickFixture.playlistsIn(stick, "rekordbox").indexOf("Sets") < 0, "deleted from rekordbox");
        let enginePlaylists = stickFixture.playlistsIn(stick, "engine");
        verify(enginePlaylists.indexOf("Sets/Inside") < 0, "the one inside is gone: " + enginePlaylists);
        verify(enginePlaylists.indexOf("Sets") >= 0, "Engine DJ's Sets stays after that Save: " + enginePlaylists);

        verify(edited(browse, browse.deletePlaylist(pioneer, engine, "Sets")), browse.errorMessage);
        compare(session.pendingCount, 1);
        summary = saveAndWait(session);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.notes, "", "nothing left alone this time");
        enginePlaylists = stickFixture.playlistsIn(stick, "engine");
        verify(enginePlaylists.indexOf("Sets") < 0, "the second delete reaches Engine DJ: " + enginePlaylists);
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
        verify(stickFixture.playlistsIn(stick, "engine").indexOf("Moved") >= 0, "Engine DJ's renamed");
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
    // The same, spelled with slashes as the fixture spells a path it planted;
    // the rows spell it the way the OS does.
    function plantedFilesOf(stick, format, playlist) {
        return playlistFilesOf(stick, format, playlist).map(f => f.replace(/\\/g, "/"));
    }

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
        compare(JSON.stringify(plan.libraries), JSON.stringify(["Engine DJ"]), "deleted from Engine DJ only");
        compare(plan.leftAlone, "In rekordbox and OneLibrary it is a folder, not a playlist, and it stays with "
                + "everything in it.");
        compare(plan.going + plan.staying, 2, "Engine DJ's two tracks, none on the folder's word: " + JSON.stringify(plan));
        compare(session.pendingCount, 0, "nothing staged by the question");

        verify(edited(browse, browse.deletePlaylistWithTracks(pioneer, engine, "Crate X", plan.going)),
               browse.errorMessage);
        compare(notes.count, 1, "told what stays");
        compare(notes.signalArguments[0][0], "\"Crate X\" is deleted from Engine DJ when you Save. In rekordbox and "
                + "OneLibrary it is a folder, not a playlist, and it stays with everything in it.");
        verify(!browse.isTrackDeleteStaged(inside[0]), "the folder's track is not struck out");
        const summary = saveAndWait(session);
        compare(summary.error, "", JSON.stringify(summary));
        verify(summary.notes.indexOf("\"Crate X\" was not deleted in rekordbox and OneLibrary") >= 0, summary.notes);
        verify(stickFixture.playlistsIn(stick, "engine").indexOf("Crate X") < 0, "Engine DJ's playlist is gone");
        for (const library of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.playlistsIn(stick, library).indexOf("Crate X/Inside") >= 0, "the folder's stays: " + library);
            compare(JSON.stringify(playlistFilesOf(stick, library, "Crate X/Inside")), JSON.stringify(inside),
                    "with its track: " + library);
        }
        browse.discardLeftOverEdits(pioneer, engine);
    }

    // Two files whose names differ only in how an accent is stored are two
    // tracks (#473): deleting the playlist of one takes that one, and the
    // other stays in its own playlist.
    function test_aDeleteWithTracksKnowsTwoFilesOfAlmostOneName() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        const composed = stickFixture.plantEnginePlaylistWithItsOwnTrack(stick, ["Twin Doomed"], "Caf\u00e9.mp3");
        verify(composed.length > 0);
        if (stickFixture.fileExists(composed.replace("Caf\u00e9", "Cafe\u0301"))) {
            return; // one name on this disk (macOS): there are no two files
        }
        const other = stickFixture.plantEnginePlaylistWithItsOwnTrack(stick, ["Twin Kept"], "Cafe\u0301.mp3");
        verify(other.length > 0 && other !== composed);
        const third = stickFixture.plantEnginePlaylistWithItsOwnTrack(stick, ["Twin Third"], "third.mp3");
        verify(third.length > 0);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        const browse = createTemporaryObject(askingEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        const planned = createTemporaryObject(plannedSpyComponent, testCase, {target: browse});
        verify(edited(browse, browse.planDeleteWithTracks(pioneer, engine, "Twin Doomed")), browse.errorMessage);
        const plan = planned.signalArguments[0][0];
        compare(plan.going, 1, "its track goes: " + JSON.stringify(plan));
        compare(plan.staying, 0);
        verify(edited(browse, browse.deletePlaylistWithTracks(pioneer, engine, "Twin Doomed", plan.going)), browse.errorMessage);
        compare(session.pendingCount, 2, "the playlist, and its track");
        verify(browse.isTrackDeleteStaged(composed), "its track is struck out");
        verify(!browse.isTrackDeleteStaged(other), "the other is not");
        verify(edited(browse, browse.addToPlaylist(pioneer, engine, "Twin Third", other, "Other")), browse.errorMessage);
        compare(session.pendingCount, 3);
        verify(browse.isTrackDeleteStaged(composed), "an add of the other does not keep it");
        const summary = saveAndWait(session);
        compare(summary.error, "", JSON.stringify(summary));
        verify(stickFixture.playlistsIn(stick, "engine").indexOf("Twin Doomed") < 0);
        compare(JSON.stringify(plantedFilesOf(stick, "engine", "Twin Kept")), JSON.stringify([other]), "the other stays");
        compare(JSON.stringify(plantedFilesOf(stick, "engine", "Twin Third")), JSON.stringify([third, other]), "and is added");
        browse.discardLeftOverEdits(pioneer, engine);
    }

    // "Delete from Stick..." on one of two such files: the other is neither
    // struck out nor held back, can be staged beside it, and stays staged
    // when the first is kept.
    function test_aTrackDeletedBesideAnotherOfAlmostItsName() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        const composed = stickFixture.plantEnginePlaylistWithItsOwnTrack(stick, ["Twin One"], "Caf\u00e9.mp3");
        verify(composed.length > 0);
        if (stickFixture.fileExists(composed.replace("Caf\u00e9", "Cafe\u0301"))) {
            return; // one name on this disk (macOS): there are no two files
        }
        const other = stickFixture.plantEnginePlaylistWithItsOwnTrack(stick, ["Twin Two"], "Cafe\u0301.mp3");
        verify(other.length > 0 && other !== composed);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        const browse = createTemporaryObject(askingEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        verify(edited(browse, browse.deleteTrack(pioneer, engine, composed, "One", ["Twin One"])), browse.errorMessage);
        compare(session.pendingCount, 1);
        verify(browse.isTrackChosenForDelete(composed) && browse.isTrackDeleteStaged(composed));
        verify(!browse.isTrackChosenForDelete(other) && !browse.isTrackDeleteStaged(other), "the other is not struck out");

        verify(edited(browse, browse.deleteTrack(pioneer, engine, other, "Two", ["Twin Two"])), browse.errorMessage);
        compare(session.pendingCount, 2, "beside the first, not in its place");
        verify(browse.isTrackChosenForDelete(composed) && browse.isTrackChosenForDelete(other));
        browse.keepTrack(composed);
        compare(session.pendingCount, 1);
        verify(!browse.isTrackChosenForDelete(composed) && !browse.isTrackDeleteStaged(composed), "kept");
        verify(browse.isTrackChosenForDelete(other), "the other still goes");
        const summary = saveAndWait(session);
        compare(summary.error, "", JSON.stringify(summary));
        compare(JSON.stringify(plantedFilesOf(stick, "engine", "Twin One")), JSON.stringify([composed]), "the kept one stays");
        compare(plantedFilesOf(stick, "engine", "Twin Two").length, 0, "the other is gone");
        browse.discardLeftOverEdits(pioneer, engine);
    }

    // The same for a name that is an Engine playlist holding others: it
    // stays in Engine with its own tracks, which do not count as going.
    function test_aDeleteWithTracksLeavesEnginesPlaylistHoldingOthers() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        compare(stickFixture.plantPlaylist(stick, "Holder", ["rekordbox", "onelibrary"], 1).length, 1);
        compare(stickFixture.fillEnginePlaylist(stick, "Holder", 2), 2);
        verify(stickFixture.plantFolder(stick, "Holder", "engine"), "Engine DJ's Holder holds Holder/Inside");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        const enginesBefore = playlistFilesOf(stick, "engine", "Holder");
        compare(enginesBefore.length, 2, "precondition: Engine DJ's Holder lists its two");
        const browse = createTemporaryObject(askingEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        const planned = createTemporaryObject(plannedSpyComponent, testCase, {target: browse});
        verify(edited(browse, browse.planDeleteWithTracks(pioneer, engine, "Holder")), browse.errorMessage);
        const plan = planned.signalArguments[0][0];
        compare(JSON.stringify(plan.libraries), JSON.stringify(["rekordbox", "OneLibrary"]));
        compare(plan.leftAlone, "In Engine DJ it holds other playlists, and it stays with them. To delete it there, "
                + "delete or move those and Save first.");
        compare(plan.going + plan.staying, 1, "the one track of rekordbox's and OneLibrary's: " + JSON.stringify(plan));
        verify(edited(browse, browse.deletePlaylistWithTracks(pioneer, engine, "Holder", plan.going)), browse.errorMessage);
        for (const file of enginesBefore) {
            verify(!browse.isTrackDeleteStaged(file), "Engine DJ's own tracks are not struck out");
        }
        const summary = saveAndWait(session);
        compare(summary.error, "", JSON.stringify(summary));
        verify(summary.notes.indexOf("\"Holder\" was not deleted in Engine DJ") >= 0, summary.notes);
        verify(stickFixture.playlistsIn(stick, "rekordbox").indexOf("Holder") < 0, "rekordbox's is gone");
        verify(stickFixture.playlistsIn(stick, "engine").indexOf("Holder/Inside") >= 0, "Engine DJ's stays");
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
        compare(JSON.stringify(plantedFilesOf(stick, "engine", "Crate/Own")), JSON.stringify([engines]), "precondition");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const browse = createTemporaryObject(askingEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        return {stick: stick, pioneer: pioneer, engine: engine, engines: engines, session: session, browse: browse};
    }
    readonly property string enginesCrateOwnStays: "In Engine DJ it is another playlist, with other folders and another "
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
        verify(summary.notes.indexOf("\"Crate/Own\" was not deleted in Engine DJ: there it is another playlist") >= 0,
               summary.notes);
        for (const library of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.playlistsIn(t.stick, library).indexOf("Crate/Own") < 0, "gone from " + library);
        }
        compare(JSON.stringify(plantedFilesOf(t.stick, "engine", "Crate/Own")), JSON.stringify([t.engines]),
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
        compare(notes.signalArguments[0][0], "\"Crate/Own\" is deleted from Engine DJ when you Save. In rekordbox and "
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
        const refused = "\"Crate/Own\" is not deleted: rekordbox, OneLibrary and Engine DJ have different playlists that "
            + "read the same, and Seabass cannot tell which one you mean. Open Browse Library again, then "
            + "delete it from its row.";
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
        const other = data.ofEngine ? "rekordbox and OneLibrary" : "Engine DJ";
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
            compare(t.browse.errorMessage, "\"Crate/Own\" is not changed: rekordbox, OneLibrary and Engine DJ have different "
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
        compare(JSON.stringify(plantedFilesOf(t.stick, "engine", "Crate/Own")), JSON.stringify([t.engines]),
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
        verify(stickFixture.plantFolder(stick, "Slash", "engine"), "Engine DJ's Slash holds Slash/Inside");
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
        compare(JSON.stringify(plan.libraries), JSON.stringify(["Engine DJ"]));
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
        verify(stickFixture.plantFolder(stick, "Box Two", "engine"), "Engine DJ's Box Two holds Box Two/Inside now");
        browse = createTemporaryObject(askingEditComponent, testCase);
        const kept = createTemporaryObject(keptSpyComponent, testCase, {target: browse});
        verify(browse.keepLeftOverEdits(pioneer, engine), browse.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([0, 1]), JSON.stringify(refusals));
        compare(JSON.stringify(refusals), JSON.stringify(["\"Box Two\" is not deleted. In Engine DJ it holds other "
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
                + "Engine DJ a playlist holding other playlists: renamed in Engine DJ only, it would be \"Box\" there and "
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
        compare(session.pendingCount, 1, "staged: Engine DJ's Crate holds nothing yet");
        browse.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        verify(stickFixture.plantFolder(stick, "Crate", "engine"), "Engine DJ's Crate holds Crate/Inside now");
        browse = createTemporaryObject(playlistEditComponent, testCase);
        const kept = createTemporaryObject(keptSpyComponent, testCase, {target: browse});
        verify(browse.keepLeftOverEdits(pioneer, engine), browse.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([0, 1]), JSON.stringify(refusals));
        compare(JSON.stringify(refusals), JSON.stringify([
            "\"Crate\" is not renamed. In rekordbox it is a folder, and in Engine DJ a playlist holding other playlists: "
            + "renamed in Engine DJ only, it would be \"Box\" there and still \"Crate\" in rekordbox. Rename the folder "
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
                "Engine DJ's playlist holds no tracks: rekordbox's folder is left out");

        verify(stickFixture.fillEnginePlaylist(stick, "Shelf", 1) > 0, "Engine DJ's Shelf lists tracks");
        verify(browse.addToPlaylist(pioneer, engine, "Shelf", files[1], "Source Two"));
        tryCompare(browse, "busy", false, 60000);
        compare(browse.errorMessage, "");
        compare(spy.count, 2, "asked: Engine DJ lacks the file");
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

    // Names that look the same (#512). "Café" with its "é" as one code
    // point, and as "e" and a combining accent, as a Mac often stores it.
    readonly property string cafeComposed: "Caf\u00e9"
    readonly property string cafeDecomposed: "Cafe\u0301"

    // A copy of the fixture with these playlists made in its rekordbox
    // library (a "/" makes a folder of what comes before it), and Browse's
    // controller on it, with the notes said about a name like one there.
    function stickWith(playlists) {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0);
        verify(stickFixture.plantPlaylistsInOrder(stick, "rekordbox", playlists), JSON.stringify(playlists));
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const browse = createTemporaryObject(playlistEditComponent, testCase);
        browse.discardLeftOverEdits(pioneer, engine);
        const notes = [];
        if (browse.stagedBesideLookAlike !== undefined) {
            browse.stagedBesideLookAlike.connect(message => notes.push(message));
        }
        return {pioneer: pioneer, engine: engine, session: session, browse: browse, notes: notes};
    }

    // Moved into a folder holding the same name with its accents stored
    // another way: refused, as the same spelling is (#512). One that
    // differs only in capitals is moved, and said.
    function test_aMoveBesideTheSameNameStoredOtherwiseIsRefused() {
        const t = stickWith([testCase.cafeComposed, "Bar/" + testCase.cafeDecomposed, "House", "Bar/house"]);
        verify(!edited(t.browse, t.browse.movePlaylist(t.pioneer, t.engine, [testCase.cafeComposed], ["Bar"], "")),
               "refused: Bar holds that name stored another way");
        compare(t.session.pendingCount, 0, JSON.stringify(t.session.pendingDescriptions));
        verify(t.browse.errorMessage.indexOf("accents stored another way") >= 0, t.browse.errorMessage);
        verify(edited(t.browse, t.browse.movePlaylist(t.pioneer, t.engine, ["House"], ["Bar"], "")), t.browse.errorMessage);
        compare(t.session.pendingCount, 1);
        compare(t.notes.length, 1, "said once: " + JSON.stringify(t.notes));
        verify(t.notes[0].indexOf("only the capitals differ") >= 0 && t.notes[0].indexOf("\"Bar/house\"") >= 0, t.notes[0]);
    }

    // A new playlist whose name is one the stick has with its accents
    // stored another way is refused, as the same spelling is.
    function test_aNewPlaylistOfTheSameNameStoredOtherwiseIsRefused() {
        const t = stickWith([testCase.cafeDecomposed]);
        verify(!edited(t.browse, t.browse.createPlaylist(t.pioneer, t.engine, testCase.cafeComposed)),
               "refused: the stick has that name");
        compare(t.session.pendingCount, 0, JSON.stringify(t.session.pendingDescriptions));
        verify(t.browse.errorMessage.indexOf("accents stored another way") >= 0, t.browse.errorMessage);
        verify(t.browse.errorMessage.indexOf("Choose another name.") >= 0, t.browse.errorMessage);
    }

    // The same for a name a new playlist staged before already gives.
    function test_aNewPlaylistOfAStagedNameStoredOtherwiseIsRefused() {
        const t = stickWith(["Other"]);
        verify(edited(t.browse, t.browse.createPlaylist(t.pioneer, t.engine, testCase.cafeDecomposed)),
               t.browse.errorMessage);
        verify(!edited(t.browse, t.browse.createPlaylist(t.pioneer, t.engine, testCase.cafeComposed)),
               "refused: a staged playlist has that name");
        compare(t.session.pendingCount, 1, JSON.stringify(t.session.pendingDescriptions));
        verify(t.browse.errorMessage.indexOf("accents stored another way") >= 0, t.browse.errorMessage);
    }

    // One that differs only in capitals is another playlist: made, and the
    // page told there is one like it already.
    function test_aNewPlaylistDifferingOnlyInCapitalsIsMadeAndSaid() {
        const t = stickWith(["House"]);
        verify(edited(t.browse, t.browse.createPlaylist(t.pioneer, t.engine, "house")), t.browse.errorMessage);
        compare(t.session.pendingCount, 1);
        compare(t.notes.length, 1, "said once: " + JSON.stringify(t.notes));
        verify(t.notes[0].indexOf("\"House\"") >= 0 && t.notes[0].indexOf("only the capitals differ") >= 0,
               t.notes[0]);
    }

    // A rename to a name the stick has with its accents stored another way
    // is refused; the playlist's own spelling put right is no clash.
    function test_aRenameToTheSameNameStoredOtherwiseIsRefused() {
        const t = stickWith([testCase.cafeDecomposed, "Other"]);
        verify(!edited(t.browse, t.browse.renamePlaylist(t.pioneer, t.engine, "Other", testCase.cafeComposed,
                                                         ["Other"])),
               "refused: the stick has that name");
        compare(t.session.pendingCount, 0, JSON.stringify(t.session.pendingDescriptions));
        verify(t.browse.errorMessage.indexOf("accents stored another way") >= 0, t.browse.errorMessage);

        verify(edited(t.browse, t.browse.renamePlaylist(t.pioneer, t.engine, testCase.cafeDecomposed,
                                                        testCase.cafeComposed, [testCase.cafeDecomposed])),
               "its own spelling: " + t.browse.errorMessage);
        compare(t.session.pendingCount, 1);
        compare(t.notes.length, 0, JSON.stringify(t.notes));
    }

    // A rename to a name differing only in capitals from one there: staged,
    // and said. Its own capitals changed: nothing to say.
    function test_aRenameDifferingOnlyInCapitalsIsStagedAndSaid() {
        const t = stickWith(["House", "Other"]);
        verify(edited(t.browse, t.browse.renamePlaylist(t.pioneer, t.engine, "House", "HOUSE", ["House"])),
               t.browse.errorMessage);
        compare(t.notes.length, 0, "its own capitals: " + JSON.stringify(t.notes));
        verify(edited(t.browse, t.browse.renamePlaylist(t.pioneer, t.engine, "Other", "house", ["Other"])),
               t.browse.errorMessage);
        compare(t.session.pendingCount, 2);
        compare(t.notes.length, 1, "said once: " + JSON.stringify(t.notes));
        verify(t.notes[0].indexOf("only the capitals differ") >= 0 && t.notes[0].indexOf("take the rename back") >= 0,
               t.notes[0]);
    }

    // A new folder, and a folder renamed, by the same rule: a name the
    // stick has with its accents stored another way is refused, one that
    // differs only in capitals is staged and said.
    function test_aFolderNameStoredOtherwiseIsRefused() {
        const t = stickWith([testCase.cafeDecomposed, "Crate/Inside"]);
        verify(!edited(t.browse, t.browse.createFolder(t.pioneer, t.engine, testCase.cafeComposed)), "new folder");
        verify(t.browse.errorMessage.indexOf("accents stored another way") >= 0, t.browse.errorMessage);
        verify(!edited(t.browse, t.browse.renameFolder(t.pioneer, t.engine, ["Crate"], testCase.cafeComposed)),
               "renamed folder");
        verify(t.browse.errorMessage.indexOf("accents stored another way") >= 0, t.browse.errorMessage);
        compare(t.session.pendingCount, 0, JSON.stringify(t.session.pendingDescriptions));

        verify(edited(t.browse, t.browse.createFolder(t.pioneer, t.engine, "CAFE")), t.browse.errorMessage);
        compare(t.notes.length, 0, "\"Cafe\" is another name: " + JSON.stringify(t.notes));
        verify(edited(t.browse, t.browse.createFolder(t.pioneer, t.engine, "CRATE")), t.browse.errorMessage);
        compare(t.notes.length, 1, "said once: " + JSON.stringify(t.notes));
        verify(t.notes[0].indexOf("only the capitals differ") >= 0, t.notes[0]);
    }
}
