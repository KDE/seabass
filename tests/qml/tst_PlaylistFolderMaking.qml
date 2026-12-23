// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Playlist folders made and deleted, against the real edit controller on a
// stick copy: a folder in a folder, an empty one after a restart, what a
// save says, and a delete with its undo and its refusals.
PlaylistFolderTestCase {
    id: testCase
    name: "PlaylistFolderMaking"

    // ---- #360: an empty Engine folder Seabass made stays a folder ----

    // A folder created and saved on a stick: on Engine the row is marked
    // in Seabass's own side store (<stick>/Seabass/engine-folders, never
    // the Engine database), so after a restart it still reads as a folder
    // (not among the playlists), takes no tracks, and the mark survives a
    // rename. When the player puts tracks into it, it is a playlist again
    // and the mark is dropped.
    function test_anEmptyFolderSeabassMadeStaysAFolderAfterARestart() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        const picked = stickFixture.plantPlaylist(stick, "Picked", all, 1);
        compare(picked.length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.createFolder(pioneer, engine, "Fresh"), edits.errorMessage);
        verify(edits.createFolder(pioneer, engine, "Empty2"), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        // The folders are in every library, and the marks are in the side
        // store, keyed by the playlist entity UUID (one line each).
        for (const library of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.topLevelFoldersIn(stick, library).indexOf("Fresh") >= 0, library);
        }
        const marks = stickFixture.engineFolderMarks(stick);
        compare(marks.length, 2, "one mark per folder: " + JSON.stringify(marks));
        verify(marks[0].indexOf(":") > 0, "an entity UUID, <library uuid>:<id>: " + marks[0]);
        // After a restart (a fresh read): Engine reads "Fresh" as a folder,
        // not a playlist.
        verify(stickFixture.playlistsIn(stick, "engine").indexOf("Fresh") < 0,
               "Fresh is no playlist in Engine DJ: " + JSON.stringify(stickFixture.playlistsIn(stick, "engine")));
        // No track goes into it: asked of a fresh controller, so the
        // refusal comes from the mark on the stick, not this session's
        // memory of making the folder.
        const edits2 = createTemporaryObject(realEditsComponent, testCase);
        edits2.discardLeftOverEdits(pioneer, engine);
        edits2.addToPlaylist(pioneer, engine, "Fresh", picked[0], "Picked's", -1);
        const said = settledEdits(edits2);
        verify(said.indexOf("\"Fresh\" is a folder in rekordbox, OneLibrary and Engine DJ, not a playlist, so it takes no tracks") === 0, said);
        compare(session.pendingCount, 0, "nothing staged");
        edits2.destroy();
        wait(50);
        // A move keeps the row's id, so the mark holds: "Picked" goes
        // into the marked folder, and the folder still reads as one.
        verify(edits.movePlaylist(pioneer, engine, ["Picked"], ["Fresh"], ""), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        const enginePlaylists = stickFixture.playlistsIn(stick, "engine");
        verify(enginePlaylists.indexOf("Fresh/Picked") >= 0,
               "Fresh/Picked is a playlist in Engine DJ: " + JSON.stringify(enginePlaylists));
        verify(enginePlaylists.indexOf("Fresh") < 0, "Fresh is still no playlist (a folder) in Engine DJ");
        compare(stickFixture.engineFolderMarks(stick).length, 2, "the marks survived the move");
        // The player puts tracks into the other marked folder, which holds
        // no child: a playlist now. A read never writes the store, so the
        // mark is still in the file but no longer applies; the next save that
        // writes Engine playlist rows drops it (here: the move of Picked back
        // out to the top level).
        verify(stickFixture.fillEnginePlaylist(stick, "Empty2", 2) > 0);
        const afterTracks = stickFixture.playlistsIn(stick, "engine");
        verify(afterTracks.indexOf("Empty2") >= 0,
               "with tracks in it, Empty2 is a playlist in Engine: " + JSON.stringify(afterTracks));
        compare(stickFixture.engineFolderMarks(stick).length, 2, "the read path does not write the store");
        verify(edits.movePlaylist(pioneer, engine, ["Fresh", "Picked"], [], ""), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        const enginePlaylists2 = stickFixture.playlistsIn(stick, "engine");
        verify(enginePlaylists2.indexOf("Picked") >= 0 && enginePlaylists2.indexOf("Fresh/Picked") < 0,
               "Picked is back at the top level: " + JSON.stringify(enginePlaylists2));
        verify(enginePlaylists2.indexOf("Fresh") < 0, "Fresh is still a folder in Engine DJ");
        compare(stickFixture.engineFolderMarks(stick).length, 1,
                "the save dropped the mark of the row that gained tracks; the folder's own stays");
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A folder saved on a stick, then Undo Last Save: the mark is taken
    // back with the row -- the side store file the save created is removed
    // -- and the playlist made next, which takes the freed id over, is a
    // playlist, not a folder.
    function test_undoLastSaveTakesTheMarksFileBackAndAReusedIdIsAPlaylist() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.createFolder(pioneer, engine, "Fresh"), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        compare(stickFixture.engineFolderMarks(stick).length, 1, "the save wrote one mark");
        verify(stickFixture.playlistsIn(stick, "engine").indexOf("Fresh") < 0,
               "Fresh is no playlist in Engine DJ (a folder through its mark)");
        // Undo Last Save takes the folder and its mark back.
        verify(session.canUndo);
        undone(session);
        compare(stickFixture.engineFolderMarks(stick).length, 0,
                "Undo Last Save removed the marks file the save created");
        for (const library of all) {
            verify(stickFixture.playlistsIn(stick, library).indexOf("Fresh") < 0, "Fresh is gone from " + library);
        }
        // The next playlist made takes the freed id over: a playlist, not a
        // folder, and no mark appears for it.
        verify(edits.createPlaylist(pioneer, engine, "Reused"), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        compare(stickFixture.engineFolderMarks(stick).length, 0, "no mark for the reused id");
        verify(stickFixture.playlistsIn(stick, "engine").indexOf("Reused") >= 0,
               "the reused id is a playlist in Engine DJ: " + JSON.stringify(stickFixture.playlistsIn(stick, "engine")));
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // createFolder with the folder it goes into: staged there, named at
    // that level (the same name at the top level and inside is no clash,
    // twice at one level is), in a folder that is itself only staged, and
    // kept over a crash with its parent, as a batch kept before folders
    // had one comes back at the top level.
    function test_aFolderIsCreatedInAFolderAndKeptOverACrash() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        compare(stickFixture.plantPlaylist(stick, "Picked", ["rekordbox", "onelibrary"], 1).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const created = (name, parent) => {
            verify(edits.createFolder(pioneer, engine, name, parent), edits.errorMessage);
            tryCompare(edits, "busy", false, 60000);
            compare(edits.errorMessage, "");
        };
        const folders = () => JSON.stringify(edits.stagedTreeEdits().filter(e => e.kind === "folder")
                                             .map(e => e.parent.concat([e.name]).join("/")));
        // Nothing goes inside a playlist: asked at once while no other
        // tree edit waits (with one waiting, Save asks over the tree it
        // leaves).
        edits.createFolder(pioneer, engine, "Inside", ["Picked"]);
        tryCompare(edits, "busy", false, 60000);
        verify(edits.errorMessage.indexOf("\"Picked\"") >= 0, "nothing goes inside a playlist: " + edits.errorMessage);
        compare(session.pendingCount, 0);
        created("Crate", []);
        created("Inner", ["Crate"]);
        created("Inner", []);
        compare(folders(), JSON.stringify(["Crate", "Crate/Inner", "Inner"]));
        compare(session.pendingCount, 3);
        verify(!edits.createFolder(pioneer, engine, "Inner", ["Crate"]), "twice in one folder");
        compare(edits.errorMessage.indexOf("The folder \"Inner\" is already waiting to be created in \"Crate\"."), 0,
                edits.errorMessage);

        // Kept over a crash, parent and all; a hand-written old batch
        // entry without one comes back at the top level.
        const file = edits.leftOverEditsFile(pioneer, engine);
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        const batch = JSON.parse(stickFixture.readText(file));
        compare(batch.edits.length, 3);
        const old = Object.assign({}, batch.edits[0]);
        old.playlist = "Older";
        delete old.title;
        batch.edits.push(old);
        verify(stickFixture.writeText(file, JSON.stringify(batch)));
        edits = createTemporaryObject(realEditsComponent, testCase);
        const kept = signalSpy.createObject(testCase, {target: edits, signalName: "leftOverEditsKept"});
        verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        kept.destroy();
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([4, 4]), JSON.stringify(refusals));
        compare(folders(), JSON.stringify(["Crate", "Crate/Inner", "Inner", "Older"]));
        session.discard();
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // The line after a save is a sentence about what was done, not
    // "<path> saved: <action>": a folder deleted from the folder it was in
    // reads Folder "Sub" deleted from "Track IDs". And the delete does what
    // it says: the folder is gone from the library, its parent stays.
    function test_aSaveIsSaidAsASentenceAboutTheFolderOrPlaylist() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        compare(stickFixture.plantPlaylist(stick, "Picked", all, 1).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const staged = ok => {
            verify(ok, edits.errorMessage);
            compare(settledEdits(edits), "");
        };
        staged(edits.createFolder(pioneer, engine, "Track IDs"));
        saved(session);
        compare(edits.lastSavedSummary, "Folder \"Track IDs\" created");
        staged(edits.createFolder(pioneer, engine, "Sub", ["Track IDs"]));
        saved(session);
        compare(edits.lastSavedSummary, "Folder \"Sub\" created in \"Track IDs\"");
        staged(edits.movePlaylist(pioneer, engine, ["Picked"], ["Track IDs"], ""));
        saved(session);
        compare(edits.lastSavedSummary, "\"Picked\" moved to \"Track IDs\"");
        staged(edits.renamePlaylist(pioneer, engine, "Track IDs/Picked", "Chosen", ["Track IDs", "Picked"]));
        saved(session);
        compare(edits.lastSavedSummary, "\"Track IDs/Picked\" renamed to \"Track IDs/Chosen\"");
        staged(edits.deletePlaylist(pioneer, engine, "Track IDs/Chosen"));
        saved(session);
        compare(edits.lastSavedSummary, "Playlist \"Track IDs/Chosen\" deleted");

        const plan = plannedDelete(edits, pioneer, engine, ["Track IDs", "Sub"]);
        verify(plan !== null, edits.errorMessage);
        staged(edits.deleteFolder(pioneer, engine, ["Track IDs", "Sub"], plan.contents));
        saved(session);
        compare(edits.lastSavedSummary, "Folder \"Sub\" deleted from \"Track IDs\"");
        compare(plannedDelete(edits, pioneer, engine, ["Track IDs", "Sub"]), null, "the folder is gone");
        verify(plannedDelete(edits, pioneer, engine, ["Track IDs"]) !== null, "its parent stays");
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A playlist is said by its whole name (a "/" in a name cannot be told
    // from a folder level in the joined path, and a split would name a
    // folder that is not there): "House/Picked" is neither "Picked" in
    // "House" nor an invented parent.
    function test_aPlaylistIsSaidWholeNotAsOneInAnInventedFolder() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        const picked = stickFixture.plantPlaylist(stick, "Picked", all, 1);
        compare(picked.length, 1);
        const other = stickFixture.plantPlaylist(stick, "Other", all, 1);
        compare(other.length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.createFolder(pioneer, engine, "House"), edits.errorMessage);
        compare(settledEdits(edits), "");
        verify(edits.movePlaylist(pioneer, engine, ["Picked"], ["House"], ""), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        verify(edits.deletePlaylist(pioneer, engine, "House/Picked"), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        compare(edits.lastSavedSummary, "Playlist \"House/Picked\" deleted");
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A folder with a playlist in all three libraries, saved: the
    // playlist's move into it waits, and the delete is refused (in
    // either order); asked, it says what goes; staged, the folder and
    // the playlist wait, Keep takes both back, as Keep on its playlist
    // does; a delete agreed for what it held before is refused when it
    // holds as many playlists, but others; kept over a crash, and refused
    // when the record says it held something else; saved, the folder is
    // gone, and Undo Last Save brings it back with its playlist.
    function test_aFolderWithAPlaylistIsDeletedKeptAndUndone() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        const picked = stickFixture.plantPlaylist(stick, "Picked", all, 1);
        compare(picked.length, 1);
        const other = stickFixture.plantPlaylist(stick, "Other", all, 1);
        compare(other.length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.createFolder(pioneer, engine, "Box"), edits.errorMessage);
        compare(settledEdits(edits), "");
        verify(edits.movePlaylist(pioneer, engine, ["Picked"], ["Box"], ""), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);

        // A move into it waits: the delete is refused.
        verify(edits.movePlaylist(pioneer, engine, ["Other"], ["Box"], ""), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 1);
        compare(plannedDelete(edits, pioneer, engine, ["Box"]), null);
        verify(edits.errorMessage.indexOf("\"Box\"") >= 0, edits.errorMessage);
        compare(session.pendingCount, 1);
        session.discard();
        compare(session.pendingCount, 0);

        const plan = plannedDelete(edits, pioneer, engine, ["Box"]);
        verify(plan !== null, edits.errorMessage);
        compare(JSON.stringify([plan.name, plan.titles, plan.playlists, plan.subfolders]),
                JSON.stringify(["Box", ["Box"], 1, 0]));
        compare(session.pendingCount, 0, "asking stages nothing");
        verify(edits.deleteFolder(pioneer, engine, ["Box"], plan.contents), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 2);
        verify(edits.isFolderDeleteStaged("Box"));
        verify(edits.isPlaylistStaged("Box/Picked"));

        // Staged: no move into it or out of it.
        edits.movePlaylist(pioneer, engine, ["Other"], ["Box"], "");
        verify(settledEdits(edits).indexOf("the folder \"Box\" waits to be deleted") >= 0, edits.errorMessage);
        edits.movePlaylist(pioneer, engine, ["Box", "Picked"], [], "");
        verify(settledEdits(edits).length > 0, "a playlist of a folder staged to go does not move out");
        compare(session.pendingCount, 2);
        // Nor does a track go into its playlist, out of it, or move in it.
        const going = "the folder \"Box\" waits to be deleted";
        verify(!edits.addToPlaylist(pioneer, engine, "Box/Picked", other[0], "Other's", -1));
        verify(edits.errorMessage.indexOf("Adding a track to \"Box/Picked\"") === 0, edits.errorMessage);
        verify(edits.errorMessage.indexOf(going) > 0, edits.errorMessage);
        verify(!edits.addToPlaylist(pioneer, engine, "Other", picked[0], "Picked's", -1, "Box/Picked"));
        verify(edits.errorMessage.indexOf(going) > 0, "nor is one moved out of it: " + edits.errorMessage);
        verify(!edits.moveInPlaylist(pioneer, engine, "Box/Picked", picked[0], "Picked's", 0));
        verify(edits.errorMessage.indexOf("Moving a track in \"Box/Picked\"") === 0, edits.errorMessage);
        verify(!edits.removeFromPlaylist(pioneer, engine, "Box/Picked", picked[0], "Picked's"));
        verify(edits.errorMessage.indexOf("Removing a track from \"Box/Picked\"") === 0, edits.errorMessage);
        compare(session.pendingCount, 2);

        // Keep takes all of it back, and so does Keep on its playlist.
        edits.keepFolder("Box");
        compare(session.pendingCount, 0);
        verify(!edits.isFolderDeleteStaged("Box"));
        verify(!edits.isPlaylistStaged("Box/Picked"));
        verify(edits.deleteFolder(pioneer, engine, ["Box"], plan.contents), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 2);
        edits.keepPlaylist("Box/Picked");
        compare(session.pendingCount, 0, "the playlist is kept with its folder");
        verify(!edits.isFolderDeleteStaged("Box"));
        verify(!edits.isPlaylistStaged("Box/Picked"));

        // The same for a playlist deleted on its own: Save would make the
        // edit after the delete, find no playlist and stop whole.
        verify(edits.deletePlaylist(pioneer, engine, "Other"), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 1);
        const gone = " cannot be staged now: the playlist \"Other\" is to be deleted when you Save. Keep the playlist "
                   + "first (its menu, Keep this playlist), then try again.";
        verify(!edits.addToPlaylist(pioneer, engine, "Other", picked[0], "Picked's", -1));
        compare(edits.errorMessage, "Adding a track to \"Other\"" + gone);
        verify(!edits.addToPlaylist(pioneer, engine, "Box/Picked", other[0], "Other's", -1, "Other"));
        compare(edits.errorMessage, "Adding a track to \"Box/Picked\"" + gone);
        verify(!edits.moveInPlaylist(pioneer, engine, "Other", other[0], "Other's", 0));
        compare(edits.errorMessage, "Moving a track in \"Other\"" + gone);
        verify(!edits.removeFromPlaylist(pioneer, engine, "Other", other[0], "Other's"));
        compare(edits.errorMessage, "Removing a track from \"Other\"" + gone);
        compare(session.pendingCount, 1);
        edits.keepPlaylist("Other");
        compare(session.pendingCount, 0);
        // Asked for while the delete is still being looked up: refused in
        // its turn. Kept, it is taken.
        verify(edits.deletePlaylist(pioneer, engine, "Other"), edits.errorMessage);
        verify(edits.moveInPlaylist(pioneer, engine, "Other", other[0], "Other's", 0), edits.errorMessage);
        compare(settledEdits(edits), "Moving a track in \"Other\"" + gone);
        compare(session.pendingCount, 1);
        edits.keepPlaylist("Other");
        verify(edits.moveInPlaylist(pioneer, engine, "Other", other[0], "Other's", 0), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 1);
        session.discard();
        compare(session.pendingCount, 0);

        // Agreed for what it held: one playlist in, the other out, it holds
        // as many as before, and the delete is refused.
        verify(edits.movePlaylist(pioneer, engine, ["Other"], ["Box"], ""), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        verify(edits.movePlaylist(pioneer, engine, ["Box", "Picked"], [], ""), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        edits.deleteFolder(pioneer, engine, ["Box"], plan.contents);
        const drifted = settledEdits(edits);
        verify(drifted.indexOf("The folder \"Box\" is not as it was when you chose to delete it") === 0, drifted);
        verify(drifted.indexOf("\"Box/Other\" is new in it") >= 0, drifted);
        verify(drifted.indexOf("\"Box/Picked\" is gone from it") >= 0, drifted);
        compare(session.pendingCount, 0);
        const now = plannedDelete(edits, pioneer, engine, ["Box"]);
        verify(now !== null, edits.errorMessage);
        compare(now.playlists, 1);

        // Kept over a crash; a record that says it held something else is
        // refused, as written it is kept.
        verify(edits.deleteFolder(pioneer, engine, ["Box"], now.contents), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 2);
        const file = edits.leftOverEditsFile(pioneer, engine);
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        const written = stickFixture.readText(file);
        const record = JSON.parse(written);
        compare(record.edits.length, 1, "one call staged it all");
        verify(record.edits[0].title.indexOf("Box/Other") >= 0, JSON.stringify(record.edits[0]));
        record.edits[0].title = record.edits[0].title.split("Box/Other").join("Box/Elsewhere");
        verify(stickFixture.writeText(file, JSON.stringify(record)));
        const keptOnce = (expectKept) => {
            const kept = signalSpy.createObject(testCase, {target: edits, signalName: "leftOverEditsKept"});
            verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
            tryCompare(kept, "count", 1, 60000);
            const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
            kept.destroy();
            compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([expectKept, 1]), JSON.stringify(refusals));
            return refusals.join(" ");
        };
        edits = createTemporaryObject(realEditsComponent, testCase);
        const refused = keptOnce(0);
        verify(refused.indexOf("not as it was when you chose to delete it") >= 0, refused);
        verify(refused.indexOf("\"Box/Other\" is new in it") >= 0, refused);
        verify(refused.indexOf("\"Box/Elsewhere\" is gone from it") >= 0, refused);
        compare(session.pendingCount, 0);
        verify(stickFixture.writeText(file, written));
        keptOnce(1);
        compare(session.pendingCount, 2);
        verify(edits.isFolderDeleteStaged("Box"));

        // Saved: gone. Undone: back, with its playlist.
        saved(session);
        compare(plannedDelete(edits, pioneer, engine, ["Box"]), null);
        verify(edits.errorMessage.indexOf("No library on the stick has a folder \"Box\"") === 0, edits.errorMessage);
        verify(session.canUndo);
        undone(session);
        const back = plannedDelete(edits, pioneer, engine, ["Box"]);
        verify(back !== null, edits.errorMessage);
        compare(back.playlists, 1);
        session.discard();
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // An empty saved folder is staged without a plan to agree to, and
    // saved; a new folder taken back takes this page's moves into it.
    function test_anEmptyFolderGoesAndANewOneIsTakenBackWithItsMoves() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        compare(stickFixture.plantPlaylist(stick, "Picked", ["rekordbox", "onelibrary", "engine"], 1).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.createFolder(pioneer, engine, "Fresh"), edits.errorMessage);
        compare(settledEdits(edits), "");
        verify(edits.movePlaylist(pioneer, engine, ["Picked"], ["Fresh"], ""), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 2);
        verify(edits.dropNewFolder("Fresh"), edits.errorMessage);
        compare(session.pendingCount, 0, "the move into it went with it");
        compare(edits.stagedTreeEdits().length, 0);

        verify(edits.createFolder(pioneer, engine, "Empty"), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        const plan = plannedDelete(edits, pioneer, engine, ["Empty"]);
        verify(plan !== null, edits.errorMessage);
        compare(JSON.stringify([plan.playlists, plan.subfolders]), JSON.stringify([0, 0]));
        verify(edits.deleteFolder(pioneer, engine, ["Empty"], plan.contents), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 1);
        verify(edits.isFolderDeleteStaged("Empty"));
        saved(session);
        compare(plannedDelete(edits, pioneer, engine, ["Empty"]), null);
        verify(edits.errorMessage.indexOf("No library on the stick has a folder \"Empty\"") === 0, edits.errorMessage);
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // An Engine row of a folder's name that lists tracks is never taken
    // along as the folder: a rekordbox folder over an Engine playlist
    // with tracks, and an Engine row holding tracks and a playlist, are
    // refused when asked, and nothing is staged.
    function test_aFolderOverAnEngineTrackListIsRefused() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(stickFixture.plantFolder(stick, "Grown", "rekordbox"));
        verify(stickFixture.fillEnginePlaylist(stick, "Grown", 2) > 0, "Engine DJ's Grown lists tracks");
        verify(stickFixture.plantFolder(stick, "Both Ways", "engine"));
        verify(stickFixture.fillEnginePlaylist(stick, "Both Ways", 2) > 0, "Engine DJ's Both Ways lists tracks");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);

        compare(plannedDelete(edits, pioneer, engine, ["Grown"]), null);
        verify(edits.errorMessage.indexOf("\"Grown\" is a folder in rekordbox but a playlist with tracks in Engine")
               === 0, edits.errorMessage);
        edits.deleteFolder(pioneer, engine, ["Grown"], []);
        verify(settledEdits(edits).indexOf("a playlist with tracks in Engine") >= 0, edits.errorMessage);
        compare(session.pendingCount, 0);

        compare(plannedDelete(edits, pioneer, engine, ["Both Ways"]), null);
        verify(edits.errorMessage.indexOf("\"Both Ways\" holds tracks as well as playlists in Engine") === 0,
               edits.errorMessage);
        edits.deleteFolder(pioneer, engine, ["Both Ways"], []);
        verify(settledEdits(edits).indexOf("holds tracks as well as playlists in Engine") >= 0, edits.errorMessage);
        compare(session.pendingCount, 0);
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A name that is a folder in rekordbox and a playlist in OneLibrary
    // is refused when its delete is asked: Seabass cannot tell what it
    // would take.
    function test_aFolderThatIsAPlaylistElsewhereIsRefused() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(stickFixture.plantFolder(stick, "Mix", "rekordbox"));
        compare(stickFixture.plantPlaylist(stick, "Mix", ["onelibrary"], 0).length, 0);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        compare(plannedDelete(edits, pioneer, engine, ["Mix"]), null);
        verify(edits.errorMessage.indexOf("\"Mix\" is a folder in one library and a playlist in another") === 0,
               edits.errorMessage);
        compare(session.pendingCount, 0);
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A folder's playlist deleted by the first half of a Save, the folder
    // refused by the second (export.pdb's new copy has a folder in its
    // way; the playlist is OneLibrary's alone, so the first half never
    // writes export.pdb): the summary says the playlists are gone, the
    // folder is not, and that Undo Last Save brings them back; kept over a
    // restart, it says that save deleted them.
    function test_aFolderRefusedAfterItsPlaylistsWentSaysHowToUndo() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(stickFixture.plantFolder(stick, "Box", "rekordbox"));
        verify(stickFixture.plantFolder(stick, "Box", "onelibrary"));
        compare(stickFixture.plantPlaylist(stick, "In", ["onelibrary"], 0).length, 0);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.movePlaylist(pioneer, engine, ["In"], ["Box"], ""), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        verify(stickFixture.playlistsIn(stick, "onelibrary").indexOf("Box/In") >= 0,
               JSON.stringify(stickFixture.playlistsIn(stick, "onelibrary")));

        const plan = plannedDelete(edits, pioneer, engine, ["Box"]);
        verify(plan !== null, edits.errorMessage);
        compare(plan.playlists, 1);
        verify(edits.deleteFolder(pioneer, engine, ["Box"], plan.contents), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 2);

        const obstacle = pioneer + "/rekordbox/export.pdb.tmp-seabass-write";
        verify(stickFixture.makeDirectory(obstacle + "/in the way"));
        let summary = null;
        const done = result => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        verify(stickFixture.removePath(obstacle + "/in the way") && stickFixture.removePath(obstacle));
        const said = summary.error ?? "";
        verify(said.indexOf("Your other edits are saved") === 0, JSON.stringify(summary));
        verify(said.indexOf("The playlists inside \"Box\" are deleted already and the folder is not") > 0, said);
        verify(said.indexOf("Undo Last Save") > 0, said);
        verify(said.indexOf("nothing of it was changed") < 0, said);
        verify(stickFixture.playlistsIn(stick, "onelibrary").indexOf("Box/In") < 0, "the first half deleted it");
        verify(edits.isFolderDeleteStaged("Box"));

        // Kept over a restart: its own playlists are gone, and it says the
        // save that did not finish deleted them, and how to get them back.
        const file = edits.leftOverEditsFile(pioneer, engine);
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        compare(session.pendingCount, 0);
        const record = JSON.parse(stickFixture.readText(file));
        compare(record.edits.length, 1, JSON.stringify(record));
        edits = createTemporaryObject(realEditsComponent, testCase);
        const kept = signalSpy.createObject(testCase, {target: edits, signalName: "leftOverEditsKept"});
        verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        kept.destroy();
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([0, 1]), JSON.stringify(refusals));
        const replayed = refusals.join(" ");
        verify(replayed.indexOf("The playlists inside \"Box\" were deleted by a save that did not finish") >= 0,
               replayed);
        verify(replayed.indexOf("Undo Last Save") > 0, replayed);
        verify(replayed.indexOf("is gone from it") < 0, replayed);
        compare(session.pendingCount, 0);

        // As it says: Undo Last Save.
        compare(session.pendingCount, 0);
        verify(session.canUndo);
        undone(session);
        verify(stickFixture.playlistsIn(stick, "onelibrary").indexOf("Box/In") >= 0, "Undo brought it back");
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A new folder inside a folder that one library on the stick lacks
    // is refused when asked: Save could not make it everywhere.
    function test_aNewFolderInAFolderOneLibraryLacksIsRefused() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(stickFixture.plantFolder(stick, "Only Here", "rekordbox"));
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        edits.createFolder(pioneer, engine, "Inner", ["Only Here"]);
        const said = settledEdits(edits);
        verify(said.indexOf("\"Only Here\" is a folder in rekordbox but there is no \"Only Here\" in OneLibrary and "
                            + "Engine DJ") === 0, said);
        compare(session.pendingCount, 0, "nothing is staged");
        compare(edits.stagedTreeEdits().length, 0);
        edits.discardLeftOverEdits(pioneer, engine);
    }
}
