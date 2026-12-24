// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The titles of playlists and folders, against the real edit controller on a
// stick copy: a title with a slash, two playlists that read as one path
// (#324), and a playlist or a folder renamed in every library.
PlaylistFolderTestCase {
    id: testCase
    name: "PlaylistFolderNames"

    Component {
        id: twinScanComponent
        ScanController {}
    }

    // "DC" in the folder "AC" beside a top-level "AC/DC": the sidebar has a
    // row for each, by a name of its own, with its own tracks and count
    // (#324). The other playlists keep their path.
    function test_twoPlaylistsOfOnePathAreTwoRows() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(stickFixture.plantEngineSlashTwin(stick, "AC", "DC", true), "two playlists spell AC/DC");
        const scan = createTemporaryObject(twinScanComponent, testCase);
        scan.scan("engine", stick + "/Engine Library");
        tryCompare(scan, "busy", false, 60000);
        compare(scan.errorMessage, "");
        const rows = scan.playlistTreeRows.filter(r => r.path.indexOf("AC") === 0);
        const said = rows.map(r => [r.path, r.name, r.depth, r.folder, r.parent].join("|")).sort();
        compare(said.join("\n"), ["AC/DC (DC in AC)|DC|1|false|AC", "AC/DC (top level)|AC/DC|0|false|",
                                  "AC|AC|0|true|"].sort().join("\n"));
        const inside = "AC/DC (DC in AC)";
        const top = "AC/DC (top level)";
        compare(scan.playlistTrackCounts[inside], 2);
        compare(scan.playlistTrackCounts[top], 1);
        compare(scan.playlistNames.filter(n => n === inside || n === top).length, 2);
        compare(scan.playlistOwnName(inside), "DC");
        compare(scan.playlistOwnName(top), "AC/DC");
        compare(scan.playlistSummary(inside).count, 2);
        scan.filterByPlaylist(top);
        compare(scan.tracks.trackCount(), 1, "the top-level one's own track");
        scan.filterByPlaylist(inside);
        compare(scan.tracks.trackCount(), 2, "the two of the one in the folder");
        compare(scan.folderTracks([inside, top]).map(t => t.folderPlaylist).join(" "), "DC DC AC/DC");
        // The folder renamed: what it holds goes along, its twin stays.
        scan.setPlaylistAliases({"AC": "Volt"});
        compare(scan.playlistNames.filter(n => n === "Volt/DC" || n === top).length, 2, scan.playlistNames.join(" "));
        compare(scan.playlistTrackCounts["Volt/DC"], 2);
        compare(scan.playlistOwnName("Volt/DC"), "DC");
        compare(scan.playlistOwnName(top), "AC/DC");
    }

    // By the names the sidebar has for them: either of the two can be
    // renamed, which is the way out, and any other edit says so and stages
    // nothing. The rename is of that row alone, also when it is kept over a
    // crash (#324).
    // A rename of one of two playlists of one path, kept over a crash, and
    // the other one gone from the stick meanwhile: Browse lists the one left
    // by its path alone, and the rename is of that row.
    function test_aKeptRenameAfterTheOtherOfItsPathIsGone() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(stickFixture.plantEngineSlashTwin(stick, "AC", "DC", true), "two playlists spell AC/DC");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const scan = createTemporaryObject(twinScanComponent, testCase);
        const read = () => {
            scan.scan("engine", engine);
            tryCompare(scan, "busy", false, 60000);
        };
        const shown = () => scan.playlistNames.filter(n => n.indexOf("AC/DC") === 0 || n === "Volt" || n === "Ampere").sort().join("|");
        const top = "AC/DC (top level)";
        read();
        const file = scan.folderTracks(["AC/DC (DC in AC)"])[0].filePath;
        edits.renamePlaylist(pioneer, engine, top, "Volt", ["AC/DC"]);
        tryCompare(edits, "busy", false, 60000);
        compare(JSON.stringify(edits.pendingRenames), JSON.stringify({[top]: "Volt"}));
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        verify(stickFixture.deleteEnginePlaylistByTitles(stick, ["AC", "DC"]), "the other one is gone");

        edits = createTemporaryObject(realEditsComponent, testCase);
        verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, "");
        read();
        compare(shown(), "AC/DC", "the one left goes by its path");
        compare(JSON.stringify(edits.pendingRenames), JSON.stringify({"AC/DC": "Volt"}));
        verify(edits.isRenameStaged("AC/DC"), "the rename is of the row on screen");
        scan.setPlaylistAliases(edits.pendingRenames);
        compare(shown(), "Volt");
        // Renamed again, and given a track: both reach it at Save.
        edits.renamePlaylist(pioneer, engine, "Volt", "Ampere", ["Volt"]);
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, "");
        compare(JSON.stringify(edits.pendingRenames), JSON.stringify({"AC/DC": "Ampere"}));
        edits.addToPlaylist(pioneer, engine, "Ampere", file, "T", -1, "", ["Ampere"]);
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, "");
        compare(session.pendingCount, 2);
        session.save();
        tryCompare(session, "writing", true, 5000);
        tryVerify(() => !session.writing, 120000, "the save finishes");
        compare(session.pendingCount, 0);
        scan.setPlaylistAliases({});
        read();
        compare(shown(), "Ampere");
        compare(scan.playlistTrackCounts["Ampere"], 2);
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A "/" typed in a playlist's name is part of its one title (#324): made
    // new, renamed before Save and after, kept over a restart, and written
    // as one top-level playlist in every library, never as a folder.
    function test_aTypedNameWithASlashIsOneTitle() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const scan = createTemporaryObject(twinScanComponent, testCase);
        const read = (format) => {
            scan.scan(format, format === "engine" ? engine : pioneer);
            tryCompare(scan, "busy", false, 60000);
        };
        const settled = (what) => {
            tryCompare(edits, "busy", false, 60000);
            compare(edits.errorMessage, "", what);
        };
        read("engine");
        const file = scan.tracks.trackAt(0).filePath;

        verify(!edits.createPlaylist(pioneer, engine, "AC;DC"), "Engine parts titles with a ;");
        compare(edits.errorMessage, "A playlist name cannot hold \";\": Engine DJ uses that character to tell a name from its folder. " +
                "Choose another name.");
        for (const name of ["AC/DC", "AC;DC"]) {
            verify(!edits.createFolder(pioneer, engine, name, []), "no folder " + name);
            compare(edits.errorMessage, "A folder name cannot hold \"/\" or \";\": Seabass finds it by its path, where " +
                    "\"/\" parts the names, and Engine DJ uses \";\" for that. Choose another name.");
        }

        edits.createPlaylist(pioneer, engine, "Draft/One");
        settled("created");
        edits.addToPlaylist(pioneer, engine, "Draft/One", file, "T");
        settled("a track added to it");
        // The fixture's libraries spell the file differently: asked, and yes.
        edits.addAnyway("Draft/One", file);
        settled("added where it has a row");
        edits.renamePlaylist(pioneer, engine, "Draft/One", "AC/DC");
        settled("renamed before it is made");
        edits.renamePlaylist(pioneer, engine, "Playlist 001", "Back/In Black", ["Playlist 001"]);
        settled("one of the stick's renamed");
        compare(JSON.stringify(edits.newPlaylists), JSON.stringify(["AC/DC"]));
        compare(session.pendingCount, 3);

        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        edits = createTemporaryObject(realEditsComponent, testCase);
        verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
        settled("kept over a restart");
        compare(JSON.stringify(edits.newPlaylists), JSON.stringify(["AC/DC"]));
        compare(session.pendingCount, 3);

        session.save();
        tryCompare(session, "writing", true, 5000);
        tryVerify(() => !session.writing, 120000, "the save finishes");
        compare(session.pendingCount, 0);
        for (const format of ["rekordbox", "onelibrary", "engine"]) {
            read(format);
            for (const name of ["AC/DC", "Back/In Black"]) {
                const rows = scan.playlistTreeRows.filter(r => r.path === name);
                compare(JSON.stringify(rows.map(r => [r.name, r.depth, r.folder])), JSON.stringify([[name, 0, false]]),
                        format);
            }
            compare(scan.playlistTreeRows.filter(r => ["AC", "Back", "Draft"].indexOf(r.name) >= 0).length, 0,
                    format + ": no folder made of it");
            verify(scan.playlistNames.indexOf("Playlist 001") < 0, format);
        }
        compare(scan.playlistTrackCounts["AC/DC"], 1);

        // Taken now, whichever way it is asked for.
        edits.createPlaylist(pioneer, engine, "AC/DC");
        tryCompare(edits, "busy", false, 60000);
        verify(edits.errorMessage.indexOf("There is already a playlist or folder that reads \"AC/DC\"") === 0, edits.errorMessage);
        edits.renamePlaylist(pioneer, engine, "Back/In Black", "AC/DC", ["Back/In Black"]);
        tryCompare(edits, "busy", false, 60000);
        verify(edits.errorMessage.indexOf("There is already a playlist or folder that reads \"AC/DC\"") === 0, edits.errorMessage);
        compare(session.pendingCount, 0);
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // "A/B" the playlist, and B moved into the folder A, read the same, and
    // no library may hold both: refused in either order, when staged (#324).
    function test_aMoveAndANewNameThatReadTheSameAreRefusedInBothOrders() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        for (const library of all) {
            for (const folder of ["A", "Box"]) {
                verify(stickFixture.plantFolder(stick, folder, library), folder + " planted in " + library);
            }
        }
        for (const name of ["B", "C"]) {
            compare(stickFixture.plantPlaylist(stick, name, all, 1).length, 1);
        }
        compare(stickFixture.plantPlaylist(stick, "Box/In", all, 1, ["Box", "In"]).length, 1);
        compare(stickFixture.plantPlaylist(stick, "A/Keep", all, 1, ["A", "Keep"]).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const stage = (call) => {
            call();
            tryCompare(edits, "busy", false, 60000);
            return edits.errorMessage;
        };
        const create = name => () => edits.createPlaylist(pioneer, engine, name);
        const rename = name => () => edits.renamePlaylist(pioneer, engine, "C", name, ["C"]);
        const move = (name, into) => () => edits.movePlaylist(pioneer, engine, [name], [into], "");
        const pairs = [
            {what: "new, B", name: create("A/B"), tree: move("B", "A")},
            {what: "renamed, B", name: rename("A/B"), tree: move("B", "A")},
            {what: "new, a folder's own", name: create("A/Box/In"), tree: move("Box", "A")},
            {what: "renamed, a folder's own", name: rename("A/Box/In"), tree: move("Box", "A")},
            {what: "new, a new folder", name: create("A/Fresh"),
             tree: () => edits.createFolder(pioneer, engine, "Fresh", ["A"])},
            {what: "new, a new folder holding", name: create("Fresh/B"), staged: 1,
             tree: () => edits.createFolderHolding(pioneer, engine, "Fresh", [], ["B"])}];
        const wrong = [];
        for (const pair of pairs) {
            for (const nameFirst of [true, false]) {
                const first = nameFirst ? pair.name : pair.tree;
                const second = nameFirst ? pair.tree : pair.name;
                compare(stage(first), "", pair.what);
                const waiting = session.pendingCount;
                verify(waiting > 0, pair.what);
                const said = stage(second);
                if (said.length === 0 || session.pendingCount !== waiting) {
                    wrong.push(pair.what + (nameFirst ? ", name first" : ", tree first") + ": \"" + said + "\"");
                }
                edits.discardLeftOverEdits(pioneer, engine);
                session.discard();
                tryCompare(session, "pendingCount", 0);
            }
        }
        compare(wrong.join("; "), "");
        // Others are not in the way.
        compare(stage(create("A/Other")), "");
        compare(stage(move("B", "A")), "");
        compare(session.pendingCount, 2);
        session.discard();
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A new playlist staged where it was missing, in no library yet, is
    // renamed as any new one: to a name with a "/", and saved (#324).
    function test_aPlaylistMadeWhereMissingTakesANameWithASlash() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        edits.createPlaylistWhereMissing(pioneer, engine, "Own Recordings");
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, "");
        edits.renamePlaylist(pioneer, engine, "Own Recordings", "Live/2026");
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, "");
        compare(JSON.stringify(edits.newPlaylists), JSON.stringify(["Live/2026"]));
        session.save();
        tryCompare(session, "writing", true, 5000);
        tryVerify(() => !session.writing, 120000, "the save finishes");
        compare(session.lastSummary.error || "", "");
        compare(session.pendingCount, 0);
        for (const library of ["rekordbox", "onelibrary", "engine"]) {
            verify(stickFixture.playlistsIn(stick, library).indexOf("Live/2026") >= 0, library);
            verify(stickFixture.topLevelFoldersIn(stick, library).indexOf("Live") < 0, library + ": no folder of it");
        }
        edits.discardLeftOverEdits(pioneer, engine);
    }

    function test_oneOfTwoPlaylistsOfOnePathIsRenamed() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        verify(stickFixture.plantEngineSlashTwin(stick, "AC", "DC", true), "two playlists spell AC/DC");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const scan = createTemporaryObject(twinScanComponent, testCase);
        const read = () => {
            scan.scan("engine", engine);
            tryCompare(scan, "busy", false, 60000);
        };
        const inside = "AC/DC (DC in AC)";
        const top = "AC/DC (top level)";
        read();
        const file = scan.folderTracks([top])[0].filePath;
        const refused = call => {
            call();
            tryCompare(edits, "busy", false, 60000);
            verify(edits.errorMessage.indexOf("More than one playlist is called \"AC/DC\" (in Engine DJ)") === 0,
                   edits.errorMessage);
            compare(session.pendingCount, 0);
        };
        refused(() => edits.addToPlaylist(pioneer, engine, inside, file, "T", -1, "", ["AC", "DC"]));
        refused(() => edits.removeFromPlaylist(pioneer, engine, top, file, "T", ["AC/DC"]));
        refused(() => edits.moveInPlaylist(pioneer, engine, inside, file, "T", 0, ["AC", "DC"]));
        refused(() => edits.deletePlaylist(pioneer, engine, top, ["AC/DC"]));
        refused(() => edits.deletePlaylistWithTracks(pioneer, engine, top, -1, ["AC/DC"]));
        refused(() => edits.planDeleteWithTracks(pioneer, engine, inside, ["AC", "DC"]));

        const renamed = (name, to, titles) => {
            edits.renamePlaylist(pioneer, engine, name, to, titles);
            tryCompare(edits, "busy", false, 60000);
        };
        renamed(top, "Volt", ["AC/DC"]);
        compare(edits.errorMessage, "");
        compare(session.pendingCount, 1);
        compare(JSON.stringify(edits.pendingRenames), JSON.stringify({[top]: "Volt"}));
        verify(edits.isRenameStaged(top) && !edits.isRenameStaged(inside), "the rename is of one row");
        scan.setPlaylistAliases(edits.pendingRenames);
        compare(scan.playlistNames.filter(n => n === "Volt" || n === inside || n === top).sort().join("|"),
                [inside, "Volt"].sort().join("|"));
        // The other one would take its place in the list of edits.
        renamed(inside, "Ohm", ["AC", "DC"]);
        verify(edits.errorMessage.indexOf("Save that first") > 0, edits.errorMessage);
        compare(JSON.stringify(edits.pendingRenames), JSON.stringify({[top]: "Volt"}));
        // Named again, and back.
        renamed("Volt", "Ampere", ["Volt"]);
        compare(edits.errorMessage, "");
        compare(JSON.stringify(edits.pendingRenames), JSON.stringify({[top]: "Ampere"}));

        // Kept over a crash: the same one.
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        compare(session.pendingCount, 0);
        edits = createTemporaryObject(realEditsComponent, testCase);
        verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
        tryCompare(edits, "busy", false, 60000);
        compare(edits.errorMessage, "");
        compare(JSON.stringify(edits.pendingRenames), JSON.stringify({[top]: "Ampere"}));

        session.save();
        tryCompare(session, "writing", true, 5000);
        tryVerify(() => !session.writing, 120000, "the save finishes");
        compare(session.pendingCount, 0);
        read();
        compare(scan.playlistNames.filter(n => n.indexOf("AC/DC") === 0 || n === "Ampere").sort().join("|"), "AC/DC|Ampere",
                "one playlist is left of that path, and goes by it");
        compare(scan.playlistTrackCounts["AC/DC"], 2, "the one in the folder, with its tracks");
        compare(scan.playlistTrackCounts["Ampere"], 1);
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // A rename kept by a build from before #324 has no titles: replayed,
    // one whose name holds a "/" is refused, saying how to go on, never
    // guessed into a folder; one without a "/" is renamed as before.
    function test_aRenameKeptWithoutTitlesIsNotGuessed() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        compare(stickFixture.plantPlaylist(stick, "Top/Inner", ["onelibrary"], 0, ["Top/Inner"]).length, 0);
        compare(stickFixture.plantPlaylist(stick, "Solo", ["onelibrary"], 0).length, 0);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        let edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(edits.renamePlaylist(pioneer, engine, "Top/Inner", "Outer", ["Top/Inner"]), edits.errorMessage);
        compare(settledEdits(edits), "");
        verify(edits.renamePlaylist(pioneer, engine, "Solo", "Duo", ["Solo"]), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 2);

        const file = edits.leftOverEditsFile(pioneer, engine);
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        const record = JSON.parse(stickFixture.readText(file));
        compare(record.edits.length, 2, JSON.stringify(record));
        for (const e of record.edits) {
            compare(e.kind, "rename", JSON.stringify(e));
            e.title = "";
        }
        verify(stickFixture.writeText(file, JSON.stringify(record)));

        edits = createTemporaryObject(realEditsComponent, testCase);
        const kept = signalSpy.createObject(testCase, {target: edits, signalName: "leftOverEditsKept"});
        verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        kept.destroy();
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([1, 2]), JSON.stringify(refusals));
        const replayed = refusals.join(" ");
        verify(replayed.indexOf("\"Top/Inner\" is not renamed: without its titles") >= 0, replayed);
        verify(replayed.indexOf("Open Browse Library again and rename it once more.") > 0, replayed);
        compare(session.pendingCount, 1);
        edits.discardLeftOverEdits(pioneer, engine);
        EditSessionRegistry.discardAll();
    }

    // #405: a folder renamed from Browse is renamed in every library,
    // rekordbox's and OneLibrary's folder as much as Engine's playlist
    // that holds the others, and what it holds goes along. Staged, it
    // shows under the new name and Keep takes it back; nothing is written
    // before Save.
    function test_aFolderIsRenamedInEveryLibrary() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        compare(stickFixture.plantPlaylist(stick, "Picked", all, 1).length, 1);
        compare(stickFixture.plantPlaylist(stick, "Other", all, 1).length, 1);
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
        const under = (library, folder) => stickFixture.playlistsIn(stick, library)
            .filter(p => p === folder || p.indexOf(folder + "/") === 0).join(",");
        for (const library of all) {
            compare(under(library, "Box"), "Box/Picked",
                    "set up in " + library);
        }
        const count = (library, path) => library === "engine" ? stickFixture.enginePlaylistTrackIds(stick, path).length
            : stickFixture.playlistTrackCountIn(stick, library, path);
        const tracksBefore = all.map(library => count(library, "Box/Picked"));

        // A name another node has: refused, nothing staged.
        edits.renameFolder(pioneer, engine, ["Box"], "Other");
        compare(settledEdits(edits), "There is already a playlist or folder that reads \"Other\" (in rekordbox, " +
                "OneLibrary, Engine DJ). Choose another name.", "a taken name is refused, saying why");
        compare(session.pendingCount, 0);
        // A name no playlist may have.
        verify(!edits.renameFolder(pioneer, engine, ["Box"], "A;B"));
        verify(edits.errorMessage.length > 0);
        compare(session.pendingCount, 0);

        // Staged: shown under the new name, Keep takes it back.
        verify(edits.renameFolder(pioneer, engine, ["Box"], "Crate"), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 1);
        verify(edits.isRenameStaged("Crate"), "staged under the new name");
        edits.keepPlaylistName("Crate");
        compare(session.pendingCount, 0, "Keep takes the folder's rename back");

        verify(edits.renameFolder(pioneer, engine, ["Box"], "Crate"), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 1);
        for (const library of all) {
            compare(under(library, "Box"), "Box/Picked", "nothing written before Save in " + library);
        }

        // Kept over a crash: staged again from the kept batch.
        const file = edits.leftOverEditsFile(pioneer, engine);
        edits.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        const batch = JSON.parse(stickFixture.readText(file));
        compare(batch.edits.length, 1);
        compare(batch.edits[0].kind, "rename-folder");
        edits = createTemporaryObject(realEditsComponent, testCase);
        const kept = signalSpy.createObject(testCase, {target: edits, signalName: "leftOverEditsKept"});
        verify(edits.keepLeftOverEdits(pioneer, engine), edits.errorMessage);
        tryCompare(kept, "count", 1, 60000);
        const [keptCount, keptTotal, refusals] = kept.signalArguments[0];
        kept.destroy();
        compare(JSON.stringify([keptCount, keptTotal]), JSON.stringify([1, 1]), JSON.stringify(refusals));
        verify(edits.isRenameStaged("Crate"));
        const again = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        saved(again);
        compare(edits.lastSavedSummary.indexOf("Folder \"Box\" renamed to \"Crate\"") >= 0, true,
                edits.lastSavedSummary);
        for (const library of all) {
            compare(under(library, "Crate"), "Crate/Picked", "renamed in " + library);
            compare(under(library, "Box"), "", "the old name is gone in " + library);
            compare(count(library, "Crate/Picked"), tracksBefore[all.indexOf(library)],
                    "the playlist inside keeps its track in " + library);
        }
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // #405c review: a new top-level playlist titled with a "/" (#324) that
    // reads like a path under the folder waiting to be renamed, by its old
    // name or its new one, is a title: an add where missing stages, and at
    // Save it is top-level in every library, with no "Box" folder made.
    function test_aSlashTitleIsNotARenamedFoldersPath() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        const picked = stickFixture.plantPlaylist(stick, "Box/Picked", all, 2, ["Box", "Picked"]);
        compare(picked.length, 2);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const scan = createTemporaryObject(twinScanComponent, testCase);
        // Picked's track, which the fixture's Engine has no row for.
        const file = picked[1];

        verify(edits.renameFolder(pioneer, engine, ["Box"], "Crate"), edits.errorMessage);
        compare(settledEdits(edits), "");
        const titles = ["Box/New Here", "Crate/Also New"];
        for (const name of titles) {
            edits.createPlaylist(pioneer, engine, name);
            compare(settledEdits(edits), "", "made " + name);
            edits.addToPlaylistMakingItWhereMissing(pioneer, engine, name, file, "T", -1);
            compare(settledEdits(edits), "", "an add where missing to " + name);
            // The fixture's libraries spell the file differently: asked, and yes.
            edits.addAnyway(name, file);
            compare(settledEdits(edits), "", "added where it has a row in " + name);
        }
        compare(session.pendingCount, 5, "the rename, both made and both adds");

        session.save();
        tryCompare(session, "writing", true, 5000);
        tryVerify(() => !session.writing, 120000, "the save finishes");
        compare(session.pendingCount, 0);
        for (const format of all) {
            scan.scan(format, format === "engine" ? engine : pioneer);
            tryCompare(scan, "busy", false, 60000);
            for (const name of titles) {
                const rows = scan.playlistTreeRows.filter(r => r.path === name);
                compare(JSON.stringify(rows.map(r => [r.name, r.depth, r.folder])),
                        JSON.stringify([[name, 0, false]]), format + ": " + name + " top-level");
                compare(scan.playlistTrackCounts[name], format === "engine" ? 0 : 1, format + ": the track in " + name);
            }
            compare(scan.playlistTreeRows.filter(r => r.name === "Box").length, 0, format + ": no Box made");
            compare(scan.playlistTreeRows.filter(r => r.name === "Crate" && r.folder).length, 1, format + ": Crate");
        }
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // #405 review: after a folder rename is staged, the playlists inside it
    // are edited by their new path; one staged by the old path is refused,
    // saying where it is now. Playlists only rekordbox and OneLibrary have
    // go along like the others, and edits to them land at Save.
    function test_editsInsideARenamedFolderUseTheNewPath() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        const pioneerOnly = ["rekordbox", "onelibrary"];
        // Every planted playlist starts with the fixture's first track:
        // the add takes Picked's second, which "Only" lacks.
        const picked = stickFixture.plantPlaylist(stick, "Box/Picked", all, 2, ["Box", "Picked"]);
        compare(picked.length, 2);
        compare(stickFixture.plantPlaylist(stick, "Box/Only", pioneerOnly, 1, ["Box", "Only"]).length, 1);
        compare(stickFixture.plantPlaylist(stick, "Box/Zed", pioneerOnly, 1, ["Box", "Zed"]).length, 1);
        compare(stickFixture.plantPlaylist(stick, "Loose", all, 1).length, 1);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const under = (library, folder) => stickFixture.playlistsIn(stick, library)
            .filter(p => p.indexOf(folder + "/") === 0).sort().join(",");
        compare(under("rekordbox", "Box"), "Box/Only,Box/Picked,Box/Zed");
        compare(under("engine", "Box"), "Box/Picked");

        verify(edits.renameFolder(pioneer, engine, ["Box"], "Crate"), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 1);

        // By the old path: refused, nothing staged.
        edits.renamePlaylist(pioneer, engine, "Box/Only", "Solo", ["Box", "Only"]);
        compare(settledEdits(edits), "\"Box/Only\" is in \"Box\", which waits to be renamed \"Crate\": until you " +
                "Save it is \"Crate/Only\". Edit it there, or Save first.", "a rename by the old path");
        edits.deletePlaylist(pioneer, engine, "Box/Zed", ["Box", "Zed"]);
        compare(settledEdits(edits), "\"Box/Zed\" is in \"Box\", which waits to be renamed \"Crate\": until you " +
                "Save it is \"Crate/Zed\". Edit it there, or Save first.", "a delete by the old path");
        edits.addToPlaylistMakingItWhereMissing(pioneer, engine, "Box/Only", picked[1], "Picked's", -1);
        compare(settledEdits(edits), "\"Box/Only\" is in \"Box\", which waits to be renamed \"Crate\": until you " +
                "Save it is \"Crate/Only\". Edit it there, or Save first.", "an add where missing by the old path");
        // One not on the stick yet, by the old path: said where it would be.
        edits.addToPlaylistMakingItWhereMissing(pioneer, engine, "Box/New Here", picked[1], "Picked's", -1);
        compare(settledEdits(edits), "\"Box/New Here\" is in \"Box\", which waits to be renamed \"Crate\". Save " +
                "first, then add to \"Crate/New Here\".", "a new one where missing by the old path");
        compare(session.pendingCount, 1, "nothing staged by the old path");

        // Made where missing, moved into or given a new folder by the new
        // name: the stick has no "Crate" until Save.
        edits.addToPlaylistMakingItWhereMissing(pioneer, engine, "Crate/Only", picked[1], "Picked's", -1);
        compare(settledEdits(edits), "\"Crate/Only\" is in \"Crate\", which is \"Box\" until you Save. Save " +
                "first, then add to it.", "an add where missing by the new path");
        edits.movePlaylist(pioneer, engine, ["Loose"], ["Crate"], "");
        compare(settledEdits(edits), "\"Crate\" is the new name of \"Box\", given when you Save. Save first, then " +
                "try again.", "a move into the renamed folder");
        edits.createFolder(pioneer, engine, "Inner", ["Crate"]);
        compare(settledEdits(edits), "\"Crate\" is the new name of \"Box\", given when you Save. Save first, then " +
                "try again.", "a new folder in the renamed folder");
        compare(session.pendingCount, 1, "nothing staged into the new name");

        // A rename inside the renamed folder waits for Save, as for a
        // renamed playlist (0291d80fe).
        edits.renamePlaylist(pioneer, engine, "Crate/Only", "Solo", ["Crate", "Only"]);
        compare(settledEdits(edits), "\"Box\" is being renamed to \"Crate\". Save that first to rename \"Crate/Only\".");
        compare(session.pendingCount, 1);

        // By the new path: staged, and they land at Save.
        const onlyBefore = stickFixture.playlistTrackCountIn(stick, "rekordbox", "Box/Only");
        edits.addToPlaylist(pioneer, engine, "Crate/Only", picked[1], "Picked's", -1);
        compare(settledEdits(edits), "", "an add by the new path");
        edits.deletePlaylist(pioneer, engine, "Crate/Zed", ["Crate", "Zed"]);
        compare(settledEdits(edits), "", "a delete by the new path");
        compare(session.pendingCount, 3);
        saved(session);
        for (const library of pioneerOnly) {
            compare(under(library, "Crate"), "Crate/Only,Crate/Picked", "the delete landed in " + library);
            compare(stickFixture.playlistTrackCountIn(stick, library, "Crate/Only"), onlyBefore + 1,
                    "the add landed in " + library);
            compare(under(library, "Box"), "", "nothing left under the old name in " + library);
        }
        compare(under("engine", "Crate"), "Crate/Picked");
        compare(edits.lastSavedSummary, "3 playlists saved: 1 folder renamed, 1 track added, 1 deleted");
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // #405 review: where Engine has a plain playlist by the folder's name,
    // holding no others, it is not that folder: rekordbox's and OneLibrary's
    // folder are renamed, Engine's playlist keeps its name.
    function test_anEnginePlaylistOfTheFoldersNameIsNotRenamed() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const pioneerOnly = ["rekordbox", "onelibrary"];
        verify(stickFixture.plantEnginePlaylistWithItsOwnTrack(stick, ["Mix"], "mix.mp3").length > 0);
        for (const library of pioneerOnly) {
            verify(stickFixture.plantFolder(stick, "Mix", library), library);
        }
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        verify(stickFixture.playlistsIn(stick, "engine").indexOf("Mix") >= 0);

        verify(edits.renameFolder(pioneer, engine, ["Mix"], "Max"), edits.errorMessage);
        compare(settledEdits(edits), "");
        saved(session);
        for (const library of pioneerOnly) {
            compare(stickFixture.topLevelFoldersIn(stick, library).filter(f => f === "Mix" || f === "Max").join(","),
                    "Max", "renamed in " + library);
        }
        const inEngine = stickFixture.playlistsIn(stick, "engine");
        verify(inEngine.indexOf("Mix") >= 0 && inEngine.indexOf("Max") < 0,
               "Engine's playlist keeps its name: " + JSON.stringify(inEngine));
        edits.discardLeftOverEdits(pioneer, engine);
    }

    // #405 review: a folder inside a folder renamed, with a folder inside
    // it: the playlist two levels down is edited by its new path, never
    // by its old one, in every library.
    function test_aNestedFolderIsRenamedWithWhatItHolds() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const all = ["rekordbox", "onelibrary", "engine"];
        const files = stickFixture.plantPlaylist(stick, "Outer/Box/Sub/Leaf", all, 2, ["Outer", "Box", "Sub", "Leaf"]);
        compare(files.length, 2);
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        verify(session !== null);
        const edits = createTemporaryObject(realEditsComponent, testCase);
        edits.discardLeftOverEdits(pioneer, engine);
        const count = (library, path) => library === "engine" ? stickFixture.enginePlaylistTrackIds(stick, path).length
            : stickFixture.playlistTrackCountIn(stick, library, path);
        const before = all.map(library => count(library, "Outer/Box/Sub/Leaf"));

        verify(edits.renameFolder(pioneer, engine, ["Outer", "Box"], "Crate"), edits.errorMessage);
        compare(settledEdits(edits), "");
        compare(session.pendingCount, 1);
        edits.removeFromPlaylist(pioneer, engine, "Outer/Box/Sub/Leaf", files[0], "T", ["Outer", "Box", "Sub", "Leaf"]);
        compare(settledEdits(edits), "\"Outer/Box/Sub/Leaf\" is in \"Outer/Box\", which waits to be renamed " +
                "\"Outer/Crate\": until you Save it is \"Outer/Crate/Sub/Leaf\". Edit it there, or Save first.");
        edits.deleteFolder(pioneer, engine, ["Outer", "Box", "Sub"], []);
        verify(edits.errorMessage.indexOf("which waits to be renamed \"Outer/Crate\"") > 0, edits.errorMessage);
        compare(session.pendingCount, 1, "nothing staged by the old path");

        edits.removeFromPlaylist(pioneer, engine, "Outer/Crate/Sub/Leaf", files[0], "T",
                                 ["Outer", "Crate", "Sub", "Leaf"]);
        compare(settledEdits(edits), "", "a remove by the new path");
        compare(session.pendingCount, 2);
        saved(session);
        for (const library of all) {
            verify(stickFixture.playlistsIn(stick, library).indexOf("Outer/Crate/Sub/Leaf") >= 0,
                   "renamed two levels up in " + library);
            // The fixture's Engine spells the files differently: it holds
            // none of them, so the remove is checked where they are.
            if (library !== "engine") {
                verify(before[all.indexOf(library)] === 2, "planted in " + library);
                compare(count(library, "Outer/Crate/Sub/Leaf"), 1, "the remove landed in " + library);
            }
            compare(stickFixture.playlistsIn(stick, library).filter(p => p.indexOf("Outer/Box") === 0).join(","), "",
                    "nothing left under the old name in " + library);
        }
        edits.discardLeftOverEdits(pioneer, engine);
    }
}
