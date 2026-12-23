// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Playlists and folders moved in Browse's list, against the real edit
// controller on a stick copy: a moved row dragged again, a drop within a
// folder or between rows of another, which asks for that folder's new order
// (#384) in every library, a drop on "New Folder..." (#365), and the moves
// that are refused.
PlaylistFolderTestCase {
    id: testCase
    name: "PlaylistFolderMoves"

    // A row moved and not saved yet is dragged again, into and out of a
    // folder that is still to be made, by the pointer like a user: every
    // move is staged, none refused, and the rows follow each one.
    function test_aMovedRowIsDraggedAgainBeforeSave() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        // Its rekordbox's two top-level "Playlist" would refuse the top
        // level's order below (#384): the second gets a title of its own.
        verify(stickFixture.tellRekordboxTwinsApart(stick) > 0, "the rekordbox twins get titles of their own");
        compare(stickFixture.plantPlaylist(stick, "Picked", ["rekordbox", "onelibrary"], 1).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.createFolder(pioneer, engine, "Crate"), edits.errorMessage);
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, "");
        const fake = createTemporaryObject(fakeScanComponent, testCase, {
            playlistTreeRows: [node("Picked", 0, false, true)], playlistTrackCounts: ({"Picked": 1})});
        const list = createTemporaryObject(realListComponent, testCase, {
            scanController: fake, edits: edits, pioneer: pioneer, engine: engine});
        waitForRendering(list);
        compare(names(list), "All tracks|Picked|Crate");
        const moved = (depth, count) => {
            tryCompare(edits, "busy", false, 60000);
            compare(edits.errorMessage, "");
            tryCompare(session, "pendingCount", count, 5000);
            tryVerify(() => list.treeRowByPath.get("Picked").depth === depth, 2000, "at depth " + depth);
            verify(row(list, "Picked").pendingMove);
            compare(row(list, "Picked").depth, depth);
        };
        dragDrop(list, "Picked", "Crate", 0.5);
        moved(1, 2);
        // Moved, and dragged again: out of the folder, before it, which is
        // the move in last and the top level's new order (#384).
        dragDrop(list, "Picked", "Crate", 0.1);
        moved(0, 4);
        compare(names(list), "All tracks|Picked|Crate");
        // And back in.
        dragDrop(list, "Picked", "Crate", 0.5);
        moved(1, 5);
        compare(names(list), "All tracks|Crate|Picked");
        compare(JSON.stringify(edits.stagedTreeEdits().map(e => e.kind === "folder" ? e.name
                                                         : e.kind === "order" ? "order:" + e.order.join(",")
                                                         : e.titles.join("/") + ">" + e.parent.join("/"))),
                JSON.stringify(["Crate", "Picked>Crate", "Crate/Picked>", "order:Picked,Crate", "Picked>Crate"]));
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // ---- #384: a folder's playlists in the order shown, in every library ----

    // Box holds A, B and C in three orders, one per library.
    function boxStick() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(stickFixture.plantPlaylistsInOrder(stick, "rekordbox", ["Box/A", "Box/B", "Box/C"]));
        verify(stickFixture.plantPlaylistsInOrder(stick, "onelibrary", ["Box/C", "Box/A", "Box/B"]));
        verify(stickFixture.plantPlaylistsInOrder(stick, "engine", ["Box/B", "Box/C", "Box/A"]));
        return stick;
    }

    function spokenTreeEdits(edits) {
        return edits.stagedTreeEdits().map(e => e.kind === "order"
                                           ? "order " + e.parent.join("/") + ": " + e.order.join(",") + " (" + e.dragged + ")"
                                           : e.kind).join(" | ");
    }

    function boxOrderIn(stick, library) {
        return stickFixture.playlistsIn(stick, library).filter(p => p.indexOf("Box/") === 0).join(",");
    }

    function boxList(edits, pioneer, engine) {
        const fake = createTemporaryObject(fakeScanComponent, testCase, {
            playlistTreeRows: [node("Box", 0, true, false), node("Box/A", 1, false, true), node("Box/B", 1, false, true),
                               node("Box/C", 1, false, true)],
            playlistTrackCounts: ({})});
        const list = createTemporaryObject(realListComponent, testCase, {
            scanController: fake, edits: edits, pioneer: pioneer, engine: engine});
        waitForRendering(list);
        compare(names(list), "All tracks|Box|Box/A|Box/B|Box/C");
        return list;
    }

    // C dragged above A by the pointer, wired like the page, and saved:
    // Box reads C, A, B in rekordbox, OneLibrary and Engine alike, and
    // Undo Last Save puts each library's own order back.
    function test_aDragWithinAFolderSavesThatOrderInEveryLibrary() {
        const stick = boxStick();
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        compare(boxOrderIn(stick, "rekordbox"), "Box/A,Box/B,Box/C");
        compare(boxOrderIn(stick, "onelibrary"), "Box/C,Box/A,Box/B");
        compare(boxOrderIn(stick, "engine"), "Box/B,Box/C,Box/A");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const list = boxList(edits, pioneer, engine);
        dragDrop(list, "Box/C", "Box/A", 0.2);
        compare(settledEdits(edits), "");
        tryCompare(session, "pendingCount", 1, 5000);
        compare(spokenTreeEdits(edits), "order Box: C,A,B (C)");
        tryVerify(() => names(list) === "All tracks|Box|Box/C|Box/A|Box/B", 2000, "shown in the new order");
        verify(row(list, "Box/C").pendingMove);
        saved(session);
        compare(edits.lastSavedSummary, "The playlists in \"Box\" put in the new order");
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            compare(boxOrderIn(stick, library), "Box/C,Box/A,Box/B", "the order shown in " + library);
        }
        verify(session.canUndo);
        undone(session);
        compare(boxOrderIn(stick, "rekordbox"), "Box/A,Box/B,Box/C");
        compare(boxOrderIn(stick, "onelibrary"), "Box/C,Box/A,Box/B");
        compare(boxOrderIn(stick, "engine"), "Box/B,Box/C,Box/A");
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // Two of one title in the order are refused when it is staged (Save
    // would leave the folder alone everywhere); a rename or delete inside
    // a folder whose order waits is refused until it is saved or undone;
    // the order is kept over a crash and staged again.
    function test_aFolderOrderIsRefusedGuardedAndKeptOverACrash() {
        const stick = boxStick();
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(!edits.reorderPlaylists(pioneer, engine, ["Box"], ["A", "A", "B"], "A"));
        compare(edits.errorMessage, "The new order of \"Box\" was not staged: two playlists there are called \"A\", "
                + "and Seabass cannot tell them apart in every library. Rename one of them, then drag again.");
        compare(session.pendingCount, 0, "nothing staged");

        verify(edits.reorderPlaylists(pioneer, engine, ["Box"], ["B", "C", "A"], "B"), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 1);
        edits.renamePlaylist(pioneer, engine, "Box/A", "Z", ["Box", "A"]);
        let said = settledEdits(edits);
        verify(said.indexOf("Save or undo the new order of \"Box\" first") > 0, said);
        verify(said.indexOf("--") < 0 && said.indexOf("\u2014") < 0, said);
        edits.deletePlaylist(pioneer, engine, "Box/C", ["Box", "C"]);
        said = settledEdits(edits);
        verify(said.indexOf("Save or undo the new order of \"Box\" first") > 0, said);
        compare(session.pendingCount, 1, "neither the rename nor the delete is staged");

        // Kept over a crash: staged again from the kept batch.
        const file = edits.leftOverEditsFile(pioneer, engine);
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        const batch = JSON.parse(stickFixture.readText(file));
        compare(batch.edits.length, 1);
        compare(batch.edits[0].kind, "order-playlists");
        edits = createTemporaryObject(realEditsComponent, testCase);
        const kept = signalSpy.createObject(testCase, {target: edits, signalName: "leftOverEditsKept"});
        verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        kept.destroy();
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([1, 1]), JSON.stringify(refusals));
        compare(spokenTreeEdits(edits), "order Box: B,C,A (B)");
        const again = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        saved(again);
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            compare(boxOrderIn(stick, library), "Box/B,Box/C,Box/A", "the kept order in " + library);
        }
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // Box as boxStick has it, and Solo at the top level in every library.
    function boxAndSoloStick() {
        const stick = boxStick();
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            verify(stickFixture.plantPlaylistsInOrder(stick, library, ["Solo"]), "Solo in " + library);
        }
        return stick;
    }

    function boxAndSoloList(edits, pioneer, engine) {
        const fake = createTemporaryObject(fakeScanComponent, testCase, {
            playlistTreeRows: [node("Box", 0, true, false), node("Box/A", 1, false, true), node("Box/B", 1, false, true),
                               node("Box/C", 1, false, true), node("Solo", 0, false, true)],
            playlistTrackCounts: ({})});
        const list = createTemporaryObject(realListComponent, testCase, {
            scanController: fake, edits: edits, pioneer: pioneer, engine: engine});
        waitForRendering(list);
        compare(names(list), "All tracks|Box|Box/A|Box/B|Box/C|Solo");
        return list;
    }

    function spokenMoveAndOrder(edits) {
        return edits.stagedTreeEdits().map(e => e.kind === "order"
                                           ? "order " + e.parent.join("/") + ": " + e.order.join(",")
                                           : e.kind === "move" ? "move " + e.titles.join("/") + " > " + e.parent.join("/")
                                           : e.kind).join(" | ");
    }

    // #384 condition 1: Solo dropped by the pointer between A and B of Box,
    // wired like the page, stages the move in last and then Box's new
    // order, in that order; kept over a crash the two are staged again as
    // a pair; saved, Box reads A, Solo, B, C in rekordbox, OneLibrary and
    // Engine alike, and Solo is no longer at the top level.
    function test_aDropBetweenRowsOfAnotherFolderSavesTheMoveAndItsOrderEverywhere() {
        const stick = boxAndSoloStick();
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const list = boxAndSoloList(edits, pioneer, engine);
        dragDrop(list, "Solo", "Box/B", 0.2);
        compare(settledEdits(edits), "");
        tryCompare(session, "pendingCount", 2, 5000);
        compare(spokenMoveAndOrder(edits), "move Solo > Box | order Box: A,Solo,B,C");
        tryVerify(() => names(list) === "All tracks|Box|Box/A|Solo|Box/B|Box/C", 2000, "shown where it lands: "
                  + names(list));

        // Kept over a crash: one drop, kept as such, staged again as a pair.
        const file = edits.leftOverEditsFile(pioneer, engine);
        list.destroy();
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        const batch = JSON.parse(stickFixture.readText(file));
        compare(JSON.stringify(batch.edits.map(e => e.kind)), JSON.stringify(["move-playlist", "order-playlists"]));
        compare(batch.edits[1].anyway, true, "the order is kept as one drop with its move");
        compare(batch.edits[1].titles, "Solo");
        edits = createTemporaryObject(realEditsComponent, testCase);
        const kept = signalSpy.createObject(testCase, {target: edits, signalName: "leftOverEditsKept"});
        verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        kept.destroy();
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([2, 2]), JSON.stringify(refusals));
        compare(spokenMoveAndOrder(edits), "move Solo > Box | order Box: A,Solo,B,C");

        const again = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        saved(again);
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            compare(boxOrderIn(stick, library), "Box/A,Box/Solo,Box/B,Box/C", "where it was dropped in " + library);
            verify(stickFixture.playlistsIn(stick, library).indexOf("Solo") < 0, "Solo left the top level in " + library);
        }
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A drop whose order is refused takes its move back: when it is
    // staged, and when the kept pair is staged again after a crash (here
    // the kept order made to name A twice, as a stick changed meanwhile
    // could refuse it). Nothing is left staged, and each is said.
    function test_aRefusedOrderTakesItsMoveBackAtStagingAndAfterACrash() {
        const stick = boxAndSoloStick();
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.movePlaylistInOrder(pioneer, engine, ["Solo"], ["Box"], ["A", "Solo", "A"]), edits.errorMessage);
        const said = settledEdits(edits);
        compare(said, "The new order of \"Box\" was not staged: two playlists there are called \"A\", and Seabass "
                + "cannot tell them apart in every library. Rename one of them, then drag again. Moving \"Solo\" "
                + "into \"Box\" is not staged either, so nothing is waiting to be saved for this drop.");
        compare(session.pendingCount, 0, "the move is taken back with the order");
        compare(spokenMoveAndOrder(edits), "");

        verify(edits.movePlaylistInOrder(pioneer, engine, ["Solo"], ["Box"], ["A", "Solo", "B", "C"]),
               edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 2);
        const file = edits.leftOverEditsFile(pioneer, engine);
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        const batch = JSON.parse(stickFixture.readText(file));
        compare(batch.edits.length, 2);
        batch.edits[1].title = ["A", "Solo", "A"].join("\u001f");
        verify(stickFixture.writeText(file, JSON.stringify(batch)));
        edits = createTemporaryObject(realEditsComponent, testCase);
        const kept = signalSpy.createObject(testCase, {target: edits, signalName: "leftOverEditsKept"});
        verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        kept.destroy();
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([0, 2]), JSON.stringify(refusals));
        verify(refusals.join(" ").indexOf("Moving \"Solo\" into \"Box\" was one drop with the new order of \"Box\", "
                                          + "so it is not kept either.") >= 0, JSON.stringify(refusals));
        const again = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        compare(again.pendingCount, 0, "neither is staged again");
        compare(spokenMoveAndOrder(edits), "");
        for (const said of refusals) {
            verify(said.indexOf("--") < 0 && said.indexOf("\u2014") < 0, said);
        }
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A level where one library has two playlists of one title (the
    // fixture's rekordbox, at the top level) can never take an order keyed
    // on titles: a drop there is refused when it is made, says which
    // library and title, and nothing is staged, not even the move a drop
    // from another folder comes with. Box's level has no such pair, and a
    // drop there is still staged.
    function test_anOrderALibraryCannotTellApartIsRefusedWhenDropped() {
        const stick = boxAndSoloStick();
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const list = boxAndSoloList(edits, pioneer, engine);
        const refusal = /^Not moved: two playlists at the top level are both called "Playlist" in rekordbox, so Seabass cannot tell them apart to write the new order\. Rename one of them in rekordbox, then drag again\./;
        const calm = said => {
            verify(said.indexOf("--") < 0 && said.indexOf("\u2014") < 0, said);
        };

        // Within the top level: Solo dropped above Box.
        dragDrop(list, "Solo", "Box", 0.2);
        let said = settledEdits(edits);
        verify(refusal.test(said), said);
        verify(said.endsWith("then drag again."), said);
        calm(said);
        compare(session.pendingCount, 0, "the order is not staged");
        compare(spokenMoveAndOrder(edits), "");
        compare(names(list), "All tracks|Box|Box/A|Box/B|Box/C|Solo");
        verify(!row(list, "Solo").pendingMove);

        // From Box to between rows of the top level: the move in last and
        // the top level's order, neither staged.
        dragDrop(list, "Box/A", "Solo", 0.2);
        said = settledEdits(edits);
        verify(refusal.test(said), said);
        verify(said.endsWith(" Moving \"A\" into the top level is not staged either, so nothing is waiting to be "
                             + "saved for this drop."), said);
        calm(said);
        compare(session.pendingCount, 0, "the move is not staged either");
        compare(spokenMoveAndOrder(edits), "");
        compare(names(list), "All tracks|Box|Box/A|Box/B|Box/C|Solo");

        // Box has no two of one title anywhere: its order is staged.
        dragDrop(list, "Box/C", "Box/A", 0.2);
        compare(settledEdits(edits), "");
        tryCompare(session, "pendingCount", 1, 5000);
        compare(spokenMoveAndOrder(edits), "order Box: C,A,B");
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A playlist moved into a folder that already holds one of its title
    // would make two of one name side by side, and Save refuses the whole
    // move (and the save with it). It is refused when it is dropped or
    // asked for, says where, what and in which library, and nothing is
    // staged: not the move on a folder's middle, not the move and order of
    // a drop between rows, not a move asked by name. A clash in one
    // library alone is said for that one. A move into a folder without
    // one of its title is still staged.
    function test_aMoveIntoAFolderHoldingItsTitleIsRefusedWhenDropped() {
        const stick = boxAndSoloStick();
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            verify(stickFixture.plantPlaylistsInOrder(stick, library, ["A", "Z"]), "A and Z in " + library);
        }
        verify(stickFixture.plantPlaylistsInOrder(stick, "engine", ["Box/Z"]), "Box/Z in Engine alone");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const fake = createTemporaryObject(fakeScanComponent, testCase, {
            playlistTreeRows: [node("Box", 0, true, false), node("Box/A", 1, false, true), node("Box/B", 1, false, true),
                               node("Box/C", 1, false, true), node("Solo", 0, false, true), node("A", 0, false, true)],
            playlistTrackCounts: ({})});
        const list = createTemporaryObject(realListComponent, testCase, {
            scanController: fake, edits: edits, pioneer: pioneer, engine: engine});
        waitForRendering(list);
        compare(names(list), "All tracks|Box|Box/A|Box/B|Box/C|Solo|A");
        const everywhere = "Not moved: \"Box\" already holds a playlist called \"A\" in rekordbox, OneLibrary and "
                           + "Engine DJ, and two of one name side by side cannot be told apart. Rename one of them, "
                           + "then move it again.";
        const nothingStaged = (what) => {
            compare(session.pendingCount, 0, what + ": nothing is staged");
            compare(spokenMoveAndOrder(edits), "", what);
            compare(names(list), "All tracks|Box|Box/A|Box/B|Box/C|Solo|A", what + ": the rows stay");
        };

        // On Box's middle: the move in last.
        dragDrop(list, "A", "Box", 0.5);
        compare(settledEdits(edits), everywhere);
        nothingStaged("on the folder's middle");
        // Between two rows of Box: the move in last and Box's order.
        dragDrop(list, "A", "Box/B", 0.2);
        compare(settledEdits(edits), everywhere);
        nothingStaged("between two rows");
        // Asked by name, as a kept move is staged again.
        verify(edits.movePlaylist(pioneer, engine, ["A"], ["Box"], ""), edits.errorMessage);
        compare(settledEdits(edits), everywhere);
        nothingStaged("asked by name");
        // Box/Z is in Engine DJ alone: that is the one said.
        verify(edits.movePlaylist(pioneer, engine, ["Z"], ["Box"], ""), edits.errorMessage);
        const said = settledEdits(edits);
        compare(said, "Not moved: \"Box\" already holds a playlist called \"Z\" in Engine DJ, and two of one name "
                + "side by side cannot be told apart. Rename one of them, then move it again.");
        verify(said.indexOf("--") < 0 && said.indexOf("\u2014") < 0, said);
        nothingStaged("in one library");

        // Box holds no Solo: that move is staged.
        dragDrop(list, "Solo", "Box", 0.5);
        compare(settledEdits(edits), "");
        tryCompare(session, "pendingCount", 1, 5000);
        compare(spokenMoveAndOrder(edits), "move Solo > Box");

        // Box's A moved out first, into a new folder, by a staged move: the
        // stick still has it in Box until that is saved, so the move in is
        // refused all the same, and the sentence says to save first.
        verify(edits.createFolder(pioneer, engine, "Crate"), edits.errorMessage);
        compare(settledEdits(edits), "");
        verify(edits.movePlaylist(pioneer, engine, ["Box", "A"], ["Crate"], ""), edits.errorMessage);
        compare(settledEdits(edits), "");
        tryCompare(session, "pendingCount", 3, 5000);
        verify(edits.movePlaylist(pioneer, engine, ["A"], ["Box"], ""), edits.errorMessage);
        compare(settledEdits(edits), "Not moved: \"Box\" still holds a playlist called \"A\" in rekordbox, OneLibrary "
                + "and Engine DJ until the waiting move of it is saved. Save that first, then move this one again.");
        compare(session.pendingCount, 3, "the move in is not staged");
        compare(spokenMoveAndOrder(edits), "move Solo > Box | folder | move Box/A > Crate");
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A "/" in a title is no level (#324): folder AC holds DC and Other in
    // Engine DJ, and a playlist "AC/DC" is at the top level. DC dragged
    // within AC is told apart from the top-level one by its titles, so its
    // order is staged, not refused as two of one name, and saved.
    function test_aFolderOrderFindsTheDraggedRowByItsTitles() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(stickFixture.plantEngineSlashTwin(stick, "AC", "DC"), "two playlists spell AC/DC");
        verify(stickFixture.plantPlaylistsInOrder(stick, "engine", ["AC/Other"]));
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const inAC = () => stickFixture.playlistsIn(stick, "engine").filter(p => p === "AC/DC" || p === "AC/Other")
                           .join(",");
        const before = inAC();
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.reorderPlaylists(pioneer, engine, ["AC"], ["Other", "DC"], "DC"), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 1, "staged");
        saved(session);
        compare(edits.lastSavedSummary, "The playlists in \"AC\" put in the new order");
        const after = inAC();
        verify(after !== before, before + " -> " + after);
        compare(after, "AC/DC,AC/Other,AC/DC", "Other before DC inside AC, the top-level AC/DC first as it was");
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A saved folder and a playlist dragged onto a folder made in this
    // session and not saved yet, wired like the page: the new folder is
    // marked while each is held over it, and each drop is staged.
    function test_aSavedFolderAndAPlaylistAreDroppedOnANewFolder() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(stickFixture.plantFolder(stick, "Box", "rekordbox"));
        verify(stickFixture.plantFolder(stick, "Box", "onelibrary"));
        compare(stickFixture.plantPlaylist(stick, "Picked", ["rekordbox", "onelibrary"], 1).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.createFolder(pioneer, engine, "Fresh"), edits.errorMessage);
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, "");
        const fake = createTemporaryObject(fakeScanComponent, testCase, {
            playlistTreeRows: [node("Box", 0, true, false), node("Picked", 0, false, true)],
            playlistTrackCounts: ({"Picked": 1})});
        const list = createTemporaryObject(realListComponent, testCase, {
            scanController: fake, edits: edits, pioneer: pioneer, engine: engine});
        waitForRendering(list);
        compare(names(list), "All tracks|Box|Picked|Fresh");
        const heldOver = (from, count) => {
            dragStart(list, from);
            dragTo(list, "Fresh", 0.5);
            tryVerify(() => row(list, "Fresh").moveDropTarget, 2000, from + " held over Fresh marks it");
            drop(list);
            tryCompare(edits, "busy", false, 60000);
            compare(edits.errorMessage, "");
            tryCompare(session, "pendingCount", count, 5000);
            tryVerify(() => list.treeRowByPath.get(from).depth === 1, 2000, from + " is in Fresh");
        };
        heldOver("Box", 2);
        heldOver("Picked", 3);
        compare(names(list), "All tracks|Fresh|Box|Picked");
        compare(JSON.stringify(edits.stagedTreeEdits().map(e => e.kind === "folder" ? e.name
                                                         : e.titles.join("/") + ">" + e.parent.join("/"))),
                JSON.stringify(["Fresh", "Box>Fresh", "Picked>Fresh"]));
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A folder dragged onto "New Folder..." (wired like the page) and
    // saved: one new folder holding the dragged one, in every library on
    // the stick (rekordbox, OneLibrary, Engine), and Undo Last Save
    // takes both back.
    function test_aFolderDroppedOnNewFolderRowSavesAsOneFolderHoldingIt() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        for (const library of all) {
            verify(stickFixture.plantFolder(stick, "Box", library), "Box planted in " + library);
        }
        compare(stickFixture.plantPlaylist(stick, "Box/In", all, 1, ["Box", "In"]).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const fake = createTemporaryObject(fakeScanComponent, testCase, {
            playlistTreeRows: [node("Box", 0, true, false), node("Picked", 0, false, true)],
            playlistTrackCounts: ({"Picked": 1})});
        const list = createTemporaryObject(realListComponent, testCase, {
            scanController: fake, edits: edits, pioneer: pioneer, engine: engine});
        waitForRendering(list);
        compare(names(list), "All tracks|Box|Picked");
        // Drag the Box row onto "New Folder..." and let go.
        dragStart(list, "Box");
        const p = newFolderPoint(list);
        mouseMove(list, p.x, p.y, 20, Qt.LeftButton);
        tryVerify(() => list.dropPlan !== null && list.dropPlan.intoNewFolder === true, 2000, "the plan");
        drop(list);
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, "");
        compare(session.pendingCount, 2, "the folder and the move into it");
        compare(JSON.stringify(edits.stagedTreeEdits().map(e => e.kind === "folder" ? e.name
                                                         : e.titles.join("/") + ">" + e.parent.join("/"))),
                JSON.stringify(["Fresh", "Box>Fresh"]));
        tryVerify(() => names(list) === "All tracks|Picked|Fresh|Box", 2000, "shown as Save will leave it: "
                   + names(list));
        saved(session);
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            const playlists = stickFixture.playlistsIn(stick, library);
            verify(playlists.indexOf("Fresh/Box/In") >= 0, "Fresh/Box/In in " + library + ": "
                   + JSON.stringify(playlists));
            verify(playlists.indexOf("Box/In") < 0, "Box/In is gone from " + library + ": "
                   + JSON.stringify(playlists));
        }
        for (const library of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.topLevelFoldersIn(stick, library).indexOf("Fresh") >= 0,
                   "Fresh is a top-level folder in " + library);
            verify(stickFixture.topLevelFoldersIn(stick, library).indexOf("Box") < 0,
                   "Box is no longer top-level in " + library);
        }
        // Undo Last Save takes both back.
        verify(session.canUndo);
        undone(session);
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            const playlists = stickFixture.playlistsIn(stick, library);
            verify(playlists.indexOf("Box/In") >= 0, "Box/In is back in " + library + ": " + JSON.stringify(playlists));
            verify(playlists.indexOf("Fresh/Box/In") < 0, "Fresh/Box/In is gone from " + library);
        }
        for (const library of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.topLevelFoldersIn(stick, library).indexOf("Fresh") < 0,
                   "Fresh is gone from " + library);
            verify(stickFixture.topLevelFoldersIn(stick, library).indexOf("Box") >= 0, "Box is back in " + library);
        }
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A name already used at that level is refused with the same message
    // the click gives, and nothing of either edit is staged.
    function test_aTakenNameForTheDroppedFolderRefusesAndStagesNothing() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        for (const library of all) {
            verify(stickFixture.plantFolder(stick, "Box", library), "Box planted in " + library);
        }
        compare(stickFixture.plantPlaylist(stick, "Box/In", all, 1, ["Box", "In"]).length, 1);
        compare(stickFixture.plantPlaylist(stick, "Taken", all, 1).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        edits.createFolderHolding(pioneer, engine, "Taken", [], ["Box"]);
        const said = settledEdits(edits);
        verify(said.indexOf("There is already a playlist \"Taken\"") === 0, said);
        compare(session.pendingCount, 0, "nothing staged");
        compare(edits.stagedTreeEdits().length, 0);
        // The stick is as it was.
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            verify(stickFixture.playlistsIn(stick, library).indexOf("Box/In") >= 0, library);
        }
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A folder dropped on "New Folder..." under the dragged folder's own
    // name: the move into the new folder is refused ("cannot go inside
    // itself"), and the new folder is unstaged again, so neither edit is
    // staged and the message says why and that nothing is waiting.
    function test_aRefusedMoveUnstagesTheDroppedFolderAndSaysSo() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        for (const library of all) {
            verify(stickFixture.plantFolder(stick, "Box", library), "Box planted in " + library);
        }
        compare(stickFixture.plantPlaylist(stick, "Box/In", all, 1, ["Box", "In"]).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        // The new folder takes the dragged folder's own name: the folder
        // stages (the name check skips folders), the move into it is refused.
        edits.createFolderHolding(pioneer, engine, "Box", [], ["Box"]);
        const said = settledEdits(edits);
        verify(said.indexOf("\"Box\" cannot go inside itself") === 0, said);
        verify(said.indexOf("The new folder \"Box\" is not staged either") > 0, said);
        compare(session.pendingCount, 0, "neither edit is staged");
        compare(edits.stagedTreeEdits().length, 0);
        // The stick is as it was.
        for (const library of all) {
            verify(stickFixture.playlistsIn(stick, library).indexOf("Box/In") >= 0, library);
        }
        for (const library of ["rekordbox", "onelibrary"]) {
            verify(stickFixture.topLevelFoldersIn(stick, library).indexOf("Box") >= 0, library);
        }
        compare(stickFixture.engineFolderMarks(stick).length, 0, "no marks on the stick");
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // The move's own look at the stick fails (the library cannot be read
    // any more by then): the new folder staged ahead of it is unstaged
    // again, so nothing is left waiting (#365 review, SHOULD 1). The
    // stick is damaged the moment the folder stages, before the move
    // reads it, as another program could.
    function test_anUnreadableStickForTheMoveUnstagesTheDroppedFolder() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        for (const library of all) {
            verify(stickFixture.plantFolder(stick, "Box", library), "Box planted in " + library);
        }
        compare(stickFixture.plantPlaylist(stick, "Box/In", all, 1, ["Box", "In"]).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        let damaged = false;
        const damage = () => {
            if (!damaged && session.pendingCount === 1) {
                damaged = true;
                verify(stickFixture.writeText(pioneer + "/rekordbox/export.pdb", "not a database"));
                stickFixture.forgetCatalogs(stick);
            }
        };
        session.pendingChanged.connect(damage);
        edits.createFolderHolding(pioneer, engine, "Fresh", [], ["Box"]);
        const said = settledEdits(edits);
        session.pendingChanged.disconnect(damage);
        verify(damaged, "the folder staged first");
        verify(said.indexOf("Seabass could not read the playlists of") === 0, said);
        verify(said.indexOf("The new folder \"Fresh\" is not staged either") > 0, said);
        compare(session.pendingCount, 0, "neither edit is staged");
        compare(edits.stagedTreeEdits().length, 0);
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A move the session's stage() refuses -- the stick locked by another
    // Seabass here -- is said: what happened, why, and what next, and
    // nothing is staged. (Before, the callback returned without a word.)
    function test_aMoveTheSessionRefusesAtStagingSaysSoAndStagesNothing() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        for (const library of all) {
            verify(stickFixture.plantFolder(stick, "Box", library), "Box planted in " + library);
        }
        compare(stickFixture.plantPlaylist(stick, "Box/In", all, 1, ["Box", "In"]).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const libraryId = EditSessionRegistry.libraryIdForPath(pioneer);
        verify(libraryId.length > 0, "the stick has a library id");
        const session = EditSessionRegistry.sessionFor(libraryId);
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        // Another Seabass takes the library's lock: the session's stage()
        // refuses the move when its lookup lands.
        controllerFixture.holdLibraryAsAnotherInstance(libraryId);
        edits.movePlaylist(pioneer, engine, ["Box", "In"], [], "");
        const said = settledEdits(edits);
        verify(said.indexOf("was not staged") >= 0, said);
        verify(said.indexOf("locked") >= 0, said);
        verify(said.indexOf("Nothing is waiting to be saved") >= 0, said);
        compare(session.pendingCount, 0, "nothing staged");
        compare(edits.stagedTreeEdits().length, 0);
        controllerFixture.releaseOtherInstanceHold();
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A move asked while a save writes is refused at once, with what
    // happened, why, and what next -- not only the save's own sentence.
    function test_aMoveAskedWhileASaveWritesIsRefusedAndSaysSo() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        for (const library of all) {
            verify(stickFixture.plantFolder(stick, "Box", library), "Box planted in " + library);
        }
        compare(stickFixture.plantPlaylist(stick, "Box/In", all, 1, ["Box", "In"]).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.createFolder(pioneer, engine, "Pre"), edits.errorMessage);
        tryCompare(edits, "busy", false, 60000);
        compare(session.pendingCount, 1, "the folder is staged");
        // The save starts (writing is set at once), then the move is asked.
        session.save();
        tryCompare(session, "writing", true, 5000);
        edits.movePlaylist(pioneer, engine, ["Box", "In"], [], "");
        const said = edits.errorMessage;
        verify(said.indexOf("was not staged") >= 0, said);
        verify(said.indexOf("saving") >= 0, said);
        verify(said.indexOf("Nothing is waiting to be saved") >= 0, said);
        tryVerify(() => !session.writing, 120000, "the save finishes");
        compare(session.pendingCount, 0, "only the save's folder went");
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // Two Engine playlists spelling "AC/DC" (one named so, one "DC" in a
    // folder "AC"): a move of that path, or into it, would have to guess
    // which one, so it is refused when asked, as a delete is, and nothing
    // is staged to fail at Save.
    function test_aMoveOfOrIntoATwiceSpelledPathIsRefused() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        compare(stickFixture.plantPlaylist(stick, "Picked", ["rekordbox", "onelibrary", "engine"], 1).length, 1);
        verify(stickFixture.plantEngineSlashTwin(stick, "AC", "DC"), "two playlists spell AC/DC");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const refused = (titles, parent) => {
            edits.movePlaylist(pioneer, engine, titles, parent, "");
            tryCompare(edits, "busy", false, 60000);
            verify(edits.errorMessage.indexOf("More than one playlist is called \"AC/DC\" (in Engine DJ)") === 0,
                   edits.errorMessage);
            compare(session.pendingCount, 0);
        };
        refused(["AC", "DC"], []);
        refused(["Picked"], ["AC", "DC"]);
        edits.discardLeftOverEdits(pioneer, engine);
    }
}
