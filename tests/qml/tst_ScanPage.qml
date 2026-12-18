// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtCore
import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Browse Library's header, against the real controllers the page builds
// itself. No stick: nothing is scanned.
TestCase {
    id: testCase
    name: "ScanPage"
    // Wide enough for Browse at the 1000 x 700 the column test renders.
    width: 1000
    height: 700
    visible: true
    when: windowShown

    PlaybackController { id: realPlayback }
    AppSettingsController { id: realAppSettings }

    Component {
        id: pageComponent
        ScanPage {}
    }

    // Matching graduated on 2026-09-17, so its sidebar pane is the layout
    // every run gets, whatever the experimental setting says.

    function makePage() {
        var page = createTemporaryObject(pageComponent, testCase, {
            width: 880, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER", enginePath: "/nonexistent/TESTSTICK/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings});
        verify(page !== null);
        waitForRendering(page);
        return page;
    }

    // ---- Playlist editing: a stand-in controller records what the menus
    // stage. Out of the experimental setting since 2026-11-19, so every
    // page here is made with it off: the tests prove nothing needs it. ----

    Component {
        id: fakePlaylistEditComponent
        QtObject {
            id: fakeController
            property int pendingRevision: 0
            property string errorMessage: ""
            property var staged: ({})
            property var calls: []
            property var newPlaylists: []
            // Staging as the real controller does it, a moment later (it
            // looks the playlist up off the GUI thread first): a move or a
            // placed add reaches pendingMoves/pendingAdditions, and
            // pendingChanged fires, only when the stager runs. Off, nothing
            // is ever previewed.
            property bool asyncStaging: false
            property var pendingAdditions: ({})
            property var pendingMoves: ({})
            signal pendingChanged()
            // The real controller emits this when a create's lookup has
            // staged it (createPlaylist returns before that).
            signal createStaged(string playlist)
            // The real controller emits this when a create's lookup
            // refuses the name instead (nothing is staged then).
            signal createRefused(string playlist)
            // The save finished and wrote the staged playlists: what the
            // real controller emits after a Save that wrote anything.
            signal playlistsSaved()
            // A save that wrote nothing, or a change of stick.
            signal saveWroteNothing()
            // The session is about to save: the page takes the staged creates now.
            signal aboutToSave()
            property var queued: []
            property Timer stager: Timer {
                interval: 250
                onTriggered: {
                    const work = fakeController.queued;
                    fakeController.queued = [];
                    for (const fn of work) {
                        fn();
                    }
                    fakeController.pendingChanged();
                    if (fakeController.queued.length > 0) {
                        stager.restart();
                    }
                }
            }
            function stageLater(fn) {
                if (asyncStaging) {
                    queued.push(fn);
                    stager.restart();
                }
            }
            // The lookup a create waits for before it stages (the real
            // controller stages from its async lookup and only then says
            // so, with createStaged). Off, a create stages at once. On,
            // it stages -- or refuses with createLookupRefusal, or with
            // "already a playlist" for a name in existingPlaylists, and
            // says so with createRefused -- when the stager runs.
            property bool asyncCreateLookup: false
            property string createLookupRefusal: ""
            property var existingPlaylists: []
            function createPlaylist(rekordboxPath, enginePath, name) {
                calls.push(["create", rekordboxPath, enginePath, name]);
                if (asyncCreateLookup) {
                    queued.push(() => {
                        if (createLookupRefusal !== "" || existingPlaylists.indexOf(name) >= 0) {
                            errorMessage = createLookupRefusal !== ""
                                ? createLookupRefusal
                                : "There is already a playlist \"" + name + "\".";
                            createRefused(name);
                            return;
                        }
                        staged["n:" + name] = true;
                        newPlaylists = newPlaylists.concat([name]);
                        pendingRevision++;
                        createStaged(name);
                    });
                    stager.restart();
                    return true;
                }
                staged["n:" + name] = true;
                newPlaylists = newPlaylists.concat([name]);
                pendingRevision++;
                createStaged(name);
                return true;
            }
            // Folders and moves: recorded, and staged for the list to show,
            // as the real controller does. A refusal text set in
            // `refuseWith` comes back as errorMessage instead.
            property string refuseWith: ""
            property var treeEdits: []
            function createFolder(rekordboxPath, enginePath, name, parentTitles) {
                calls.push(["createFolder", rekordboxPath, enginePath, name, (parentTitles ?? []).join("/")]);
                if (refuseWith !== "") {
                    errorMessage = refuseWith;
                    return false;
                }
                treeEdits = treeEdits.concat([{kind: "folder", name: name, parent: parentTitles ?? []}]);
                pendingRevision++;
                return true;
            }
            // A row dropped on "New Folder...": the folder and the move
            // into it, as the real controller stages them.
            function createFolderHolding(rekordboxPath, enginePath, name, parentTitles, moveTitles) {
                calls.push(["createFolderHolding", rekordboxPath, enginePath, name, (parentTitles ?? []).join("/"),
                            (moveTitles ?? []).join("/")]);
                if (refuseWith !== "") {
                    errorMessage = refuseWith;
                    return false;
                }
                treeEdits = treeEdits.concat([{kind: "folder", name: name, parent: parentTitles ?? []},
                                              {kind: "move", titles: moveTitles ?? [],
                                               parent: (parentTitles ?? []).concat([name]), before: ""}]);
                pendingRevision++;
                return true;
            }
            function movePlaylist(rekordboxPath, enginePath, titles, parentTitles, beforeSibling) {
                calls.push(["move", rekordboxPath, enginePath, titles.join("/"), parentTitles.join("/"), beforeSibling]);
                if (refuseWith !== "") {
                    errorMessage = refuseWith;
                    return false;
                }
                treeEdits = treeEdits.concat([{kind: "move", titles: titles, parent: parentTitles, before: beforeSibling}]);
                pendingRevision++;
                return true;
            }
            function stagedTreeEdits() { return treeEdits; }
            function dropNewPlaylist(name) {
                calls.push(["dropNew", name]);
                delete staged["n:" + name];
                newPlaylists = newPlaylists.filter(n => n !== name);
                pendingRevision++;
            }
            function isNewPlaylistStaged(name) { return staged["n:" + name] === true; }
            property string lastAddPlaylist: ""
            // Set to a list of library names: the next add asks instead of
            // staging (additionNeedsLibraries), as the real one does for a
            // track some library holding the playlist has no row for.
            property var missingForNextAdd: []
            // ...and the libraries with a folder of the playlist's name.
            property var foldersForNextAdd: []
            signal additionNeedsLibraries(string playlist, string filePath, string title, var missingLibraries,
                                          int toIndex, var addedLibraries, var folderLibraries)
            function addAnyway(playlist, filePath) { calls.push(["addAnyway", playlist, filePath]); }
            function dropAddition(playlist, filePath) { calls.push(["dropAddition", playlist, filePath]); }
            function dropWaitingAdditions() { calls.push(["dropWaiting"]); }
            signal waitingAdditionsDropped()
            // Staged a moment later, with pendingChanged alone to say so
            // (as the real controller does): the add and its removal both.
            property bool lateStaging: false
            // The page's own refusal: the call answers false.
            property bool refuseNextAdd: false
            function addToPlaylist(rekordboxPath, enginePath, playlist, filePath, title, toIndex, moveFrom) {
                if (refuseNextAdd) {
                    refuseNextAdd = false;
                    return false;
                }
                if (lateStaging && missingForNextAdd.length === 0 && foldersForNextAdd.length === 0) {
                    calls.push(["add", rekordboxPath, enginePath, playlist, filePath, title]);
                    // The add first; its removal a tick later, with a signal
                    // of its own, as the real controller's second lookup.
                    queued.push(() => {
                        staged["a:" + playlist + "|" + filePath] = true;
                        if (moveFrom !== undefined && moveFrom.length > 0) {
                            queued.push(() => { staged["r:" + moveFrom + "|" + filePath] = true; });
                        }
                    });
                    stager.restart();
                    return true;
                }
                if (missingForNextAdd.length > 0 || foldersForNextAdd.length > 0) {
                    const missing = missingForNextAdd;
                    const folders = foldersForNextAdd;
                    missingForNextAdd = [];
                    foldersForNextAdd = [];
                    calls.push(["asked", playlist, filePath, moveFrom || ""]);
                    additionNeedsLibraries(playlist, filePath, title, missing, toIndex === undefined ? -1 : toIndex,
                                           ["rekordbox", "OneLibrary", "Engine"].filter(
                                               n => missing.indexOf(n) < 0 && folders.indexOf(n) < 0), folders);
                    return true;
                }
                // A place only when one is given, as the page passes -1 for none.
                const call = ["add", rekordboxPath, enginePath, playlist, filePath, title];
                if (toIndex !== undefined && toIndex >= 0) {
                    call.push(toIndex);
                    stageLater(() => {
                        const additions = Object.assign({}, pendingAdditions);
                        additions[playlist] = (additions[playlist] || []).concat([filePath]);
                        pendingAdditions = additions;
                        const moves = Object.assign({}, pendingMoves);
                        moves[playlist] = (moves[playlist] || []).concat([{filePath: filePath, toIndex: toIndex,
                                                                          addedAt: true}]);
                        pendingMoves = moves;
                    });
                }
                calls.push(call);
                staged["a:" + playlist + "|" + filePath] = true;
                lastAddPlaylist = playlist;
                pendingRevision++;
                // A move's removal, staged after the add as the real one does.
                if (moveFrom !== undefined && moveFrom.length > 0) {
                    removeFromPlaylist(rekordboxPath, enginePath, moveFrom, filePath, title);
                }
                return true;
            }
            function keepOutOfPlaylist(playlist, filePath) {
                calls.push(["keepOut", playlist, filePath]);
                delete staged["a:" + playlist + "|" + filePath];
                pendingRevision++;
            }
            function isAdditionStaged(playlist, filePath) { return staged["a:" + playlist + "|" + filePath] === true; }
            property string lastSavedSummary: ""
            function deletePlaylist(rekordboxPath, enginePath, playlist) {
                calls.push(["delete", rekordboxPath, enginePath, playlist]);
                staged["p:" + playlist] = true;
                pendingRevision++;
                return true;
            }
            function removeFromPlaylist(rekordboxPath, enginePath, playlist, filePath, title) {
                calls.push(["remove", playlist, filePath, title]);
                staged["r:" + playlist + "|" + filePath] = true;
                pendingRevision++;
                return true;
            }
            function keepPlaylist(playlist) {
                calls.push(["keep", playlist]);
                delete staged["p:" + playlist];
                delete staged["t:" + playlist];
                tracksGoing = [];
                pendingRevision++;
            }
            // "Delete playlist and its tracks": the plan the next ask
            // answers with, as the real one reads it from the stick, and
            // the files a staged one takes.
            property var nextTracksPlan: ({libraries: ["rekordbox", "OneLibrary", "Engine"], going: 12, staying: 3,
                                           withoutFile: 0, megabytes: 340})
            property var tracksGoing: []
            signal deleteWithTracksPlanned(var plan)
            function planDeleteWithTracks(rekordboxPath, enginePath, playlist) {
                calls.push(["planWithTracks", rekordboxPath, enginePath, playlist]);
                deleteWithTracksPlanned(Object.assign({playlist: playlist}, nextTracksPlan));
                return true;
            }
            function deletePlaylistWithTracks(rekordboxPath, enginePath, playlist, confirmedTracks) {
                calls.push(["deleteWithTracks", rekordboxPath, enginePath, playlist, confirmedTracks]);
                staged["p:" + playlist] = true;
                staged["t:" + playlist] = true;
                pendingRevision++;
                return true;
            }
            function isTracksDeleteStaged(playlist) { return staged["t:" + playlist] === true; }
            function isTrackDeleteStaged(filePath) { return tracksGoing.indexOf(filePath) >= 0; }
            function keepInPlaylist(playlist, filePath) {
                calls.push(["keepIn", playlist, filePath]);
                delete staged["r:" + playlist + "|" + filePath];
                pendingRevision++;
            }
            function isPlaylistStaged(playlist) { return staged["p:" + playlist] === true; }
            function isRemovalStaged(playlist, filePath) { return staged["r:" + playlist + "|" + filePath] === true; }
            function moveInPlaylist(rekordboxPath, enginePath, playlist, filePath, title, toIndex) {
                calls.push(["move", rekordboxPath, enginePath, playlist, filePath, title, toIndex]);
                stageLater(() => {
                    const moves = Object.assign({}, pendingMoves);
                    moves[playlist] = (moves[playlist] || []).concat([{filePath: filePath, toIndex: toIndex}]);
                    pendingMoves = moves;
                });
                staged["m:" + playlist + "|" + filePath] = true;
                pendingRevision++;
                return true;
            }
            function keepPositionInPlaylist(playlist, filePath) {
                calls.push(["keepPosition", playlist, filePath]);
                delete staged["m:" + playlist + "|" + filePath];
                pendingRevision++;
            }
            function isMoveStaged(playlist, filePath) { return staged["m:" + playlist + "|" + filePath] === true; }
            property var pendingRenames: ({})
            function renamePlaylist(rekordboxPath, enginePath, playlist, newName, titles) {
                calls.push(["rename", rekordboxPath, enginePath, playlist, newName, titles]);
                return true;
            }
            function keepPlaylistName(playlist) {
                calls.push(["keepName", playlist]);
                pendingRevision++;
            }
            function isRenameStaged(playlist) {
                for (const from in pendingRenames) {
                    if (from === playlist || pendingRenames[from] === playlist) {
                        return true;
                    }
                }
                return false;
            }
        }
    }

    function makeEditingPage() {
        realAppSettings.experimentalFeaturesEnabled = false;
        // A library that reads, with nothing in it: the page's own read
        // of a path that is not there fails, and its error dialog is
        // modal over everything these tests click.
        browseFixture.holdCues(0);
        const page = makePage();
        page.playlistEditController = createTemporaryObject(fakePlaylistEditComponent, testCase);
        return page;
    }

    function cleanupExperimental() {
        realAppSettings.experimentalFeaturesEnabled = false;
    }

    Component {
        id: fakeRowComponent
        QtObject {
            property string filePath: "/nonexistent/a.mp3"
            property string title: "A Track"
            property string streamingSource: ""
            property bool pendingAddition: false
            property bool pendingMove: false
            // In "Peak", the playlist the menu tests show.
            property var playlistNames: ["Peak"]
        }
    }

    Component {
        id: playlistRowComponent
        PlaylistRowDelegate { index: 1; width: 240 }
    }

    // A playlist staged to be renamed: listed under the new name in
    // italics, greyed like a new one, its count as it is; tracks staged
    // into it as well add the count after Save, in bold.
    function test_aRenamedPlaylistIsItalicWithItsCount() {
        const row = createTemporaryObject(playlistRowComponent, testCase,
                                          {name: "Summit", count: 12, edited: true, pendingRename: true});
        // The name and the count (the thumbnail tile comes first in the row).
        const labels = [findChild(row, "playlistRowName"), findChild(row, "playlistRowCount")];
        compare(labels[0].font.italic, true);
        compare(labels[0].font.bold, false, "a rename alone is not a track edit");
        compare(String(labels[0].color), String(Theme.textMuted), "greyed");
        compare(labels[1].text, "12", "its count unchanged");
        row.countChange = 1;
        compare(labels[0].font.bold, true);
        compare(labels[1].text, "12 (13)");
    }

    // The playlist menu renames: the dialog opens on the current name (a
    // playlist's own, not its folder's), and OK asks the controller.
    function test_renamingAPlaylistAsksForTheNewName() {
        const page = makeEditingPage();
        const menu = findChild(page, "playlistMenu");
        const dialog = findChild(page, "renamePlaylistDialog");
        const field = findChild(page, "renamePlaylistNameField");
        page.openPlaylistMenu("Crate/Peak", page);
        tryCompare(menu, "opened", true);
        compare(findChild(page, "keepPlaylistNameItem").visible, false, "not renamed");
        const item = findChild(page, "renamePlaylistItem");
        compare(item.text, "Rename playlist...");
        item.triggered();
        tryCompare(dialog, "opened", true);
        compare(field.text, "Peak", "prefilled with its name");
        waitForRendering(page);
        saveScreenshot(page, "browse_rename_playlist_dialog");
        compare(page.playlistEditController.calls.length, 0, "nothing staged before OK");
        field.text = "Summit";
        dialog.accept();
        compare(JSON.stringify(page.playlistEditController.calls[0]), JSON.stringify(["rename",
                "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Crate/Peak", "Summit",
                []]), "no row of the list spells it, so no titles");
        cleanupExperimental();
    }

    // A top-level playlist whose title holds a "/" (#328): its node says
    // the title is "A / B"; the dialog opens on that, not on the text
    // after the last slash, and a playlist inside it still on its own.
    function test_renamingAPlaylistWhoseTitleHoldsASlashPrefillsTheWholeTitle() {
        realAppSettings.experimentalFeaturesEnabled = false;
        browseFixture.holdCues(0);
        browseFixture.setPlaylistOwnNames({"A / B": "A / B", "A / B/Kid": "Kid"});
        const page = makePage();
        page.playlistEditController = createTemporaryObject(fakePlaylistEditComponent, testCase);
        const scan = findChild(page, "scanController");
        tryCompare(scan, "busy", false);
        verify(scan.playlistOwnName("A / B") === "A / B");
        const dialog = findChild(page, "renamePlaylistDialog");
        const field = findChild(page, "renamePlaylistNameField");
        for (const [shown, title] of [["A / B", "A / B"], ["A / B/Kid", "Kid"]]) {
            dialog.playlist = shown;
            dialog.open();
            tryCompare(dialog, "opened", true);
            compare(field.text, title, "prefilled with the title of " + shown);
            dialog.close();
            tryCompare(dialog, "visible", false);
        }
        cleanupExperimental();
    }

    // The rename asks with the playlist's titles from the list (#324): a
    // folder whose title holds a "/" is one title, not two.
    function test_aRenameGoesWithThePlaylistsTitles() {
        realAppSettings.experimentalFeaturesEnabled = false;
        browseFixture.holdCues(0);
        browseFixture.setPlaylistNodes([{path: "A / B", ownName: "A / B", depth: 0, folder: true},
                                        {path: "A / B/Kid", ownName: "Kid", depth: 1, folder: false}]);
        const page = makePage();
        page.playlistEditController = createTemporaryObject(fakePlaylistEditComponent, testCase);
        tryCompare(findChild(page, "scanController"), "busy", false);
        verify(findChild(page, "playlistList").treeRows.some(r => r.path === "A / B/Kid"), "the list has it");
        page.openPlaylistMenu("A / B/Kid", page);
        tryCompare(findChild(page, "playlistMenu"), "opened", true);
        findChild(page, "renamePlaylistItem").triggered();
        const dialog = findChild(page, "renamePlaylistDialog");
        tryCompare(dialog, "opened", true);
        findChild(page, "renamePlaylistNameField").text = "Grown";
        dialog.accept();
        const call = page.playlistEditController.calls[0];
        compare(JSON.stringify(call.slice(3)), JSON.stringify(["A / B/Kid", "Grown", ["A / B", "Kid"]]));
        cleanupExperimental();
    }

    // Twins (#324): folder "Slash" staged renamed to "Dash" puts its
    // playlist "001" at "Dash/001", beside a top-level playlist whose
    // title is "Dash/001". Each row's rename goes with that row's own
    // titles, not the first row's of that path.
    function test_aRenameOfATwinGoesWithItsOwnRowsTitles() {
        realAppSettings.experimentalFeaturesEnabled = false;
        browseFixture.holdCues(0);
        browseFixture.setPlaylistNodes([{path: "Slash", ownName: "Slash", depth: 0, folder: true},
                                        {path: "Slash/001", ownName: "001", depth: 1, folder: false},
                                        {path: "Dash/001", ownName: "Dash/001", depth: 0, folder: false}]);
        const page = makePage();
        const fake = createTemporaryObject(fakePlaylistEditComponent, testCase);
        page.playlistEditController = fake;
        tryCompare(findChild(page, "scanController"), "busy", false);
        fake.pendingRenames = {"Slash": "Dash"};
        fake.pendingRevision++;
        const list = findChild(page, "playlistList");
        compare(list.treeRows.filter(r => r.path === "Dash/001").length, 2, "the list has both twins");
        const twins = [];
        for (let i = 0; i < list.count; ++i) {
            const row = list.itemAtIndex(i);
            if (row !== null && row.modelData === "Dash/001") {
                twins.push(row);
            }
        }
        compare(twins.length, 2, "both twins are rows");
        const dialog = findChild(page, "renamePlaylistDialog");
        const asked = [];
        for (const row of twins) {
            row.contextRequested();
            tryCompare(findChild(page, "playlistMenu"), "opened", true);
            findChild(page, "renamePlaylistItem").triggered();
            tryCompare(dialog, "opened", true);
            asked.push(JSON.stringify(dialog.titles));
            dialog.close();
            tryCompare(dialog, "visible", false);
        }
        compare(asked.sort().join(" "), JSON.stringify(["Dash", "001"]) + " " + JSON.stringify(["Dash/001"]),
                "each twin's own titles");
        // Asked by path alone, two rows answer: no titles, so no guess.
        page.openPlaylistMenu("Dash/001", page);
        tryCompare(findChild(page, "playlistMenu"), "opened", true);
        findChild(page, "renamePlaylistItem").triggered();
        tryCompare(dialog, "opened", true);
        compare(JSON.stringify(dialog.titles), "[]", "no row named, no titles");
        dialog.close();
        tryCompare(dialog, "visible", false);
        cleanupExperimental();
    }

    // Twins with no rename staged have one path and one key: folder
    // "Slash" holding "001", beside a top-level "Slash/001". Each row's
    // titles are its own, also with a move staged that shifts the rows
    // (#324). The scan keeps one row per path (ScanController's `placed`),
    // so twins of one key do not come from it today: the list is given its
    // rows here.
    function pageWithRows(rows) {
        realAppSettings.experimentalFeaturesEnabled = false;
        browseFixture.holdCues(0);
        browseFixture.setPlaylistNodes([{path: "Slash/001", ownName: "Slash/001", depth: 0, folder: false}]);
        const page = makePage();
        tryCompare(findChild(page, "scanController"), "busy", false);
        findChild(page, "playlistList").scanController = {
            playlistTreeRows: rows.map(r => ({path: r[0], key: r[0], name: r[1], depth: r[2], folder: r[3],
                                              playlist: !r[3], parent: ""})),
            playlistNames: rows.filter(r => !r[3]).map(r => r[0]), playlistTrackCounts: {}, totalTrackCount: 0,
            collapsedPlaylistFolders: [], playlistThumbnails: {}, playlistSummary: () => "", folderSummary: () => ""
        };
        return page;
    }
    function test_twinsOfOneKeyEachHaveTheirOwnTitles() {
        const page = pageWithRows([["Other", "Other", 0, true], ["Slash", "Slash", 0, true],
                                   ["Slash/001", "001", 1, false], ["Slash/001", "Slash/001", 0, false]]);
        const list = findChild(page, "playlistList");
        const titlesOfTwins = () => {
            const titles = [];
            list.treeRows.forEach((r, i) => {
                if (r.path === "Slash/001") {
                    titles.push(JSON.stringify(page.playlistTitles(r.path, i)));
                }
            });
            return titles.sort().join(" ");
        };
        const both = JSON.stringify(["Slash", "001"]) + " " + JSON.stringify(["Slash/001"]);
        compare(titlesOfTwins(), both, "each twin's own titles");
        list.treeEdits = [{kind: "move", titles: ["Slash/001"], parent: ["Other"], before: ""}];
        compare(list.treeRows[1].name, "Slash/001", "the top-level twin is shown in Other");
        compare(titlesOfTwins(), both, "each twin's own titles, one of them moved");
        cleanupExperimental();
    }

    // Dragged, a twin is the row that was taken, and the row under the
    // pointer is that row, not the first one of the same path (#324).
    function test_aDraggedTwinIsTheRowThatMoves() {
        const page = pageWithRows([["Other", "Other", 0, true], ["Slash", "Slash", 0, true],
                                   ["Slash/001", "001", 1, false], ["Slash/001", "Slash/001", 0, false]]);
        const list = findChild(page, "playlistList");
        tryVerify(() => list.treeRows.length === 4 && list.count >= 4);
        list.forceLayout();
        const top = list.itemAtIndex(list.count - 1);
        verify(top !== null);
        compare(top.treeIndex, 3, "the last row is the top-level twin");
        const above = list.planDrop(list.treeRows[2], top.y + top.height * 0.2);
        verify(above !== null, "the twin inside Slash can go above the one beside it");
        compare(JSON.stringify([above.parentTitles, above.before]), JSON.stringify([[], "Slash/001"]));
        compare(list.planDrop(list.treeRows[3], top.y + top.height * 0.2), null, "a row is not dropped on itself");

        const moves = [];
        const took = titles => moves.push(JSON.stringify(titles));
        list.treeMoveRequested.connect(took);
        list.treeDragEnabled = true;
        for (const i of [2, 3]) {
            list.beginRowDrag(list.treeRows[i]);
            list.dropPlan = {intoPath: "", parentTitles: ["Other"], before: "", lineY: 0, lineDepth: 1, rowHeight: 10};
            list.endRowDrag();
        }
        list.treeMoveRequested.disconnect(took);
        compare(moves.join(" "), JSON.stringify(["Slash", "001"]) + " " + JSON.stringify(["Slash/001"]));
        cleanupExperimental();
    }

    // The rows read anew while one is dragged: another playlist stands in
    // its place now, and is not the one that moves (#324).
    function test_aDragOverANewListMovesNoOtherRow() {
        const rows = [["Other", "Other", 0, true], ["One", "One", 0, false], ["Two", "Two", 0, false]];
        const page = pageWithRows(rows);
        const list = findChild(page, "playlistList");
        tryVerify(() => list.treeRows.length === 3);
        const moves = [];
        const took = titles => moves.push(JSON.stringify(titles));
        list.treeMoveRequested.connect(took);
        list.treeDragEnabled = true;
        const dropped = () => {
            list.dropPlan = {intoPath: "", parentTitles: ["Other"], before: "", lineY: 0, lineDepth: 1, rowHeight: 10};
            list.endRowDrag();
        };
        list.beginRowDrag(list.treeRows[2]);
        list.scanController = Object.assign({}, list.scanController, {
            playlistTreeRows: [rows[0], ["New", "New", 0, false], rows[1], rows[2]].map(
                r => ({path: r[0], key: r[0], name: r[1], depth: r[2], folder: r[3], playlist: !r[3], parent: ""}))
        });
        tryVerify(() => list.treeRows.length === 4);
        compare(list.treeRows[2].path, "One", "One stands where Two was");
        dropped();
        compare(moves.join(" "), "", "One is not moved for Two");
        list.beginRowDrag(list.treeRows[3]);
        dropped();
        compare(moves.join(" "), JSON.stringify(["Two"]), "taken from the new list, Two moves");
        list.treeMoveRequested.disconnect(took);
        cleanupExperimental();
    }

    // Folder "B" in "A", beside a top-level folder "A/B": the menu of each
    // deletes the folder it was opened on (#324).
    function test_theMenuOfATwinFolderIsThatFolders() {
        const page = pageWithRows([["A", "A", 0, true], ["A/B", "B", 1, true], ["A/B/In", "In", 2, false],
                                   ["A/B", "A/B", 0, true]]);
        const list = findChild(page, "playlistList");
        tryVerify(() => list.treeRows.length === 4 && list.count >= 4);
        list.forceLayout();
        const menu = findChild(page, "folderMenu");
        const asked = [];
        for (let i = 0; i < list.count; ++i) {
            const row = list.itemAtIndex(i);
            if (row !== null && row.modelData === "A/B") {
                row.contextRequested();
                tryCompare(menu, "opened", true);
                asked.push(JSON.stringify([menu.titles, menu.hasContent, menu.playlists]));
                menu.close();
                tryCompare(menu, "visible", false);
            }
        }
        compare(asked.join(" "), JSON.stringify([["A", "B"], true, ["A/B/In"]]) + " "
                + JSON.stringify([["A/B"], false, []]));
        cleanupExperimental();
    }

    // Two folders at the path picked, B inside A and a top-level "A/B": not
    // known which is meant, so a new folder goes to the top of the list and
    // the dialog says so. With one it goes inside (#324).
    function test_aNewFolderWithTwoFoldersPickedGoesToTheTop() {
        const rows = [["A", "A", 0, true], ["A/B", "B", 1, true], ["A/B/In", "In", 2, false]];
        for (const twin of [false, true]) {
            const page = pageWithRows(twin ? rows.concat([["A/B", "A/B", 0, true]]) : rows);
            const list = findChild(page, "playlistList");
            tryVerify(() => list.treeRows.length === (twin ? 4 : 3));
            page.showFolder("A/B", []);
            page.openNewFolderDialog();
            const dialog = findChild(page, "newFolderDialog");
            tryCompare(dialog, "opened", true);
            compare(JSON.stringify(dialog.parentTitles), JSON.stringify(twin ? [] : ["A", "B"]));
            compare(dialog.headline.indexOf("top of the playlist list") >= 0, twin, dialog.headline);
            dialog.reject();
            tryCompare(dialog, "visible", false);
            page.destroy();
        }
        cleanupExperimental();
    }

    // A playlist with a move staged keeps its path on the stick until
    // Save: its rename goes with the titles of that place, which spell
    // the path, not with those of the folder it is shown in (#324).
    function test_aRenameOfAMovedPlaylistGoesWithItsTitlesOnTheStick() {
        realAppSettings.experimentalFeaturesEnabled = false;
        browseFixture.holdCues(0);
        browseFixture.setPlaylistNodes([{path: "Crate", ownName: "Crate", depth: 0, folder: true},
                                        {path: "Crate/Peak", ownName: "Peak", depth: 1, folder: false},
                                        {path: "Box", ownName: "Box", depth: 0, folder: true}]);
        const page = makePage();
        const fake = createTemporaryObject(fakePlaylistEditComponent, testCase);
        page.playlistEditController = fake;
        tryCompare(findChild(page, "scanController"), "busy", false);
        fake.movePlaylist("", "", ["Crate", "Peak"], ["Box"], "");
        const list = findChild(page, "playlistList");
        tryVerify(() => list.treeRows.some(r => r.path === "Crate/Peak" && r.parent === "Box"), 2000, "shown in Box");
        let moved = null;
        for (let i = 0; i < list.count; ++i) {
            const row = list.itemAtIndex(i);
            if (row !== null && row.modelData === "Crate/Peak") {
                moved = row;
            }
        }
        verify(moved !== null, "the moved playlist is a row");
        moved.contextRequested();
        tryCompare(findChild(page, "playlistMenu"), "opened", true);
        findChild(page, "renamePlaylistItem").triggered();
        const dialog = findChild(page, "renamePlaylistDialog");
        tryCompare(dialog, "opened", true);
        compare(JSON.stringify(dialog.titles), JSON.stringify(["Crate", "Peak"]), "the titles on the stick");
        dialog.close();
        tryCompare(dialog, "visible", false);
        cleanupExperimental();
    }

    Component {
        id: entranceComponent
        EntranceAct {}
    }

    // A name typed while the dialog is still coming in is typed on, not
    // selected and typed over (#237).
    function test_aNameTypedDuringTheEntranceStays() {
        const page = makeEditingPage();
        const dialog = findChild(page, "renamePlaylistDialog");
        const field = findChild(page, "renamePlaylistNameField");
        dialog.enter = createTemporaryObject(entranceComponent, testCase, {dialog: dialog, act: () => {
            mouseClick(field);
            keyClick(Qt.Key_End);
            keyClick("a");
        }});
        page.openPlaylistMenu("Crate/Peak", page);
        tryCompare(findChild(page, "playlistMenu"), "opened", true);
        findChild(page, "renamePlaylistItem").triggered();
        tryCompare(dialog, "opened", true);
        compare(dialog.enter.actedWhileEntering, true);
        wait(50);
        keyClick("b");
        compare(field.text, "Peakab");
        compare(dialog.footerDefaultButton, dialog.standardButton(Dialog.Ok), "Return is still OK");
        dialog.close();
        tryCompare(dialog, "visible", false);
        cleanupExperimental();
    }

    // A rename staged: the page's list takes the new name from the
    // controller (no rescan), and the renamed playlist's menu offers to
    // keep the old name.
    function test_aStagedRenameOffersToKeepTheOldName() {
        const page = makeEditingPage();
        const fake = page.playlistEditController;
        fake.pendingRenames = {"Peak": "Summit"};
        fake.pendingRevision++;
        compare(findChild(page, "scanController").currentPlaylistName("Peak"), "Summit",
                "the list's names come from the controller's renames");
        const menu = findChild(page, "playlistMenu");
        const keep = findChild(page, "keepPlaylistNameItem");
        page.openPlaylistMenu("Summit", page);
        tryCompare(menu, "opened", true);
        compare(keep.visible, true);
        compare(keep.text, "Keep the name \"Peak\"");
        keep.triggered();
        compare(JSON.stringify(fake.calls[0]), JSON.stringify(["keepName", "Summit"]));
        menu.close();
        tryCompare(menu, "visible", false);
        page.openPlaylistMenu("Other", page);
        tryCompare(menu, "opened", true);
        compare(keep.visible, false, "another playlist keeps no name");
        menu.close();
        fake.pendingRenames = {};
        compare(findChild(page, "scanController").currentPlaylistName("Summit"), "Peak", "taken back");
        cleanupExperimental();
    }

    // A playlist with tracks staged into or out of it: bold italics, and
    // the count after Save in parentheses; a new one counts its tracks.
    function test_anEditedPlaylistShowsItsNewCount() {
        const row = createTemporaryObject(playlistRowComponent, testCase,
                                          {name: "Peak", count: 12, edited: true, countChange: 1});
        // The name and the count (the thumbnail tile comes first in the row).
        const labels = [findChild(row, "playlistRowName"), findChild(row, "playlistRowCount")];
        compare(labels[0].font.bold, true);
        compare(labels[0].font.italic, true);
        compare(labels[1].text, "12 (13)");
        row.countChange = -2;
        compare(labels[1].text, "12 (10)");
        row.edited = false;
        compare(labels[1].text, "12");
        compare(labels[0].font.bold, false);
        row.pendingNew = true;
        row.countChange = 2;
        compare(labels[1].text, "new (2)");
        row.countChange = 0;
        compare(labels[1].text, "new");
    }

    // The pointer over a row's text shades the row, not just over its
    // margins: under org.kde.desktop a Label has a HoverHandler of its
    // own, and a MouseArea's hover under it never fired.
    function test_aPlaylistRowShadesUnderItsName() {
        const row = createTemporaryObject(playlistRowComponent, testCase, {name: "Peak Time", count: 12, y: 40});
        waitForRendering(row);
        const name = findChild(row, "playlistRowName");
        compare(name.text, "Peak Time");
        verify(!Qt.colorEqual(row.color, Theme.rowHover));
        mouseMove(name, 4, name.height / 2);
        tryVerify(() => Qt.colorEqual(row.color, Theme.rowHover), 1000, "shaded under the name: " + row.color);
        mouseMove(testCase, testCase.width - 2, testCase.height - 2);
        tryVerify(() => !Qt.colorEqual(row.color, Theme.rowHover), 1000, "and not once the pointer has gone");
    }

    // A Matching result's menu button opens Browse's row menu for it,
    // Add to included; no "Remove from" for a track not in the playlist
    // shown.
    function test_aMatchingResultHasTheRowMenu() {
        const page = makeEditingPage();
        // "Peak" is shown and is a target too: the match is not in it.
        page.playlistEditController.newPlaylists = ["Chill", "Peak"];
        page.shownPlaylist = "Peak";
        const menu = findChild(page, "trackMenu");
        const matching = findChild(page, "matchingPage");
        verify(matching !== null);
        const candidate = {sourceId: "7", title: "Match", artist: "Someone", key: "8A", bpm: 124,
                           filePath: "/nonexistent/m.mp3", streamingSource: "", artworkPath: "",
                           fallbackArtworkPath: "", playlistNames: ["Other"]};
        matching.menuRequested(candidate, page);
        tryCompare(menu, "opened", true);
        compare(menu.row, candidate);
        compare(findChild(page, "removeFromPlaylistItem").visible, false, "not in Peak");
        const addTo = findChild(page, "addToMenu");
        compare(menu.itemAt(menu.count - 1).subMenu, addTo);
        compare(addTo.count, 2, "Chill and the shown Peak, which the match is not in");
        compare(addTo.itemAt(1).text, "Peak");
        addTo.itemAt(0).triggered();
        compare(JSON.stringify(page.playlistEditController.calls[0]), JSON.stringify(["add",
                "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Chill",
                "/nonexistent/m.mp3", "Match"]));
        menu.close();
        tryCompare(menu, "visible", false);
        candidate.playlistNames = ["Peak"];
        matching.menuRequested(candidate, page);
        tryCompare(menu, "opened", true);
        compare(findChild(page, "removeFromPlaylistItem").visible, true, "in Peak");
        menu.close();
        cleanupExperimental();
    }

    // A row shown in the playlist only because it is staged to be added:
    // its menu takes the add back instead of offering a removal.
    function test_aTrackStagedIntoThePlaylistShownCanBeTakenBack() {
        const page = makeEditingPage();
        const menu = findChild(page, "trackMenu");
        const item = findChild(page, "removeFromPlaylistItem");
        const row = createTemporaryObject(fakeRowComponent, testCase, {pendingAddition: true});
        page.shownPlaylist = "Peak";
        page.openTrackMenu(row, page);
        tryCompare(menu, "opened", true);
        compare(item.visible, true);
        compare(item.text, "Don't add to \"Peak\"");
        item.triggered();
        compare(JSON.stringify(page.playlistEditController.calls[0]),
                JSON.stringify(["keepOut", "Peak", "/nonexistent/a.mp3"]));
        menu.close();
        cleanupExperimental();
    }

    // A row shown at a place a staged move gives it: its menu offers to
    // keep it at its place, which takes the move back; a row not moved
    // has no such entry.
    function test_aTrackMovedWithinThePlaylistShownCanBeKeptAtItsPlace() {
        const page = makeEditingPage();
        const menu = findChild(page, "trackMenu");
        const item = findChild(page, "keepPositionItem");
        page.shownPlaylist = "Peak";
        page.openTrackMenu(createTemporaryObject(fakeRowComponent, testCase), page);
        tryCompare(menu, "opened", true);
        compare(item.visible, false, "not moved");
        menu.close();
        tryCompare(menu, "visible", false);
        const row = createTemporaryObject(fakeRowComponent, testCase, {pendingMove: true});
        page.openTrackMenu(row, page);
        tryCompare(menu, "opened", true);
        compare(item.visible, true);
        compare(item.text, "Keep at its place in \"Peak\"");
        compare(findChild(page, "removeFromPlaylistItem").text, "Remove from \"Peak\"", "a moved track can still go");
        item.triggered();
        compare(JSON.stringify(page.playlistEditController.calls[0]),
                JSON.stringify(["keepPosition", "Peak", "/nonexistent/a.mp3"]));
        menu.close();
        cleanupExperimental();
    }

    // ---- Drop to reorder: a stand-in drag item with the playlist-dnd
    // contract's keys and properties. ----

    Component {
        id: fakeDragComponent
        Item {
            width: 10
            height: 10
            Drag.keys: ["seabass/track"]
            Drag.hotSpot.x: 5
            Drag.hotSpot.y: 5
            property string sourceId: "3"
            property string filePath: "/nonexistent/d.mp3"
            property string title: "Dragged"
            property string artist: "Someone"
            property double durationSeconds: 300
            property double bpm: 124
            property string key: "8A"
            property string artworkPath: ""
            property string fallbackArtworkPath: ""
            property string streamingSource: ""
            property var playlistNames: ["Peak"]
        }
    }

    // The component alone, fed by a DropArea as ScanPage feeds it: five
    // rows of 50, the dragged track the fourth (index 3).
    Component {
        id: dropHarnessComponent
        Item {
            width: 600
            height: 400
            property alias gap: harnessGap
            property var moves: []
            DropArea {
                id: harnessArea
                anchors.fill: parent
                keys: ["seabass/track"]
                onDropped: (drop) => {
                    if (harnessGap.release()) {
                        drop.accept(Qt.MoveAction);
                    }
                }
            }
            PlaylistDropGap {
                id: harnessGap
                anchors.fill: parent
                draggedTrack: harnessArea.containsDrag ? harnessArea.drag.source : null
                draggedIndex: draggedTrack ? Number(draggedTrack.sourceId) : -1
                playlist: "Peak"
                orderShown: true
                hovering: harnessArea.containsDrag
                pointerY: harnessArea.drag.y
                rowHeight: 50
                rowCount: 5
                hoverDelay: 400
                onMoveRequested: (filePath, title, toIndex) => moves.push([filePath, title, toIndex])
            }
        }
    }

    function dragOver(parent, props, x, y) {
        const drag = createTemporaryObject(fakeDragComponent, parent, props || {});
        drag.x = x - 5;
        drag.y = y - 5;
        drag.Drag.active = true;
        return drag;
    }

    // Held over a gap for the delay, the gap opens: the rows below move
    // down a row and the faded copy says where it goes; it then follows
    // the pointer at once, and a release asks for the move, as the place
    // the track takes afterwards.
    function test_aTrackHeldOverAGapOpensItAndDropsThere() {
        const h = createTemporaryObject(dropHarnessComponent, testCase);
        const ghost = findChild(h.gap, "dropGapGhost");
        const drag = dragOver(h, {}, 100, 52);
        tryCompare(h.gap, "hovering", true);
        compare(h.gap.gapIndex, -1, "not at once");
        wait(150);
        compare(h.gap.gapIndex, -1, "not before the delay");
        compare(ghost.visible, false);
        tryCompare(h.gap, "gapIndex", 1, 2000);
        verify(ghost.visible);
        compare(ghost.y, 50);
        compare(findChild(h.gap, "dropGapLabel").text, "Move track here");
        compare(findChild(h.gap, "dropGapTitle").text, "Dragged");
        compare(h.gap.shiftFor(0), 0);
        compare(h.gap.shiftFor(1), 50, "the rows from the gap on make room");
        compare(h.gap.shiftFor(4), 50);
        waitForRendering(h);
        saveScreenshot(h, "browse_drop_gap");
        // Over the copy it stays; below it, the rows' places count as they
        // were before they moved down.
        drag.y = 80 - 5;
        tryCompare(h.gap, "pointerY", 80);
        compare(h.gap.gapIndex, 1, "over the copy");
        drag.y = 130 - 5;
        tryCompare(h.gap, "pointerY", 130);
        compare(h.gap.gapIndex, 2, "below the copy, a row lower: follows at once once open");
        drag.y = 4 - 5;
        tryCompare(h.gap, "pointerY", 4);
        compare(h.gap.gapIndex, 0, "follows at once once open");
        drag.Drag.drop();
        compare(JSON.stringify(h.moves), JSON.stringify([["/nonexistent/d.mp3", "Dragged", 0]]));
        compare(h.gap.gapIndex, -1, "closed after the drop");
        verify(!ghost.visible);
    }

    // Below its own row the place counts without it: gap 5 (after the
    // last of five) is place 4; the gaps on either side of its own row
    // leave it where it is and ask for nothing.
    function test_aDropBelowItsOwnRowCountsWithoutIt() {
        const h = createTemporaryObject(dropHarnessComponent, testCase);
        let drag = dragOver(h, {}, 100, 248);
        tryCompare(h.gap, "gapIndex", 5, 2000);
        drag.Drag.drop();
        compare(JSON.stringify(h.moves), JSON.stringify([["/nonexistent/d.mp3", "Dragged", 4]]));
        // Right below its own row: that would move nothing, so no gap
        // opens (the row would seem to be in the list twice).
        drag = dragOver(h, {}, 100, 198);
        wait(h.gap.hoverDelay + 200);
        compare(h.gap.gapIndex, -1, "no gap just below its own row");
        drag.Drag.drop();
        drag = dragOver(h, {}, 100, 152);
        wait(h.gap.hoverDelay + 200);
        compare(h.gap.gapIndex, -1, "nor just above it");
        drag.Drag.drop();
        compare(h.moves.length, 1, "its own place asks for nothing");
    }

    // Leaving the list closes the gap; a track from another playlist, or a
    // list not in the playlist's order, never opens one.
    function test_theGapClosesOnLeavingAndOpensOnlyForThePlaylistsTracks() {
        const h = createTemporaryObject(dropHarnessComponent, testCase);
        let drag = dragOver(h, {}, 100, 100);
        tryCompare(h.gap, "gapIndex", 2, 2000);
        drag.x = 2000;
        tryCompare(h.gap, "hovering", false);
        compare(h.gap.gapIndex, -1, "closed on leaving");
        drag.Drag.active = false;

        drag = dragOver(h, {playlistNames: ["Other"]}, 100, 100);
        tryCompare(h.gap, "hovering", true);
        wait(h.gap.hoverDelay + 300);
        compare(h.gap.gapIndex, -1, "not a track of the playlist shown");
        drag.Drag.active = false;

        h.gap.orderShown = false;
        drag = dragOver(h, {}, 100, 100);
        tryCompare(h.gap, "hovering", true);
        wait(h.gap.hoverDelay + 300);
        compare(h.gap.gapIndex, -1, "a sorted list has no places");
        drag.Drag.drop();
        compare(h.moves.length, 0);
    }

    // On the page: the drop area over the track list feeds the gap, and a
    // drop at an open gap stages the move with the controller. Nothing is
    // scanned here, so the list's rows are given to the gap by hand.
    function test_theTrackListStagesAMoveDroppedOnIt() {
        const page = makeEditingPage();
        realAppSettings.hideStreamingTracks = false;
        page.shownPlaylist = "Peak";
        const list = findChild(page, "trackListView");
        const gap = findChild(page, "playlistDropGap");
        verify(gap !== null);
        compare(gap.parent, list, "over the list, not its scrolling content");
        compare(gap.hoverDelay, 0, "opens at once: the drag is deliberate already");
        verify(gap.orderShown, "the playlist's own order");
        gap.hoverDelay = 300;
        gap.draggedIndex = 3;
        gap.rowCount = 5;
        gap.rowHeight = 50;
        const at = list.mapToItem(page, 100, 52);
        const drag = dragOver(page, {}, at.x, at.y);
        tryCompare(gap, "hovering", true);
        compare(gap.draggedTrack, drag);
        compare(gap.pointerY, 52);
        tryCompare(gap, "gapIndex", 1, 3000);
        drag.Drag.drop();
        compare(JSON.stringify(page.playlistEditController.calls[0]), JSON.stringify(["move",
                "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Peak",
                "/nonexistent/d.mp3", "Dragged", 1]));
        page.sortAscending = false;
        verify(!gap.orderShown, "sorted the other way: no places");
        cleanupExperimental();
    }

    // An add the controller asks about (a track some library holding the
    // playlist has no row for): the page's dialog names the libraries left
    // out, the ones reached and the player that would not see it, and each
    // button answers as it says; Escape is "Don't add"; Open Sync drops the
    // add and asks for Sync after Rekordbox Export.
    Component { id: openSyncSpyComponent; SignalSpy { signalName: "openRekordboxExportSyncRequested" } }

    // A library with a folder of the playlist's name is left out of an
    // add: the dialog says so, alone or beside a library without the
    // track, and names the players that would not see it.
    function test_theDialogNamesAFolderLeftOut() {
        const page = makeEditingPage();
        const fake = page.playlistEditController;
        const dialog = findChild(page, "missingLibrariesDialog");
        const text = findChild(page, "missingLibrariesText");
        fake.foldersForNextAdd = ["rekordbox"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/a.mp3", "A Track", -1);
        tryCompare(dialog, "opened", true);
        compare(text.text, "In rekordbox, \"Peak\" is a folder, not a playlist, so \"A Track\" would be added to the "
                + "playlist \"Peak\" in OneLibrary and Engine only, and a Pioneer player would not see it there.");
        compare(findChild(page, "openSyncButton").visible, false, "nothing to sync");
        findChild(page, "addAnywayButton").clicked();
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(fake.calls.slice(-1)), JSON.stringify([["addAnyway", "Peak", "/nonexistent/a.mp3"]]));

        fake.missingForNextAdd = ["Engine"];
        fake.foldersForNextAdd = ["rekordbox"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/b.mp3", "B Track", -1);
        tryCompare(dialog, "opened", true);
        compare(text.text, "\"B Track\" is not in the Engine library on this stick, so it would be added to \"Peak\" "
                + "in OneLibrary only, and Denon and Pioneer players would not see it there. In rekordbox, \"Peak\" is "
                + "a folder, not a playlist, so it is not added there either. Run Sync after Rekordbox Export first to "
                + "bring the track into Engine.");
        verify(text.text.indexOf("\u2014") < 0 && text.text.indexOf("--") < 0, "no dashes on screen");
        findChild(page, "dontAddButton").clicked();
        tryCompare(dialog, "visible", false);
        cleanupExperimental();
    }
    // Two asks in a row (two kept adds replayed after a restart): the
    // second waits for the first's answer, and each answer goes to its own
    // add.
    function test_asksComingTogetherAreAnsweredInTurn() {
        const page = makeEditingPage();
        const fake = page.playlistEditController;
        const dialog = findChild(page, "missingLibrariesDialog");
        const text = findChild(page, "missingLibrariesText");
        fake.missingForNextAdd = ["Engine"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/a.mp3", "A Track", -1);
        fake.missingForNextAdd = ["Engine"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/b.mp3", "B Track", -1);
        tryCompare(dialog, "opened", true);
        verify(text.text.indexOf("\"A Track\"") === 0, "the first ask first: " + text.text);
        findChild(page, "addAnywayButton").clicked();
        tryVerify(() => text.text.indexOf("\"B Track\"") === 0, 5000, "then the second: " + text.text);
        tryCompare(dialog, "opened", true, 5000, "the second ask follows");
        findChild(page, "dontAddButton").clicked();
        tryCompare(dialog, "visible", false);
        wait(50);
        compare(dialog.visible, false, "nothing more to ask");
        compare(JSON.stringify(fake.calls.filter(c => c[0] === "addAnyway" || c[0] === "dropAddition")),
                JSON.stringify([["addAnyway", "Peak", "/nonexistent/a.mp3"], ["dropAddition", "Peak", "/nonexistent/b.mp3"]]),
                "each answer to its own add");
        cleanupExperimental();
    }
    // "Open Sync" leaves the page: the asks queued behind the open one are
    // dropped with it, and none opens after.
    function test_openSyncDropsTheAsksWaiting() {
        const page = makeEditingPage();
        const fake = page.playlistEditController;
        const dialog = findChild(page, "missingLibrariesDialog");
        const spy = createTemporaryObject(openSyncSpyComponent, testCase, {target: page});
        fake.missingForNextAdd = ["Engine"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/a.mp3", "A Track", -1);
        fake.missingForNextAdd = ["Engine"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/b.mp3", "B Track", -1);
        tryCompare(dialog, "opened", true);
        findChild(page, "openSyncButton").clicked();
        tryCompare(dialog, "visible", false);
        compare(spy.count, 1);
        wait(100);
        compare(dialog.visible, false, "the second ask does not open over the page being left");
        compare(dialog.waitingAsks.length, 0);
        compare(JSON.stringify(fake.calls.filter(c => c[0] === "addAnyway" || c[0] === "dropAddition"
                                                    || c[0] === "dropWaiting")),
                JSON.stringify([["dropAddition", "Peak", "/nonexistent/a.mp3"], ["dropWaiting"]]),
                "the open one dropped, and the controller told to drop the rest");
        cleanupExperimental();
    }
    // The controller calls the asks void (a discard, another stick): the
    // open one closes unanswered and the queued ones never open.
    function test_asksTheControllerDropsCloseUnanswered() {
        const page = makeEditingPage();
        const fake = page.playlistEditController;
        const dialog = findChild(page, "missingLibrariesDialog");
        fake.missingForNextAdd = ["Engine"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/a.mp3", "A Track", -1);
        fake.missingForNextAdd = ["Engine"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/b.mp3", "B Track", -1);
        tryCompare(dialog, "opened", true);
        fake.waitingAdditionsDropped();
        tryCompare(dialog, "visible", false);
        wait(100);
        compare(dialog.visible, false, "nothing more opens");
        compare(fake.calls.filter(c => c[0] === "addAnyway" || c[0] === "dropAddition").length, 0,
                "no answer sent for a void ask");
        cleanupExperimental();
    }
    // The page's own stick changes while an ask is open: the page closes
    // it and tells the controller to drop its asks as well, so the same
    // track dragged onto the same playlist later is asked again.
    function test_aStickChangeDropsTheControllersAsks_data() {
        return [{tag: "rekordbox path", property: "rekordboxPath"}, {tag: "Engine path", property: "enginePath"}];
    }
    function test_aStickChangeDropsTheControllersAsks(data) {
        const page = makeEditingPage();
        const fake = page.playlistEditController;
        const dialog = findChild(page, "missingLibrariesDialog");
        fake.missingForNextAdd = ["Engine"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/a.mp3", "A Track", -1);
        tryCompare(dialog, "opened", true);
        compare(fake.calls.filter(c => c[0] === "dropWaiting").length, 0, "precondition");
        page[data.property] = page[data.property] + "-other";
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(fake.calls.filter(c => c[0] === "dropWaiting" || c[0] === "dropAddition"
                                                    || c[0] === "addAnyway")),
                JSON.stringify([["dropWaiting"]]), "the controller drops its asks, none answered");
        cleanupExperimental();
    }
    function test_anAddTheControllerAsksAboutOpensTheDialog() {
        const page = makeEditingPage();
        const fake = page.playlistEditController;
        const dialog = findChild(page, "missingLibrariesDialog");
        const text = findChild(page, "missingLibrariesText");
        const spy = createTemporaryObject(openSyncSpyComponent, testCase, {target: page});

        fake.missingForNextAdd = ["Engine"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/a.mp3", "A Track", -1);
        tryCompare(dialog, "opened", true);
        compare(dialog.title, "Not in every library");
        compare(text.text, "\"A Track\" is not in the Engine library on this stick, so it would be added to \"Peak\" in "
                + "rekordbox and OneLibrary only, and a Denon player would not see it there. Run Sync after Rekordbox "
                + "Export first to bring the track into Engine.");
        verify(text.text.indexOf("\u2014") < 0 && text.text.indexOf("--") < 0, "no dashes on screen");
        compare(findChild(page, "openSyncButton").visible, true);
        waitForRendering(page);
        saveScreenshot(page, "browse_missing_libraries_dialog");
        findChild(page, "addAnywayButton").clicked();
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(fake.calls.slice(-1)), JSON.stringify([["addAnyway", "Peak", "/nonexistent/a.mp3"]]));

        fake.missingForNextAdd = ["Engine"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/b.mp3", "B Track", -1);
        tryCompare(dialog, "opened", true);
        findChild(page, "dontAddButton").clicked();
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(fake.calls.slice(-1)), JSON.stringify([["dropAddition", "Peak", "/nonexistent/b.mp3"]]));

        fake.missingForNextAdd = ["Engine"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/c.mp3", "C Track", -1);
        tryCompare(dialog, "opened", true);
        keyClick(Qt.Key_Escape);
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(fake.calls.slice(-1)), JSON.stringify([["dropAddition", "Peak", "/nonexistent/c.mp3"]]),
                "Escape is Don't add");

        fake.missingForNextAdd = ["Engine"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/d.mp3", "D Track", -1);
        tryCompare(dialog, "opened", true);
        findChild(page, "openSyncButton").clicked();
        tryCompare(dialog, "visible", false);
        compare(spy.count, 1, "Sync after Rekordbox Export asked for");
        compare(JSON.stringify(fake.calls.slice(-2)),
                JSON.stringify([["dropAddition", "Peak", "/nonexistent/d.mp3"], ["dropWaiting"]]),
                "and the add dropped, with any still waiting");
        const before = fake.calls.length;

        // Two left out, of both makers: both named, both players, and no
        // Open Sync when Engine has the track.
        fake.missingForNextAdd = ["rekordbox", "Engine"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/e.mp3", "E Track", -1);
        tryCompare(dialog, "opened", true);
        compare(text.text, "\"E Track\" is not in the rekordbox and Engine libraries on this stick, so it would be added "
                + "to \"Peak\" in OneLibrary only, and Denon and Pioneer players would not see it there. Run Sync after "
                + "Rekordbox Export first to bring the track into Engine. Export the track to this stick from rekordbox "
                + "first to bring it into rekordbox.");
        findChild(page, "dontAddButton").clicked();
        tryCompare(dialog, "visible", false);
        fake.missingForNextAdd = ["OneLibrary"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/f.mp3", "F Track", -1);
        tryCompare(dialog, "opened", true);
        verify(text.text.indexOf("a Pioneer player would not see it") > 0, text.text);
        compare(findChild(page, "openSyncButton").visible, false, "Sync does not bring a track into OneLibrary");
        findChild(page, "dontAddButton").clicked();
        tryCompare(dialog, "visible", false);
        compare(spy.count, 1);
        verify(fake.calls.length > before);

        // The drag card's Move hands its source to the add, so the removal
        // waits with it rather than being staged on its own.
        fake.missingForNextAdd = ["Engine"];
        const count = fake.calls.length;
        page.addDraggedTrack("Peak", "Warmup");
        tryCompare(dialog, "opened", true);
        compare(JSON.stringify(fake.calls.slice(count)), JSON.stringify([["asked", "Peak", "", "Warmup"]]),
                "asked with the source, and nothing removed");
        findChild(page, "dontAddButton").clicked();
        tryCompare(dialog, "visible", false);
        verify(!fake.calls.some(c => c[0] === "remove"), "no removal on its own");
        cleanupExperimental();
    }

    // Graduated 2026-11-19: with Experimental off a playlist has its menu,
    // and the row menu (Merge, Find) offers "Remove from" the one shown.
    function test_playlistEditingNeedsNoExperimentalSetting() {
        const page = makeEditingPage();
        compare(realAppSettings.experimentalFeaturesEnabled, false);
        page.shownPlaylist = "Peak";
        page.openPlaylistMenu("Peak", page);
        const playlistMenu = findChild(page, "playlistMenu");
        tryCompare(playlistMenu, "opened", true);
        playlistMenu.close();
        const menu = findChild(page, "trackMenu");
        page.openTrackMenu(createTemporaryObject(fakeRowComponent, testCase), page);
        tryCompare(menu, "opened", true);
        verify(findChild(page, "mergeTrackItem").visible && findChild(page, "findMatchingItem").visible);
        compare(findChild(page, "removeFromPlaylistItem").visible, true);
        menu.close();
        cleanupExperimental();
    }

    // A streaming track has no file to merge: the item says so, disabled.
    function test_aStreamingRowCannotBeMerged() {
        const page = makeEditingPage();
        const menu = findChild(page, "trackMenu");
        page.openTrackMenu(createTemporaryObject(fakeRowComponent, testCase, {streamingSource: "TIDAL"}), page);
        tryCompare(menu, "opened", true);
        const merge = findChild(page, "mergeTrackItem");
        compare(merge.enabled, false);
        verify(merge.text.indexOf("streaming track") > 0, merge.text);
        verify(merge.ToolTip.text.indexOf("on the stick twice") >= 0, "says what merging is for: " + merge.ToolTip.text);
        compare(merge.ToolTip.text.indexOf("--"), -1);
        menu.close();
        cleanupExperimental();
    }

    // Delete stages at once, with no question asked: nothing is written
    // before Save, and the menu then offers Keep, which takes it back.
    function test_deletingAPlaylistStagesAtOnceAndKeepTakesItBack() {
        const page = makeEditingPage();
        const menu = findChild(page, "playlistMenu");
        compare(findChild(page, "deletePlaylistDialog"), null, "no dialog to ask in");
        page.openPlaylistMenu("Peak", page);
        tryCompare(menu, "opened", true);
        const item = findChild(page, "deletePlaylistItem");
        compare(item.text, "Delete playlist", "no dots: nothing follows the click");
        waitForRendering(page);
        saveScreenshot(page, "browse_playlist_menu");
        item.triggered();
        compare(page.playlistEditController.calls.length, 1, "staged by the click itself");
        compare(JSON.stringify(page.playlistEditController.calls[0]),
                JSON.stringify(["delete", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Peak"]));
        menu.close();
        tryCompare(menu, "visible", false);
        page.openPlaylistMenu("Peak", page);
        tryCompare(menu, "opened", true);
        compare(item.text, "Keep this playlist");
        item.triggered();
        compare(JSON.stringify(page.playlistEditController.calls[1]), JSON.stringify(["keep", "Peak"]));
        cleanupExperimental();
    }

    // "Delete playlist and its tracks" does ask, with what the controller
    // read from the stick: the libraries the playlist goes from, the
    // tracks that go, the ones another playlist keeps. Only OK stages;
    // the menu then offers to keep the playlist and its tracks.
    function test_deletingAPlaylistWithItsTracksAsksWithWhatWasRead() {
        const page = makeEditingPage();
        const fake = page.playlistEditController;
        const menu = findChild(page, "playlistMenu");
        const dialog = findChild(page, "deleteWithTracksDialog");
        const withTracks = findChild(page, "deletePlaylistWithTracksItem");
        page.openPlaylistMenu("Peak", page);
        tryCompare(menu, "opened", true);
        compare(withTracks.visible, true);
        compare(withTracks.text, "Delete playlist and its tracks...");
        withTracks.triggered();
        compare(JSON.stringify(fake.calls), JSON.stringify([
            ["planWithTracks", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Peak"]]),
            "read first, nothing staged");
        tryCompare(dialog, "opened", true);
        compare(findChild(dialog, "deleteWithTracksHeadline").text, "Delete \"Peak\" and 12 of its 15 tracks from this stick?");
        compare(findChild(dialog, "deleteWithTracksDetail").text,
                "The playlist is deleted from rekordbox, OneLibrary and Engine. "
                + "12 tracks are taken out of every library on the stick, and their files (340 MB) are listed for "
                + "Free Up Space to delete. 3 tracks stay on the stick: other playlists hold them. "
                + "Nothing changes until you Save.");
        waitForRendering(page);
        saveScreenshot(page, "browse_delete_playlist_with_tracks_dialog");
        dialog.reject();
        tryCompare(dialog, "visible", false);
        compare(fake.calls.length, 1, "Cancel stages nothing");
        compare(fake.isPlaylistStaged("Peak"), false);

        withTracks.triggered();
        tryCompare(dialog, "opened", true);
        dialog.accept();
        compare(JSON.stringify(fake.calls[2]), JSON.stringify(
            ["deleteWithTracks", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Peak", 12]),
            "with the number agreed to");
        tryCompare(dialog, "visible", false);
        menu.close();
        tryCompare(menu, "visible", false);

        // Staged: one way back, for the playlist and its tracks together.
        page.openPlaylistMenu("Peak", page);
        tryCompare(menu, "opened", true);
        const item = findChild(page, "deletePlaylistItem");
        compare(item.text, "Keep this playlist and its tracks");
        compare(withTracks.visible, false, "not offered again while it is staged");
        item.triggered();
        compare(JSON.stringify(fake.calls[3]), JSON.stringify(["keep", "Peak"]));
        compare(fake.isTracksDeleteStaged("Peak"), false);
        menu.close();
        tryCompare(menu, "visible", false);

        // A plain delete keeps its plain way back.
        fake.deletePlaylist("", "", "Peak");
        page.openPlaylistMenu("Peak", page);
        tryCompare(menu, "opened", true);
        compare(item.text, "Keep this playlist");
        menu.close();
        cleanupExperimental();
    }

    // The question's words for what was read: one track, all of them,
    // none (every one is another playlist's too), one library, a
    // streaming row, and no size known.
    function test_theDeleteWithTracksQuestionSaysWhatGoes_data() {
        return [
            {tag: "one track, one library",
             plan: {libraries: ["Engine"], going: 1, staying: 0, withoutFile: 0, megabytes: 9},
             headline: "Delete \"Peak\" and its track from this stick?",
             detail: "The playlist is deleted from Engine. Its track is taken out of every library on the stick, and "
                     + "the file (9 MB) is listed for Free Up Space to delete. Nothing changes until you Save."},
            {tag: "all of them, no size",
             plan: {libraries: ["rekordbox", "OneLibrary"], going: 7, staying: 0, withoutFile: 0, megabytes: 0},
             headline: "Delete \"Peak\" and its 7 tracks from this stick?",
             detail: "The playlist is deleted from rekordbox and OneLibrary. 7 tracks are taken out of every library on "
                     + "the stick, and their files are listed for Free Up Space to delete. Nothing changes until you Save."},
            {tag: "none can go",
             plan: {libraries: ["rekordbox", "OneLibrary", "Engine"], going: 0, staying: 1, withoutFile: 2, megabytes: 0},
             headline: "Delete \"Peak\"? None of its tracks would go with it.",
             detail: "The playlist is deleted from rekordbox, OneLibrary and Engine. 1 track stays on the stick: another "
                     + "playlist holds it. 2 streaming tracks have no file here to delete. Nothing changes until you Save."},
            {tag: "a library left alone",
             plan: {libraries: ["Engine"], going: 2, staying: 0, withoutFile: 0, megabytes: 0,
                    leftAlone: "In rekordbox it is a folder, not a playlist, and it stays with everything in it."},
             headline: "Delete \"Peak\" and its 2 tracks from this stick?",
             detail: "The playlist is deleted from Engine. In rekordbox it is a folder, not a playlist, and it stays "
                     + "with everything in it. 2 tracks are taken out of every library on the stick, and their files "
                     + "are listed for Free Up Space to delete. Nothing changes until you Save."},
        ];
    }
    function test_theDeleteWithTracksQuestionSaysWhatGoes(data) {
        const page = makeEditingPage();
        const fake = page.playlistEditController;
        const dialog = findChild(page, "deleteWithTracksDialog");
        fake.nextTracksPlan = data.plan;
        fake.planDeleteWithTracks("", "", "Peak");
        tryCompare(dialog, "opened", true);
        compare(findChild(dialog, "deleteWithTracksHeadline").text, data.headline);
        compare(findChild(dialog, "deleteWithTracksDetail").text, data.detail);
        dialog.reject();
        tryCompare(dialog, "visible", false);
        cleanupExperimental();
    }

    // Remove from the playlist shown, and Keep, in the row menu; with "All
    // tracks" shown there is no playlist to take a track out of.
    function test_removingATrackFromThePlaylistShownStagesAndKeeps() {
        const page = makeEditingPage();
        const menu = findChild(page, "trackMenu");
        const item = findChild(page, "removeFromPlaylistItem");
        const row = createTemporaryObject(fakeRowComponent, testCase);
        page.shownPlaylist = "";
        page.openTrackMenu(row, page);
        tryCompare(menu, "opened", true);
        compare(item.visible, false, "no playlist shown, no Remove");
        menu.close();
        tryCompare(menu, "visible", false);
        page.shownPlaylist = "Peak";
        page.openTrackMenu(row, page);
        tryCompare(menu, "opened", true);
        compare(item.visible, true);
        compare(item.text, "Remove from \"Peak\"");
        waitForRendering(page);
        saveScreenshot(page, "browse_track_menu");
        item.triggered();
        compare(JSON.stringify(page.playlistEditController.calls[0]),
                JSON.stringify(["remove", "Peak", "/nonexistent/a.mp3", "A Track"]));
        menu.close();
        tryCompare(menu, "visible", false);
        page.openTrackMenu(row, page);
        tryCompare(menu, "opened", true);
        compare(item.text, "Keep in \"Peak\"");
        item.triggered();
        compare(JSON.stringify(page.playlistEditController.calls[1]), JSON.stringify(["keepIn", "Peak", "/nonexistent/a.mp3"]));
        menu.close();
        cleanupExperimental();
    }

    // The playlist shown is the one picked, by name, not by its row: with
    // the playlist search in use the row number is the filtered list's.
    function test_theShownPlaylistIsThePickedName() {
        const page = makeEditingPage();
        page.selectPlaylist(2, "Tech House", false);
        compare(page.shownPlaylist, "Tech House");
        page.selectPlaylist(0, "", false);
        compare(page.shownPlaylist, "");
        cleanupExperimental();
    }

    // The list's last row: it asks for a name, OK
    // only once there is one, and stages the create; the new playlist is
    // listed until Save, shows its staged tracks when clicked, and its
    // menu takes it back.
    function test_theLastRowCreatesAPlaylist() {
        const page = makeEditingPage();
        const list = findChild(page, "playlistList");
        const row = findChild(page, "createPlaylistRow");
        verify(row !== null);
        tryCompare(row, "visible", true);
        const rowTop = row.mapToItem(list.contentItem, 0, 0).y;
        verify(rowTop >= list.contentItem.childrenRect.y + 32 - 1, "after the playlists: " + rowTop);
        compare(row.contentItem.children[1].text, "New Playlist...");
        mouseClick(row);
        const dialog = findChild(page, "createPlaylistDialog");
        tryCompare(dialog, "opened", true);
        const field = findChild(page, "newPlaylistNameField");
        tryCompare(field, "activeFocus", true);
        // Return in the field is OK, so OK is the button marked as the
        // default, not Cancel as SeabassDialog would pick on its own. Marked
        // a moment after opening (Qt.callLater), as the field's focus is.
        tryCompare(dialog.standardButton(Dialog.Ok), "highlighted", true, 2000, "OK is the default");
        compare(dialog.standardButton(Dialog.Cancel).highlighted, false, "Cancel is not");
        compare(dialog.standardButton(Dialog.Ok).enabled, false, "no name, no OK");
        field.text = "   ";
        compare(dialog.standardButton(Dialog.Ok).enabled, false, "spaces are no name");
        field.text = "Warm & Melodic 2";
        compare(dialog.standardButton(Dialog.Ok).enabled, true);
        waitForRendering(page);
        saveScreenshot(page, "browse_create_playlist_dialog");
        compare(page.playlistEditController.calls.length, 0, "nothing staged before OK");
        keyClick(Qt.Key_Return);
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(page.playlistEditController.calls[0]),
                JSON.stringify(["create", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library",
                                "Warm & Melodic 2"]));
        tryVerify(() => findChild(list, "createPlaylistRow").mapToItem(list.contentItem, 0, 0).y >= rowTop + 32 - 1,
                  5000, "the new one is listed above the create row");
        waitForRendering(page);
        saveScreenshot(page, "browse_new_playlist_pending");
        // Clicked, it is the playlist shown (the tracks staged into it).
        let pending = null;
        (function walk(item) {
            if (pending === null && item.acceptsTrackDrop !== undefined && item.name === "Warm & Melodic 2") {
                pending = item;
            }
            for (let i = 0; pending === null && i < item.children.length; ++i) {
                walk(item.children[i]);
            }
        })(list.contentItem);
        verify(pending !== null, "the new playlist has a row");
        verify(pending.mapToItem(list.contentItem, 0, 0).y <= 32 + 1, "right under All tracks, not at the end");
        compare(pending.name, "Warm & Melodic 2");
        mouseClick(pending);
        compare(page.shownPlaylist, "Warm & Melodic 2");
        tryCompare(pending, "isCurrent", true);

        const menu = findChild(page, "playlistMenu");
        page.openPlaylistMenu("Warm & Melodic 2", page);
        tryCompare(menu, "opened", true);
        const item = findChild(page, "deletePlaylistItem");
        compare(item.text, "Don't create this playlist");
        item.triggered();
        compare(JSON.stringify(page.playlistEditController.calls[1]), JSON.stringify(["dropNew", "Warm & Melodic 2"]));
        compare(page.playlistEditController.newPlaylists.length, 0);
        menu.close();
        tryCompare(menu, "visible", false);

        // Opened again, the field starts empty.
        mouseClick(row);
        tryCompare(dialog, "opened", true);
        compare(field.text, "");
        dialog.reject();
        compare(page.playlistEditController.calls.length, 2, "cancel stages nothing");
        cleanupExperimental();
    }

    // A playlist created and then Saved is written last on the stick, so the
    // reread after the Save lists it last, often below the fold: it is still
    // selected there and its row scrolled into view, not left looking lost
    // (#319). Several created: the last one created is the one revealed.
    function test_aSavedNewPlaylistIsSelectedAndScrolledIntoView() {
        realAppSettings.experimentalFeaturesEnabled = false;
        realAppSettings.lastPlaylistName = "";
        // Enough stick playlists that the last row is below the fold.
        const stickNames = [];
        for (let i = 0; i < 30; ++i) {
            stickNames.push("Crate " + (i < 10 ? "0" : "") + i);
        }
        browseFixture.holdCues(3, false, false, "", stickNames.join("|"));
        const page = makePage();
        const controller = findChild(page, "scanController");
        const playlists = findChild(page, "playlistList");
        verify(playlists !== null);
        tryCompare(controller, "busy", false);
        tryCompare(playlists, "count", stickNames.length + 2, 20000, "All tracks, Held Playlist and the crates");
        verify(waitForPolish(playlists));

        // Two creates staged, as the dialog's OK does; before the Save they
        // are listed at the top, above the stick's.
        const fake = createTemporaryObject(fakePlaylistEditComponent, testCase);
        page.playlistEditController = fake;
        fake.createPlaylist("/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Fresh Set");
        fake.createPlaylist("/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Last Set");
        tryCompare(playlists, "count", stickNames.length + 4);
        compare(playlists.model[1], "Fresh Set", "a new one at the top, before the stick's");
        compare(playlists.model[2], "Last Set");

        // The Save writes them last on the stick: the reread lists them
        // last, and the controller's staged creates are gone.
        browseFixture.holdCues(3, false, false, "", stickNames.concat(["Fresh Set", "Last Set"]).join("|"));
        fake.aboutToSave();
        fake.newPlaylists = [];
        fake.playlistsSaved();
        tryVerify(() => controller.playlistNames.indexOf("Last Set") >= 0, 20000, "the reread lists the created playlists");
        tryVerify(() => playlists.model[playlists.count - 1] === "Last Set", 20000, "last, where the stick put it");
        const last = playlists.count - 1;
        verify(playlists.model.indexOf("Fresh Set") >= 0 && playlists.model.indexOf("Fresh Set") < last,
               "the other created one is in the reread list too");

        // The last one created is the one selected, and its row is on screen.
        tryCompare(playlists, "currentIndex", last, 20000, "the row current");
        compare(page.shownPlaylist, "Last Set");
        waitForRendering(page);
        tryVerify(() => {
            const row = playlists.itemAtIndex(last);
            if (row === null) {
                return false;
            }
            const y = row.mapToItem(playlists, 0, 0).y;
            return y >= -1 && y + row.height <= playlists.height + 1;
        }, 5000, "the row scrolled into view at y of " + playlists.height);
        browseFixture.releaseCues();
        cleanupExperimental();
    }

    // A create taken back, then an unrelated save whose reread happens to
    // list a playlist of that name: the selection stays where it was.
    function test_aTakenBackCreateIsNotRevealedByALaterSave() {
        realAppSettings.experimentalFeaturesEnabled = false;
        realAppSettings.lastPlaylistName = "";
        browseFixture.holdCues(3, false, false, "", "Crate 1|Crate 2");
        const page = makePage();
        const controller = findChild(page, "scanController");
        const playlists = findChild(page, "playlistList");
        verify(playlists !== null);
        tryCompare(controller, "busy", false);
        tryCompare(playlists, "count", 4, 20000);
        const fake = createTemporaryObject(fakePlaylistEditComponent, testCase);
        page.playlistEditController = fake;
        fake.createPlaylist("/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Taken Back");
        tryCompare(playlists, "count", 5);
        fake.dropNewPlaylist("Taken Back");
        tryCompare(playlists, "count", 4);

        // An unrelated save: nothing staged at its start; its reread lists
        // a playlist of the taken-back name.
        browseFixture.holdCues(3, false, false, "", "Crate 1|Crate 2|Taken Back");
        fake.aboutToSave();
        fake.playlistsSaved();
        tryVerify(() => controller.playlistNames.indexOf("Taken Back") >= 0, 20000);
        tryCompare(controller, "busy", false);
        compare(playlists.currentIndex, 0, "the selection did not jump");
        compare(page.shownPlaylist, "");
        browseFixture.releaseCues();
        cleanupExperimental();
    }

    // A save whose reread does not list the created playlist (a failed
    // scan ends alike) leaves no reveal pending: a later rescan does not
    // jump to the name when it appears.
    function test_aRereadWithoutTheCreatedPlaylistLeavesNoPendingReveal() {
        realAppSettings.experimentalFeaturesEnabled = false;
        realAppSettings.lastPlaylistName = "";
        browseFixture.holdCues(3, false, false, "", "Crate 1|Crate 2");
        const page = makePage();
        const controller = findChild(page, "scanController");
        const playlists = findChild(page, "playlistList");
        verify(playlists !== null);
        tryCompare(controller, "busy", false);
        tryCompare(playlists, "count", 4, 20000);
        const fake = createTemporaryObject(fakePlaylistEditComponent, testCase);
        page.playlistEditController = fake;
        fake.createPlaylist("/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Fresh Set");
        tryCompare(playlists, "count", 5);
        fake.aboutToSave();
        fake.newPlaylists = [];
        fake.playlistsSaved();
        tryCompare(playlists, "count", 4, 20000);
        tryCompare(controller, "busy", false);
        compare(page.playlistToReveal, "", "nothing left pending after the scan");

        // Format switch or any later rescan, the name now there.
        browseFixture.holdCues(3, false, false, "", "Crate 1|Crate 2|Fresh Set");
        // (rescan() drops a pending reveal itself, so this half does not
        // exercise the page's busy handling; the half above does.)
        page.rescan();
        tryVerify(() => controller.playlistNames.indexOf("Fresh Set") >= 0, 20000);
        tryCompare(controller, "busy", false);
        compare(playlists.currentIndex, 0, "the selection did not jump");
        browseFixture.releaseCues();
        cleanupExperimental();
    }

    // A create taken at a save that then wrote nothing, then an Undo Last
    // Save (playlistsSaved without aboutToSave) whose reread lists that
    // name: the selection stays where it was.
    function test_aSaveThatWroteNothingLeavesNoRevealForALaterUndo() {
        realAppSettings.experimentalFeaturesEnabled = false;
        realAppSettings.lastPlaylistName = "";
        browseFixture.holdCues(3, false, false, "", "Crate 1|Crate 2");
        const page = makePage();
        const controller = findChild(page, "scanController");
        const playlists = findChild(page, "playlistList");
        verify(playlists !== null);
        tryCompare(controller, "busy", false);
        tryCompare(playlists, "count", 4, 20000);
        const fake = createTemporaryObject(fakePlaylistEditComponent, testCase);
        page.playlistEditController = fake;
        fake.createPlaylist("/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Fresh Set");
        tryCompare(playlists, "count", 5);
        fake.aboutToSave();
        fake.newPlaylists = [];
        fake.saveWroteNothing();
        compare(page.createdBySave, "");

        browseFixture.holdCues(3, false, false, "", "Crate 1|Crate 2|Fresh Set");
        fake.playlistsSaved();
        tryVerify(() => controller.playlistNames.indexOf("Fresh Set") >= 0, 20000);
        tryCompare(controller, "busy", false);
        compare(playlists.currentIndex, 0, "the selection did not jump");
        compare(page.shownPlaylist, "");
        browseFixture.releaseCues();
        cleanupExperimental();
    }

    Component {
        id: plainDelegateComponent
        ItemDelegate {
            width: 200
            height: 32
            z: 1000
            text: "A plain row"
        }
    }

    // The row to create a playlist looks idle, pressed and in focus as a
    // plain row of the style does: the outline the track import puts over
    // it while files are held over the list is an item of its own, not
    // its background.
    function test_theCreateRowKeepsTheStylesLook() {
        const page = makeEditingPage();
        const row = findChild(page, "createPlaylistRow");
        tryCompare(row, "visible", true);
        verify(waitForPolish(page.Window.window), "the list is laid out");
        // A plain row beside it, with the same palette.
        const plain = createTemporaryObject(plainDelegateComponent, page);
        const look = item => JSON.stringify({visible: item.background.visible, color: String(item.background.color),
                                             border: item.background.border ? item.background.border.width : 0});
        compare(look(row), look(plain), "idle, it looks as a plain row does");
        const pressedLook = item => {
            mousePress(item, item.width - 12, item.height / 2);
            tryCompare(item, "down", true);
            const pressed = look(item);
            // Let go away from it: no click, so no dialog.
            mouseRelease(item, item.width - 12, -40);
            compare(item.down, false);
            return pressed;
        };
        // What a press shows is the style's (Basic shows the background,
        // the desktop style draws it): the same as the plain row's.
        const plainPressed = pressedLook(plain);
        compare(pressedLook(row), plainPressed, "pressed, it looks as a plain row does");
        compare(findChild(page, "createPlaylistDropOutline").visible, false, "no files held, no outline");
        compare(page.playlistEditController.calls.length, 0);
        cleanupExperimental();
    }

    // The row menu ends in "Add to..." with every playlist but the one
    // shown, a tick on the ones the track is staged into; once a track was
    // added somewhere, "Add to <that one>" stands above it.
    function test_aTrackIsAddedToAPlaylistFromItsMenu() {
        const page = makeEditingPage();
        const fake = page.playlistEditController;
        fake.newPlaylists = ["Peak", "Chill"];  // the targets, with no stick scanned
        const menu = findChild(page, "trackMenu");
        const addTo = findChild(page, "addToMenu");
        const last = findChild(page, "addToLastPlaylistItem");
        const row = createTemporaryObject(fakeRowComponent, testCase);
        page.shownPlaylist = "Peak";
        page.openTrackMenu(row, page);
        tryCompare(menu, "opened", true);
        compare(menu.itemAt(menu.count - 1).subMenu, addTo, "the last entry");
        compare(addTo.title, "Add to...");
        compare(addTo.count, 1, "not a playlist it is in");
        compare(addTo.itemAt(0).text, "Chill");
        compare(last.visible, false, "nothing added yet");
        menu.itemAt(menu.count - 1).triggered();
        tryCompare(addTo, "opened", true);
        waitForRendering(page);
        saveScreenshot(page, "browse_add_to_menu");
        addTo.itemAt(0).triggered();
        compare(JSON.stringify(fake.calls[0]), JSON.stringify(["add", "/nonexistent/TESTSTICK/PIONEER",
                "/nonexistent/TESTSTICK/Engine Library", "Chill", "/nonexistent/a.mp3", "A Track"]));
        menu.close();
        tryCompare(menu, "visible", false);

        page.shownPlaylist = "";
        page.openTrackMenu(row, page);
        tryCompare(menu, "opened", true);
        compare(addTo.count, 2);
        verify(addTo.itemAt(1).checked, "Chill: staged, ticked");
        verify(!addTo.itemAt(0).checked);
        compare(last.visible, true);
        compare(last.text, "Don't add to \"Chill\"");
        waitForRendering(page);
        saveScreenshot(page, "browse_add_to_last");
        last.triggered();
        compare(JSON.stringify(fake.calls[1]), JSON.stringify(["keepOut", "Chill", "/nonexistent/a.mp3"]));
        menu.close();
        tryCompare(menu, "visible", false);
        page.openTrackMenu(row, page);
        tryCompare(menu, "opened", true);
        compare(last.text, "Add to \"Chill\"");
        verify(!addTo.itemAt(1).checked, "taken back, no tick");
        last.triggered();
        compare(fake.calls[2][0], "add");
        compare(fake.calls[2][3], "Chill");
        menu.close();
        cleanupExperimental();
    }

    // Every close of the row menu takes every Add to entry out of the
    // submenu and the next open puts each back, by its playlist's name:
    // hundreds of times in a session. Kept in a plain object's names,
    // that wrote past the object's end on Qt 6.11.1 (QTBUG-147153) once
    // its class had seen 255 such changes, and the collector crashed on
    // what it overwrote (tst_ScanPageStorm's Add To round, 2026-11-10).
    function test_theAddToEntriesSurviveTheRowMenuOpenedAndClosedOften() {
        const page = makeEditingPage();
        const names = [];
        for (let i = 0; i < 40; ++i) {
            names.push("Set " + (i < 10 ? "0" : "") + i);
        }
        page.playlistEditController.newPlaylists = names;
        const menu = findChild(page, "trackMenu");
        const addTo = findChild(page, "addToMenu");
        const row = createTemporaryObject(fakeRowComponent, testCase);
        for (let cycle = 0; cycle < 150; ++cycle) {
            menu.row = row;  // what opening the menu on a row sets
            compare(addTo.count, names.length, "open " + cycle);
            menu.row = null;  // what closing it does
            compare(addTo.count, 0, "closed " + cycle);
            gc();
        }
        page.openTrackMenu(row, page);
        tryCompare(menu, "opened", true);
        compare(addTo.count, names.length);
        for (let i = 0; i < names.length; ++i) {
            compare(addTo.itemAt(i).text, names[i]);
        }
        menu.close();
        tryCompare(menu, "visible", false);
        cleanupExperimental();
    }

    function test_addToListsTheNewPlaylistsFirst() {
        const page = makePage();
        compare(JSON.stringify(page.addTargetsFor(["Chill", "Peak", "Warm"], ["Fresh"], ["Peak"], "Peak")),
                JSON.stringify(["Fresh", "Chill", "Warm"]), "a row of the playlist shown: not that one");
        compare(JSON.stringify(page.addTargetsFor(["Chill", "Peak", "Warm"], ["Fresh"], ["Other"], "Peak")),
                JSON.stringify(["Fresh", "Chill", "Peak", "Warm"]), "a track from elsewhere: the shown one too");
        compare(JSON.stringify(page.addTargetsFor(["Chill"], ["Fresh", "Chill"], [], "")),
                JSON.stringify(["Fresh", "Chill"]), "a name on both lists once");
        compare(JSON.stringify(page.addTargetsFor(["Chill"], [], ["Chill"], "Chill")), "[]");
    }

    // A save that landed whole is said over the list (ConfirmationToast,
    // tested on its own), in the controller's words when it wrote playlist
    // edits, the save's own otherwise; one that fell short is not (its
    // summary dialog is).
    function test_aCleanSaveIsSaidOverTheList() {
        const page = makeEditingPage();
        compare(findChild(page, "editHost").quietCleanSaves, true, "no summary dialog over the toast");
        const toast = findChild(page, "savedToast");
        const label = findChild(page, "confirmationToastLabel");
        toast.duration = 400;
        compare(toast.showing, false);
        page.showSaved({written: 3, total: 3, skipped: 0, unit: "cues", verb: "added", error: "", cancelled: false});
        compare(toast.showing, true);
        compare(label.text, "3 cues added");
        waitForRendering(page);
        saveScreenshot(page, "browse_saved_toast");
        toast.dismiss();

        page.playlistEditController.lastSavedSummary = "2 tracks added to \"Peak\"";
        page.showSaved({written: 2, total: 2, skipped: 0, unit: "playlist entries", verb: "added", error: "",
                        cancelled: false});
        compare(label.text, "2 tracks added to \"Peak\"");
        toast.dismiss();

        page.showSaved({written: 1, total: 2, skipped: 1, unit: "playlist entries", verb: "added", error: "",
                        cancelled: false});
        compare(toast.showing, false, "a save that fell short gets the dialog, not the toast");
        page.showSaved({written: 0, total: 0, skipped: 0, unit: "", verb: "", error: "", cancelled: false});
        compare(toast.showing, false, "nothing written, nothing said");
        page.showSaved({written: 2, total: 2, skipped: 0, unit: "playlist entries", verb: "added", error: "",
                        warning: "the import counter could not be set", cancelled: false});
        compare(toast.showing, false, "a warning is news the dialog carries");
        cleanupExperimental();
    }

    // Graduated 2026-11-19: Add to is in the row menu with Experimental off.
    function test_withoutExperimentalTracksHaveAddTo() {
        const page = makeEditingPage();
        compare(realAppSettings.experimentalFeaturesEnabled, false);
        page.playlistEditController.newPlaylists = ["Chill"];
        const menu = findChild(page, "trackMenu");
        page.openTrackMenu(createTemporaryObject(fakeRowComponent, testCase), page);
        tryCompare(menu, "opened", true);
        const addTo = findChild(page, "addToMenu");
        let found = false;
        for (let i = 0; i < menu.count; ++i) {
            found = found || (menu.itemAt(i) && menu.itemAt(i).subMenu === addTo);
        }
        verify(found, "Add to is a submenu of the row menu");
        menu.close();
        cleanupExperimental();
    }

    // "New Folder..." beside "New Playlist...": it asks for a name, OK
    // only once there is one, and stages a top-level folder through the
    // edit controller.
    function test_newFolderAsksForANameAndStagesIt() {
        const page = makeEditingPage();
        const row = findChild(page, "newFolderRow");
        verify(row !== null);
        tryCompare(row, "visible", true);
        mouseClick(row);
        const dialog = findChild(page, "newFolderDialog");
        tryCompare(dialog, "opened", true);
        const field = findChild(page, "newFolderNameField");
        compare(dialog.standardButton(Dialog.Ok).enabled, false, "no name, no OK");
        field.text = "   ";
        compare(dialog.standardButton(Dialog.Ok).enabled, false, "spaces are no name");
        field.text = "Track IDs";
        compare(dialog.standardButton(Dialog.Ok).enabled, true);
        dialog.accept();
        const calls = page.playlistEditController.calls;
        compare(calls.length, 1);
        compare(calls[0][0], "createFolder");
        compare(calls[0][3], "Track IDs");
        compare(calls[0][4], "", "nothing picked: the top level");
        compare(page.playlistEditController.treeEdits.length, 1);
    }

    // A folder picked in the list: the new folder goes inside it, and the
    // dialog says where. Here the folder picked is itself staged, not saved.
    function test_aNewFolderGoesIntoTheFolderPicked() {
        const page = makeEditingPage();
        const edits = page.playlistEditController;
        page.openNewFolderDialog();
        const dialog = findChild(page, "newFolderDialog");
        tryCompare(dialog, "opened", true);
        verify(dialog.headline.indexOf("top of the playlist list") >= 0, dialog.headline);
        findChild(page, "newFolderNameField").text = "Sets";
        dialog.accept();
        tryCompare(dialog, "opened", false);
        const list = findChild(page, "playlistList");
        tryVerify(() => list.model.indexOf("Sets") >= 0, 2000, "the staged folder is listed");
        page.showFolder("Sets", []);
        page.openNewFolderDialog();
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "New folder in \"Sets\"");
        findChild(page, "newFolderNameField").text = "Fresh";
        dialog.accept();
        compare(edits.calls.length, 2);
        compare(edits.calls[1][3], "Fresh");
        compare(edits.calls[1][4], "Sets");
        tryVerify(() => list.model.indexOf("Sets/Fresh") >= 0, 2000, "listed inside Sets");
        // Back to All tracks: the top level again.
        page.leaveFolder();
        page.openNewFolderDialog();
        tryCompare(dialog, "opened", true);
        verify(dialog.headline.indexOf("top of the playlist list") >= 0, dialog.headline);
        dialog.reject();
    }

    function test_newFolderCancelledStagesNothing() {
        const page = makeEditingPage();
        page.openNewFolderDialog();
        const dialog = findChild(page, "newFolderDialog");
        tryCompare(dialog, "opened", true);
        dialog.reject();
        compare(page.playlistEditController.calls.length, 0);
    }

    // A folder row dropped on the list's "New Folder..." (#365): the same
    // name dialog opens, and OK stages the new folder and the move of the
    // dragged row into it as one ask; Cancel stages nothing.
    function test_aFolderDroppedOnNewFolderRowAsksForTheNameAndStagesBoth() {
        const page = makeEditingPage();
        const list = findChild(page, "playlistList");
        list.newFolderDropRequested(["Sets"], []);
        const dialog = findChild(page, "newFolderDialog");
        tryCompare(dialog, "opened", true);
        verify(dialog.headline.indexOf("top of the playlist list") >= 0, dialog.headline);
        findChild(page, "newFolderNameField").text = "Fresh";
        dialog.accept();
        const calls = page.playlistEditController.calls;
        compare(calls.length, 1);
        compare(calls[0][0], "createFolderHolding");
        compare(calls[0][3], "Fresh");
        compare(calls[0][4], "", "the dragged row was at the top level");
        compare(calls[0][5], "Sets");
        const edits = page.playlistEditController.treeEdits;
        compare(edits.length, 2, "both staged edits");
        compare(edits[0].kind, "folder");
        compare(edits[0].name, "Fresh");
        compare(edits[1].kind, "move");
        compare(JSON.stringify(edits[1].titles), JSON.stringify(["Sets"]));
        compare(JSON.stringify(edits[1].parent), JSON.stringify(["Fresh"]));
        // Inside a folder: the new folder goes at that level, and the
        // dialog says so.
        list.newFolderDropRequested(["Inner"], ["Sets"]);
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "New folder in \"Sets\"");
        dialog.reject();
        compare(page.playlistEditController.calls.length, 1, "Cancel stages nothing");
        compare(page.playlistEditController.treeEdits.length, 2);
    }

    // A drop the list reports is asked of the edit controller with the
    // page's two library paths.
    function test_aDropOnTheListIsAMoveRequest() {
        const page = makeEditingPage();
        const list = findChild(page, "playlistList");
        verify(list.treeDragEnabled, "the page turns drag on");
        list.treeMoveRequested(["Sets", "Peak"], ["Crate"], "Inner");
        const calls = page.playlistEditController.calls;
        compare(calls.length, 1);
        compare(calls[0][0], "move");
        compare(calls[0][3], "Sets/Peak");
        compare(calls[0][4], "Crate");
        compare(calls[0][5], "Inner");
    }

    // A refusal's own text is shown where the list's other edit errors are.
    function test_aRefusedMoveShowsTheControllersText() {
        const page = makeEditingPage();
        const list = findChild(page, "playlistList");
        const text = "\"Solo\" is not moved, nothing was changed: a test reason. Save first.";
        page.playlistEditController.refuseWith = text;
        list.treeMoveRequested(["Solo"], [], "");
        const message = findChild(page, "playlistEditMessage");
        verify(message !== null);
        tryCompare(message, "opened", true);
        verify(message.headline.indexOf("a test reason") >= 0, message.headline);
    }

    function test_aRefusedNewFolderShowsTheControllersText() {
        const page = makeEditingPage();
        page.playlistEditController.refuseWith = "\"X\" is not created, nothing was changed: a test reason. Try again.";
        page.openNewFolderDialog();
        findChild(page, "newFolderNameField").text = "X";
        findChild(page, "newFolderDialog").accept();
        const message = findChild(page, "playlistEditMessage");
        tryCompare(message, "opened", true);
        verify(message.headline.indexOf("a test reason") >= 0, message.headline);
    }

    // Graduated 2026-11-19: the list ends with the create row, and it asks
    // for a name, with Experimental off.
    function test_withoutExperimentalTheListHasTheCreateRow() {
        const page = makeEditingPage();
        compare(realAppSettings.experimentalFeaturesEnabled, false);
        const row = findChild(page, "createPlaylistRow");
        verify(row !== null);
        tryCompare(row, "visible", true);
        page.openCreatePlaylistDialog();
        const dialog = findChild(page, "createPlaylistDialog");
        tryCompare(dialog, "opened", true);
        dialog.reject();
        compare(page.playlistEditController.calls.length, 0);
        cleanupExperimental();
    }

    // The sort combo's popup keeps its own 1 px on every side: FluentWinUI3,
    // the Windows style, gives a Popup 16 on each side itself, which
    // `padding` alone does not reach (#230). Under that style on Windows and
    // in the Fluent lane elsewhere.
    function test_theSortPopupKeepsItsOwnPadding() {
        const page = makePage();
        const popup = findChild(page, "sortCombo").popup;
        compare(popup.topPadding, 1, "top");
        compare(popup.bottomPadding, 1, "bottom");
        compare(popup.leftPadding, 1, "left");
        compare(popup.rightPadding, 1, "right");
    }

    // The sort combo stands in the same page as the library picker, one
    // row down, and is as tall as it.
    function test_theSortComboIsAsTallAsTheLibraryPicker() {
        const page = makePage();
        const combo = findChild(page, "sortCombo");
        const toggle = findChild(page, "librarySourceToggle");
        verify(combo !== null && toggle !== null);
        verify(toggle.height > 0);
        compare(toggle.height, Theme.compactControlHeight);
        compare(combo.height, toggle.height);
    }

    // One left line for the page. Since Matching graduated (2026-09-17) the
    // header row starts with the sidebar's own pill button, and the
    // playlists sidebar -- open by default, where the classic playlist
    // column used to be -- is the list's left edge; its filter starts
    // there too (#106).
    function test_theHeaderAndTheListShareOneLeftLine() {
        const page = makePage();
        const pill = findChild(page, "playlistSidebarButton");
        const filter = findChild(page, "playlistFilterField");
        const sidebar = findChild(page, "playlistSidebar");
        verify(pill !== null && filter !== null && sidebar !== null);
        waitForPolish(page.Window.window);
        compare(sidebar.visible, true, "the playlists sidebar is the list's left edge");
        compare(Math.round(pill.mapToItem(page, 0, 0).x), Math.round(sidebar.mapToItem(page, 0, 0).x));
        compare(Math.round(sidebar.mapToItem(page, 0, 0).x), Theme.pageMargin);
        compare(Math.round(filter.mapToItem(page, 0, 0).x), Theme.pageMargin);
    }

    // ---- Two filters (#106): the sidebar's narrows playlists by name,
    // the track list's narrows its tracks, and neither touches the other.
    // Six held tracks ("Held Track 1000" on, albums "Even Side" and "Odd
    // Side") in "Held Playlist" and "Held Reversed". ----

    function makeFilterPage(extraPlaylist) {
        realAppSettings.lastPlaylistName = "";
        browseFixture.holdCues(6, true, false, "", extraPlaylist || "");
        const page = makePage();
        const controller = findChild(page, "scanController");
        const tracks = findChild(page, "trackListView");
        tryCompare(tracks, "count", 6);
        tryCompare(controller, "busy", false);
        browseFixture.releaseCues();
        tryCompare(controller, "cuesPending", false);
        const t = {page: page, controller: controller, tracks: tracks,
                   playlists: findChild(page, "playlistList"),
                   playlistFilter: findChild(page, "playlistFilterField"),
                   search: findChild(page, "searchField")};
        verify(t.playlists !== null && t.playlistFilter !== null && t.search !== null);
        tryCompare(t.playlists, "count", extraPlaylist ? 4 : 3);
        waitForRendering(page);
        return t;
    }

    // The track search opened with its icon, and grown to its full width.
    function openSearch(page) {
        const search = findChild(page, "searchField");
        if (!page.searchExpanded) {
            mouseClick(findChild(page, "searchButton"));
        }
        tryCompare(search, "width", search.openWidth);
        return search;
    }

    // Typed, key by key, the way a user fills it. The track search is
    // folded into its icon until asked for.
    function typeInto(field, text) {
        if (field.objectName === "searchField") {
            let page = field.parent;
            while (page !== null && typeof page.openSearch !== "function") {
                page = page.parent;
            }
            openSearch(page);
        }
        mouseClick(field);
        tryCompare(field, "activeFocus", true);
        for (const ch of text) {
            keyClick(ch);
        }
        compare(field.text, text);
    }

    function playlistNamesShown(list) {
        const names = [];
        for (let i = 0; i < list.count; ++i) {
            names.push(list.model[i]);
        }
        return names;
    }

    function test_thePlaylistFilterNarrowsThePlaylistsOnly() {
        const t = makeFilterPage();
        typeInto(t.playlistFilter, "reversed");
        tryCompare(t.playlists, "count", 2);
        compare(JSON.stringify(playlistNamesShown(t.playlists)), JSON.stringify(["All tracks", "Held Reversed"]));
        compare(t.search.text, "", "the track search is left alone");
        waitForRendering(t.page);
        compare(t.tracks.count, 6, "the track list is left alone");
        compare(findChild(t.page, "trackListEmptyState").visible, false);
    }

    // The playlist shown, hidden by the sidebar filter: the track list and
    // the playlist shown stay as they are, no row is current while it is
    // hidden, and clearing the filter makes its row current again (#106).
    function test_hidingTheShownPlaylistKeepsItShown() {
        const t = makeFilterPage();
        const names = playlistNamesShown(t.playlists);
        verify(names.length === 3, "All tracks and two playlists");
        const shown = names[1];
        const other = names[2];
        t.page.selectPlaylist(1, shown);
        tryCompare(t.playlists, "currentIndex", 1);
        waitForRendering(t.page);
        const tracksShown = t.tracks.count;

        typeInto(t.playlistFilter, other.slice(-4));
        tryCompare(t.playlists, "count", 2);
        compare(JSON.stringify(playlistNamesShown(t.playlists)), JSON.stringify(["All tracks", other]));
        compare(t.page.shownPlaylist, shown, "the playlist shown stays shown");
        compare(t.tracks.count, tracksShown, "and so do its tracks");
        compare(t.playlists.currentIndex, -1, "no row stands for it while it is hidden");

        t.playlistFilter.text = "";
        tryCompare(t.playlists, "count", 3);
        compare(t.playlists.currentIndex, 1, "cleared, its row is current again");
        compare(t.page.shownPlaylist, shown);
    }

    function test_theFiltersHaveNamesForScreenReaders() {
        const t = makeFilterPage();
        compare(t.playlistFilter.Accessible.name, "Filter playlists");
        compare(t.search.Accessible.name, "Search tracks");
    }

    function test_theTrackSearchNarrowsTheTracksOnly() {
        const t = makeFilterPage();
        typeInto(t.search, "1003");
        tryCompare(t.tracks, "count", 1);
        compare(t.tracks.itemAtIndex(0).title, "Held Track 1003");
        compare(t.playlistFilter.text, "", "the playlist filter is left alone");
        compare(t.playlists.count, 3, "the sidebar is left alone");

        // By album too, case aside.
        t.search.text = "";
        tryCompare(t.tracks, "count", 6);
        typeInto(t.search, "ODD side");
        tryCompare(t.tracks, "count", 3);
        for (let i = 0; i < 3; ++i) {
            compare(t.tracks.itemAtIndex(i).album, "Odd Side");
        }
        compare(t.playlists.count, 3, "the sidebar is left alone");
    }

    function test_eachClearButtonClearsItsOwnField() {
        const t = makeFilterPage();
        typeInto(t.playlistFilter, "held p");
        typeInto(t.search, "1002");
        tryCompare(t.playlists, "count", 2);
        tryCompare(t.tracks, "count", 1);

        const playlistClear = findChild(t.page, "playlistFilterClearButton");
        const searchClear = findChild(t.page, "searchClearButton");
        verify(playlistClear !== null && searchClear !== null);
        verify(playlistClear !== searchClear);
        tryCompare(playlistClear, "visible", true);
        tryCompare(searchClear, "visible", true);

        mouseClick(playlistClear);
        compare(t.playlistFilter.text, "");
        compare(t.search.text, "1002", "the playlist filter's clear leaves the search");
        tryCompare(t.playlists, "count", 3);
        compare(t.tracks.count, 1);
        tryCompare(playlistClear, "visible", false);

        typeInto(t.playlistFilter, "rev");
        tryCompare(t.playlists, "count", 2);
        mouseClick(searchClear);
        compare(t.search.text, "");
        compare(t.playlistFilter.text, "rev", "the search's clear leaves the playlist filter");
        tryCompare(t.tracks, "count", 6);
        compare(t.playlists.count, 2);
        tryCompare(searchClear, "visible", false);
    }

    // The track search is an icon in the header's second row, the one
    // with the sidebar button and Sort by, starting at the track list's
    // left edge: clicked, it grows into the field and takes the keyboard.
    function test_theTrackSearchIsAnIconUntilAskedFor() {
        const t = makeFilterPage();
        const button = findChild(t.page, "searchButton");
        verify(button !== null && button.visible);
        compare(t.search.visible, false, "folded away until asked for");
        compare(t.page.searchExpanded, false);
        // In the header's second row with the sidebar button, starting at
        // the track list's left edge (not over the sidebar).
        const pill = findChild(t.page, "playlistSidebarButton");
        const listAt = t.tracks.mapToItem(t.page, 0, 0);
        const buttonAt = button.mapToItem(t.page, 0, 0);
        const pillAt = pill.mapToItem(t.page, 0, 0);
        verify(buttonAt.y < pillAt.y + pill.height && pillAt.y < buttonAt.y + button.height,
               "in the sidebar button's row");
        compare(Math.round(buttonAt.x), Math.round(listAt.x), "at the track list's left edge");
        verify(buttonAt.y + button.height <= listAt.y, "in the header, above the list");

        mouseClick(button);
        compare(t.page.searchExpanded, true);
        compare(t.search.visible, true);
        tryCompare(t.search, "activeFocus", true);
        tryCompare(t.search, "width", t.search.openWidth);
        compare(t.search.parent, button.parent, "beside its icon");
        verify(t.search.x > button.x);
        for (const ch of "1004") {
            keyClick(ch);
        }
        compare(t.search.text, "1004", "typed straight in, with no second click");
        tryCompare(t.tracks, "count", 1);
    }

    // Left empty, the field folds back into the icon; holding text it
    // stays, wherever the keyboard goes, so a narrowed list shows why.
    function test_theTrackSearchFoldsAwayOnlyWhenEmpty() {
        const t = makeFilterPage();
        openSearch(t.page);
        tryCompare(t.search, "activeFocus", true);
        t.tracks.forceActiveFocus();
        tryCompare(t.search, "visible", false);
        compare(t.page.searchExpanded, false);

        typeInto(t.search, "1002");
        tryCompare(t.tracks, "count", 1);
        t.tracks.forceActiveFocus();
        tryCompare(t.search, "activeFocus", false);
        wait(Theme.shortTransitionDuration * 2);
        compare(t.search.visible, true, "a search in force stays in sight");
        compare(t.search.width, t.search.openWidth);
        compare(t.tracks.count, 1);

        // Text put there by anything else opens it too.
        t.search.text = "";
        tryCompare(t.search, "visible", false);
        t.search.text = "1005";
        compare(t.search.visible, true);
        tryCompare(t.tracks, "count", 1);
    }

    // Escape, or the icon again, closes the search and ends it: closed,
    // it narrows nothing.
    function test_closingTheTrackSearchEndsIt() {
        const t = makeFilterPage();
        typeInto(t.search, "1001");
        tryCompare(t.tracks, "count", 1);
        keyClick(Qt.Key_Escape);
        compare(t.search.text, "");
        tryCompare(t.search, "visible", false);
        tryCompare(t.tracks, "count", 6);

        typeInto(t.search, "1003");
        tryCompare(t.tracks, "count", 1);
        const button = findChild(t.page, "searchButton");
        compare(button.text, "Close the search");
        mouseClick(button);
        compare(t.search.text, "");
        tryCompare(t.search, "visible", false);
        tryCompare(t.tracks, "count", 6);
        compare(button.text, "Search tracks");

        // Open and empty, the icon closes it as well, and one click does
        // not open it straight back.
        mouseClick(button);
        tryCompare(t.search, "activeFocus", true);
        mouseClick(button);
        tryCompare(t.search, "visible", false);
        compare(t.page.searchExpanded, false);
    }

    // Cleared with its button, a field keeps the keyboard: the track
    // search stays open for the next thing to look for.
    function test_clearingAFieldKeepsTheKeyboardInIt() {
        const t = makeFilterPage();
        typeInto(t.search, "1002");
        const searchClear = findChild(t.page, "searchClearButton");
        tryCompare(searchClear, "visible", true);
        mouseClick(searchClear);
        compare(t.search.text, "");
        tryCompare(t.search, "activeFocus", true);
        compare(t.search.visible, true);
        compare(t.page.searchExpanded, true, "open, for the next search");
        for (const ch of "1005") {
            keyClick(ch);
        }
        compare(t.search.text, "1005");

        typeInto(t.playlistFilter, "rev");
        mouseClick(findChild(t.page, "playlistFilterClearButton"));
        compare(t.playlistFilter.text, "");
        tryCompare(t.playlistFilter, "activeFocus", true);
    }

    function test_anEmptyFilterResultSaysSo() {
        const t = makeFilterPage();
        const playlistsEmpty = findChild(t.page, "playlistFilterEmptyState");
        const tracksEmpty = findChild(t.page, "trackListEmptyState");
        verify(playlistsEmpty !== null && tracksEmpty !== null);
        compare(playlistsEmpty.visible, false);
        compare(tracksEmpty.visible, false);

        typeInto(t.playlistFilter, "nothing like it");
        tryCompare(playlistsEmpty, "visible", true);
        compare(playlistsEmpty.text, "No playlists match.");
        compare(tracksEmpty.visible, false, "the track list still has its tracks");
        // In the sidebar, under "All tracks", which every filter keeps.
        const allTracksRow = t.playlists.itemAtIndex(0);
        verify(allTracksRow !== null);
        const cardTop = playlistsEmpty.mapToItem(t.page, 0, 0);
        verify(cardTop.y >= allTracksRow.mapToItem(t.page, 0, allTracksRow.height).y,
               "below the All tracks row: " + cardTop.y);
        const sidebar = findChild(t.page, "playlistSidebar");
        const sidebarLeft = sidebar.mapToItem(t.page, 0, 0).x;
        verify(cardTop.x >= sidebarLeft && cardTop.x + playlistsEmpty.width <= sidebarLeft + sidebar.width,
               "inside the sidebar");

        t.playlistFilter.text = "";
        tryCompare(playlistsEmpty, "visible", false);

        typeInto(t.search, "nothing like it");
        tryCompare(t.tracks, "count", 0);
        tryCompare(tracksEmpty, "visible", true);
        compare(tracksEmpty.text, "No tracks match.");
        compare(playlistsEmpty.visible, false, "the sidebar still has its playlists");

        t.page.selectPlaylist(1, "Held Playlist", false);
        tryCompare(t.page, "shownPlaylist", "Held Playlist");
        tryCompare(tracksEmpty, "text", "No tracks in this playlist match.");
        compare(tracksEmpty.visible, true);
    }

    // The playlist filter stands over the sidebar it filters; the track
    // search stands in the header's second row, starting at the track
    // list's left edge, over the list it narrows.
    function test_eachFilterSitsWithItsOwnList() {
        const t = makeFilterPage();
        openSearch(t.page);
        waitForPolish(t.page.Window.window);
        const sidebar = findChild(t.page, "playlistSidebar");
        const sidebarLeft = sidebar.mapToItem(t.page, 0, 0).x;
        const filterAt = t.playlistFilter.mapToItem(t.page, 0, 0);
        const searchAt = t.search.mapToItem(t.page, 0, 0);
        verify(t.playlistFilter.width > 0 && t.search.width > 0);

        verify(filterAt.x >= sidebarLeft && filterAt.x + t.playlistFilter.width <= sidebarLeft + sidebar.width,
               "the playlist filter within the sidebar: " + filterAt.x + " in " + sidebarLeft + ".." + (sidebarLeft + sidebar.width));
        verify(filterAt.y + t.playlistFilter.height <= t.playlists.mapToItem(t.page, 0, 0).y + 1, "over the playlists");

        const column = t.tracks.parent;
        const columnAt = column.mapToItem(t.page, 0, 0);
        const button = findChild(t.page, "searchButton");
        const buttonAt = button.mapToItem(t.page, 0, 0);
        compare(Math.round(buttonAt.x), Math.round(columnAt.x), "at the list's left edge");
        verify(searchAt.x >= columnAt.x && searchAt.x + t.search.width <= columnAt.x + column.width,
               "the search within the track list's column: " + searchAt.x + " in " + columnAt.x + ".." + (columnAt.x + column.width));
        const pill = findChild(t.page, "playlistSidebarButton");
        const pillAt = pill.mapToItem(t.page, 0, 0);
        verify(buttonAt.y < pillAt.y + pill.height && pillAt.y < buttonAt.y + button.height,
               "in the sidebar button's row");
        const listTop = t.tracks.mapToItem(t.page, 0, 0).y;
        verify(searchAt.y + t.search.height <= listTop + 1,
               "in the header, above the list: " + (searchAt.y + t.search.height) + " above " + listTop);
        compare(t.playlistFilter.height, t.search.height);
    }

    // The search button stays in the header's second row and follows the
    // track list, not the sidebar: open, its x in window coordinates is
    // the track list's x; resized by the sidebar's handle, it follows;
    // closed, it sits in the same row right after the sidebar button
    // (#106).
    function test_theSearchButtonSitsWithTheTrackListAcrossTheSidebar() {
        const t = makeFilterPage();
        openSearch(t.page);
        const window = t.page.Window.window;
        const scene = window.contentItem;
        waitForPolish(window);
        const button = findChild(t.page, "searchButton");
        const sidebar = findChild(t.page, "playlistSidebar");
        const pill = findChild(t.page, "playlistSidebarButton");
        verify(button !== null && sidebar !== null && pill !== null);

        // Open: at the track list's x in window coordinates, right of the
        // sidebar's pane (its width plus the split handle).
        compare(Math.round(button.mapToItem(scene, 0, 0).x), Math.round(t.tracks.mapToItem(scene, 0, 0).x));
        verify(button.mapToItem(scene, 0, 0).x >= sidebar.mapToItem(scene, 0, 0).x + sidebar.width,
               "right of the sidebar: " + button.mapToItem(scene, 0, 0).x + " vs "
               + (sidebar.mapToItem(scene, 0, 0).x + sidebar.width));
        const buttonAtOpen = button.mapToItem(scene, 0, 0);
        const pillAtOpen = pill.mapToItem(scene, 0, 0);
        verify(buttonAtOpen.y < pillAtOpen.y + pill.height && pillAtOpen.y < buttonAtOpen.y + button.height,
               "in the sidebar button's row");

        // Resized by its handle, the search follows the list.
        const handle = findChild(t.page, "splitHandle");
        verify(handle !== null, "the split handle between the panes");
        mousePress(handle, handle.width / 2, handle.height / 2);
        mouseMove(handle, handle.width / 2 + 80, handle.height / 2, 20);
        mouseRelease(handle, handle.width / 2 + 80, handle.height / 2);
        waitForPolish(window);
        waitForRendering(t.page);
        verify(sidebar.width > 240, "the sidebar actually grew: " + sidebar.width);
        compare(Math.round(button.mapToItem(scene, 0, 0).x), Math.round(t.tracks.mapToItem(scene, 0, 0).x),
                "after a resize, still at the list's x");

        // Closed: the list starts at the page's left line, where the
        // sidebar button is, and the search button sits right after it,
        // in the same row.
        t.page.playlistSidebarOpen = false;
        waitForPolish(window);
        waitForRendering(t.page);
        compare(sidebar.visible, false);
        const buttonAt = button.mapToItem(scene, 0, 0);
        const pillAt = pill.mapToItem(scene, 0, 0);
        verify(buttonAt.y < pillAt.y + pill.height && pillAt.y < buttonAt.y + button.height,
               "in the sidebar button's row");
        // Within a pixel: the sidebar button's width is fractional under
        // the Mac's fonts (95.2 px), and the layout puts the next item
        // after that width rounded up to whole pixels, where this sum
        // rounds the fraction away (16 + 95.2 + 12 = 123.2, the button at
        // 124). The same place with the other rounding, not another one.
        const afterPill = pillAt.x + pill.width + button.parent.spacing;
        verify(Math.abs(buttonAt.x - afterPill) <= 1,
               "right after the sidebar button: " + buttonAt.x + " vs " + afterPill);

        // Open again, back at the list's x.
        t.page.playlistSidebarOpen = true;
        waitForPolish(window);
        waitForRendering(t.page);
        compare(Math.round(button.mapToItem(scene, 0, 0).x), Math.round(t.tracks.mapToItem(scene, 0, 0).x));
    }

    // A playlist named wider than the sidebar pane: the sidebar button's
    // label elides and the button never outgrows the pane, so the search
    // button still starts at the track list's left edge; closed, the full
    // label shows again (#106).
    function test_theSearchButtonSitsWithTheTrackListForALongPlaylistName() {
        const longName = "Warehouse Sessions After The Very Long Closing Set";
        const t = makeFilterPage(longName);
        const index = t.controller.playlistNames.indexOf(longName);
        verify(index >= 0, "the long-named playlist is listed");
        t.page.selectPlaylist(index + 1, longName, false);
        waitForRendering(t.page);
        compare(t.page.currentPlaylistLabel, longName);
        const window = t.page.Window.window;
        const scene = window.contentItem;
        waitForPolish(window);
        const button = findChild(t.page, "searchButton");
        const pill = findChild(t.page, "playlistSidebarButton");
        const sidebar = findChild(t.page, "playlistSidebar");
        verify(button !== null && pill !== null && sidebar !== null);

        // Open: the sidebar button is capped to the pane -- its label
        // elided -- and the search button sits at the track list's x in
        // window coordinates, right of the sidebar's pane.
        verify(pill.width < pill.implicitWidth,
               "the long label is elided: " + pill.width + " < " + pill.implicitWidth);
        compare(Math.round(button.mapToItem(scene, 0, 0).x), Math.round(t.tracks.mapToItem(scene, 0, 0).x));
        verify(button.mapToItem(scene, 0, 0).x >= sidebar.mapToItem(scene, 0, 0).x + sidebar.width,
               "right of the sidebar: " + button.mapToItem(scene, 0, 0).x + " vs "
               + (sidebar.mapToItem(scene, 0, 0).x + sidebar.width));

        // Closed: the sidebar button shows its full label again, and the
        // search button sits right after it, in the same row.
        t.page.playlistSidebarOpen = false;
        waitForPolish(window);
        waitForRendering(t.page);
        compare(sidebar.visible, false);
        verify(pill.width >= pill.implicitWidth - 0.5, "closed, the full label shows: "
               + pill.width + " vs " + pill.implicitWidth);
        const buttonAt = button.mapToItem(scene, 0, 0);
        const pillAt = pill.mapToItem(scene, 0, 0);
        verify(buttonAt.y < pillAt.y + pill.height && pillAt.y < buttonAt.y + button.height,
               "in the sidebar button's row");
        // Within a pixel: the sidebar button's width is fractional under
        // the Mac's fonts (95.2 px), and the layout puts the next item
        // after that width rounded up to whole pixels, where this sum
        // rounds the fraction away (16 + 95.2 + 12 = 123.2, the button at
        // 124). The same place with the other rounding, not another one.
        const afterPill = pillAt.x + pill.width + button.parent.spacing;
        verify(Math.abs(buttonAt.x - afterPill) <= 1,
               "right after the sidebar button: " + buttonAt.x + " vs " + afterPill);
    }

    // Tab runs along the header's second row: from the sidebar button to
    // the search button to Sort by (#106).
    function test_theTabOrderRunsAlongTheHeaderRow() {
        const t = makeFilterPage();
        const pill = findChild(t.page, "playlistSidebarButton");
        const button = findChild(t.page, "searchButton");
        const combo = findChild(t.page, "sortCombo");
        pill.forceActiveFocus();
        tryCompare(pill, "activeFocus", true);
        keyClick(Qt.Key_Tab);
        verify(button.activeFocus, "Tab from the sidebar button goes to the search button");
        keyClick(Qt.Key_Tab);
        verify(combo.activeFocus, "Tab from the search button goes to Sort by");
    }

    // The pane is where the playing track is shown. A track played from
    // the list with the pane shut, or turned to another track, used to
    // play with nothing to show for it.
    function test_playingARowTurnsTheDetailsPaneToIt() {
        var page = makePage();
        var pane = findChild(page, "trackDetailPanel");
        compare(page.trackPanelOpen, false);
        var row = {sourceId: "17", title: "Played From The List", artist: "Someone", filePath: "/nonexistent/a.mp3",
                   artworkPath: "", cues: [], durationSeconds: 300, playlistNames: [], streamingSource: "",
                   rating: -1, bpm: 124, key: "8A", bitrate: 0, playCount: 0, comment: "", album: ""};
        page.playRow(row);
        compare(page.trackPanelOpen, true, "the pane opens");
        compare(pane.trackSourceId, "17", "on the track that was played");
        compare(realPlayback.currentSourceId, "17");
        compare(pane.isLoadedTrack, true, "so the pane knows it is showing the loaded track");
        realPlayback.stop();
    }

    // The player bar's "details" button: the pane on the track that is
    // playing, wherever it was turned to or shut.
    function test_thePlayerBarsDetailsButtonOpensThePaneOnThePlayingTrack() {
        const page = makePage();
        const pane = findChild(page, "trackDetailPanel");
        const row = {sourceId: "17", title: "Played From The List", artist: "Someone", filePath: "/nonexistent/a.mp3",
                     artworkPath: "", cues: [], durationSeconds: 300, playlistNames: [], streamingSource: "",
                     rating: -1, bpm: 124, key: "8A", bitrate: 0, playCount: 0, comment: "", album: ""};
        compare(page.canShowPlayingTrackDetails(), false, "nothing is playing");
        page.playRow(row);
        page.trackPanelOpen = false;
        compare(page.canShowPlayingTrackDetails(), true, "asked without opening anything");
        compare(page.trackPanelOpen, false);
        compare(page.showPlayingTrackDetails(), true);
        compare(page.trackPanelOpen, true, "the pane opens");
        compare(pane.trackSourceId, "17", "on the playing track");
        // A recording is no track of a library: no details to show.
        realPlayback.loadFile("rekordbox", page.currentPath(), "/nonexistent/rec.wav", "Rec", "Own Recordings");
        page.trackPanelOpen = false;
        compare(page.canShowPlayingTrackDetails(), false, "a recording has none");
        realPlayback.stop();
        compare(page.showPlayingTrackDetails(), false, "nothing playing, nothing to show");
    }

    // A track dropped on Matching becomes its Source, as the edit button
    // of its row makes it.
    function test_aTrackDroppedOnMatchingBecomesTheSource() {
        const page = makePage();
        page.matchingPanelOpen = true;
        const matching = findChild(page, "matchingPage");
        verify(matching !== null);
        matching.anchorDropped({sourceId: "786", title: "Discotech", artist: "Huntemann", key: "8A", bpm: 138,
                                artworkPath: "", fallbackArtworkPath: "", playlistNames: ["Peak"]});
        compare(page.anchorSourceId, "786");
        compare(page.anchorTitle, "Discotech");
        compare(page.anchorArtist, "Huntemann");
        compare(page.anchorBpm, 138);
        compare(JSON.stringify(page.anchorPlaylistNames), JSON.stringify(["Peak"]));
        compare(page.matchingPanelOpen, true);
    }

    // Another library chosen closes the details pane and Matching: they
    // show a row of the list they were opened from, and its id is another
    // track in the library now listed (Engine's 786 is "1985" in that
    // stick's export.pdb, and the pane's waveform opened it as the track
    // shown, Sebastian's screenshot of 2026-11-24).
    function test_anotherLibraryClosesThePanesOfTheOldOne() {
        const page = makePage();
        compare(page.format, "rekordbox");
        const row = {sourceId: "786", title: "Discotech", artist: "Huntemann", filePath: "/nonexistent/a.m4a",
                     artworkPath: "", cues: [], durationSeconds: 346, playlistNames: [], streamingSource: "",
                     rating: -1, bpm: 138, key: "8A", bitrate: 0, playCount: 0, comment: "", album: ""};
        findChild(page, "trackDetailPanel").showFor(row);
        page.trackPanelOpen = true;
        page.anchorSourceId = "786";
        page.matchingPanelOpen = true;
        compare(page.trackPanelOpen, true);
        page.format = "engine";
        compare(page.trackPanelOpen, false, "the details pane closes");
        compare(page.matchingPanelOpen, false, "and Matching");
        compare(page.anchorSourceId, "", "with no anchor kept from the other library");
    }

    // ---- Browse in two phases, against a held catalog cache
    // (browseFixture): the rekordbox list is up at once and its cue pass
    // waits until the test lets it go. ----

    Component {
        id: controllerComponent
        ScanController {}
    }

    // Browse remembers the playlist picked (lastPlaylistName), and every
    // page with a playlist picker opens on it, Sync included: a name left
    // behind here scoped tst_SyncPage, which runs after this file in the
    // same process, to a playlist none of its rows are in.
    property string lastPlaylistBefore: ""
    function init() {
        lastPlaylistBefore = realAppSettings.lastPlaylistName;
        // Neither is allowed on the terminal: the Compact row's title cap
        // bound to its own layout's width, and the Add to entries made
        // under a Menu, which is no Item.
        failOnWarning(/recursive rearrange/);
        failOnWarning(/not placed in the graphics scene/);
    }

    function cleanup() {
        cleanupLeftOvers();
        SystemFontMetrics.generalPointSizeOverride = 0;
        realAppSettings.lastPlaylistName = lastPlaylistBefore;
        // The Plays column is off by default; a test that showed it puts
        // the setting back.
        realAppSettings.showPlayCount = false;
        realAppSettings.trackRowSize = 2;
        realAppSettings.experimentalFeaturesEnabled = false;
        rowStripHooks.reset(realPlayback);
        browseFixture.restore();
        // The pointer off every page's rows. QtTest leaves it where the
        // last case put it, and the next case's page is built under it:
        // a sidebar row there is hovered, its summary opens after the
        // delay beside it, over the track list's covers, and takes the
        // next case's click on a cover (test_aDraggableRowStillClicks
        // after test_aDeletedPlaylistTakesNoDropANewOneDoes, whose drops
        // end on the sidebar). The clicks QtTest sends elsewhere move no
        // pointer, so nothing unhovers the row.
        mouseMove(testCase, testCase.width - 1, testCase.height - 1);
    }

    function makeHeldPage(trackCount) {
        browseFixture.holdCues(trackCount);
        const page = makePage();
        // The list's full width, so every column is there to look at.
        page.playlistSidebarOpen = false;
        const controller = findChild(page, "scanController");
        verify(controller !== null);
        const list = findChild(page, "trackListView");
        tryCompare(list, "count", trackCount);
        tryCompare(controller, "busy", false);
        tryVerify(() => browseFixture.cuePassWaiting(), 5000, "the cue pass is running, held");
        waitForRendering(page);
        return {page: page, controller: controller, list: list};
    }

    // The pill above the sidebar names the playlist shown: a stick's, a
    // new one staged to be created, a renamed one by its new name, and
    // "All tracks" for the whole library.
    function test_theSidebarPillNamesThePlaylistShown() {
        realAppSettings.experimentalFeaturesEnabled = false;
        const t = makeHeldPage(3);
        const fake = createTemporaryObject(fakePlaylistEditComponent, testCase);
        t.page.playlistEditController = fake;
        const pill = findChild(t.page, "playlistSidebarButton");
        t.page.selectPlaylist(0, "");
        compare(pill.text, "All tracks");
        t.page.selectPlaylist(1, "Held Playlist");
        compare(pill.text, "Held Playlist");
        fake.newPlaylists = ["Fresh"];
        t.page.selectPlaylist(-1, "Fresh");
        compare(pill.text, "Fresh", "a new playlist, not among the scan's names");
        t.page.selectPlaylist(1, "Held Playlist");
        fake.pendingRenames = {"Held Playlist": "Held Renamed"};
        compare(pill.text, "Held Renamed", "a renamed one by its new name");
        fake.pendingRenames = {};
        compare(pill.text, "Held Playlist");
        browseFixture.releaseCues();
        cleanupExperimental();
    }

    // A rename staged while the page shows the playlist: the sidebar lists
    // the new name, still picked, the list still the playlist's tracks and
    // the rows naming it anew; taken back, the old name, still picked.
    // From the controller's renames alone: nothing is scanned again.
    function test_thePlaylistShownStaysShownAcrossARenameAndItsTakeBack() {
        realAppSettings.experimentalFeaturesEnabled = false;
        const t = makeHeldPage(3);
        const fake = createTemporaryObject(fakePlaylistEditComponent, testCase);
        t.page.playlistEditController = fake;
        t.page.selectPlaylist(1, "Held Playlist");
        compare(t.page.shownPlaylist, "Held Playlist");
        fake.pendingRenames = {"Held Playlist": "Held Renamed"};
        compare(JSON.stringify(t.controller.playlistNames), JSON.stringify(["Held Renamed"]));
        compare(t.page.shownPlaylist, "Held Renamed", "still the one shown, under its new name");
        compare(t.page.selectedPlaylistIndex, 1);
        compare(t.list.count, 3, "its tracks");
        compare(t.controller.playlistTrackCounts["Held Renamed"], 3);
        verify(t.controller.tracks.trackAt(0).playlistNames.indexOf("Held Renamed") >= 0);
        fake.pendingRenames = {};
        compare(JSON.stringify(t.controller.playlistNames), JSON.stringify(["Held Playlist"]));
        compare(t.page.shownPlaylist, "Held Playlist", "taken back: the old name, still shown");
        compare(t.list.count, 3);
        browseFixture.releaseCues();
        cleanupExperimental();
    }

    // Nothing under the list: the "N tracks" line repeated what the
    // playlist sidebar says, and the rows need the room.
    function test_theListReachesTheBottomOfThePage() {
        const held = makeHeldPage(3);
        const bottom = held.list.mapToItem(held.page, 0, held.list.height).y;
        verify(held.page.height - bottom <= 1, "list ends at " + bottom + " of " + held.page.height);
        browseFixture.releaseCues();
    }

    // A track row shades under its title, as a playlist row does.
    function test_aTrackRowShadesUnderItsTitle() {
        const held = makeHeldPage(3);
        const row = held.list.itemAtIndex(1);
        const shade = findChild(row, "rowHoverShade");
        const cell = findChild(row, "rowCell_title");
        verify(shade !== null && cell !== null);
        verify(!shade.hovered);
        mouseMove(cell, 4, cell.height / 2);
        tryVerify(() => shade.hovered, 1000, "shaded under the title");
        tryCompare(shade, "opacity", 1, 2000);
        mouseMove(held.page, 2, 2);
        tryVerify(() => !shade.hovered, 1000, "and not once the pointer has gone");
        browseFixture.releaseCues();
    }

    function saveScreenshot(item, name) {
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(item).save(screenshotDir + "/" + name + ".png");
        }
    }

    // The list before its cues, and the same rows after: the delegates,
    // the scroll position and the current row all survive the cues
    // landing, because they land as an update, not a new list.
    function test_theListShowsBeforeItsCuesAndUpdatesInPlace() {
        const held = makeHeldPage(60);
        const list = held.list;
        compare(held.controller.cuesPending, true);
        compare(findChild(held.page, "cuesPendingNote").visible, true, "the header says the cues are on their way");
        compare(held.controller.busy, false, "no busy overlay over the list while the cues are read");

        list.positionViewAtIndex(20, ListView.Beginning);
        list.currentIndex = 22;
        waitForRendering(held.page);
        const contentY = list.contentY;
        verify(contentY > 0, "scrolled");
        const row = list.itemAtIndex(22);
        verify(row !== null);
        compare(row.title, "Held Track 1022");
        const cueLabel = findChild(row, "cueCountLabel");
        compare(cueLabel.visible, true);
        compare(cueLabel.text, "", "an unknown cue count is empty, not 0");
        saveScreenshot(held.page, "browse-cues-pending");

        const resets = createTemporaryObject(signalSpyComponent, testCase,
                                             {target: held.controller.tracks, signalName: "modelReset"});
        const published = createTemporaryObject(signalSpyComponent, testCase,
                                                {target: held.controller, signalName: "tracksPublished"});
        browseFixture.releaseCues();
        tryCompare(held.controller, "cuesPending", false);
        compare(published.count, 1);
        compare(published.signalArguments[0][0], true, "published as the cues landing");

        compare(resets.count, 0, "no list reset");
        compare(list.itemAtIndex(22), row, "the same row object");
        compare(list.contentY, contentY, "the same scroll position");
        compare(list.currentIndex, 22, "the current row kept");
        compare(cueLabel.text, "2", "the row's cue count, where it stands");
        compare(findChild(held.page, "cuesPendingNote").visible, false);
        compare(browseFixture.cuePasses(), 1, "one cue pass");
        waitForRendering(held.page);
        saveScreenshot(held.page, "browse-cues-settled");
    }

    // ---- Dragging a track to a playlist (made with Experimental off) ----

    // Browse on six held tracks with files, in "Held Playlist" and "Held
    // Reversed", with the stand-in playlist controller.
    function makeDragPage(withFiles, trackCount) {
        const rows = trackCount === undefined ? 6 : trackCount;
        browseFixture.holdCues(rows, true, withFiles !== false);
        realAppSettings.experimentalFeaturesEnabled = false;
        const page = makePage();
        page.playlistEditController = createTemporaryObject(fakePlaylistEditComponent, testCase);
        const controller = findChild(page, "scanController");
        const list = findChild(page, "trackListView");
        tryCompare(list, "count", rows);
        tryCompare(controller, "busy", false);
        browseFixture.releaseCues();
        tryCompare(controller, "cuesPending", false);
        waitForRendering(page);
        return {page: page, controller: controller, list: list, fake: page.playlistEditController,
                sidebar: findChild(page, "playlistList"), card: findChild(page, "trackDragItem")};
    }

    // A choice on the drag card, once its buttons are laid out. The test
    // waits for the buttons to stand side by side: a RowLayout places them
    // in its polish step, before the first shown frame, and a click sooner
    // than that lands on whichever button is on top. The app has no such
    // gap for a user to hit.
    function clickDropChoice(t, button) {
        const row = findChild(t.card, "dropChoices");
        verify(waitForPolish(row), "the card's buttons are laid out");
        verify(button.visible, button.objectName + " is offered");
        tryVerify(() => {
            const shown = [];
            for (let i = 0; i < row.children.length; ++i) {
                if (row.children[i].visible) {
                    shown.push(row.children[i]);
                }
            }
            for (let i = 0; i < shown.length; ++i) {
                if (shown[i].width <= 0) {
                    return false;
                }
                for (let j = i + 1; j < shown.length; ++j) {
                    if (shown[i].x < shown[j].x + shown[j].width && shown[j].x < shown[i].x + shown[i].width) {
                        return false;
                    }
                }
            }
            return true;
        }, 3000, "the card's buttons stand apart");
        mouseClick(button);
    }

    // The track list's delegate at `index`, once it exists and has a size:
    // a ListView makes its delegates a polish after the model fills, which a
    // slow machine can stretch. A press on null is a TypeError.
    function trackRow(t, index) {
        tryVerify(() => {
            const item = t.list.itemAtIndex(index);
            return item !== null && item !== undefined && item.width > 0 && item.height > 0;
        }, 5000, "the track list has a laid out row " + index);
        return t.list.itemAtIndex(index);
    }

    // The sidebar's row for a playlist, a new one included, once it exists.
    function findPlaylistRow(t, name) {
        let found = null;
        function walk(item) {
            if (found !== null) {
                return;
            }
            if (item.acceptsTrackDrop !== undefined && item.name === name) {
                found = item;
                return;
            }
            for (let i = 0; i < item.children.length; ++i) {
                walk(item.children[i]);
            }
        }
        walk(t.sidebar.contentItem);
        return found;
    }
    function playlistRow(t, name) {
        tryVerify(() => {
            const item = findPlaylistRow(t, name);
            return item !== null && item.width > 0 && item.height > 0;
        }, 5000, "a laid out sidebar row for " + name);
        return findPlaylistRow(t, name);
    }

    // A press held on a row shows the closed hand before anything moves,
    // so the track is known to be one that can be picked up; a click
    // (shorter) and a release do not.
    function test_aHeldPressShowsTheClosedHand() {
        const t = makeDragPage();
        const row = trackRow(t, 1);
        const area = findChild(row, "rowMouseArea");
        verify(area !== null);
        compare(area.cursorShape, Qt.ArrowCursor);
        const at = grabPoint(row);
        mousePress(row, at.x, at.y);
        compare(area.cursorShape, Qt.ArrowCursor, "not at the press");
        tryCompare(area, "held", true, 2000);
        compare(area.cursorShape, Qt.ClosedHandCursor, "held: the closed hand");
        mouseRelease(row, at.x, at.y);
        compare(area.held, false);
        compare(area.cursorShape, Qt.ArrowCursor, "let go");
        cleanupExperimental();
    }

    // The sidebar marks the playlist Browse opens on (the one remembered
    // from last time), not the first row: the rows follow the playlist
    // shown, whatever the list's own current index does when its model is
    // rebuilt by a scan.
    function test_theSidebarMarksTheRememberedPlaylistOnOpen() {
        realAppSettings.lastPlaylistName = "Held Playlist";
        const t = makeDragPage();
        tryCompare(t.page, "shownPlaylist", "Held Playlist");
        compare(playlistRow(t, "Held Playlist").isCurrent, true, "the remembered playlist is marked");
        compare(playlistRow(t, "All tracks").isCurrent, false, "and the first row is not");
        t.page.selectPlaylist(0, "");
        compare(playlistRow(t, "All tracks").isCurrent, true);
        compare(playlistRow(t, "Held Playlist").isCurrent, false);
        cleanupExperimental();
    }

    // A playlist staged to be created, right under "All tracks", shows it
    // takes the drop like any other row: the accent outline while the
    // track hovers it, and the card says what the drop does.
    function test_aNewPlaylistShowsItTakesTheDrop() {
        const t = makeDragPage();
        t.fake.newPlaylists = ["Fresh"];
        const target = playlistRow(t, "Fresh");
        const row = trackRow(t, 1);
        dragOnto(row, target);
        tryCompare(target, "dropTarget", true, 3000, "the new playlist wears the outline");
        tryCompare(findChild(t.card, "dragHint"), "text", "Drop to add to \"Fresh\"");
        mouseRelease(row, grabPoint(row).x, grabPoint(row).y);
        tryCompare(t.card, "confirming", true);
        keyClick(Qt.Key_Escape);
        tryCompare(t.card, "confirming", false);
        cleanupExperimental();
    }

    // The playlist shown takes a drop unless the dragged track is in it
    // already (a Browse row of it): a track from elsewhere (a Matching
    // result found while looking at it) lands in it like in any other.
    function test_aPlaylistTakesADropUnlessTheTrackIsInIt() {
        const t = makeDragPage();
        t.page.selectPlaylist(1, "Held Playlist");
        compare(t.page.shownPlaylist, "Held Playlist");
        t.sidebar.droppedTrackPlaylists = ["Held Reversed"];
        compare(playlistRow(t, "Held Playlist").acceptsTrackDrop, true, "shown, but the track is not in it");
        compare(playlistRow(t, "Held Reversed").acceptsTrackDrop, true, "not shown: a target as ever");
        t.sidebar.droppedTrackPlaylists = ["Held Playlist", "Held Reversed"];
        compare(playlistRow(t, "Held Playlist").acceptsTrackDrop, false, "shown, and the track is in it");
        compare(playlistRow(t, "Held Reversed").acceptsTrackDrop, true);
        cleanupExperimental();
    }

    // Where a press on a track row lands: on the title column, clear of
    // the cover (which plays) and the key badge (which opens the wheel).
    function grabPoint(row) {
        return Qt.point(Theme.iconSizeNormal + 3 * Theme.rowSpacing, row.height / 2);
    }

    // Presses on `row`, moves past the drag threshold and then onto the
    // middle of `target`, in steps, and leaves the button down. A DropArea
    // hears of a drag only from a move after it started, so every step is
    // its own move.
    function dragOnto(row, target) {
        const start = grabPoint(row);
        mousePress(row, start.x, start.y, Qt.LeftButton);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(row, start.x - 6 * i, start.y + 2 * i, 0, Qt.LeftButton);
        }
        moveOnto(row, target);
    }
    function moveOnto(row, target) {
        const p = target.mapToItem(row, target.width / 2, target.height / 2);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(row, p.x + (4 - i) * 12, p.y + (4 - i) * 6, 0, Qt.LeftButton);
        }
        mouseMove(row, p.x + 1, p.y, 0, Qt.LeftButton);
        return p;
    }
    function dropOnto(row, target) {
        const p = target.mapToItem(row, target.width / 2, target.height / 2);
        mouseRelease(row, p.x + 1, p.y, Qt.LeftButton);
    }

    // A playlist row is a drop target while a track is dragged: its
    // summary stays shut however long the drag hovers it, and while the
    // card asks what the drop should do.
    function test_noSummaryWhileATrackIsDraggedOverAPlaylist() {
        const t = makeDragPage();
        t.sidebar.summaryDelay = 300;
        const row = trackRow(t, 0);
        const target = playlistRow(t, "Held Playlist");
        dragOnto(row, target);
        tryCompare(target, "dropTarget", true);
        compare(t.page.dragging, true);
        // Still over the row, a little moving, well past the delay.
        for (let i = 0; i < 6; ++i) {
            moveOnto(row, target);
            wait(150);
        }
        compare(t.sidebar.summaryShown, false, "no summary while dragging");
        // The drag holds the pointer, so the row hears no hover from it
        // today; switched off as well, it stays shut should that change.
        compare(t.sidebar.summariesEnabled, false, "summaries off while dragging");
        dropOnto(row, target);
        compare(t.card.confirming, true);
        wait(900);
        compare(t.sidebar.summaryShown, false, "nor while the card asks");
        t.card.close();
        tryCompare(t.card, "confirming", false);
        // Hover is the summary's again once the drag is over.
        const other = playlistRow(t, "Held Reversed");
        mouseMove(other, other.width / 2, other.height / 2);
        tryVerify(() => t.sidebar.summaryShown, 3000, "a summary after the drag");
        mouseMove(t.page, 2, 2);
        cleanupExperimental();
    }

    // ---- A playlist's thumbnail in the sidebar ----

    // Browse on the held library, its sidebar open.
    function makeThumbnailPage(artwork) {
        browseFixture.holdCues(6, true, false, artwork || "");
        const page = makePage();
        const controller = findChild(page, "scanController");
        tryCompare(findChild(page, "trackListView"), "count", 6);
        tryCompare(controller, "busy", false);
        browseFixture.releaseCues();
        tryCompare(controller, "cuesPending", false);
        waitForRendering(page);
        return {page: page, controller: controller, sidebar: findChild(page, "playlistList")};
    }

    // Each sidebar row shows its playlist's thumbnail, composed by the
    // playlist-thumb provider from the playlist's covers: the id is the
    // covers themselves, the image comes back drawn in them. A stick
    // whose covers changed asks for another image.
    function test_aPlaylistRowShowsItsThumbnail() {
        const t = makeThumbnailPage();
        const row = playlistRow(t, "Held Playlist");
        const tile = findChild(row, "playlistThumbnailTile");
        compare(tile.visible, true);
        compare(Math.round(tile.width), Math.round(Theme.scaled(18)));
        const image = findChild(row, "playlistThumbnail");
        verify(image.source.toString().startsWith("image://playlist-thumb/"), "the provider's");
        compare(t.controller.playlistThumbnails["Held Playlist"], image.source.toString());
        compare(t.controller.playlistThumbnails[""], image.source.toString(), "and All tracks has the same");
        compare(findChild(playlistRow(t, "All tracks"), "playlistThumbnail").source.toString(), image.source.toString());
        tryCompare(image, "status", Image.Ready, 5000);
        compare(image.sourceSize.width, Math.ceil(image.width * Screen.devicePixelRatio), "composed at the pixels drawn");
        // Drawn in the cover's colour (presentArtwork is 200, 40, 40).
        waitForRendering(row);
        const ground = testCase.Window.contentItem;
        const at = image.mapToItem(ground, image.width / 2, image.height / 2);
        const grab = grabImage(ground);
        const scale = grab.width / ground.width;
        const pixel = grab.pixel(Math.round(at.x * scale), Math.round(at.y * scale));
        verify(Math.abs(pixel.r - 200 / 255) < 0.05 && Math.abs(pixel.g - 40 / 255) < 0.05,
               "the cover's colour in the middle: " + pixel);
        saveScreenshot(t.sidebar, "browse-sidebar-thumbnails");

        // The same playlist with another cover: another id, another image.
        const otherUrl = browseFixture.colouredArtworkUrl("#2050c0");
        const t2 = makeThumbnailPage(decodeURIComponent(otherUrl.replace(/^file:\/\//, "")));
        const image2 = findChild(playlistRow(t2, "Held Playlist"), "playlistThumbnail");
        verify(image2.source.toString() !== image.source.toString(), "a changed cover, a new key");
        tryCompare(image2, "status", Image.Ready, 5000);
    }

    // Four covers of their own, real JPEGs in folders as a stick has them:
    // each comes back in its quarter of the row's thumbnail, through the
    // engine's own image request. One cover alone did not show the
    // trouble: a stick's playlists, with four, came back clear.
    function test_aPlaylistOfFourCoversShowsAllFour() {
        const t = makeThumbnailPage("distinct");
        const row = playlistRow(t, "Held Playlist");
        const image = findChild(row, "playlistThumbnail");
        verify(image.source.toString().length > 0, "a source");
        tryCompare(image, "status", Image.Ready, 5000);
        waitForRendering(row);
        const ground = testCase.Window.contentItem;
        const grab = grabImage(ground);
        const scale = grab.width / ground.width;
        // Held Playlist holds the tracks in scan order: covers 0 to 3.
        const quarters = [[0.25, 0.25], [0.75, 0.25], [0.25, 0.75], [0.75, 0.75]];
        for (let i = 0; i < 4; ++i) {
            const at = image.mapToItem(ground, image.width * quarters[i][0], image.height * quarters[i][1]);
            const got = grab.pixel(Math.round(at.x * scale), Math.round(at.y * scale));
            const want = Qt.color(browseFixture.distinctArtworkColour(i));
            verify(Math.abs(got.r - want.r) < 0.08 && Math.abs(got.g - want.g) < 0.08 && Math.abs(got.b - want.b) < 0.08,
                   "cover " + i + " in its quarter: got " + got + ", want " + want);
        }
        // Held Reversed holds them the other way round: its own four.
        const reversed = findChild(playlistRow(t, "Held Reversed"), "playlistThumbnail");
        verify(reversed.source.toString() !== image.source.toString(), "another playlist order, another image");
    }

    // A playlist with no covers shows the neutral tile, the track glyph
    // on the ground tone, and asks the provider for nothing.
    function test_aPlaylistWithoutCoversShowsTheNeutralTile() {
        const t = makeThumbnailPage("none");
        const row = playlistRow(t, "Held Playlist");
        compare(t.controller.playlistThumbnails["Held Playlist"], "");
        compare(findChild(row, "playlistThumbnail").source.toString(), "");
        compare(findChild(row, "playlistThumbnailTile").visible, true);
        compare(findChild(row, "playlistThumbnailGlyph").visible, true);
        compare(Qt.colorEqual(findChild(row, "playlistThumbnailTile").color, Theme.groupBackground), true);
    }

    function isAccentOutlined(item) {
        return item.border.width === 2 && Qt.colorEqual(item.border.color, Theme.accent);
    }

    // A row dragged: the card plops up under the pointer with the track on
    // it, the page says what is dragged, "All tracks" takes no drop and a
    // playlist row lights up as the target. Let go there, nothing is staged:
    // the card stays and asks, the target still marked, and only "Add to"
    // stages, as the row menu's Add to does. With no playlist shown there
    // is nothing to move the track out of, so no Move.
    function test_aTrackDroppedOnAPlaylistAsksBeforeAnythingIsStaged() {
        const t = makeDragPage();
        // The drop must not open the playlist first: a slow machine passes
        // springLoadDelay between the hover and the drop, the spring load
        // filters the track list and the row held here is gone.
        t.sidebar.springLoadDelay = 60000;
        // A playlist the track is not in yet.
        t.fake.newPlaylists = ["Fresh"];
        waitForRendering(t.page);
        const row = trackRow(t, 0);
        compare(row.title, "Held Track 1000");
        const all = playlistRow(t, "All tracks");
        const target = playlistRow(t, "Fresh");
        compare(t.card.visible, false);
        compare(t.page.dragging, false);
        compare(t.page.draggedTrack, null);

        dragOnto(row, all);
        compare(t.page.dragging, true, "a drag");
        compare(t.card.visible, true);
        compare(t.card.Drag.active, true);
        compare(JSON.stringify(t.card.Drag.keys), JSON.stringify(["seabass/track"]));
        compare(t.page.draggedTrack.title, "Held Track 1000");
        compare(t.page.draggedTrack.filePath, "/nonexistent/HELD/Contents/held-1000.mp3");
        compare(t.page.draggedTrack.sourceId, "1");
        compare(t.page.draggedTrack.durationSeconds, 200);
        compare(JSON.stringify(Object.keys(t.page.draggedTrack).sort()), JSON.stringify(["artist", "artworkPath",
                "bpm", "durationSeconds", "fallbackArtworkPath", "filePath", "key", "playlistNames", "sourceId",
                "streamingSource", "title"]), "the contract's fields");
        compare(findChild(t.card, "dragTitle").text, "Held Track 1000");
        compare(findChild(t.card, "dragArtist").text, "Held Artist");
        compare(findChild(t.card, "dragDuration").text, "3:20");
        compare(all.isCurrent, true, "All tracks is shown, and outlined for that");
        verify(!all.dropTarget, "but is no target");
        verify(!target.dropTarget);

        const p = moveOnto(row, target);
        tryCompare(target, "dropTarget", true);
        verify(isAccentOutlined(target), "the target wears the accent outline");
        tryCompare(t.card, "opacity", 1);
        waitForRendering(t.page);
        saveScreenshot(t.page, "browse_drag_over_playlist");

        dropOnto(row, target);
        compare(t.page.dragging, false);
        compare(t.page.draggedTrack, null);
        compare(t.fake.calls.length, 0, "nothing staged on the drop");
        compare(t.card.confirming, true, "the card stays and asks");
        compare(t.card.visible, true);
        verify(isAccentOutlined(target), "the target stays marked while the card asks");
        const hot = t.card.mapToItem(row, t.card.Drag.hotSpot.x, t.card.Drag.hotSpot.y);
        verify(Math.abs(hot.x - p.x) <= 2 && Math.abs(hot.y - p.y) <= 2, "where it was dropped: " + hot.x + "," + hot.y
               + " for " + p.x + "," + p.y);
        const add = findChild(t.card, "dropAddButton");
        const move = findChild(t.card, "dropMoveButton");
        compare(add.visible, true);
        compare(add.text, "Add to \"Fresh\"");
        compare(move.visible, false, "no playlist shown, nothing to move out of");
        compare(t.page.trackPanelOpen, false, "a drag is no click");
        compare(findChild(t.page, "trackMenu").opened, false, "nor a press and hold");
        waitForRendering(t.page);
        saveScreenshot(t.page, "browse_drop_confirm_add");

        clickDropChoice(t, add);
        compare(JSON.stringify(t.fake.calls), JSON.stringify([["add", "/nonexistent/TESTSTICK/PIONEER",
                "/nonexistent/TESTSTICK/Engine Library", "Fresh", "/nonexistent/HELD/Contents/held-1000.mp3",
                "Held Track 1000"]]));
        tryCompare(t.card, "visible", false);
        verify(!isAccentOutlined(target));
        cleanupExperimental();
    }

    // A track dragged onto the "New Playlist..." row (or the empty part
    // of the list, as files go) makes a new playlist with that track in
    // it: the row wears the same outline while the track is held over it,
    // the name is asked the same way as the row's click, and the create
    // and the add are staged in that order, written at Save (#343).
    function test_aTrackDroppedOnTheCreateRowMakesANewPlaylistWithIt() {
        const t = makeDragPage();
        // The drop must not open a playlist first: a slow machine passes
        // springLoadDelay between the hover and the drop (see the row
        // drop test above).
        t.sidebar.springLoadDelay = 60000;
        const row = trackRow(t, 0);
        compare(row.title, "Held Track 1000");
        const create = findChild(t.page, "createPlaylistRow");
        verify(create !== null);
        tryCompare(create, "visible", true);
        compare(findChild(t.page, "createPlaylistDropOutline").visible, false, "no track held, no outline");

        dragOnto(row, create);
        compare(t.page.dragging, true, "a drag");
        // The same outline the file import puts over the row.
        tryCompare(findChild(t.page, "createPlaylistDropOutline"), "visible", true);
        dropOnto(row, create);
        // The card lets go without asking: the name is asked instead.
        compare(t.card.confirming, false);
        tryCompare(t.card, "visible", false);
        compare(t.fake.calls.length, 0, "nothing staged on the drop");
        const dialog = findChild(t.page, "createPlaylistDialog");
        verify(dialog !== null);
        tryCompare(dialog, "opened", true, 5000, "the name is asked, as the click asks");
        compare(t.fake.calls.length, 0, "nothing staged before the name is given");
        findChild(t.page, "newPlaylistNameField").text = "Fresh Set";
        dialog.accept();
        // Until the popup is fully closed (past its closing fade, which
        // the desktop style draws) it still takes the presses meant for
        // the list below it.
        tryVerify(() => !dialog.visible, 5000, "the name dialog is fully closed");
        compare(JSON.stringify(t.fake.calls), JSON.stringify([
            ["create", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Fresh Set"],
            ["add", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Fresh Set",
             "/nonexistent/HELD/Contents/held-1000.mp3", "Held Track 1000"]]),
            "the create first, the track into it");

        // The empty part of the list takes the drop the same way.
        const row2 = trackRow(t, 1);
        const at = t.sidebar.mapToItem(row2, t.sidebar.width / 2, t.sidebar.height - 15);
        mousePress(row2, grabPoint(row2).x, grabPoint(row2).y, Qt.LeftButton);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(row2, grabPoint(row2).x - 6 * i, grabPoint(row2).y + 2 * i, 0, Qt.LeftButton);
        }
        for (let i = 1; i <= 4; ++i) {
            mouseMove(row2, at.x + (4 - i) * 12, at.y + (4 - i) * 6, 0, Qt.LeftButton);
        }
        mouseMove(row2, at.x + 1, at.y, 0, Qt.LeftButton);
        compare(t.page.dragging, true);
        mouseRelease(row2, at.x + 1, at.y, Qt.LeftButton);
        tryCompare(dialog, "opened", true, 5000, "the empty part asks for the name too");
        const callsBefore = t.fake.calls.length;
        dialog.reject();
        tryVerify(() => !dialog.visible, 5000, "the name dialog is fully closed again");
        compare(t.fake.calls.length, callsBefore, "a cancelled name stages nothing");
        cleanupExperimental();
    }

    // A name typed with padding around it ("  Padded Set  ") is trimmed
    // where the page reads the field: the create and the add of the dropped
    // track both take "Padded Set", and a padded duplicate of a playlist
    // the stick has is seen as that duplicate, so no add is staged into a
    // name that does not exist (#343).
    function test_aPaddedPlaylistNameIsTrimmedForTheCreateAndTheAdd() {
        const t = makeDragPage();
        t.sidebar.springLoadDelay = 60000;
        const dialog = findChild(t.page, "createPlaylistDialog");
        const field = findChild(t.page, "newPlaylistNameField");

        // A fresh name, padded: both calls take the trimmed spelling.
        const row = trackRow(t, 0);
        const create = findChild(t.page, "createPlaylistRow");
        dragOnto(row, create);
        dropOnto(row, create);
        tryCompare(dialog, "opened", true, 5000);
        field.text = "  Padded Set  ";
        dialog.accept();
        tryVerify(() => !dialog.visible, 5000);
        compare(JSON.stringify(t.fake.calls), JSON.stringify([
            ["create", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Padded Set"],
            ["add", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Padded Set",
             "/nonexistent/HELD/Contents/held-1000.mp3", "Held Track 1000"]]),
            "the create and the add both take the trimmed name");

        // A padded duplicate of "Held Playlist" (the stick has it): the
        // create is asked with the trimmed name, and the duplicate guard
        // sees it, so no add goes to a playlist that does not exist.
        const callsBefore = t.fake.calls.length;
        const row2 = trackRow(t, 1);
        dragOnto(row2, create);
        dropOnto(row2, create);
        tryCompare(dialog, "opened", true, 5000);
        field.text = " Held Playlist ";
        dialog.accept();
        tryVerify(() => !dialog.visible, 5000);
        compare(JSON.stringify(t.fake.calls.slice(callsBefore)), JSON.stringify([
            ["create", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Held Playlist"]]),
            "the create alone: the duplicate takes no track");
        verify(!t.fake.calls.slice(callsBefore).some(c => c[0] === "add"), "no add staged under the padded name");
        cleanupExperimental();
    }

    // The create's lookup can still refuse the name after the dialog was
    // accepted (a library the scan did not list has it, or the stick has no
    // library to add to): the add of the dropped track is staged only once
    // the create is confirmed, so a refused create stages no add, and the
    // refusal (createRefused) clears what the accepted dialog left waiting,
    // so a later create of the same name through another path that shares
    // the controller stages no stale add either (#343).
    function test_aNameTheCreateLookupRefusesStagesNoAdd() {
        const t = makeDragPage();
        t.sidebar.springLoadDelay = 60000;
        t.fake.asyncCreateLookup = true;
        t.fake.createLookupRefusal = "There is already a playlist \"Set\" (in rekordbox).";
        const row = trackRow(t, 0);
        const create = findChild(t.page, "createPlaylistRow");
        dragOnto(row, create);
        dropOnto(row, create);
        const dialog = findChild(t.page, "createPlaylistDialog");
        tryCompare(dialog, "opened", true, 5000);
        findChild(t.page, "newPlaylistNameField").text = "Set";
        dialog.accept();
        tryVerify(() => !dialog.visible, 5000);
        // The create was asked for; its confirmation has not come yet, so
        // nothing but the create is staged -- not even while the lookup is
        // still out.
        compare(JSON.stringify(t.fake.calls), JSON.stringify([
            ["create", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Set"]]),
            "the create alone while its lookup is out");
        // The lookup refuses: the refusal is said, and still no add.
        const message = findChild(t.page, "playlistEditMessage");
        tryCompare(message, "opened", true, 5000, "the refusal is shown");
        compare(message.headline, "There is already a playlist \"Set\" (in rekordbox).");
        tryVerify(() => t.fake.calls.filter(c => c[0] === "add").length === 0, 1000,
                  "no add after the refused create");
        verify(!t.fake.isNewPlaylistStaged("Set"), "the refused create is not staged");
        // The refusal lets go of what the accepted dialog left waiting for
        // the create's confirmation: the dropped track and the name.
        compare(t.page.pendingNewPlaylistTrack, null, "the dropped track is no longer waiting");
        compare(t.page.pendingNewPlaylistName, "", "the refused name is no longer waiting");
        // A later create of the same name, through another path that shares
        // the controller (the import into a new playlist), is confirmed and
        // says so with createStaged: it stages the create, and no add of
        // the track the refused create left behind.
        t.fake.createLookupRefusal = "";
        t.fake.createPlaylist("/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Set");
        tryVerify(() => t.fake.isNewPlaylistStaged("Set"), 5000, "the later create is staged");
        compare(JSON.stringify(t.fake.calls), JSON.stringify([
            ["create", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Set"],
            ["create", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Set"]]),
            "the two creates, and no add for the refused one's track");
        verify(!t.fake.calls.some(c => c[0] === "add"), "the later createStaged stages no stale add");
        message.accept();
        tryCompare(message, "opened", false);
        cleanupExperimental();
    }

    // A name the stick already has ("Held Playlist"): the create's lookup
    // refuses it, the refusal is said, and neither a create nor an add of
    // the dropped track is staged (#343).
    function test_aDuplicatePlaylistNameIsRefusedAndStagesNothing() {
        const t = makeDragPage();
        t.sidebar.springLoadDelay = 60000;
        t.fake.asyncCreateLookup = true;
        t.fake.existingPlaylists = t.controller.playlistNames;
        const row = trackRow(t, 0);
        const create = findChild(t.page, "createPlaylistRow");
        dragOnto(row, create);
        dropOnto(row, create);
        const dialog = findChild(t.page, "createPlaylistDialog");
        tryCompare(dialog, "opened", true, 5000);
        findChild(t.page, "newPlaylistNameField").text = "Held Playlist";
        dialog.accept();
        tryVerify(() => !dialog.visible, 5000);
        compare(JSON.stringify(t.fake.calls), JSON.stringify([
            ["create", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Held Playlist"]]),
            "the create asked, nothing else yet");
        const message = findChild(t.page, "playlistEditMessage");
        tryCompare(message, "opened", true, 5000, "the duplicate is refused");
        verify(message.headline.indexOf("already a playlist") >= 0, message.headline);
        tryVerify(() => t.fake.calls.filter(c => c[0] === "add").length === 0, 1000, "no add for the duplicate");
        verify(!t.fake.isNewPlaylistStaged("Held Playlist"));
        message.accept();
        tryCompare(message, "opened", false);
        cleanupExperimental();
    }

    // While a scan runs, a track let go on the "New Playlist..." row is
    // refused with its own message: under the busy overlay the name dialog
    // cannot be answered, so it is not opened, and nothing is staged (#343).
    function test_aTrackDroppedOnTheCreateRowWhileTheScanIsBusyIsRefused() {
        const t = makeDragPage();
        t.sidebar.springLoadDelay = 60000;
        const row = trackRow(t, 0);
        const create = findChild(t.page, "createPlaylistRow");
        dragOnto(row, create);
        compare(t.page.dragging, true, "the track is held over the row");
        // The scan starts while the track is held there.
        catalogGate.hold(6, true);
        t.page.rescan();
        tryVerify(() => t.controller.busy, 5000, "the rescan is reading");
        dropOnto(row, create);
        const dialog = findChild(t.page, "createPlaylistDialog");
        compare(dialog.opened, false, "no name asked under the busy overlay");
        compare(t.fake.calls.length, 0, "nothing staged");
        const message = findChild(t.page, "playlistEditMessage");
        tryCompare(message, "opened", true, 5000, "the busy refusal is said");
        compare(message.title, "No new playlist");
        compare(message.headline, "The stick is still being read. Wait for it to finish, then drop the track again.");
        message.accept();
        tryCompare(message, "opened", false);
        catalogGate.release();
        tryCompare(t.controller, "busy", false, 10000);
        catalogGate.restore();
        cleanupExperimental();
    }

    // A track let go over a row that refuses it ("All tracks", a playlist
    // staged for deletion) is swallowed there: no new playlist is asked
    // for and nothing is staged (#343).
    function test_aTrackDroppedOnARowThatRefusesItMakesNoNewPlaylist() {
        const t = makeDragPage();
        t.sidebar.springLoadDelay = 60000;
        const row = trackRow(t, 0);
        const dialog = findChild(t.page, "createPlaylistDialog");

        // "All tracks" is no playlist: it takes no track drop.
        const all = playlistRow(t, "All tracks");
        dragOnto(row, all);
        dropOnto(row, all);
        compare(dialog.opened, false, "no name asked over \"All tracks\"");
        compare(t.fake.calls.length, 0, "nothing staged");
        tryCompare(t.card, "visible", false, 5000, "the card let go");

        // A playlist staged for deletion refuses the drop the same way.
        t.fake.deletePlaylist("/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library",
                              "Held Playlist");
        const callsBefore = t.fake.calls.length;
        const target = playlistRow(t, "Held Playlist");
        dragOnto(row, target);
        dropOnto(row, target);
        compare(dialog.opened, false, "no name asked over a row staged for deletion");
        compare(t.fake.calls.length, callsBefore, "nothing staged but the delete");
        verify(!t.fake.calls.slice(callsBefore).some(c => c[0] === "create" || c[0] === "add"));
        cleanupExperimental();
    }

    // ---- Open playlist as popup (#322) ----

    // The menu offers the popup for a playlist on the stick, not for one
    // staged to be created or to be deleted.
    function test_thePopupItemIsOfferedForSavedPlaylistsOnly() {
        const page = makeEditingPage();
        const menu = findChild(page, "playlistMenu");
        const item = findChild(page, "openPlaylistPopupItem");
        page.openPlaylistMenu("Crate/Peak", page);
        tryCompare(menu, "opened", true);
        compare(item.visible, true);
        compare(item.text, "Open playlist as popup");
        menu.close();
        tryCompare(menu, "visible", false);
        page.playlistEditController.newPlaylists = ["Fresh"];
        page.playlistEditController.createPlaylist("/x", "/y", "Fresh");
        page.openPlaylistMenu("Fresh", page);
        tryCompare(menu, "opened", true);
        compare(menu.isNew, true);
        compare(item.visible, false, "not for a playlist not created yet");
        menu.close();
        tryCompare(menu, "visible", false);
        page.playlistEditController.deletePlaylist("/x", "/y", "Crate/Peak");
        page.openPlaylistMenu("Crate/Peak", page);
        tryCompare(menu, "opened", true);
        compare(menu.staged, true);
        compare(item.visible, false, "nor for one staged to be deleted");
        cleanupExperimental();
    }

    // The popup lists the playlist's tracks in its order, and asking for
    // the same playlist again raises the window it has.
    function test_thePopupListsTheTracksAndOpensOnce() {
        const t = makeDragPage();
        const popup = t.page.openPlaylistPopup("Held Playlist");
        verify(popup !== null);
        tryCompare(popup, "visible", true);
        compare(popup.title, "Held Playlist");
        compare(popup.trackCount, 6);
        const list = findChild(popup, "playlistPopupList");
        tryCompare(list, "count", 6);
        waitForRendering(list);
        tryVerify(() => list.itemAtIndex(0) !== null);
        compare(list.itemAtIndex(0).modelData.title, "Held Track 1000");
        compare(t.page.openPlaylistPopup("Held Playlist"), popup, "the same window");
        compare(t.page.playlistPopupCount, 1);
        const other = t.page.openPlaylistPopup("Held Reversed");
        verify(other !== popup);
        compare(t.page.playlistPopupCount, 2);
        compare(other.tracks[0].title, "Held Track 1005", "its own order");
        popup.close();
        tryCompare(t.page, "playlistPopupCount", 1);
        other.close();
        cleanupExperimental();
    }

    // A popup for `name`, laid out, its system drag off (it would wait
    // for a real pointer): the tests take its payload to the page's drop
    // area themselves.
    function openTestPopup(t, name) {
        const popup = t.page.openPlaylistPopup(name);
        verify(popup !== null);
        popup.systemDrag = false;
        tryCompare(popup, "visible", true);
        const list = findChild(popup, "playlistPopupList");
        tryVerify(() => list.count > 0 && list.itemAtIndex(0) !== null);
        waitForRendering(list);
        return {popup: popup, list: list};
    }
    // The payload a drag of row `index` of the popup carries, by pressing
    // and moving on the row as the person would.
    function popupPayload(p, index) {
        tryVerify(() => p.list.itemAtIndex(index) !== null, 5000, "the popup has row " + index);
        const area = findChild(p.list.itemAtIndex(index), "playlistPopupRowArea");
        verify(area !== null, "the popup row has its press area");
        const before = p.popup.lastDragPayload;
        p.popup.lastDragPayload = "";
        mousePress(area, 30, 10, Qt.LeftButton);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(area, 30 + 6 * i, 10 + 2 * i, 0, Qt.LeftButton);
        }
        mouseRelease(area, 54, 18, Qt.LeftButton);
        verify(p.popup.lastDragPayload.length > 0, "the row started a drag");
        return p.popup.lastDragPayload;
    }
    // Where `item`'s (`x`, `y`) is in the page's drop area: the
    // coordinates its DropArea hands the page.
    function dropPoint(t, item, x, y) {
        return item.mapToItem(findChild(t.page, "popupDropArea"), x, y);
    }
    function dropEnterOver(t, item, payload) {
        const at = dropPoint(t, item, item.width / 2, item.height / 2);
        return t.page.popupDropEnter(at.x, at.y, payload);
    }
    function dropMoveOver(t, item, dx, dy) {
        const at = dropPoint(t, item, item.width / 2 + (dx || 0), item.height / 2 + (dy || 0));
        t.page.popupDropMove(at.x, at.y);
    }
    function dropReleaseOver(t, item) {
        const at = dropPoint(t, item, item.width / 2, item.height / 2);
        return t.page.popupDropRelease(at.x, at.y);
    }

    // A row of the popup starts a system drag (the window system carries
    // it between the windows) whose only data is the track as
    // seabass/track text, with the page's token and the playlist it came
    // from. The window is a tool window of Browse's, not kept over every
    // other program.
    function test_aPopupRowStartsASystemDragWithTheTrack() {
        const t = makeDragPage();
        const p = openTestPopup(t, "Held Playlist");
        compare(p.popup.transientParent, t.page.Window.window);
        compare(p.popup.flags & Qt.WindowStaysOnTopHint, 0, "no stays-on-top hint");
        const source = findChild(p.list.itemAtIndex(0), "playlistPopupDragSource");
        verify(source !== null, "the popup row has its drag source");
        compare(source.Drag.dragType, Drag.Automatic);
        compare(source.Drag.supportedActions, Qt.CopyAction | Qt.MoveAction);
        compare(JSON.stringify(Object.keys(source.Drag.mimeData)), JSON.stringify(["seabass/track"]),
                "no file URLs: nothing else takes it");
        const payload = JSON.parse(popupPayload(p, 0));
        compare(payload.token, t.page.popupDragToken);
        verify(payload.token.length >= 8);
        compare(payload.playlist, "Held Playlist");
        compare(payload.track.title, "Held Track 1000");
        compare(payload.track.filePath, "/nonexistent/HELD/Contents/held-1000.mp3");
        verify(payload.track.sourceId.length > 0);
        compare(payload.track.playlistNames.indexOf("Held Playlist") >= 0, true);
        compare(source.Drag.mimeData["seabass/track"], JSON.stringify(payload), "the same text is dragged");
        compare(t.page.dragging, false, "the page's card waits for the drag to come over");
        p.popup.close();
        cleanupExperimental();
    }

    // Over the page, the popup's drag is the page's card: onto a playlist
    // of the sidebar it comes to the same question as a drag from a Browse
    // row, and Move stages the add and the removal from the popup's
    // playlist, nothing before the choice.
    function test_aPopupDropStagesTheSameMove() {
        const t = makeDragPage();
        t.fake.newPlaylists = ["Fresh"];
        const p = openTestPopup(t, "Held Playlist");
        const payload = popupPayload(p, 0);
        const target = playlistRow(t, "Fresh");
        verify(dropEnterOver(t, t.list, payload), "the page takes its own drag");
        compare(t.page.dragging, true);
        compare(t.page.dragSource, "Held Playlist", "picked up in the popup's playlist");
        compare(t.page.draggedTrack.title, "Held Track 1000");
        dropMoveOver(t, target, -12, 0);
        dropMoveOver(t, target);
        tryCompare(target, "dropTarget", true);
        compare(findChild(t.card, "dragHint").text, "Drop to add to \"Fresh\"");
        verify(dropReleaseOver(t, target), "the drop is taken");
        compare(t.page.dragging, false);
        compare(t.card.confirming, true, "the card asks");
        compare(t.card.targetPlaylist, "Fresh");
        compare(t.fake.calls.length, 0, "nothing staged on the drop");
        const move = findChild(t.card, "dropMoveButton");
        compare(move.visible, true, "picked up in Held Playlist: a Move is offered");
        clickDropChoice(t, move);
        compare(JSON.stringify(t.fake.calls), JSON.stringify([
            ["add", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Fresh",
             "/nonexistent/HELD/Contents/held-1000.mp3", "Held Track 1000"],
            ["remove", "Held Playlist", "/nonexistent/HELD/Contents/held-1000.mp3", "Held Track 1000"]]));
        tryCompare(t.card, "visible", false);
        p.popup.close();
        cleanupExperimental();
    }

    // Under the busy overlay the card and its question cannot be clicked:
    // a popup drag is not taken while the page scans, and one in progress
    // goes when the scan starts.
    function test_aPopupDragIsNotTakenWhileTheScanIsBusy() {
        const t = makeDragPage();
        const p = openTestPopup(t, "Held Playlist");
        const payload = popupPayload(p, 0);
        catalogGate.hold(6, true);
        t.page.rescan();
        tryVerify(() => t.controller.busy, 5000, "the rescan is reading");
        compare(dropEnterOver(t, t.list, payload), false, "not taken under the busy overlay");
        compare(t.page.dragging, false);
        catalogGate.release();
        tryCompare(t.controller, "busy", false, 10000);
        verify(dropEnterOver(t, t.list, payload), "taken again once the scan is done");
        compare(t.page.dragging, true);
        catalogGate.hold(6, true);
        t.page.rescan();
        tryVerify(() => t.controller.busy, 5000, "the second rescan is reading");
        compare(t.page.dragging, false, "the drag in progress goes when busy starts");
        compare(t.card.confirming, false);
        compare(t.page.popupDragFrom, "");
        catalogGate.release();
        tryCompare(t.controller, "busy", false, 10000);
        catalogGate.restore();
        p.popup.close();
        cleanupExperimental();
    }

    // Add after a popup drop stages the one add and nothing else.
    function test_aPopupDropStagesTheAddAlone() {
        const t = makeDragPage();
        t.fake.newPlaylists = ["Fresh"];
        const p = openTestPopup(t, "Held Playlist");
        const target = playlistRow(t, "Fresh");
        verify(dropEnterOver(t, target, popupPayload(p, 0)));
        dropMoveOver(t, target);
        tryCompare(target, "dropTarget", true);
        verify(dropReleaseOver(t, target));
        compare(t.card.confirming, true);
        const add = findChild(t.card, "dropAddButton");
        compare(add.text, "Add to \"Fresh\"");
        clickDropChoice(t, add);
        compare(JSON.stringify(t.fake.calls), JSON.stringify([["add", "/nonexistent/TESTSTICK/PIONEER",
                "/nonexistent/TESTSTICK/Engine Library", "Fresh", "/nonexistent/HELD/Contents/held-1000.mp3",
                "Held Track 1000"]]), "one add, no removal");
        tryCompare(t.card, "visible", false);
        p.popup.close();
        cleanupExperimental();
    }

    // Held over a playlist, the popup's drag opens it as a Browse drag
    // does, and a release at a place in it stages the add there.
    function test_aPopupDragSpringLoadsAPlaylist() {
        const t = makeDragPage();
        realAppSettings.hideStreamingTracks = false;
        t.fake.newPlaylists = ["Fresh"];
        t.sidebar.springLoadDelay = 300;
        const p = openTestPopup(t, "Held Playlist");
        const fresh = playlistRow(t, "Fresh");
        verify(dropEnterOver(t, fresh, popupPayload(p, 0)));
        dropMoveOver(t, fresh, 2, 0);
        tryCompare(fresh, "dropTarget", true);
        tryCompare(t.page, "shownPlaylist", "Fresh", 3000);
        compare(t.page.dragging, true, "the drag goes on");
        compare(findChild(t.card, "dragHint").text, "Opened \"Fresh\": drop it where it goes");
        tryCompare(t.list, "count", 0, 3000);
        const gap = findChild(t.page, "playlistDropGap");
        let at = t.list.mapToItem(findChild(t.page, "popupDropArea"), t.list.width / 2 - 20, 20);
        t.page.popupDropMove(at.x, at.y);
        at = t.list.mapToItem(findChild(t.page, "popupDropArea"), t.list.width / 2, 20);
        t.page.popupDropMove(at.x, at.y);
        tryCompare(gap, "gapIndex", 0, 3000);
        compare(findChild(t.page, "dropGapLabel").text, "Add track here");
        verify(t.page.popupDropRelease(at.x, at.y));
        compare(t.card.confirming, true);
        compare(t.card.targetPlaylist, "Fresh");
        compare(t.card.moveFrom, "Held Playlist", "Move takes it out of the popup's playlist");
        clickDropChoice(t, findChild(t.card, "dropAddButton"));
        compare(JSON.stringify(t.fake.calls), JSON.stringify([
            ["add", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Fresh",
             "/nonexistent/HELD/Contents/held-1000.mp3", "Held Track 1000", 0]]), "one add at the place");
        tryCompare(t.card, "visible", false);
        p.popup.close();
        cleanupExperimental();
    }

    // The page takes only a drag of its own popups: another token (another
    // Seabass, another program), text that is no payload, a playlist with
    // no popup open, a track with no file. And a drag let go off every
    // playlist, or out of the page again, stages nothing.
    function test_aForeignPopupDragIsRefused() {
        const t = makeDragPage();
        t.fake.newPlaylists = ["Fresh"];
        const p = openTestPopup(t, "Held Playlist");
        const payload = JSON.parse(popupPayload(p, 0));
        const target = playlistRow(t, "Fresh");
        const foreign = Object.assign({}, payload, {token: "someone-else"});
        verify(!dropEnterOver(t, target, JSON.stringify(foreign)), "another token");
        verify(!dropEnterOver(t, target, "file:///home/someone/track.mp3"), "no payload");
        verify(!dropEnterOver(t, target, JSON.stringify(Object.assign({}, payload, {playlist: "Held Reversed"}))),
               "no popup open for that playlist");
        const streamed = Object.assign({}, payload);
        streamed.track = Object.assign({}, payload.track, {filePath: ""});
        verify(!dropEnterOver(t, target, JSON.stringify(streamed)), "no file");
        compare(t.page.dragging, false);
        verify(!dropReleaseOver(t, target), "a drop not entered is not taken");
        compare(t.card.confirming, false);

        verify(dropEnterOver(t, t.list, JSON.stringify(payload)));
        const header = findChild(t.page, "popupDropArea");
        t.page.popupDropMove(header.width - 4, 4);
        verify(!t.page.popupDropRelease(header.width - 4, 4), "let go where nothing takes it: not taken");
        compare(t.card.confirming, false);
        verify(dropEnterOver(t, t.list, JSON.stringify(payload)));
        t.page.popupDropExit();
        compare(t.page.dragging, false, "out of the page: the card goes");
        tryCompare(t.card, "visible", false);
        compare(t.fake.calls.length, 0, "nothing staged");
        p.popup.close();
        cleanupExperimental();
    }

    // A popup drag that comes while the card still asks replaces the
    // question, which stages nothing.
    function test_aPopupDragReplacesAnOpenQuestion() {
        const t = makeDragPage();
        t.fake.newPlaylists = ["Fresh"];
        const p = openTestPopup(t, "Held Playlist");
        const payload = popupPayload(p, 0);
        const target = playlistRow(t, "Fresh");
        verify(dropEnterOver(t, target, payload));
        dropMoveOver(t, target);
        tryCompare(target, "dropTarget", true);
        verify(dropReleaseOver(t, target));
        compare(t.card.confirming, true);
        verify(dropEnterOver(t, t.list, payload), "a new drag is taken");
        compare(t.card.confirming, false, "the question is gone");
        compare(t.page.dragging, true);
        t.page.popupDropExit();
        tryCompare(t.card, "visible", false);
        compare(t.fake.calls.length, 0, "nothing staged");
        p.popup.close();
        cleanupExperimental();
    }

    // A popup playlist has the same zoom slider, on the same setting.
    function test_thePopupZoomsAsBrowseDoes() {
        realAppSettings.trackRowSize = 2;
        const t = makeDragPage();
        const p = openTestPopup(t, "Held Playlist");
        const slider = findChild(p.popup, "rowSizeSlider");
        verify(slider !== null, "the slider is in the popup");
        verify(findChild(p.popup, "rowZoomLabel") !== null);
        compare(slider.to, 3, "no Extra large without the experimental features");
        const row = () => p.list.itemAtIndex(0);
        compare(row().height, 56);
        compare(findChild(row(), "playlistPopupTitle").font.bold, true);
        // The slider sets the one setting.
        mouseWheel(slider, slider.width / 2, slider.height / 2, 0, 120);
        compare(realAppSettings.trackRowSize, 3);
        tryCompare(row(), "height", 80, 3000);
        // Ctrl + wheel over the list, a plain wheel scrolls (nothing to scroll here).
        realAppSettings.experimentalFeaturesEnabled = true;
        compare(slider.to, 4, "Extra large with them");
        mouseWheel(p.list, p.list.width / 2, 100, 0, -120, Qt.NoButton, Qt.ControlModifier);
        compare(realAppSettings.trackRowSize, 2, "Ctrl + wheel down is smaller");
        mouseWheel(slider, slider.width / 2, slider.height / 2, 0, -120);
        compare(realAppSettings.trackRowSize, 1, "the wheel over the slider too");
        tryCompare(row(), "height", 40, 3000);
        mouseWheel(slider, slider.width / 2, slider.height / 2, 0, -120);
        tryCompare(row(), "height", 28, 3000);
        const title = findChild(row(), "playlistPopupTitle");
        const artist = findChild(row(), "playlistPopupArtist");
        compare(title.font.bold, false, "Compact: title not bold");
        compare(title.y, artist.y, "title and artist on one line");
        realAppSettings.trackRowSize = 1;
        tryCompare(row(), "height", 40, 3000);
        verify(findChild(row(), "playlistPopupArtist").y > findChild(row(), "playlistPopupTitle").y, "two lines");
        realAppSettings.trackRowSize = 4;
        tryCompare(row(), "height", 112, 3000);
        compare(p.popup.coverSize, RowSizes.coverSizes[4]);
        realAppSettings.trackRowSize = 2;
        p.popup.close();
        cleanupExperimental();
    }

    // Zooming a long popup playlist keeps the place: the slider keeps the
    // first visible row, Ctrl + wheel the row under the pointer.
    function test_thePopupKeepsItsPlaceWhileZooming() {
        realAppSettings.trackRowSize = 2;
        const t = makeDragPage();
        const p = openTestPopup(t, "Held Playlist");
        const base = p.popup.tracks[0];
        const many = [];
        for (let i = 0; i < 200; ++i) {
            many.push(Object.assign({}, base, {title: "Long " + i, filePath: "/nonexistent/long-" + i + ".mp3"}));
        }
        p.popup.tracks = many;
        tryCompare(p.list, "count", 200);
        verify(waitForPolish(p.list));
        // Row 40 first, half of it scrolled past.
        p.list.contentY = p.list.originY + 40.5 * 56;
        verify(waitForPolish(p.list));
        compare(p.list.indexAt(10, p.list.contentY + 1), 40, "row 40 is first");
        p.popup.setRowSizeStop(3);
        tryCompare(p.popup, "rowHeight", 80, 3000);
        tryCompare(p.popup, "zoomAnchorIndex", -1, 3000);
        verify(waitForPolish(p.list));
        verify(Math.abs(p.list.contentY - p.list.originY - 40.5 * 80) <= 1,
               "row 40 is still first, as far in as before, contentY " + (p.list.contentY - p.list.originY));
        // Ctrl + wheel: the row point under the pointer stays under it.
        const y = Math.min(300, p.list.height - 10);
        const before = (p.list.contentY - p.list.originY + y) / 80;
        mouseWheel(p.list, p.list.width / 2, y, 0, -120, Qt.NoButton, Qt.ControlModifier);
        compare(realAppSettings.trackRowSize, 2);
        tryCompare(p.popup, "rowHeight", 56, 3000);
        tryCompare(p.popup, "zoomAnchorIndex", -1, 3000);
        verify(waitForPolish(p.list));
        const after = (p.list.contentY - p.list.originY + y) / 56;
        verify(Math.abs(after - before) <= 1 / 56, "the row point under the pointer is still there: "
               + before + " then " + after);
        realAppSettings.trackRowSize = 2;
        p.popup.close();
        cleanupExperimental();
    }

    // The popup shows what is staged in its playlist, as Browse would:
    // a staged move in its new place, italic; a staged removal struck
    // through.
    function test_thePopupShowsTheStagedState() {
        const t = makeDragPage();
        const p = openTestPopup(t, "Held Playlist");
        compare(p.popup.tracks[0].title, "Held Track 1000");
        t.fake.pendingMoves = {"Held Playlist": [{filePath: "/nonexistent/HELD/Contents/held-1003.mp3", toIndex: 0}]};
        t.fake.staged["r:Held Playlist|/nonexistent/HELD/Contents/held-1001.mp3"] = true;
        t.fake.pendingRevision++;
        tryVerify(() => p.popup.tracks[0].title === "Held Track 1003", 3000, "the staged move is shown");
        compare(p.popup.tracks[0].pendingMove, true);
        compare(p.popup.trackCount, 6);
        tryVerify(() => p.list.itemAtIndex(0) !== null && p.list.itemAtIndex(0).modelData.title === "Held Track 1003");
        const moved = findChild(p.list.itemAtIndex(0), "playlistPopupTitle");
        compare(moved.font.italic, true);
        let removed = null;
        for (let i = 0; i < p.list.count; ++i) {
            const row = p.list.itemAtIndex(i);
            if (row && row.modelData.title === "Held Track 1001") {
                removed = findChild(row, "playlistPopupTitle");
            }
        }
        verify(removed !== null);
        compare(removed.font.strikeout, true);
        compare(removed.font.italic, false);
        p.popup.close();
        cleanupExperimental();
    }

    // A popup closes when what it lists is no longer its playlist: the
    // stick changed, the playlist is staged to be deleted, or a staged
    // rename took or gave its name. Others stay.
    function test_popupsCloseWhenTheirPlaylistGoes() {
        const t = makeDragPage();
        let held = openTestPopup(t, "Held Playlist");
        const reversed = openTestPopup(t, "Held Reversed");
        compare(t.page.playlistPopupCount, 2);
        t.fake.deletePlaylist("/x", "/y", "Held Playlist");
        tryCompare(t.page, "playlistPopupCount", 1);
        compare(t.page.playlistPopups["Held Reversed"], reversed.popup, "the other stays");
        tryCompare(held.popup, "visible", false);

        delete t.fake.staged["p:Held Playlist"];
        held = openTestPopup(t, "Held Playlist");
        compare(t.page.playlistPopupCount, 2);
        t.fake.pendingRenames = {"Held Reversed": "Held Playlist"};
        t.fake.pendingRevision++;
        tryCompare(t.page, "playlistPopupCount", 0);

        // The real controller says it with pendingChanged alone.
        t.fake.pendingRenames = {};
        openTestPopup(t, "Held Playlist");
        compare(t.page.playlistPopupCount, 1);
        t.fake.staged["p:Held Playlist"] = true;
        t.fake.pendingChanged();
        tryCompare(t.page, "playlistPopupCount", 0);
        delete t.fake.staged["p:Held Playlist"];

        openTestPopup(t, "Held Playlist");
        compare(t.page.playlistPopupCount, 1);
        t.fake.pendingRevision++;
        wait(50);
        compare(t.page.playlistPopupCount, 1, "opened under the rename: stays while it stands");

        t.page.forgetAsksOfThisStick();
        compare(t.page.playlistPopupCount, 0, "another stick: all close");
        cleanupExperimental();
    }

    // Closed while its drag is over the page, the popup takes the card
    // with it: nothing is left hanging, and the drop is not taken.
    function test_closingThePopupMidDragDropsTheCard() {
        const t = makeDragPage();
        t.fake.newPlaylists = ["Fresh"];
        const p = openTestPopup(t, "Held Playlist");
        const target = playlistRow(t, "Fresh");
        verify(dropEnterOver(t, target, popupPayload(p, 0)));
        dropMoveOver(t, target);
        tryCompare(target, "dropTarget", true);
        p.popup.close();
        compare(t.page.playlistPopupCount, 0);
        compare(t.page.dragging, false, "the card went with it");
        verify(!dropReleaseOver(t, target), "the drop is not taken");
        compare(t.card.confirming, false);
        tryCompare(t.card, "visible", false);
        compare(t.fake.calls.length, 0);
        cleanupExperimental();
    }

    // With a playlist shown that the track is in, the card also offers
    // Move: the add to the target and the removal from the shown one, in
    // that order. The shown playlist itself is no target.
    function test_aTrackInThePlaylistShownCanBeMoved() {
        const t = makeDragPage();
        t.fake.newPlaylists = ["Fresh"];
        const reversed = t.controller.playlistNames.indexOf("Held Reversed");
        t.page.selectPlaylist(reversed + 1, "Held Reversed", false);
        waitForRendering(t.page);
        let row = trackRow(t, 0);
        compare(row.title, "Held Track 1005", "the reversed playlist's first");
        const shown = playlistRow(t, "Held Reversed");
        const target = playlistRow(t, "Fresh");

        dragOnto(row, shown);
        compare(t.page.dragging, true);
        verify(!shown.dropTarget, "the playlist shown is no target");
        dropOnto(row, shown);
        compare(t.card.confirming, false, "let go over no target: nothing asked");
        tryCompare(t.card, "visible", false);

        // The list may make its rows again after a drop: the row as it is now.
        row = trackRow(t, 0);
        compare(row.title, "Held Track 1005");
        dragOnto(row, target);
        tryCompare(target, "dropTarget", true);
        dropOnto(row, target);
        compare(t.card.confirming, true);
        const move = findChild(t.card, "dropMoveButton");
        compare(move.visible, true);
        compare(move.text, "Move to \"Fresh\"");
        compare(findChild(t.card, "dropAddButton").text, "Add to \"Fresh\"");
        tryCompare(t.card, "opacity", 1);
        waitForRendering(t.page);
        saveScreenshot(t.page, "browse_drop_confirm_move");
        compare(t.fake.calls.length, 0);
        clickDropChoice(t, move);
        compare(JSON.stringify(t.fake.calls), JSON.stringify([
            ["add", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Fresh",
             "/nonexistent/HELD/Contents/held-1005.mp3", "Held Track 1005"],
            ["remove", "Held Reversed", "/nonexistent/HELD/Contents/held-1005.mp3", "Held Track 1005"]]));
        tryCompare(t.card, "visible", false);
        cleanupExperimental();
    }

    // A track dropped on a playlist it is already in is not added a second
    // time (Engine holds a track once per playlist): the hint says so on
    // the way, and the card asks whether to move it to the end, Cancel
    // the default, so Return or a stray click leaves the playlist as it
    // was.
    function test_aTrackAlreadyInThePlaylistAsksToMoveIt() {
        const t = makeDragPage();
        compare(trackRow(t, 0).title, "Held Track 1000");
        const target = playlistRow(t, "Held Reversed");
        compare(t.controller.playlistTrackCounts["Held Reversed"], 6);
        const confirmDrop = () => {
            // The list may make its rows again after a drop, so each drag
            // takes the row as it is now.
            const row = trackRow(t, 0);
            compare(row.title, "Held Track 1000");
            dragOnto(row, target);
            tryCompare(target, "dropTarget", true);
            compare(findChild(t.card, "dragHint").text, "Already in \"Held Reversed\"");
            dropOnto(row, target);
            compare(t.card.confirming, true);
            compare(t.card.alreadyInTarget, true);
        };

        confirmDrop();
        compare(findChild(t.card, "dropAddButton").visible, false, "no second copy");
        compare(findChild(t.card, "dropMoveButton").visible, false);
        compare(findChild(t.card, "dropAlreadyInLabel").visible, true);
        compare(findChild(t.card, "dropAlreadyInLabel").text, "Already in \"Held Reversed\"");
        const toEnd = findChild(t.card, "dropMoveToEndButton");
        const cancel = findChild(t.card, "dropCancelButton");
        compare(toEnd.visible, true);
        compare(toEnd.text, "Move to the end");
        compare(toEnd.highlighted, false);
        compare(cancel.visible, true);
        compare(cancel.highlighted, true, "Cancel is the default");
        tryCompare(t.card, "opacity", 1);
        waitForRendering(t.page);
        saveScreenshot(t.page, "browse_drop_already_in");
        tryCompare(t.card, "activeFocus", true);
        keyClick(Qt.Key_Return);
        tryCompare(t.card, "visible", false);
        compare(t.fake.calls.length, 0, "Return cancels");

        confirmDrop();
        clickDropChoice(t, findChild(t.card, "dropCancelButton"));
        tryCompare(t.card, "visible", false);
        compare(t.fake.calls.length, 0, "Cancel stages nothing");

        confirmDrop();
        clickDropChoice(t, findChild(t.card, "dropMoveToEndButton"));
        compare(JSON.stringify(t.fake.calls), JSON.stringify([
            ["move", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Held Reversed",
             "/nonexistent/HELD/Contents/held-1000.mp3", "Held Track 1000", 5]]), "a move to its last place");
        tryCompare(t.card, "visible", false);
        cleanupExperimental();
    }

    // The drag held over the playlist that is asked about is over: the
    // card waits for the answer, and the list does not switch to that
    // playlist under it once the spring-load delay has run out (a slow
    // machine got there between the drop and the next step of a test).
    function test_aDropAskingDoesNotSpringLoadThePlaylist() {
        const t = makeDragPage();
        t.sidebar.springLoadDelay = 300;
        const target = playlistRow(t, "Held Reversed");
        const row = trackRow(t, 0);
        compare(row.title, "Held Track 1000");
        dragOnto(row, target);
        tryCompare(target, "dropTarget", true);
        dropOnto(row, target);
        compare(t.card.confirming, true);
        wait(t.sidebar.springLoadDelay * 3);
        compare(t.card.confirming, true);
        compare(t.page.shownPlaylist, "", "the list stays where it was");
        compare(trackRow(t, 0).title, "Held Track 1000");
        compare(t.page.springOpened, "");
        keyClick(Qt.Key_Escape);
        tryCompare(t.card, "visible", false);
        cleanupExperimental();
    }

    // The card asking goes away, staging nothing, on Escape, on a click
    // anywhere else (which does nothing else), and on a press on the row
    // it came from.
    function test_aDropIsCancelledByEscapeOrAClickElsewhere() {
        const t = makeDragPage();
        // A row the card, put down on the playlist, does not reach over:
        // a press under the card is the card's. The list may make its rows
        // again after a drop, so each use takes the row as it is now.
        let row = trackRow(t, 4);
        const target = playlistRow(t, "Held Playlist");
        const confirmDrop = () => {
            row = trackRow(t, 4);
            dragOnto(row, target);
            dropOnto(row, target);
            compare(t.card.confirming, true);
            row = trackRow(t, 4);
        };

        confirmDrop();
        tryCompare(t.card, "activeFocus", true);
        keyClick(Qt.Key_Escape);
        compare(t.card.confirming, false);
        tryCompare(t.card, "visible", false);

        confirmDrop();
        mouseClick(trackRow(t, 3), grabPoint(row).x, row.height / 2);
        tryCompare(t.card, "visible", false);
        compare(t.page.trackPanelOpen, false, "the click only let the card go");

        confirmDrop();
        mousePress(row, grabPoint(row).x, row.height / 2);
        compare(t.card.confirming, false, "the row pressed again");
        mouseRelease(row, grabPoint(row).x, row.height / 2);
        tryCompare(t.card, "visible", false);

        // Let go over the list, not a playlist: the card goes at once.
        row = trackRow(t, 4);
        dragOnto(row, row);
        mouseRelease(row, grabPoint(row).x, row.height / 2 + row.height * 3);
        compare(t.card.confirming, false);
        tryCompare(t.card, "visible", false);
        compare(t.fake.calls.length, 0, "nothing staged at all");
        cleanupExperimental();
    }

    // A playlist staged for deletion takes no drop; one staged to be
    // created does, from the end of the list.
    function test_aDeletedPlaylistTakesNoDropANewOneDoes() {
        const t = makeDragPage();
        t.fake.staged["p:Held Playlist"] = true;
        t.fake.pendingRevision++;
        t.fake.newPlaylists = ["Fresh"];
        waitForRendering(t.page);
        let row = trackRow(t, 0);
        const deleted = playlistRow(t, "Held Playlist");
        dragOnto(row, deleted);
        compare(t.page.dragging, true);
        verify(!deleted.dropTarget, "staged for deletion");
        dropOnto(row, deleted);
        compare(t.card.confirming, false);
        tryCompare(t.card, "visible", false);

        const fresh = playlistRow(t, "Fresh");
        compare(fresh.pendingNew, true);
        // The list may make its rows again after a drop: the row as it is now.
        row = trackRow(t, 0);
        dragOnto(row, fresh);
        tryCompare(fresh, "dropTarget", true);
        dropOnto(row, fresh);
        compare(t.card.confirming, true);
        compare(findChild(t.card, "dropAddButton").text, "Add to \"Fresh\"");
        keyClick(Qt.Key_Escape);
        tryCompare(t.card, "visible", false);
        cleanupExperimental();
    }

    // The drag card asked what to do and sent away with Escape keeps
    // nothing: the next click on a cover, on the same page, plays it (the
    // card's carrier gives its mouse grab back).
    function test_aCoverPlaysAfterTheCardIsSentAway() {
        const t = makeDragPage();
        t.fake.newPlaylists = ["Fresh"];
        waitForRendering(t.page);
        let row = trackRow(t, 0);
        const fresh = playlistRow(t, "Fresh");
        dragOnto(row, fresh);
        tryCompare(fresh, "dropTarget", true);
        dropOnto(row, fresh);
        compare(t.card.confirming, true);
        keyClick(Qt.Key_Escape);
        tryCompare(t.card, "visible", false);
        compare(t.fake.calls.length, 0, "nothing staged");
        let cover = findChild(trackRow(t, 2), "rowCell_artwork");
        mouseMove(cover, cover.width / 2, cover.height / 2);
        mouseClick(cover);
        compare(realPlayback.currentSourceId, "3", "the cover plays");
        realPlayback.stop();
        compare(t.card.visible, false);

        // And sent away mid drag, the button still down: the carrier lets
        // go of the grab it took, and the button let go after is nobody's.
        // The list may make its rows again after a drop: rows as they are now.
        row = trackRow(t, 0);
        dragOnto(row, fresh);
        compare(t.card.carried, true, "carried by the card");
        keyClick(Qt.Key_Escape);
        tryCompare(t.card, "visible", false);
        compare(t.card.carried, false, "the grab given back");
        dropOnto(row, fresh);
        compare(t.card.confirming, false, "the let go asks nothing");
        cover = findChild(trackRow(t, 2), "rowCell_artwork");
        mouseMove(cover, cover.width / 2, cover.height / 2);
        mouseClick(cover);
        compare(realPlayback.currentSourceId, "3", "the cover plays after a drag sent away");
        realPlayback.stop();
        compare(t.fake.calls.length, 0, "nothing staged");
        cleanupExperimental();
    }

    // The cover of the track loaded pauses it, and a second click plays
    // on: neither loads it again (#133).
    function test_theLoadedTracksCoverPausesAndResumes() {
        const t = makeDragPage();
        const row = trackRow(t, 2);
        const cover = findChild(row, "rowCell_artwork");
        // The row's track loaded and playing, from a file that plays (the
        // fixture's rows name files that are not there).
        const wav = stickFixture.scratchDirectory() + "/cover-play.wav";
        verify(artworkFixture.writeNoiseWav(wav, 20, 0, 7));
        realPlayback.load(t.page.format, t.page.currentPath(), row.sourceId, wav, row.title, row.artist, "", [], "", true);
        tryCompare(realPlayback, "playing", true, 5000);
        verify(cover.isCurrentTrack, "the cover's track is the one loaded");
        const serial = realPlayback.trackSerial;
        mouseMove(cover, cover.width / 2, cover.height / 2);
        mouseClick(cover);
        tryCompare(realPlayback, "playing", false, 5000, "a click pauses it");
        compare(realPlayback.trackSerial, serial, "without loading the track again");
        mouseClick(cover);
        tryCompare(realPlayback, "playing", true, 5000, "a second click plays on");
        compare(realPlayback.trackSerial, serial, "still the same load");
        compare(realPlayback.currentFilePath === undefined || realPlayback.currentFilePath === wav, true);
        realPlayback.stop();
        cleanupExperimental();
    }

    // A track without a file: the key on its cover is disabled and the
    // cover says why, and a click there opens the details pane as one on
    // the rest of the row does (#133).
    function test_aCoverWithoutAFileSaysWhyAndOpensTheDetails() {
        realPlayback.stop();
        const t = makeDragPage(false);
        const row = trackRow(t, 0);
        compare(row.filePath, "");
        compare(row.streamingSource, "");
        const cover = findChild(row, "rowCell_artwork");
        const key = findChild(cover, "rowPlayButton");
        mouseMove(cover, cover.width / 2, cover.height / 2);
        tryCompare(key, "visible", true);
        compare(key.enabled, false, "nothing to play");
        tryVerify(() => cover.ToolTip.visible, 2000, "the cover says why");
        compare(cover.ToolTip.text, "No audio file for this track on the stick");
        compare(t.page.trackPanelOpen, false);
        mouseClick(cover);
        compare(t.page.trackPanelOpen, true, "the click opens the details pane");
        compare(findChild(t.page, "trackDetailPanel").trackSourceId, row.sourceId);
        compare(realPlayback.hasTrack, false, "and plays nothing");
        cleanupExperimental();
    }

    // With drags on, a row still opens the details pane on a click and its
    // menu on a right click or a press and hold, and its cover still plays.
    function test_aDraggableRowStillClicks() {
        const t = makeDragPage();
        const row = trackRow(t, 2);
        const at = grabPoint(row);
        mouseClick(row, at.x, at.y);
        compare(t.page.trackPanelOpen, true, "a click opens the details pane");
        compare(findChild(t.page, "trackDetailPanel").trackSourceId, "3");
        compare(t.card.visible, false, "and drags nothing");
        const menu = findChild(t.page, "trackMenu");
        mouseClick(row, at.x, at.y, Qt.RightButton);
        tryCompare(menu, "opened", true);
        menu.close();
        tryCompare(menu, "visible", false);
        mousePress(row, at.x, at.y);
        tryCompare(menu, "opened", true, 3000, "a press and hold opens the menu");
        mouseRelease(row, at.x, at.y);
        menu.close();
        tryCompare(menu, "visible", false);
        const cover = findChild(row, "rowCell_artwork");
        mouseClick(cover);
        compare(realPlayback.currentSourceId, "3", "the cover plays");
        realPlayback.stop();
        compare(t.card.visible, false);
        cleanupExperimental();
    }

    // A track without a file (here the held rows without one, or a
    // streaming one) cannot be dragged. (Experimental off, as every drag
    // page here: graduated 2026-11-19, the other drag tests prove a track
    // with a file drags without it.)
    function test_nothingDragsWithoutAFile() {
        const t = makeDragPage(false);
        compare(t.page.trackDragCard, t.card, "the drag card is there with Experimental off");
        const row = trackRow(t, 0);
        compare(row.filePath, "");
        dragOnto(row, playlistRow(t, "Held Playlist"));
        compare(t.page.dragging, false, "no file");
        dropOnto(row, playlistRow(t, "Held Playlist"));
        compare(t.card.confirming, false);
        verify(!t.card.canDrag({filePath: "/nonexistent/s.mp3", streamingSource: "TIDAL"}), "a streaming track");
        verify(t.card.canDrag({filePath: "/nonexistent/s.mp3", streamingSource: ""}));
        compare(t.fake.calls.length, 0);
        cleanupExperimental();
    }

    // The real drag over the playlist shown: held over the gap before the
    // fourth row, the card says to hold, then the gap opens, the rows from
    // there move down a row (the Translate on the real rows), and the card
    // stands back. Let go there, the move is staged with
    // the place the track takes, and the card fades as on any release
    // that is not on a playlist: no question asked. Over a playlist row the
    // gap never opens, however long the pointer waits.
    function test_theRealDragReordersThePlaylistShown() {
        const t = makeDragPage();
        realAppSettings.hideStreamingTracks = false;
        t.page.selectPlaylist(t.controller.playlistNames.indexOf("Held Playlist") + 1, "Held Playlist", false);
        waitForRendering(t.page);
        const gap = findChild(t.page, "playlistDropGap");
        verify(gap.orderShown);
        gap.hoverDelay = 400;
        const row = trackRow(t, 0);
        compare(row.title, "Held Track 1000");
        const rowsY = [];
        for (let i = 0; i < 6; ++i) {
            rowsY.push(t.list.itemAtIndex(i).mapToItem(t.list, 0, 0).y);
        }

        // Over a playlist row first, for longer than gap.hoverDelay. The row
        // must not open the playlist meanwhile (a slow machine passes
        // springLoadDelay while the drag gets there), so it waits longer.
        t.sidebar.springLoadDelay = 60000;
        const target = playlistRow(t, "Held Reversed");
        dragOnto(row, target);
        compare(t.page.dragging, true);
        tryCompare(target, "dropTarget", true);
        wait(gap.hoverDelay * 3);
        compare(gap.hovering, false, "the list hears nothing of a drag over the sidebar");
        compare(gap.gapIndex, -1, "no gap over a playlist row");
        compare(t.list.itemAtIndex(3).mapToItem(t.list, 0, 0).y, rowsY[3], "no row moved");
        compare(findChild(t.card, "dragHint").text, "Already in \"Held Reversed\"", "the card says what a drop does");

        // Then over the line between the third and fourth rows.
        const line = trackRow(t, 3);
        const at = line.mapToItem(row, grabPoint(line).x, 0);
        for (let i = 1; i <= 3; ++i) {
            mouseMove(row, at.x - 40 * (3 - i), at.y, 0, Qt.LeftButton);
        }
        mouseMove(row, at.x, at.y + 1, 0, Qt.LeftButton);
        // A drag's moves reach the drop areas from the event loop.
        tryVerify(() => !target.dropTarget, 2000, "the sidebar lets go of it over the list");
        tryCompare(gap, "hovering", true);
        compare(findChild(t.card, "dragHint").text, "Hold to move it here");
        tryCompare(gap, "gapIndex", 3, 3000);
        compare(findChild(t.card, "dragHint").visible, false, "the gap's own row says it now");
        compare(t.card.dimmed, true);
        for (let i = 0; i < 6; ++i) {
            const shift = i >= 3 ? gap.rowHeight : 0;
            tryCompare(t.list.itemAtIndex(i).transform[0], "y", shift, 2000, "row " + i + " shifted by " + shift);
            compare(t.list.itemAtIndex(i).mapToItem(t.list, 0, 0).y, rowsY[i] + shift, "row " + i + " drawn there");
        }
        compare(findChild(t.page, "dropGapGhost").visible, true);
        waitForRendering(t.page);
        saveScreenshot(t.page, "browse_reorder_real_drag");

        mouseRelease(row, at.x, at.y + 1, Qt.LeftButton);
        compare(JSON.stringify(t.fake.calls), JSON.stringify([["move", "/nonexistent/TESTSTICK/PIONEER",
                "/nonexistent/TESTSTICK/Engine Library", "Held Playlist", "/nonexistent/HELD/Contents/held-1000.mp3",
                "Held Track 1000", 2]]), "third place, counted without its own row");
        compare(t.card.confirming, false, "the list's accept is no playlist drop");
        tryCompare(t.card, "visible", false);
        compare(gap.gapIndex, -1);
        for (let i = 0; i < 6; ++i) {
            tryCompare(t.list.itemAtIndex(i).transform[0], "y", 0, 2000);
        }
        cleanupExperimental();
    }

    // The drop gap measures rows with the size they have now.
    function reorderAtRowSize(stop) {
        const t = makeDragPage();
        realAppSettings.hideStreamingTracks = false;
        t.page.selectPlaylist(t.controller.playlistNames.indexOf("Held Playlist") + 1, "Held Playlist", false);
        zoomTo(t, stop);
        const gap = findChild(t.page, "playlistDropGap");
        compare(gap.rowHeight, t.page.rowHeight, "the gap measures the rows' height");
        gap.hoverDelay = 400;
        const row = trackRow(t, 0);
        const target = playlistRow(t, "Held Reversed");
        dragOnto(row, target);
        compare(t.page.dragging, true);
        const line = trackRow(t, 3);
        const at = line.mapToItem(row, grabPoint(line).x, 0);
        for (let i = 1; i <= 3; ++i) {
            mouseMove(row, at.x - 40 * (3 - i), at.y, 0, Qt.LeftButton);
        }
        mouseMove(row, at.x, at.y + 1, 0, Qt.LeftButton);
        tryCompare(gap, "gapIndex", 3, 3000, "the gap opens before the fourth row");
        mouseRelease(row, at.x, at.y + 1, Qt.LeftButton);
        compare(t.fake.calls.length, 1);
        compare(t.fake.calls[0][6], 2, "third place, counted without its own row");
        cleanupExperimental();
    }

    function test_theRealDragReordersAtCompact() {
        reorderAtRowSize(0);
    }

    function test_theRealDragReordersAtLarge() {
        reorderAtRowSize(3);
    }

    // ---- Spring-loaded playlists, and a track from elsewhere put in place ----

    function showPlaylist(t, name) {
        t.page.selectPlaylist(t.controller.playlistNames.indexOf(name) + 1, name, false);
        waitForRendering(t.page);
    }

    // Moves the pointer, still held, from wherever it is onto the line
    // above `line` (a track row), in steps.
    function moveOntoLine(grabber, line) {
        const at = line.mapToItem(grabber, grabPoint(line).x, 0);
        for (let i = 1; i <= 3; ++i) {
            mouseMove(grabber, at.x - 40 * (3 - i), at.y + 1, 0, Qt.LeftButton);
        }
        mouseMove(grabber, at.x, at.y + 1, 0, Qt.LeftButton);
        return at;
    }

    // A dragged row held over a playlist that takes it opens that playlist
    // after springLoadDelay, not before; another row starts the wait again.
    // The drag goes on in the playlist opened (the list under it rebuilt),
    // the card says what happened, and a release at a place there pins the
    // card with Add and Move, Move taking the track out of the playlist it
    // was picked up in, not the one opened.
    function test_holdingATrackOverAPlaylistOpensIt() {
        const t = makeDragPage();
        realAppSettings.hideStreamingTracks = false;
        t.fake.newPlaylists = ["Fresh"];
        showPlaylist(t, "Held Playlist");
        t.sidebar.springLoadDelay = 600;
        const row = trackRow(t, 0);
        compare(row.title, "Held Track 1000");
        const reversed = playlistRow(t, "Held Reversed");
        const fresh = playlistRow(t, "Fresh");

        // Over a row and off the sidebar again before the delay: nothing.
        dragOnto(row, reversed);
        tryCompare(reversed, "dropTarget", true);
        moveOnto(row, trackRow(t, 3));
        tryVerify(() => !reversed.dropTarget, 2000);
        wait(t.sidebar.springLoadDelay + 300);
        compare(t.page.shownPlaylist, "Held Playlist", "left before the delay: not opened");

        moveOnto(row, reversed);
        tryCompare(reversed, "dropTarget", true);
        wait(350);
        compare(t.page.shownPlaylist, "Held Playlist", "not before the delay");
        moveOnto(row, fresh);
        tryCompare(fresh, "dropTarget", true);
        wait(350);
        compare(t.page.shownPlaylist, "Held Playlist", "another row starts the wait again");
        tryCompare(t.page, "shownPlaylist", "Fresh", 3000);
        compare(t.page.dragging, true, "the drag goes on");
        compare(findChild(t.card, "dragHint").text, "Opened \"Fresh\": drop it where it goes");
        verify(fresh.isCurrent, "the sidebar marks it");
        tryCompare(t.list, "count", 0, 3000);
        waitForRendering(t.page);
        saveScreenshot(t.page, "browse_spring_loaded");

        // Over the list (empty): the place a track from elsewhere is added.
        // The row the drag began on went with the list it was in: the card
        // carries the drag, and the pointer is driven from the list now.
        const gap = findChild(t.page, "playlistDropGap");
        mouseMove(t.list, t.list.width / 2 - 20, 20, 0, Qt.LeftButton);
        mouseMove(t.list, t.list.width / 2, 20, 0, Qt.LeftButton);
        tryCompare(gap, "gapIndex", 0, 3000);
        compare(findChild(t.page, "dropGapLabel").text, "Add track here");
        compare(t.page.dragging, true, "still carried");
        mouseRelease(t.list, t.list.width / 2, 20, Qt.LeftButton);
        compare(t.fake.calls.length, 0, "nothing staged on the drop");
        compare(t.card.confirming, true, "the card asks");
        compare(t.card.targetPlaylist, "Fresh");
        compare(findChild(t.card, "dropAddButton").text, "Add to \"Fresh\"");
        const move = findChild(t.card, "dropMoveButton");
        compare(move.visible, true, "picked up in Held Playlist");
        compare(t.card.moveFrom, "Held Playlist");
        clickDropChoice(t, move);
        const file = "/nonexistent/HELD/Contents/held-1000.mp3";
        compare(JSON.stringify(t.fake.calls), JSON.stringify([
            ["add", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Fresh", file,
             "Held Track 1000", 0],
            ["remove", "Held Playlist", file, "Held Track 1000"]]), "one add at the place, then the removal");
        tryCompare(t.card, "visible", false);
        cleanupExperimental();
    }

    // Matching results with fixed memberships, once a refresh due will
    // not replace them; returns the panel.
    function showResults(t, results) {
        t.page.matchingPanelOpen = true;
        const matching = findChild(t.page, "matchingPage");
        waitForRendering(t.page);
        tryCompare(findChild(matching, "refreshDebounce"), "running", false);
        matching.candidates = results.map(r => Object.assign({sourceId: "7", artist: "Someone", key: "8A",
            keyRelation: "", camelotLabel: "8A", bpm: 124, rating: -1, durationSeconds: 245, streamingSource: "",
            artworkPath: "", fallbackArtworkPath: "", cues: []}, r));
        waitForRendering(t.page);
        return matching;
    }
    function resultDragArea(matching, title) {
        let found = null;
        function walk(item) {
            if (item.objectName === "candidateDragArea" && item.track && item.track.title === title) {
                found = item;
            }
            for (let i = 0; i < item.children.length; ++i) {
                walk(item.children[i]);
            }
        }
        walk(matching);
        verify(found !== null, "a drag area for " + title);
        return found;
    }

    // A track not in the playlist shown, dragged over the list, gets a
    // place: the rows make room, the faded copy says "Add track here", and
    // the release pins the card, the gap held open, with Add only (it came
    // from no playlist shown); Add stages one add, at that place. Escape
    // lets it go instead, nothing staged.
    function test_aTrackFromElsewhereIsAddedAtItsPlace() {
        const t = makeDragPage();
        realAppSettings.hideStreamingTracks = false;
        showPlaylist(t, "Held Playlist");
        const matching = showResults(t, [{title: "Stranger", filePath: "/nonexistent/x.mp3", playlistNames: ["Other"]}]);
        const area = resultDragArea(matching, "Stranger");
        const gap = findChild(t.page, "playlistDropGap");
        const rowsY = [];
        for (let i = 0; i < 6; ++i) {
            rowsY.push(t.list.itemAtIndex(i).mapToItem(t.list, 0, 0).y);
        }

        const start = Qt.point(area.width / 2, area.height / 2);
        mousePress(area, start.x, start.y, Qt.LeftButton);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(area, start.x - 8 * i, start.y, 0, Qt.LeftButton);
        }
        const at = moveOntoLine(area, trackRow(t, 2));
        tryCompare(gap, "gapIndex", 2, 3000);
        compare(gap.addsTrack, true);
        compare(findChild(t.page, "dropGapLabel").text, "Add track here");
        compare(findChild(t.page, "dropGapTitle").text, "Stranger");
        for (let i = 0; i < 6; ++i) {
            tryCompare(t.list.itemAtIndex(i).transform[0], "y", i >= 2 ? gap.rowHeight : 0, 2000, "row " + i);
        }
        waitForRendering(t.page);
        saveScreenshot(t.page, "browse_add_at_place");
        mouseRelease(area, at.x, at.y + 1, Qt.LeftButton);
        compare(t.card.confirming, true);
        compare(t.fake.calls.length, 0);
        compare(t.card.targetIndex, 2);
        compare(findChild(t.card, "dropAddButton").text, "Add to \"Held Playlist\"");
        compare(findChild(t.card, "dropMoveButton").visible, false, "from no playlist: nothing to move out of");
        compare(t.list.itemAtIndex(3).transform[0].y, gap.rowHeight, "the gap held open while the card asks");
        compare(findChild(t.page, "dropGapLabel").text, "Add track here");
        tryCompare(t.card, "opacity", 1);
        tryCompare(t.card, "standBack", 1);
        waitForRendering(t.page);
        saveScreenshot(t.page, "browse_add_at_place_confirm");
        keyClick(Qt.Key_Escape);
        tryCompare(t.card, "visible", false);
        compare(t.fake.calls.length, 0, "Escape stages nothing");
        tryCompare(t.list.itemAtIndex(3).transform[0], "y", 0, 2000);

        // Again, and Add.
        mousePress(area, start.x, start.y, Qt.LeftButton);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(area, start.x - 8 * i, start.y, 0, Qt.LeftButton);
        }
        moveOntoLine(area, trackRow(t, 4));
        tryCompare(gap, "gapIndex", 4, 3000);
        const at4 = trackRow(t, 4).mapToItem(area, grabPoint(trackRow(t, 4)).x, 1);
        mouseRelease(area, at4.x, at4.y, Qt.LeftButton);
        compare(t.card.confirming, true);
        clickDropChoice(t, findChild(t.card, "dropAddButton"));
        compare(JSON.stringify(t.fake.calls), JSON.stringify([
            ["add", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Held Playlist",
             "/nonexistent/x.mp3", "Stranger", 4]]), "one add, at the place");
        tryCompare(t.card, "visible", false);
        cleanupExperimental();
    }

    // A result picked up in the playlist shown, carried by spring-loading
    // into another it is not in: the gap there adds it, and Move takes it
    // out of the one it came from.
    function test_aTrackCarriedToAnotherPlaylistCanBeMovedThere() {
        const t = makeDragPage();
        realAppSettings.hideStreamingTracks = false;
        showPlaylist(t, "Held Playlist");
        t.sidebar.springLoadDelay = 300;
        const matching = showResults(t, [{title: "Carried", filePath: "/nonexistent/c.mp3",
                                          playlistNames: ["Held Playlist"]}]);
        const area = resultDragArea(matching, "Carried");
        const gap = findChild(t.page, "playlistDropGap");
        dragOnto(area, playlistRow(t, "Held Reversed"));
        tryCompare(t.page, "shownPlaylist", "Held Reversed", 3000);
        compare(findChild(t.card, "dragHint").text, "Opened \"Held Reversed\": drop it where it goes");
        tryCompare(t.list, "count", 6);
        waitForRendering(t.page);
        const at = moveOntoLine(area, trackRow(t, 1));
        tryCompare(gap, "gapIndex", 1, 3000);
        compare(findChild(t.page, "dropGapLabel").text, "Add track here");
        mouseRelease(area, at.x, at.y + 1, Qt.LeftButton);
        compare(t.card.confirming, true);
        compare(t.card.moveFrom, "Held Playlist", "where it was picked up, not the playlist opened");
        compare(findChild(t.card, "dropMoveButton").text, "Move to \"Held Reversed\"");
        clickDropChoice(t, findChild(t.card, "dropMoveButton"));
        compare(JSON.stringify(t.fake.calls), JSON.stringify([
            ["add", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Held Reversed",
             "/nonexistent/c.mp3", "Carried", 1],
            ["remove", "Held Playlist", "/nonexistent/c.mp3", "Carried"]]));
        tryCompare(t.card, "visible", false);
        cleanupExperimental();
    }

    // ---- A drop settles without jumping back ----

    // Every frame or so, the lowest a row has been drawn (its y in the list,
    // the gap's room included) while `watching` holds.
    Component {
        id: rowWatchComponent
        Timer {
            property var list: null
            property string title: ""
            property var watching: () => true
            property real lowest: 1e9
            property int samples: 0
            interval: 8
            repeat: true
            running: true
            onTriggered: {
                if (!watching()) {
                    return;
                }
                for (let i = 0; i < list.count; ++i) {
                    const item = list.itemAtIndex(i);
                    if (item && item.title === title) {
                        lowest = Math.min(lowest, item.mapToItem(list, 0, 0).y);
                        ++samples;
                    }
                }
            }
        }
    }

    // A track of the playlist shown, let go at a gap: the move is staged a
    // moment later, as the real controller stages it. Until the list shows
    // it the gap stays open, the rows below it never back at their old
    // place; then the rows slide into the new order, the moved row where
    // the gap was.
    function test_aDroppedMoveSettlesWithoutJumpingBack() {
        const t = makeDragPage();
        realAppSettings.hideStreamingTracks = false;
        t.fake.asyncStaging = true;
        showPlaylist(t, "Held Playlist");
        const gap = findChild(t.page, "playlistDropGap");
        const row = trackRow(t, 0);
        const rowHeight = gap.rowHeight;
        // "Held Track 1003" is the fourth row: below the gap before it.
        const below = trackRow(t, 3);
        compare(below.title, "Held Track 1003");
        const oldY = below.mapToItem(t.list, 0, 0).y;

        dragOnto(row, trackRow(t, 1));
        const at = moveOntoLine(row, trackRow(t, 3));
        tryCompare(gap, "gapIndex", 3, 3000);
        tryVerify(() => below.mapToItem(t.list, 0, 0).y >= oldY + rowHeight - 0.5, 2000, "room made");
        const watch = createTemporaryObject(rowWatchComponent, testCase, {list: t.list, title: "Held Track 1003",
            watching: () => Object.keys(t.fake.pendingMoves).length === 0});
        const resets = createTemporaryObject(signalSpyComponent, testCase,
                                             {target: t.controller.tracks, signalName: "modelReset"});
        const rowMoves = createTemporaryObject(signalSpyComponent, testCase,
                                               {target: t.controller.tracks, signalName: "rowsMoved"});
        mouseRelease(row, at.x, at.y + 1, Qt.LeftButton);
        compare(JSON.stringify(t.fake.calls[0].slice(3)), JSON.stringify(["Held Playlist",
                "/nonexistent/HELD/Contents/held-1000.mp3", "Held Track 1000", 2]));
        compare(Object.keys(t.fake.pendingMoves).length, 0, "not staged yet");
        compare(findChild(t.page, "dropGapGhost").visible, true, "the gap held open");
        tryVerify(() => Object.keys(t.fake.pendingMoves).length > 0, 3000, "staged");
        verify(watch.samples > 5, "watched: " + watch.samples);
        verify(watch.lowest >= oldY + rowHeight - 0.5,
               "the row below the gap stayed down until the move showed: lowest " + watch.lowest + ", old " + oldY);
        // Then the new order, slid into: 1001, 1002, 1000, 1003, ...
        tryCompare(findChild(t.page, "dropGapGhost"), "visible", false, 3000);
        const titles = () => {
            const result = [];
            for (let i = 0; i < 6; ++i) {
                result.push(t.controller.tracks.trackAt(i).title);
            }
            return result;
        };
        compare(JSON.stringify(titles()), JSON.stringify(["Held Track 1001", "Held Track 1002", "Held Track 1000",
                "Held Track 1003", "Held Track 1004", "Held Track 1005"]));
        compare(resets.count, 0, "the list not rebuilt");
        verify(rowMoves.count > 0, "its rows moved");
        tryVerify(() => t.list.itemAtIndex(2) === row, 2000, "the moved row's own delegate, slid there");
        for (let i = 0; i < 6; ++i) {
            tryVerify(() => Math.abs(t.list.itemAtIndex(i).mapToItem(t.list, 0, 0).y - i * rowHeight) < 0.5, 2000,
                      "row " + i + " settled in place");
        }
        cleanupExperimental();
    }

    // A track from elsewhere added at a place: after Add, until the add is
    // staged, the place stays open and the rows below it stay down.
    function test_aPlacedAddHoldsItsPlaceUntilStaged() {
        const t = makeDragPage();
        realAppSettings.hideStreamingTracks = false;
        t.fake.asyncStaging = true;
        showPlaylist(t, "Held Playlist");
        const matching = showResults(t, [{title: "Stranger", filePath: "/nonexistent/x.mp3", playlistNames: ["Other"]}]);
        const area = resultDragArea(matching, "Stranger");
        const gap = findChild(t.page, "playlistDropGap");
        const below = trackRow(t, 2);
        const oldY = below.mapToItem(t.list, 0, 0).y;
        const start = Qt.point(area.width / 2, area.height / 2);
        mousePress(area, start.x, start.y, Qt.LeftButton);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(area, start.x - 8 * i, start.y, 0, Qt.LeftButton);
        }
        const at = moveOntoLine(area, trackRow(t, 2));
        tryCompare(gap, "gapIndex", 2, 3000);
        mouseRelease(area, at.x, at.y + 1, Qt.LeftButton);
        compare(t.card.confirming, true);
        tryVerify(() => below.mapToItem(t.list, 0, 0).y >= oldY + gap.rowHeight - 0.5, 2000);
        const watch = createTemporaryObject(rowWatchComponent, testCase, {list: t.list, title: below.title,
            watching: () => Object.keys(t.fake.pendingAdditions).length === 0});
        clickDropChoice(t, findChild(t.card, "dropAddButton"));
        compare(t.fake.calls.length, 1);
        tryVerify(() => Object.keys(t.fake.pendingAdditions).length > 0, 3000, "staged");
        verify(watch.samples > 5, "watched: " + watch.samples);
        verify(watch.lowest >= oldY + gap.rowHeight - 0.5, "stayed down until staged: lowest " + watch.lowest);
        tryCompare(findChild(t.page, "dropGapGhost"), "visible", false, 3000);
        cleanupExperimental();
    }

    // ---- Shift and Ctrl at the drop: no popup ----

    // A result from "Held Playlist" carried into "Held Reversed", let go
    // at a place there with `modifiers` held; the card is left as it is.
    function dropCarriedWithModifiers(t, modifiers) {
        realAppSettings.hideStreamingTracks = false;
        showPlaylist(t, "Held Playlist");
        t.sidebar.springLoadDelay = 300;
        const matching = showResults(t, [{title: "Carried", filePath: "/nonexistent/c.mp3",
                                          playlistNames: ["Held Playlist"]}]);
        const area = resultDragArea(matching, "Carried");
        const gap = findChild(t.page, "playlistDropGap");
        dragOnto(area, playlistRow(t, "Held Reversed"));
        tryCompare(t.page, "shownPlaylist", "Held Reversed", 3000);
        tryCompare(t.list, "count", 6);
        waitForRendering(t.page);
        const at = moveOntoLine(area, trackRow(t, 1));
        tryCompare(gap, "gapIndex", 1, 3000);
        mouseRelease(area, at.x, at.y + 1, Qt.LeftButton, modifiers);
    }

    function test_shiftAtTheDropAddsWithoutThePopup() {
        const t = makeDragPage();
        dropCarriedWithModifiers(t, Qt.ShiftModifier);
        tryCompare(t.card, "visible", false, 3000);
        compare(t.card.confirming, false, "no popup");
        compare(JSON.stringify(t.fake.calls), JSON.stringify([
            ["add", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Held Reversed",
             "/nonexistent/c.mp3", "Carried", 1]]), "added at the place, and not moved");
        const note = findChild(t.page, "dropNote");
        compare(note.visible, true);
        compare(note.text, "\"Carried\" added to \"Held Reversed\"");
        tryCompare(note, "visible", false, 5000, "fades out by itself");
        cleanupExperimental();
    }

    function test_ctrlAtTheDropMovesWithoutThePopup() {
        const t = makeDragPage();
        dropCarriedWithModifiers(t, Qt.ControlModifier);
        tryCompare(t.card, "visible", false, 3000);
        compare(t.card.confirming, false, "no popup");
        compare(JSON.stringify(t.fake.calls), JSON.stringify([
            ["add", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Held Reversed",
             "/nonexistent/c.mp3", "Carried", 1],
            ["remove", "Held Playlist", "/nonexistent/c.mp3", "Carried"]]), "added there, taken out of the source");
        const note = findChild(t.page, "dropNote");
        compare(note.visible, true);
        compare(note.text, "\"Carried\" moved to \"Held Reversed\"");
        verify(note.y >= 0 && note.x >= 0 && note.x + note.width <= t.page.width, "inside the page");
        tryCompare(note, "visible", false, 5000, "fades out by itself");
        cleanupExperimental();
    }

    // The add asks about a library it is missing from instead of staging:
    // nothing was done, so no note, with the question as for any drop.
    function test_noNoteWhileTheAddIsOnlyAsked() {
        const t = makeDragPage();
        t.fake.missingForNextAdd = ["Engine"];
        dropCarriedWithModifiers(t, Qt.ShiftModifier);
        tryCompare(t.card, "visible", false, 3000);
        compare(t.fake.calls.length, 1);
        compare(t.fake.calls[0][0], "asked");
        const dialog = findChild(t.page, "missingLibrariesDialog");
        tryCompare(dialog, "opened", true);
        compare(findChild(t.page, "dropNote").visible, false, "no note while asked");
        findChild(t.page, "dontAddButton").clicked();
        tryCompare(dialog, "visible", false);
        wait(100);
        compare(findChild(t.page, "dropNote").visible, false, "none after Cancel either");
        cleanupExperimental();
    }

    // Staged later, with only pendingChanged to say so: the note comes
    // then, not before; for a move, once the removal is staged as well.
    function test_theNoteWaitsForTheStagingAndItsSignal() {
        const t = makeDragPage();
        t.fake.lateStaging = true;
        dropCarriedWithModifiers(t, Qt.ControlModifier);
        tryCompare(t.card, "visible", false, 3000);
        const note = findChild(t.page, "dropNote");
        compare(note.visible, false, "not before it is staged");
        // The add is staged and signalled; its removal comes a tick later.
        tryVerify(() => t.fake.isAdditionStaged("Held Reversed", "/nonexistent/c.mp3"), 3000);
        compare(t.fake.isRemovalStaged("Held Playlist", "/nonexistent/c.mp3"), false);
        wait(50);
        compare(note.visible, false, "not between the add and its removal");
        tryCompare(note, "visible", true, 3000);
        compare(t.fake.isRemovalStaged("Held Playlist", "/nonexistent/c.mp3"), true);
        compare(note.text, "\"Carried\" moved to \"Held Reversed\"");
        cleanupExperimental();
    }

    // The controller refuses with a message before it stages (here it
    // stages anyway): no note.
    function test_noNoteAfterTheControllerRefuses() {
        const t = makeDragPage();
        t.fake.lateStaging = true;
        dropCarriedWithModifiers(t, Qt.ShiftModifier);
        t.fake.errorMessage = "Refused for the test";
        tryCompare(t.card, "visible", false, 3000);
        tryVerify(() => t.fake.isAdditionStaged("Held Reversed", "/nonexistent/c.mp3"), 3000);
        wait(100);
        compare(findChild(t.page, "dropNote").visible, false);
        cleanupExperimental();
    }

    // The page's own refusal (the call answers false): no note.
    function test_noNoteWhenThePageRefuses() {
        const t = makeDragPage();
        t.fake.refuseNextAdd = true;
        dropCarriedWithModifiers(t, Qt.ShiftModifier);
        tryCompare(t.card, "visible", false, 3000);
        wait(100);
        compare(t.fake.calls.length, 0);
        // Staged by hand all the same, and signalled: still no note.
        t.fake.staged["a:Held Reversed|/nonexistent/c.mp3"] = true;
        t.fake.staged["r:Held Playlist|/nonexistent/c.mp3"] = true;
        t.fake.pendingChanged();
        wait(100);
        compare(findChild(t.page, "dropNote").visible, false);
        cleanupExperimental();
    }

    // "Add anyway" after the question: the dialog was the feedback, no
    // note comes when the add stages afterwards.
    function test_noNoteAfterAddAnyway() {
        const t = makeDragPage();
        t.fake.missingForNextAdd = ["Engine"];
        dropCarriedWithModifiers(t, Qt.ShiftModifier);
        const dialog = findChild(t.page, "missingLibrariesDialog");
        tryCompare(dialog, "opened", true);
        findChild(t.page, "addAnywayButton").clicked();
        t.fake.staged["a:Held Reversed|/nonexistent/c.mp3"] = true;
        t.fake.pendingRevision++;
        t.fake.pendingChanged();
        wait(100);
        compare(findChild(t.page, "dropNote").visible, false);
        cleanupExperimental();
    }

    function test_noModifierAtTheDropStillAsks() {
        const t = makeDragPage();
        dropCarriedWithModifiers(t, Qt.NoModifier);
        compare(t.card.confirming, true, "the popup");
        compare(t.fake.calls.length, 0, "nothing staged");
        compare(findChild(t.page, "dropNote").visible, false, "no note on a plain drop");
        const add = findChild(t.card, "dropAddButton");
        const move = findChild(t.card, "dropMoveButton");
        compare(add.ToolTip.text, "Hold Shift to add without popup");
        verify(move.ToolTip.text.indexOf(Qt.platform.os === "osx" ? "Hold \u2318 to move without popup"
                                         : "Hold Ctrl to move without popup") >= 0, move.ToolTip.text);
        keyClick(Qt.Key_Escape);
        cleanupExperimental();
    }

    // Ctrl where there is nothing to move out of (a track from no
    // playlist shown) is no Move: the popup asks as it always did; Shift
    // adds there.
    function test_ctrlWithNothingToMoveOutOfStillAsksAndShiftAdds() {
        const t = makeDragPage();
        realAppSettings.hideStreamingTracks = false;
        showPlaylist(t, "Held Playlist");
        const matching = showResults(t, [{title: "Stranger", filePath: "/nonexistent/x.mp3", playlistNames: ["Other"]}]);
        const area = resultDragArea(matching, "Stranger");
        const gap = findChild(t.page, "playlistDropGap");
        const start = Qt.point(area.width / 2, area.height / 2);
        for (const modifiers of [Qt.ControlModifier, Qt.ShiftModifier]) {
            mousePress(area, start.x, start.y, Qt.LeftButton);
            for (let i = 1; i <= 4; ++i) {
                mouseMove(area, start.x - 8 * i, start.y, 0, Qt.LeftButton);
            }
            const at = moveOntoLine(area, trackRow(t, 2));
            tryCompare(gap, "gapIndex", 2, 3000);
            mouseRelease(area, at.x, at.y + 1, Qt.LeftButton, modifiers);
            if (modifiers === Qt.ControlModifier) {
                compare(t.card.confirming, true, "Ctrl: nothing to move, the popup asks");
                compare(t.fake.calls.length, 0);
                keyClick(Qt.Key_Escape);
                tryCompare(t.card, "visible", false);
            } else {
                tryCompare(t.card, "visible", false, 3000);
                compare(t.fake.calls.length, 1, "Shift: one add");
                compare(t.fake.calls[0][0], "add");
            }
        }
        cleanupExperimental();
    }

    // Shift or Ctrl on a track already in the playlist: still the question
    // (Move to the end, Cancel), nothing staged.
    function test_modifiersOnATrackAlreadyInThePlaylistStillAsk() {
        const t = makeDragPage();
        for (const modifiers of [Qt.ShiftModifier, Qt.ControlModifier]) {
            const row = trackRow(t, 0);
            const target = playlistRow(t, "Held Playlist");
            dragOnto(row, target);
            tryCompare(target, "dropTarget", true);
            const p = target.mapToItem(row, target.width / 2, target.height / 2);
            mouseRelease(row, p.x + 1, p.y, Qt.LeftButton, modifiers);
            compare(t.card.confirming, true, "asks");
            compare(findChild(t.card, "dropMoveToEndButton").visible, true);
            compare(findChild(t.card, "dropAddButton").visible, false);
            compare(t.fake.calls.length, 0, "nothing staged");
            keyClick(Qt.Key_Escape);
            tryCompare(t.card, "visible", false);
        }
        cleanupExperimental();
    }

    // Shift and Ctrl together are neither: the popup asks.
    function test_shiftAndCtrlTogetherAsk() {
        const t = makeDragPage();
        dropCarriedWithModifiers(t, Qt.ShiftModifier | Qt.ControlModifier);
        compare(t.card.confirming, true);
        compare(t.fake.calls.length, 0);
        keyClick(Qt.Key_Escape);
        cleanupExperimental();
    }

    // Shift on a playlist row of the sidebar adds there, no popup.
    function test_shiftOnASidebarPlaylistRowAdds() {
        const t = makeDragPage();
        t.fake.newPlaylists = ["Fresh"];
        const row = trackRow(t, 0);
        const target = playlistRow(t, "Fresh");
        dragOnto(row, target);
        tryCompare(target, "dropTarget", true);
        const p = target.mapToItem(row, target.width / 2, target.height / 2);
        mouseRelease(row, p.x + 1, p.y, Qt.LeftButton, Qt.ShiftModifier);
        tryCompare(t.card, "visible", false, 3000);
        compare(t.fake.calls.length, 1);
        compare(t.fake.calls[0][0], "add");
        compare(t.fake.calls[0][3], "Fresh");
        compare(findChild(t.page, "dropNote").text.indexOf("added to \"Fresh\"") > 0, true, "said at the sidebar row");
        cleanupExperimental();
    }

    // A Shift release over nothing must not linger into a later drag:
    // the next, a plain one from a popup, asks.
    function test_aShiftReleaseOnNothingDoesNotLeakIntoALaterDrag() {
        const t = makeDragPage();
        t.fake.newPlaylists = ["Fresh"];
        const row = trackRow(t, 0);
        const start = grabPoint(row);
        mousePress(row, start.x, start.y, Qt.LeftButton);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(row, start.x - 6 * i, start.y + 2 * i, 0, Qt.LeftButton);
        }
        tryCompare(t.card, "dragging", true, 2000, "the carried drag started");
        compare(t.card.carried, true);
        mouseRelease(row, start.x - 30, start.y + 10, Qt.LeftButton, Qt.ShiftModifier);
        tryCompare(t.card, "visible", false, 3000);
        compare(t.fake.calls.length, 0);

        const p = openTestPopup(t, "Held Playlist");
        const fresh = playlistRow(t, "Fresh");
        verify(dropEnterOver(t, fresh, popupPayload(p, 0)));
        verify(dropReleaseOver(t, fresh));
        compare(t.card.confirming, true, "asks");
        compare(t.fake.calls.length, 0);
        keyClick(Qt.Key_Escape);
        p.popup.close();
        cleanupExperimental();
    }

    // A drag from a popup let go with Shift or Ctrl chooses at once.
    function test_aPopupDropWithModifiersChoosesAtOnce() {
        const t = makeDragPage();
        t.fake.newPlaylists = ["Fresh"];
        const p = openTestPopup(t, "Held Playlist");
        const fresh = playlistRow(t, "Fresh");
        verify(dropEnterOver(t, fresh, popupPayload(p, 0)));
        const at = dropPoint(t, fresh, fresh.width / 2, fresh.height / 2);
        verify(t.page.popupDropRelease(at.x, at.y, Qt.ShiftModifier), "taken");
        tryCompare(t.card, "visible", false, 3000);
        compare(t.fake.calls.length, 1, "one add");
        compare(t.fake.calls[0][0], "add");
        verify(dropEnterOver(t, fresh, popupPayload(p, 1)));
        verify(t.page.popupDropRelease(at.x, at.y, Qt.ControlModifier), "taken");
        tryCompare(t.card, "visible", false, 3000);
        verify(t.fake.calls.some(c => c[0] === "remove"), "Ctrl moved: a remove from the source");
        p.popup.close();
        cleanupExperimental();
    }

    // ---- Scrolling while dragging ----

    // Held at the bottom edge of the track list, longer than it is tall,
    // the list scrolls down, steadily, and stops at its end; held in the
    // middle it stays; at the top edge it scrolls back up.
    function test_theTrackListScrollsAtItsEdgeDuringADrag() {
        const t = makeDragPage(true, 30);
        const scroller = findChild(t.page, "trackListAutoScroller");
        const row = trackRow(t, 0);
        verify(t.list.contentHeight > t.list.height, "more rows than fit");
        compare(t.list.contentY, scroller.minContentY);
        const start = grabPoint(row);
        mousePress(row, start.x, start.y, Qt.LeftButton);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(row, start.x, start.y + 6 * i, 0, Qt.LeftButton);
        }
        compare(t.page.dragging, true);
        // The middle of the list: nothing moves.
        mouseMove(t.list, start.x, t.list.height / 2, 0, Qt.LeftButton);
        wait(300);
        compare(t.list.contentY, scroller.minContentY, "not in an edge zone");
        // The bottom edge.
        mouseMove(t.list, start.x, t.list.height - scroller.edge / 2, 0, Qt.LeftButton);
        tryVerify(() => t.list.contentY > scroller.minContentY + 20, 2000, "scrolls down");
        const early = t.list.contentY;
        wait(200);
        verify(t.list.contentY > early, "steadily");
        tryCompare(t.list, "contentY", scroller.maxContentY, 15000, "to the end");
        wait(300);
        compare(t.list.contentY, scroller.maxContentY, "and stops there");
        compare(scroller.direction, 0);
        // The top edge: back up.
        mouseMove(t.list, start.x, scroller.edge / 2, 0, Qt.LeftButton);
        tryVerify(() => t.list.contentY < scroller.maxContentY - 20, 2000, "scrolls up");
        mouseMove(t.list, start.x, t.list.height / 2, 0, Qt.LeftButton);
        const left = t.list.contentY;
        wait(300);
        compare(t.list.contentY, left, "stops on leaving the zone");
        mouseRelease(t.list, start.x, t.list.height / 2, Qt.LeftButton);
        keyClick(Qt.Key_Escape);
        tryCompare(t.card, "visible", false);
        cleanupExperimental();
    }

    // The sidebar too: many playlists, the pointer held at its bottom edge.
    function test_theSidebarScrollsAtItsEdgeDuringADrag() {
        const t = makeDragPage();
        const names = [];
        for (let i = 0; i < 30; ++i) {
            names.push("New " + (100 + i));
        }
        t.fake.newPlaylists = names;
        waitForRendering(t.page);
        const scroller = findChild(t.page, "sidebarAutoScroller");
        verify(t.sidebar.contentHeight > t.sidebar.height, "more playlists than fit");
        const before = t.sidebar.contentY;
        const row = trackRow(t, 0);
        const start = grabPoint(row);
        mousePress(row, start.x, start.y, Qt.LeftButton);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(row, start.x - 6 * i, start.y, 0, Qt.LeftButton);
        }
        mouseMove(t.sidebar, t.sidebar.width / 2, t.sidebar.height / 2, 0, Qt.LeftButton);
        wait(300);
        compare(t.sidebar.contentY, before, "not in an edge zone");
        mouseMove(t.sidebar, t.sidebar.width / 2, t.sidebar.height - scroller.edge / 2, 0, Qt.LeftButton);
        tryVerify(() => t.sidebar.contentY > before + 20, 2000, "scrolls down");
        tryCompare(t.sidebar, "contentY", scroller.maxContentY, 15000, "to the end");
        wait(300);
        compare(t.sidebar.contentY, scroller.maxContentY, "and stops there");
        mouseMove(t.sidebar, t.sidebar.width / 2, t.sidebar.height / 2, 0, Qt.LeftButton);
        mouseRelease(t.sidebar, t.sidebar.width / 2, t.sidebar.height / 2, Qt.LeftButton);
        // Let go on a playlist: the card asks; Escape lets it go.
        keyClick(Qt.Key_Escape);
        tryCompare(t.card, "visible", false);
        cleanupExperimental();
    }

    // A Matching result drags to a playlist as a Browse row does; a
    // streaming one does not.
    function test_aMatchingResultDragsToAPlaylist() {
        const t = makeDragPage();
        t.page.matchingPanelOpen = true;
        const matching = findChild(t.page, "matchingPage");
        waitForRendering(t.page);
        // Results of our own, once a refresh due will not replace them.
        tryCompare(findChild(matching, "refreshDebounce"), "running", false);
        matching.candidates = [
            {sourceId: "7", title: "Match", artist: "Someone", key: "8A", keyRelation: "", camelotLabel: "8A", bpm: 124,
             rating: -1, durationSeconds: 245, filePath: "/nonexistent/m.mp3", streamingSource: "", artworkPath: "",
             fallbackArtworkPath: "", playlistNames: [], cues: []},
            {sourceId: "8", title: "Streamed", artist: "Someone", key: "8A", keyRelation: "", camelotLabel: "8A", bpm: 124,
             rating: -1, durationSeconds: 245, filePath: "/nonexistent/s.mp3", streamingSource: "TIDAL", artworkPath: "",
             fallbackArtworkPath: "", playlistNames: [], cues: []}];
        waitForRendering(t.page);
        // A result's drag area, found afresh each time: staging can
        // rebuild the list.
        function dragArea(title) {
            let found = null;
            function walk(item) {
                if (item.objectName === "candidateDragArea" && item.track && item.track.title === title) {
                    found = item;
                }
                for (let i = 0; i < item.children.length; ++i) {
                    walk(item.children[i]);
                }
            }
            walk(matching);
            verify(found !== null, "a drag area for " + title);
            return found;
        }
        const target = playlistRow(t, "Held Playlist");
        let area = dragArea("Streamed");
        dragOnto(area, target);
        compare(t.page.dragging, false, "a streaming result");
        dropOnto(area, target);
        compare(t.card.confirming, false);

        area = dragArea("Match");
        dragOnto(area, target);
        compare(t.page.dragging, true);
        compare(t.page.draggedTrack.title, "Match");
        compare(findChild(t.card, "dragBpm").text, "124");
        compare(findChild(t.card, "dragDuration").text, "4:05");
        tryCompare(target, "dropTarget", true);
        waitForRendering(t.page);
        saveScreenshot(t.page, "matching_drag_over_playlist");
        dropOnto(area, target);
        compare(t.card.confirming, true);
        compare(t.fake.calls.length, 0);
        clickDropChoice(t, findChild(t.card, "dropAddButton"));
        compare(JSON.stringify(t.fake.calls[0]), JSON.stringify(["add", "/nonexistent/TESTSTICK/PIONEER",
                "/nonexistent/TESTSTICK/Engine Library", "Held Playlist", "/nonexistent/m.mp3", "Match"]));
        tryCompare(t.card, "visible", false);

        cleanupExperimental();
    }

    // ---- Matching Tracks as a popup window (#372) ----

    // The panel's header button opens the panel in a window of its own:
    // the very page moves into it, so the window shows the same Source as
    // the panel. Asking again raises the one window; closing the window
    // moves the page back to the panel, which stays open.
    function test_theMatchingPanelOpensAsAPopupWindow() {
        const t = makeDragPage();
        t.page.toggleAnchor(trackRow(t, 0));
        compare(t.page.matchingPanelOpen, true);
        waitForRendering(t.page);
        const matching = findChild(t.page, "matchingPage");
        verify(matching !== null);
        const button = findChild(matching, "matchingPopupButton");
        verify(button !== null, "the header has the popup button");
        compare(button.text, "Open as popup");
        mouseClick(button);
        const popup = t.page.matchingPopup;
        verify(popup !== null, "the popup window opened");
        tryCompare(popup, "visible", true);
        compare(popup.title, "Matching Tracks");
        compare(popup.transientParent, t.page.Window.window);
        // The page itself is in the window, not a copy of it (reparenting
        // is visual, so the window's contentItem holds it).
        compare(matching.parent, popup.contentItem, "the same page is in the window");
        compare(findChild(popup.contentItem, "matchingPage"), matching);
        compare(matching.inPopup, true);
        compare(matching.anchorTitle, trackRow(t, 0).title, "the Source went with it");
        // The panel's pane is out of the way while the window is open.
        compare(findChild(t.page, "matchingPanelPane").visible, false);
        // Asking again raises the one window.
        compare(t.page.openMatchingPopup(), popup, "the same window");
        // Closing the window moves the page back to the panel.
        popup.close();
        tryVerify(() => t.page.matchingPopup === null, 5000, "the popup is gone");
        compare(findChild(t.page, "matchingPage"), matching, "the page is back in the panel");
        compare(matching.parent, findChild(t.page, "matchingPanelPane"));
        compare(matching.inPopup, false);
        compare(findChild(t.page, "matchingPanelPane").visible, true);
        compare(t.page.matchingPanelOpen, true, "the panel is still open");
        cleanupExperimental();
    }

    // The popup stays in step with Browse: it is the panel's own page, and
    // a new anchor picked in Browse while the window is open is the one
    // the window shows.
    function test_theMatchingPopupStaysInStepWithBrowse() {
        const t = makeDragPage();
        t.page.toggleAnchor(trackRow(t, 0));
        const matching = showResults(t, [{title: "Match One"}, {title: "Match Two"}]);
        mouseClick(findChild(matching, "matchingPopupButton"));
        const popup = t.page.matchingPopup;
        verify(popup !== null);
        tryCompare(popup, "visible", true);
        compare(matching.parent, popup.contentItem, "the window holds the panel's page");
        const list = findChild(matching, "candidatesList");
        tryCompare(list, "count", 2, 5000, "the window's list is the panel's results");
        // Another row becomes the anchor in Browse while the window is open.
        t.page.toggleAnchor(trackRow(t, 1));
        compare(matching.anchorSourceId, trackRow(t, 1).sourceId, "the window's page follows the anchor");
        compare(matching.anchorTitle, trackRow(t, 1).title);
        popup.close();
        tryVerify(() => t.page.matchingPopup === null, 5000);
        cleanupExperimental();
    }

    // A result dragged out of the popup window is a system drag of
    // seabass/track with the page's token, naming the matching list; over
    // Browse the page takes it, and a drop on a playlist stages the same
    // add as a drag from a Browse row (with no playlist to move out of,
    // only Add is offered).
    function test_aMatchingResultDragsFromThePopupToAPlaylist() {
        const t = makeDragPage();
        t.page.toggleAnchor(trackRow(t, 0));
        const matching = showResults(t, [{title: "Match", filePath: "/nonexistent/m.mp3"}]);
        mouseClick(findChild(matching, "matchingPopupButton"));
        const popup = t.page.matchingPopup;
        verify(popup !== null);
        tryCompare(popup, "visible", true);
        // The window system's drag would wait for a real pointer: the
        // test takes the reported payload to the page's drop area itself.
        matching.popupDragLive = false;
        // The popup needs a rendered frame and the activation before the
        // presses land in it.
        waitForRendering(popup.contentItem);
        popup.raise();
        popup.requestActivate();
        tryVerify(() => popup.active, 5000, "the popup window is active");
        const area = resultDragArea(matching, "Match");
        t.page.lastMatchingDragPayload = "";
        const at = Qt.point(area.width * 0.6, area.height / 2);
        mousePress(area, at.x, at.y, Qt.LeftButton);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(area, at.x + 6 * i, at.y + 2 * i, 0, Qt.LeftButton);
        }
        mouseRelease(area, at.x + 24, at.y + 8, Qt.LeftButton);
        const payload = t.page.lastMatchingDragPayload;
        verify(payload.length > 0, "the row started a drag");
        const drop = JSON.parse(payload);
        compare(drop.token, t.page.popupDragToken);
        compare(drop.playlist, "matching");
        compare(drop.track.title, "Match");
        compare(drop.track.filePath, "/nonexistent/m.mp3");
        compare(t.page.dragging, false, "the page's card waits for the drag to come over");
        const target = playlistRow(t, "Held Playlist");
        verify(dropEnterOver(t, t.list, payload), "the page takes its own drag");
        compare(t.page.dragging, true);
        compare(t.page.dragSource, "", "a match is not picked up from a playlist");
        compare(t.page.draggedTrack.title, "Match");
        dropMoveOver(t, target);
        tryCompare(target, "dropTarget", true);
        verify(dropReleaseOver(t, target), "the drop is taken");
        compare(t.card.confirming, true, "the card asks");
        compare(findChild(t.card, "dropMoveButton").visible, false, "no Move out of a match");
        clickDropChoice(t, findChild(t.card, "dropAddButton"));
        compare(JSON.stringify(t.fake.calls), JSON.stringify([["add", "/nonexistent/TESTSTICK/PIONEER",
                "/nonexistent/TESTSTICK/Engine Library", "Held Playlist", "/nonexistent/m.mp3", "Match"]]));
        tryCompare(t.card, "visible", false);
        popup.close();
        tryVerify(() => t.page.matchingPopup === null, 5000);
        cleanupExperimental();
    }

    // A track dropped on the popup window becomes the Source: the
    // payload a popup of this page drags, which the window's drop area
    // hands to the page (the tests call the handler as that area does).
    // A payload with another token is not taken.
    function test_aTrackDroppedOnTheMatchingPopupBecomesTheSource() {
        const t = makeDragPage();
        const matching = showResults(t, []);
        mouseClick(findChild(matching, "matchingPopupButton"));
        const popup = t.page.matchingPopup;
        verify(popup !== null);
        tryCompare(popup, "visible", true);
        // A drag of a playlist popup's row, carrying this page's token.
        const p = openTestPopup(t, "Held Playlist");
        const payload = popupPayload(p, 0);
        compare(t.page.anchorSourceId, "", "no Source yet");
        verify(t.page.anchorFromDrop(payload), "the drop is taken");
        const drop = JSON.parse(payload);
        compare(t.page.anchorSourceId, drop.track.sourceId);
        compare(t.page.anchorTitle, drop.track.title);
        compare(t.page.matchingPanelOpen, true);
        // A payload from another program or another Seabass is not taken.
        const wrong = JSON.parse(payload);
        wrong.token = "someone-else";
        compare(t.page.anchorFromDrop(JSON.stringify(wrong)), false);
        compare(t.page.anchorSourceId, drop.track.sourceId, "the Source is unchanged");
        p.popup.close();
        popup.close();
        tryVerify(() => t.page.matchingPopup === null, 5000);
        cleanupExperimental();
    }

    // ---- Sorting by the column headers ----

    function header(page, key) {
        const item = findChild(page, "sortHeader_" + key);
        verify(item !== null, "a header for " + key);
        return item;
    }

    function titles(controller) {
        const result = [];
        for (let i = 0; i < controller.tracks.trackCount(); ++i) {
            result.push(controller.tracks.trackAt(i).title);
        }
        return result;
    }

    // The one header that shows an arrow, and which way it points; every
    // other sortable header shows none.
    function compareIndicators(page, activeKey, ascending) {
        // The active arrow is waited for: under a parallel ctest load the
        // click's effect reached the scene a frame late once (the Races
        // session, 2026-09-28) and a synchronous read called it absent.
        // A click that never landed still fails here, after the wait.
        if (activeKey.length > 0) {
            tryCompare(findChild(header(page, activeKey), "sortIndicator"), "visible", true, 5000);
        }
        for (const key of page.columnSortKeys) {
            const arrow = findChild(header(page, key), "sortIndicator");
            verify(arrow !== null);
            compare(arrow.visible, key === activeKey, "the arrow on " + key);
            if (key === activeKey) {
                compare(arrow.iconName, ascending ? "arrow-up" : "arrow-down");
            }
        }
    }

    // A click on a header sorts the list by its column, ascending; a
    // second click on the same header reverses it.
    function test_aHeaderClickSortsByItsColumn() {
        const held = makeHeldPage(12);
        const scanOrder = titles(held.controller);
        const reversed = scanOrder.slice().reverse();
        const title = header(held.page, "title");
        compare(title.visible, true);
        // Scan order is title order in the fixture; sort the other way
        // first so the ascending click has something to do.
        held.page.sortByColumn("title");
        held.page.sortByColumn("title");
        compare(titles(held.controller), reversed, "descending");

        mouseClick(header(held.page, "duration"));
        compare(held.page.sortField, "duration");
        compare(held.page.sortAscending, true, "a new column sorts ascending");
        compare(titles(held.controller), scanOrder, "longer tracks later");

        mouseClick(header(held.page, "duration"));
        compare(held.page.sortAscending, false, "the sorted column flips");
        compare(titles(held.controller), reversed, "longest first");
        const durations = [];
        for (let i = 0; i < held.controller.tracks.trackCount(); ++i) {
            durations.push(held.controller.tracks.trackAt(i).durationSeconds);
        }
        for (let i = 1; i < durations.length; ++i) {
            verify(durations[i] <= durations[i - 1], "sorted by length, descending, at row " + i);
        }
        compare(findChild(held.page, "sortCombo").currentText, "Duration", "the combo shows the field");
    }

    // The arrow: on the sorted header only, up for ascending and down for
    // descending; the header says so in its tooltip, and takes Space and
    // Enter as a click. Replaces the separate direction button the header
    // row used to carry.
    function test_theSortedHeaderShowsItsDirection() {
        const held = makeHeldPage(8);
        verify(findChild(held.page, "sortDirectionButton") === null, "no direction button any more");
        compareIndicators(held.page, "", true);
        realAppSettings.showPlayCount = true;
        waitForRendering(held.page);
        for (const key of ["title", "key", "bpm", "duration", "cues", "plays"]) {
            compare(findChild(header(held.page, key), "sortHeaderLabel").truncated, false,
                    "the " + key + " label whole beside the room for its arrow");
        }

        const cues = header(held.page, "cues");
        compare(cues.toolTipText, "Sort by Cues");
        const widthBefore = cues.implicitWidth;
        waitForRendering(cues);
        mouseClick(cues);
        compareIndicators(held.page, "cues", true);
        compare(cues.toolTipText, "Sorted by Cues, ascending. Click to sort descending");
        compare(cues.implicitWidth, widthBefore, "the header keeps its width when the arrow shows");
        const arrow = findChild(cues, "sortIndicator");
        compare(arrow.color, Theme.text);
        verify(arrow.x + arrow.width <= cues.width + 1, "the arrow inside its column");

        cues.forceActiveFocus();
        keyClick(Qt.Key_Space);
        compareIndicators(held.page, "cues", false);
        compare(cues.toolTipText, "Sorted by Cues, descending. Click for the library's own order");
        keyClick(Qt.Key_Return);
        compareIndicators(held.page, "", true);
        compare(held.page.sortField, "playlist", "a third press goes back to the list's own order");
        keyClick(Qt.Key_Return);
        compareIndicators(held.page, "cues", true);

        header(held.page, "key").forceActiveFocus();
        keyClick(Qt.Key_Enter);
        compareIndicators(held.page, "key", true);
    }

    // A system font whose header size lands on a fractional pixel count
    // (an 11 point GNOME font is 9.35 pt, 12.47 px): every sortable header
    // still shows its whole label beside its sort arrow, the CUES one
    // included. 14 point stands in for it here, where the platform's
    // smallest-readable floor keeps an 11 point override at 12.
    function test_theHeadersAreWholeAtAFractionalHeaderSize() {
        SystemFontMetrics.generalPointSizeOverride = 14;
        const held = makeHeldPage(6);
        browseFixture.releaseCues();
        tryCompare(held.controller, "cuesPending", false);
        held.page.width = 1000;
        held.page.height = 700;
        realAppSettings.showPlayCount = true;
        waitForRendering(held.page);
        compare(held.page.browseTier, 2);
        for (const key of ["key", "bpm", "duration", "cues", "plays"]) {
            const label = findChild(header(held.page, key), "sortHeaderLabel");
            verify(label !== null, "a label for " + key);
            compare(label.truncated, false, "the " + key + " label whole");
            verify(label.width >= label.implicitWidth - 0.5,
                   "the " + key + " label given its full width: " + label.width + " of " + label.implicitWidth);
        }
        SystemFontMetrics.generalPointSizeOverride = 0;
    }

    // The combo and the headers show one sort. A header click moves the
    // combo; a column field picked in the combo lights its header and
    // keeps the direction; Playlist Order and Artist, which have no
    // column, light none and sort ascending.
    function test_theComboAndTheHeadersShowOneSort() {
        const held = makeHeldPage(10);
        const combo = findChild(held.page, "sortCombo");
        compare(combo.currentText, "Playlist Order");

        mouseClick(header(held.page, "bpm"));
        mouseClick(header(held.page, "bpm"));
        compare(combo.currentText, "BPM");
        compareIndicators(held.page, "bpm", false);

        combo.activated(held.page.sortOptions.findIndex(option => option.value === "cues"));
        compare(combo.currentText, "Cues");
        compareIndicators(held.page, "cues", false);

        combo.activated(held.page.sortOptions.findIndex(option => option.value === "artist"));
        compare(combo.currentText, "Artist");
        compareIndicators(held.page, "", true);

        // Title order is scan order in the fixture: back to a column
        // through the combo, the kept direction applies again.
        combo.activated(held.page.sortOptions.findIndex(option => option.value === "title"));
        compareIndicators(held.page, "title", false);
        verify(titles(held.controller)[0] > titles(held.controller)[1], "title, descending");

        combo.activated(held.page.sortOptions.findIndex(option => option.value === "playlist"));
        compareIndicators(held.page, "", true);
        verify(titles(held.controller)[0] < titles(held.controller)[1],
               "playlist order ascending, whatever the headers last showed");
    }

    // The page at its usual width, sorted by Cues, most first.
    function test_screenshot_sortedByCuesDescending() {
        const held = makeHeldPage(40);
        browseFixture.releaseCues();
        tryCompare(held.controller, "cuesPending", false);
        mouseClick(header(held.page, "cues"));
        mouseClick(header(held.page, "cues"));
        compareIndicators(held.page, "cues", false);
        compare(held.controller.tracks.trackAt(0).cueCount, 4, "most cues first");
        waitForRendering(held.page);
        saveScreenshot(held.page, "browse-sorted");
    }

    // A narrow page drops the numeric columns; the header row that stays
    // keeps inside the page.
    function test_aNarrowPageKeepsTheHeaderRowInside() {
        const held = makeHeldPage(6);
        held.page.width = 420;
        waitForRendering(held.page);
        compare(held.page.browseTier, 1);
        const title = header(held.page, "title");
        compare(title.visible, true);
        realAppSettings.showPlayCount = true;
        waitForRendering(held.page);
        for (const key of ["key", "bpm", "duration", "cues", "plays"]) {
            compare(header(held.page, key).visible, false, key + " is dropped");
        }
        const row = title.parent;
        const right = row.mapToItem(held.page, row.width, 0).x;
        verify(right <= held.page.width - Theme.pageMargin, "the header row ends inside the page: " + right);
        mouseClick(title);
        compareIndicators(held.page, "title", true);
        const arrow = findChild(title, "sortIndicator");
        verify(arrow.mapToItem(held.page, arrow.width, 0).x <= held.page.width - Theme.pageMargin,
               "the arrow inside the page");
        saveScreenshot(held.page, "browse-sorted-narrow");
    }

    // Sorting by cues while they are read sorts what is known (nothing
    // yet, so the scan order stays); when they land, the rows move to
    // where the sort puts them rather than the list being rebuilt.
    function test_aSortByCuesMovesTheRowsWhenTheCuesLand() {
        const held = makeHeldPage(30);
        held.controller.setSort("cues", true);
        compare(held.controller.tracks.trackAt(0).sourceId, "1");
        compare(held.controller.tracks.trackAt(1).sourceId, "2", "unknown cues sort as scan order");
        const firstRow = held.list.itemAtIndex(0);

        const resets = createTemporaryObject(signalSpyComponent, testCase,
                                             {target: held.controller.tracks, signalName: "modelReset"});
        const moves = createTemporaryObject(signalSpyComponent, testCase,
                                            {target: held.controller.tracks, signalName: "rowsMoved"});
        browseFixture.releaseCues();
        tryCompare(held.controller, "cuesPending", false);
        compare(resets.count, 0, "no list reset");
        verify(moves.count > 0, "the rows moved");
        let previous = -1;
        for (let i = 0; i < held.controller.tracks.trackCount(); ++i) {
            const cueCount = held.controller.tracks.trackAt(i).cueCount;
            verify(cueCount >= previous, "sorted by cues at row " + i);
            previous = cueCount;
        }
        compare(held.controller.tracks.trackAt(1).sourceId, "6", "the next track without cues");
        compare(held.list.itemAtIndex(0), firstRow, "the first row, which stayed first, kept its delegate");
    }

    // The details pane holds a copy of its track; the cues reach it too.
    function test_theDetailsPaneGetsTheCuesWhenTheyLand() {
        const held = makeHeldPage(20);
        const pane = findChild(held.page, "trackDetailPanel");
        pane.showFor(held.controller.tracks.trackAt(7));
        held.page.trackPanelOpen = true;
        compare(pane.trackSourceId, "8");
        compare(pane.trackCues.length, 0);
        browseFixture.releaseCues();
        tryCompare(held.controller, "cuesPending", false);
        compare(pane.trackCues.length, 2, "track 8 has 7 % 5 cues");
    }

    // A track played before its cues were read was loaded with none; when
    // they land the player takes them, without a new track (no reload,
    // playback not interrupted).
    function test_thePlayerTakesTheCuesWhenTheyLand() {
        const held = makeHeldPage(20);
        held.page.playRow(held.controller.tracks.trackAt(7));
        compare(realPlayback.currentSourceId, "8");
        compare(realPlayback.cues.length, 0, "loaded before the cues were read");
        const reloads = createTemporaryObject(signalSpyComponent, testCase,
                                              {target: realPlayback, signalName: "trackChanged"});
        browseFixture.releaseCues();
        tryCompare(held.controller, "cuesPending", false);
        const rowCues = held.controller.tracks.trackAt(held.controller.tracks.indexOfSourceId("8")).cues;
        compare(rowCues.length, 2, "track 8 has 7 % 5 cues");
        tryVerify(() => realPlayback.cues.length === 2, 5000, "the player took the row's cues");
        for (let i = 0; i < rowCues.length; ++i) {
            compare(realPlayback.cues[i].positionMs, rowCues[i].positionMs);
            compare(realPlayback.cues[i].hotCueNumber, rowCues[i].hotCueNumber);
        }
        compare(reloads.count, 0, "the same track, not loaded again");
        compare(realPlayback.currentSourceId, "8");
        realPlayback.stop();
    }

    // Only the loaded track's own row hands its cues over.
    function test_anotherRowsCuesDoNotReachThePlayer() {
        const held = makeHeldPage(20);
        held.page.playRow(held.controller.tracks.trackAt(5));
        compare(realPlayback.currentSourceId, "6");
        browseFixture.releaseCues();
        tryCompare(held.controller, "cuesPending", false);
        verify(held.controller.tracks.trackAt(held.controller.tracks.indexOfSourceId("8")).cues.length > 0,
               "other rows have cues now");
        wait(0);
        compare(realPlayback.cues.length, 0, "track 6 has 5 % 5 cues, and keeps none");
        realPlayback.stop();
    }

    // takeCues() itself: the format, the library and the id must all be
    // the loaded track's.
    function test_takeCuesOnlyTakesTheLoadedTracksCues() {
        const cues = [{kind: "hot", hotCueNumber: 1, positionMs: 5000, isLoop: false, loopEndMs: 0,
                       color: "#ffcc00", comment: ""}];
        realPlayback.load("rekordbox", "/nonexistent/A/PIONEER", "3", "/nonexistent/a.mp3", "T", "A", "", []);
        verify(!realPlayback.takeCues("rekordbox", "/nonexistent/A/PIONEER", "4", cues), "another id");
        verify(!realPlayback.takeCues("engine", "/nonexistent/A/PIONEER", "3", cues), "another format");
        verify(!realPlayback.takeCues("rekordbox", "/nonexistent/B/PIONEER", "3", cues), "another library");
        compare(realPlayback.cues.length, 0);
        const changed = createTemporaryObject(signalSpyComponent, testCase,
                                              {target: realPlayback, signalName: "cuesChanged"});
        verify(realPlayback.takeCues("rekordbox", "/nonexistent/A/PIONEER", "3", cues));
        compare(realPlayback.cues.length, 1);
        compare(realPlayback.cues[0].positionMs, 5000);
        compare(changed.count, 1);
        realPlayback.stop();
        verify(!realPlayback.takeCues("rekordbox", "/nonexistent/A/PIONEER", "3", cues), "nothing loaded");
    }

    // An Engine row names art the stick does not have; the rekordbox copy
    // of the same song has art, and the row shows that instead.
    function test_anEngineRowFallsBackToTheRekordboxArt() {
        const held = makeHeldPage(5);
        held.page.format = "engine";
        tryCompare(held.controller, "busy", false);
        compare(held.controller.cuesPending, false, "Engine's cues are in its catalog");
        tryVerify(() => !browseFixture.cuePassWaiting(), 5000, "the rekordbox cue pass was let go");
        const row = held.list.itemAtIndex(0);
        verify(row !== null);
        verify(row.artworkPath.indexOf("not-there.jpg") >= 0, "the row names its own art");
        verify(row.fallbackArtworkPath.indexOf("cover.png") >= 0, "and the rekordbox art as its fallback");
        const art = findChild(row, "rowArtwork");
        tryCompare(art, "showing", "fallback");
        compare(art.drawn, true);
        compare(row.cues.length, 1, "with its own cues from the start");

        // Played, the player carries the fallback too, from the queue.
        held.page.playRow(held.controller.tracks.trackAt(0));
        // Settled at load: the player never carries a cover that is not on
        // disk (MPRIS publishes its artworkPath as a fact), so the missing
        // one gives way to the fallback, which is then the only cover.
        compare(realPlayback.artworkPath, row.fallbackArtworkPath);
        compare(realPlayback.fallbackArtworkPath, "");
        realPlayback.stop();
    }

    // The scan itself, without the page: a rekordbox scan publishes the
    // list, then the cues; one cancelled between the two publishes once,
    // and the cues, when the read lets go, never arrive.
    function test_aScanPublishesTwice() {
        browseFixture.holdCues(12);
        const controller = createTemporaryObject(controllerComponent, testCase);
        const published = createTemporaryObject(signalSpyComponent, testCase,
                                                {target: controller, signalName: "tracksPublished"});
        controller.scan("rekordbox", "/nonexistent/HELD/PIONEER");
        tryCompare(published, "count", 1);
        compare(published.signalArguments[0][0], false, "the list first");
        compare(controller.cuesPending, true);
        compare(controller.tracks.trackCount(), 12);
        browseFixture.releaseCues();
        tryCompare(published, "count", 2);
        compare(published.signalArguments[1][0], true, "then its cues");
        compare(controller.cuesPending, false);
        compare(controller.tracks.trackAt(4).cueCount, 4);
    }

    // OneLibrary reads its cues from the analysis files too (#59), so its
    // scan publishes the list with the cues still on their way, then the
    // cues, like rekordbox's. It once published the list as final.
    function test_aOneLibraryScanPublishesItsCuesToo() {
        browseFixture.holdCues(12);
        const controller = createTemporaryObject(controllerComponent, testCase);
        const published = createTemporaryObject(signalSpyComponent, testCase,
                                                {target: controller, signalName: "tracksPublished"});
        controller.scan("onelibrary", "/nonexistent/HELD/PIONEER");
        tryCompare(published, "count", 1);
        compare(published.signalArguments[0][0], false, "the list first");
        compare(controller.cuesPending, true, "the cues are on their way");
        browseFixture.releaseCues();
        tryCompare(published, "count", 2);
        compare(published.signalArguments[1][0], true, "then its cues");
        compare(controller.cuesPending, false);
        compare(controller.tracks.trackAt(4).cueCount, 4);
    }

    // And a third publish, with no bar and no note: the Full stage's
    // lengths and sizes land in the rows where they stand, after the
    // cues, and it is not a third cue publish.
    function test_theFullStageLandsAfterTheCues() {
        browseFixture.holdCues(12);
        const controller = createTemporaryObject(controllerComponent, testCase);
        const details = createTemporaryObject(signalSpyComponent, testCase,
                                              {target: controller, signalName: "detailsPublished"});
        const published = createTemporaryObject(signalSpyComponent, testCase,
                                                {target: controller, signalName: "tracksPublished"});
        controller.scan("rekordbox", "/nonexistent/HELD/PIONEER");
        tryCompare(published, "count", 1);
        compare(details.count, 0, "nothing beyond the list while the cues are held");
        browseFixture.releaseCues();
        tryCompare(published, "count", 2);
        tryCompare(details, "count", 1);
        compare(published.count, 2, "the Full stage is not a cue publish");
        compare(controller.cuesPending, false);
        compare(controller.tracks.trackCount(), 12);
    }

    // An Engine catalog holds its cues, so its scan publishes the list
    // and then the Full stage, with no cue phase between.
    function test_anEngineScanPublishesTheListThenItsDetails() {
        browseFixture.holdCues(12);
        const controller = createTemporaryObject(controllerComponent, testCase);
        const details = createTemporaryObject(signalSpyComponent, testCase,
                                              {target: controller, signalName: "detailsPublished"});
        const published = createTemporaryObject(signalSpyComponent, testCase,
                                                {target: controller, signalName: "tracksPublished"});
        controller.scan("engine", "/nonexistent/HELD/Engine Library");
        tryCompare(published, "count", 1);
        tryCompare(details, "count", 1);
        compare(published.count, 1, "no cue phase for a catalog that holds its cues");
        compare(controller.cuesPending, false);
        compare(controller.tracks.trackCount(), 12);
    }

    function test_aScanCancelledBetweenThePhasesPublishesOnce() {
        browseFixture.holdCues(12);
        const controller = createTemporaryObject(controllerComponent, testCase);
        const published = createTemporaryObject(signalSpyComponent, testCase,
                                                {target: controller, signalName: "tracksPublished"});
        const cancelled = createTemporaryObject(signalSpyComponent, testCase,
                                                {target: controller, signalName: "scanCancelled"});
        controller.scan("rekordbox", "/nonexistent/HELD/PIONEER");
        tryCompare(published, "count", 1);
        tryVerify(() => browseFixture.cuePassWaiting(), 5000, "the cue pass is running, held");
        controller.cancelScan();
        compare(cancelled.count, 1, "cancelled at once, without waiting for the read");
        compare(controller.cuesPending, false);
        // The read notices the cancel and unwinds; everything it reported
        // has been delivered once the pool is idle and events have run.
        tryVerify(() => !browseFixture.cuePassWaiting(), 5000, "the held pass let go");
        browseFixture.waitForScans();
        wait(0);
        compare(published.count, 1, "the cues never land");
        compare(cancelled.count, 1);
        compare(controller.tracks.trackAt(4).cueCount, 0);
        compare(controller.tracks.trackCount(), 12, "the list stays");
    }

    // Leaving the page mid cue pass: the controller goes, and the pass it
    // was running stops rather than reading on for nobody.
    function test_leavingThePageStopsTheCuePass() {
        browseFixture.holdCues(12);
        const controller = controllerComponent.createObject(testCase);
        controller.scan("rekordbox", "/nonexistent/HELD/PIONEER");
        tryCompare(controller, "cuesPending", true);
        tryVerify(() => browseFixture.cuePassWaiting(), 5000, "the cue pass is running, held");
        controller.destroy();
        tryVerify(() => !browseFixture.cuePassWaiting(), 5000, "the pass stopped without a release");
        browseFixture.waitForScans();
        compare(browseFixture.cuePasses(), 1);
    }

    // ---- #159: a stick whose playlists could not be read says so ----
    // The track read is held, as the scan tests above hold theirs, while
    // the playlist read really meets a folder where the database should
    // be: the scan publishes its list, the controller says the playlists
    // could not be read, and the page says so where they would be.
    function test_anUnreadablePlaylistDatabaseIsSaidInTheSidebar() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const pioneer = stick + "/PIONEER";
        const pdb = pioneer + "/rekordbox/export.pdb";
        verify(stickFixture.fileExists(pdb), "the copy holds the database");
        verify(browseFixture.removeFile(pdb));
        verify(stickFixture.makeDirectory(pdb), "a folder where the database should be");

        browseFixture.holdCues(3);
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 880, height: 660, stickLabel: "TESTSTICK", rekordboxPath: pioneer, enginePath: "",
            playbackController: realPlayback, appSettingsController: realAppSettings});
        const controller = findChild(page, "scanController");
        tryCompare(findChild(page, "trackListView"), "count", 3, 60000, "the tracks were read");
        tryCompare(controller, "busy", false, 60000);
        compare(controller.playlistsUnreadable, true, "the playlists were not read");
        verify(controller.playlistReadError.length > 0, "with the reason");

        const notice = findChild(page, "playlistsUnreadableNotice");
        verify(notice !== null, "the notice is in the sidebar");
        tryCompare(notice, "visible", true);
        verify(notice.text.indexOf(controller.playlistReadError) >= 0,
               "it names the reason: " + notice.text);
        browseFixture.releaseCues();
    }

    Component {
        id: signalSpyComponent
        SignalSpy {}
    }

    // The playlist sidebar shows no scroll bar while its rows fit.
    function test_thePlaylistSidebarHasNoScrollBarWhenItFits() {
        const page = makePage();
        page.playlistSidebarOpen = true;
        waitForRendering(page);
        const list = findChild(page, "playlistList");
        verify(list !== null);
        tryVerify(() => list.height > 0);
        const bar = list.ScrollBar.vertical;
        verify(list.contentHeight <= list.height, "the rows fit: " + list.contentHeight + " in " + list.height);
        compare(bar.visible, false, "so no scroll bar");
    }

    // BigScrollBar itself, which every scrolling page uses: there while
    // there is something to scroll, gone while there is not.
    Component {
        id: scrollingComponent
        Flickable {
            width: 200
            height: 100
            contentWidth: 200
            ScrollBar.vertical: BigScrollBar {}
        }
    }
    function test_theBigScrollBarIsThereOnlyWhenThereIsSomethingToScroll() {
        const f = createTemporaryObject(scrollingComponent, testCase, {contentHeight: 1000});
        tryCompare(f.ScrollBar.vertical, "visible", true);
        f.contentHeight = 60;
        tryCompare(f.ScrollBar.vertical, "visible", false);
    }

    // On a long list the thumb stays big enough to see and grab: without a
    // minimum it is the visible fraction of the list, 2 px of this 100.
    function test_theBigScrollBarThumbStaysVisibleOnALongList() {
        const f = createTemporaryObject(scrollingComponent, testCase, {contentHeight: 5000});
        const bar = f.ScrollBar.vertical;
        tryCompare(bar, "visible", true);
        waitForRendering(f);
        verify(bar.contentItem.height >= 32, "the thumb is " + bar.contentItem.height + " px");
    }

    // Browse's track list scrolls with the same bar as every other list;
    // it had none at all.
    function test_theTrackListHasAScrollBar() {
        const held = makeHeldPage(40);
        const bar = held.list.ScrollBar.vertical;
        verify(bar !== null, "a scroll bar is attached");
        tryCompare(bar, "visible", true);
        verify(bar.width > 0 && bar.contentItem.height >= 32, "and can be seen: " + bar.width + " x " + bar.contentItem.height);
    }

    // ---- One column geometry for the header row and the rows ----

    // Each column's header cell and the cell under it in a row, by
    // objectName: [column, header, row].
    readonly property var columnCells: [
        ["artwork", "headerCell_artwork", "rowCell_artwork"],
        ["title", "sortHeader_title", "rowCell_title"],
        ["key", "sortHeader_key", "rowCell_key"],
        ["bpm", "sortHeader_bpm", "rowCell_bpm"],
        ["duration", "sortHeader_duration", "rowCell_duration"],
        ["cues", "sortHeader_cues", "cueCountLabel"],
        ["plays", "sortHeader_plays", "rowCell_plays"],
        ["actions", "headerCell_actions", "trackRowMenuButton"],
    ]

    // Every column the header shows starts and ends where the same column
    // does in the rows, to the pixel; a column the header drops, the rows
    // drop too. Returns how many columns were compared.
    function compareColumnGeometry(page, list, where) {
        const row = list.itemAtIndex(0);
        verify(row !== null, where + ": a first row");
        let compared = 0;
        for (const cell of testCase.columnCells) {
            const head = findChild(page, cell[1]);
            const body = findChild(row, cell[2]);
            verify(body !== null, where + ": a row cell for " + cell[0]);
            // A column switched off (Plays) has no header at all.
            if (head === null) {
                compare(body.visible, false, where + ": " + cell[0] + " has no header, so no cell");
                continue;
            }
            compare(body.visible, head.visible, where + ": " + cell[0] + " shown in both or neither");
            if (!head.visible) {
                continue;
            }
            const headX = Math.round(head.mapToItem(page, 0, 0).x);
            const bodyX = Math.round(body.mapToItem(page, 0, 0).x);
            compare(headX, bodyX, where + ": " + cell[0] + " starts on its header's line");
            compare(Math.round(head.width), Math.round(body.width), where + ": " + cell[0] + " as wide as its header");
            ++compared;
        }
        return compared;
    }

    function test_theHeadersStandOverTheirColumns() {
        const held = makeHeldPage(12);
        browseFixture.releaseCues();
        tryCompare(held.controller, "cuesPending", false);

        // The usual window, with the playlists sidebar beside the list.
        held.page.width = 1000;
        held.page.height = 700;
        held.page.playlistSidebarOpen = true;
        waitForRendering(held.page);
        saveScreenshot(held.page, "browse-columns-1000x700");
        compare(held.page.browseTier, 2);
        compare(compareColumnGeometry(held.page, held.list, "1000 wide"), 7, "every column but Plays at full width");
        realAppSettings.showPlayCount = true;
        waitForRendering(held.page);
        compare(compareColumnGeometry(held.page, held.list, "1000 wide, Plays shown"), 8, "and Plays with it");
        realAppSettings.showPlayCount = false;

        // Narrow: the numeric columns go, in the header and the rows alike.
        held.page.playlistSidebarOpen = false;
        held.page.width = 520;
        waitForRendering(held.page);
        saveScreenshot(held.page, "browse-columns-narrow");
        compare(held.page.browseTier, 1);
        compare(compareColumnGeometry(held.page, held.list, "520 wide"), 3, "artwork, title and actions");

        // Narrower still: the title goes too.
        held.page.width = 340;
        waitForRendering(held.page);
        compare(held.page.browseTier, 0);
        compare(compareColumnGeometry(held.page, held.list, "340 wide"), 2, "artwork and actions");
    }

    // ---- The Plays column, behind a setting ----

    // Off by default: no Plays header, no Plays cell in the rows, no
    // Plays in the sort combo, and the columns beside it close up.
    // Switched on, all three are there, Cues moved left of it.
    function test_thePlaysColumnFollowsItsSetting() {
        const held = makeHeldPage(6);
        browseFixture.releaseCues();
        tryCompare(held.controller, "cuesPending", false);
        held.page.width = 1000;
        waitForRendering(held.page);
        compare(realAppSettings.showPlayCount, false, "off by default");
        compare(held.page.browseTier, 2);
        const row = held.list.itemAtIndex(0);
        verify(findChild(held.page, "sortHeader_plays") === null, "no Plays header");
        compare(findChild(row, "rowCell_plays").visible, false, "no Plays cell");
        verify(held.page.sortOptions.every(option => option.value !== "plays"), "no Plays to sort by");
        const cuesHeader = findChild(held.page, "sortHeader_cues");
        const actions = findChild(held.page, "headerCell_actions");
        const gapOff = actions.mapToItem(held.page, 0, 0).x - cuesHeader.mapToItem(held.page, cuesHeader.width, 0).x;

        realAppSettings.showPlayCount = true;
        waitForRendering(held.page);
        const plays = findChild(held.page, "sortHeader_plays");
        verify(plays !== null && plays.visible, "a Plays header");
        compare(findChild(row, "rowCell_plays").visible, true, "a Plays cell");
        verify(held.page.sortOptions.some(option => option.value === "plays"), "Plays to sort by");
        const gapOn = actions.mapToItem(held.page, 0, 0).x
            - findChild(held.page, "sortHeader_cues").mapToItem(held.page, findChild(held.page, "sortHeader_cues").width, 0).x;
        verify(gapOn - gapOff >= held.page.playsColumnWidth, "Plays takes its room between Cues and the actions: "
               + gapOff + " then " + gapOn);
        compare(compareColumnGeometry(held.page, held.list, "Plays shown"), 8);
    }

    // Sorted by Plays when the column goes: back to Playlist Order, the
    // combo and the list with it.
    function test_sortingByPlaysFallsBackWhenTheColumnGoes() {
        realAppSettings.showPlayCount = true;
        const held = makeHeldPage(6);
        const scanOrder = titles(held.controller);
        held.page.sortByColumn("plays");
        held.page.sortByColumn("plays");
        compare(held.page.sortField, "plays");
        compare(findChild(held.page, "sortCombo").currentText, "Plays");
        realAppSettings.showPlayCount = false;
        compare(held.page.sortField, "playlist");
        compare(held.page.sortAscending, true);
        compare(findChild(held.page, "sortCombo").currentText, "Playlist Order");
        compare(titles(held.controller), scanOrder, "the list in its own order again");
    }

    // Without Plays the other columns fit sooner, and the full tier comes
    // where they do: no narrower, no wider.
    function test_theFullTierComesWhereTheColumnsFit() {
        const held = makeHeldPage(6);
        browseFixture.releaseCues();
        tryCompare(held.controller, "cuesPending", false);
        held.page.playlistSidebarOpen = false;
        const page = held.page;
        const room = page.playsColumnWidth + page.trackColumnSpacing;
        compare(page.fullTierWidth, 620 - room);
        realAppSettings.showPlayCount = true;
        compare(page.fullTierWidth, 620);
        realAppSettings.showPlayCount = false;
        // Just wide enough for the full tier without Plays: every column
        // shown fits, the header row inside the page.
        // Each width laid out before the tier is read: the tier follows
        // the column the layout gives Browse, a pass after the width.
        for (let w = 500; w < 800; w += 4) {
            page.width = w;
            waitForRendering(page);
            if (page.browseTier === 2) {
                break;
            }
        }
        compare(page.browseTier, 2);
        waitForRendering(page);
        compare(page.browseTier, 2, "and it stays there once the headers have come");
        const actions = findChild(page, "headerCell_actions");
        const right = actions.mapToItem(page, actions.width, 0).x;
        verify(right <= page.width - Theme.pageMargin + 1, "the header row ends inside the page at " + page.width
               + ": " + right);
        compare(compareColumnGeometry(page, held.list, "at the threshold"), 7);
    }

    // ---- Back to the playlist's own order ----

    // A third click on the sorted header returns the list to the order the
    // playlist has on the player, and the page says so: the combo reads
    // Playlist Order and no header shows an arrow.
    function test_aThirdClickReturnsToThePlaylistsOrder() {
        browseFixture.holdCues(12, true);
        const page = makePage();
        page.playlistSidebarOpen = false;
        const controller = findChild(page, "scanController");
        const list = findChild(page, "trackListView");
        tryCompare(list, "count", 12);
        tryCompare(controller, "busy", false);
        browseFixture.releaseCues();
        tryCompare(controller, "cuesPending", false);
        const index = controller.playlistNames.indexOf("Held Reversed");
        verify(index >= 0, "the reversed playlist is listed");
        // Not remembered: the last playlist is a setting every later page
        // reads, and Sync Cue Points would open on this one and find nothing.
        page.selectPlaylist(index + 1, "Held Reversed", false);
        waitForRendering(page);

        const playlistOrder = titles(controller);
        compare(playlistOrder[0], "Held Track 1011", "the playlist's first track is the scan's last");
        compare(playlistOrder[11], "Held Track 1000");
        const combo = findChild(page, "sortCombo");
        compare(combo.currentText, "Playlist Order");

        const cues = header(page, "cues");
        mouseClick(cues);
        compareIndicators(page, "cues", true);
        verify(String(titles(controller)) !== String(playlistOrder), "sorted by cues, ascending");
        mouseClick(cues);
        compareIndicators(page, "cues", false);
        verify(String(titles(controller)) !== String(playlistOrder), "sorted by cues, descending");
        compare(cues.toolTipText, "Sorted by Cues, descending. Click for the playlist's own order");

        mouseClick(cues);
        compare(page.sortField, "playlist");
        compare(titles(controller), playlistOrder, "back in the playlist's own order");
        compare(combo.currentText, "Playlist Order", "the combo says so");
        compareIndicators(page, "", true);
        compare(cues.toolTipText, "Sort by Cues");

        // And from there a click sorts by the column again, ascending.
        mouseClick(cues);
        compareIndicators(page, "cues", true);
        waitForRendering(page);
        saveScreenshot(page, "browse-sorted-by-cues");
        mouseClick(cues);
        mouseClick(cues);
        waitForRendering(page);
        saveScreenshot(page, "browse-playlist-order");
    }

    // ---- Staged playlist edits outlive a crash (2026-10-17): Browse
    // keeps the batch on this machine while it is staged, and offers it
    // back when the stick is opened again. On a copy of the anonymized
    // fixture, with the real controller the page builds. ----

    // tests/qml/ -> tests/fixtures/anonymized_library (see tst_CueTablePage).
    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }
    Component {
        id: leftOverScanComponent
        ScanController {}
    }
    // Stages into the session from outside the page (another page's
    // edits), answering "add anyway" by itself.
    Component {
        id: leftOverEditComponent
        PlaylistEditController {
            onAdditionNeedsLibraries: (playlist, filePath) => addAnyway(playlist, filePath)
        }
    }
    Component {
        id: leftOverKeptSpy
        SignalSpy { signalName: "leftOverEditsKept" }
    }
    // The stick copy a test left a batch for, removed by cleanup().
    property var leftOverStick: null

    // A fresh copy, a playlist on it of four or more different files in
    // its order, and a file only OneLibrary has a row for (so adding it
    // asks "Not in every library").
    function leftOverCopy() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const t = {stick: stick, pioneer: stick + "/PIONEER", engine: stick + "/Engine Library"};
        testCase.leftOverStick = t;
        const scan = createTemporaryObject(leftOverScanComponent, testCase);
        scan.scan("onelibrary", t.pioneer);
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 120000, "onelibrary scanned");
        const order = () => {
            const files = [];
            for (let i = 0; i < scan.tracks.trackCount(); ++i) {
                files.push(scan.tracks.trackAt(i).filePath);
            }
            return files;
        };
        t.playlist = scan.playlistNames.filter(n => {
            if (n === "Playlist 000" || scan.playlistTrackCounts[n] < 4) {
                return false;
            }
            scan.filterByPlaylist(n);
            return new Set(order()).size === order().length;
        })[0];
        verify(t.playlist !== undefined, JSON.stringify(scan.playlistTrackCounts));
        scan.filterByPlaylist(t.playlist);
        t.order = order();
        const joined = stick + "/Contents/795079.mp3";
        t.file = Qt.platform.os === "windows" ? joined.replace(/\//g, "\\") : joined;
        return t;
    }

    // Opened, and its question about left-over edits answered or found
    // moot; with `sessionInUse` the question is held back instead.
    function leftOverPage(t, sessionInUse) {
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 880, height: 660, stickLabel: "TESTSTICK", rekordboxPath: t.pioneer, enginePath: t.engine,
            playbackController: realPlayback, appSettingsController: realAppSettings});
        verify(page !== null);
        if (sessionInUse) {
            wait(200);
            compare(page.leftOverEditsChecked, false, "the question waits for a clean session");
        } else {
            tryCompare(page, "leftOverEditsChecked", true);
        }
        return page;
    }

    function leftOverSession(t) {
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(t.pioneer));
        verify(session !== null);
        return session;
    }

    // One edit asked for, looked up and staged (or refused).
    function staged(browse, accepted) {
        verify(accepted, browse.errorMessage);
        tryCompare(browse, "busy", false, 60000);
        compare(browse.errorMessage, "");
    }

    // Create, add (confirmed past "Not in every library"), move, rename,
    // and a removal asked for under the new name: five edits.
    function stageFive(page, t) {
        const browse = page.playlistEditController;
        staged(browse, browse.createPlaylist(t.pioneer, t.engine, "Kept Picks"));
        verify(browse.addToPlaylist(t.pioneer, t.engine, "Kept Picks", t.file, "A Track"));
        const ask = findChild(page, "missingLibrariesDialog");
        tryCompare(ask, "opened", true);
        findChild(ask, "addAnywayButton").clicked();
        tryCompare(ask, "visible", false);
        tryCompare(browse, "busy", false, 60000);
        staged(browse, browse.moveInPlaylist(t.pioneer, t.engine, t.playlist, t.order[0], "Moving", 2));
        staged(browse, browse.renamePlaylist(t.pioneer, t.engine, t.playlist, t.playlist + " Kept"));
        staged(browse, browse.removeFromPlaylist(t.pioneer, t.engine, t.playlist + " Kept", t.order[1], "Out"));
        compare(leftOverSession(t).pendingCount, 5);
    }

    // What a crash leaves: the page and its controller gone without a
    // discard, and the session's memory with them. The kept file stays.
    function crash(page, t, file) {
        page.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        compare(leftOverSession(t).pendingCount, 0);
        verify(stickFixture.fileExists(file), "the crash leaves the last batch");
    }

    function cleanupLeftOvers() {
        if (testCase.leftOverStick !== null) {
            EditSessionRegistry.discardAll();
            realAppSettings.experimentalFeaturesEnabled = false;
            const t = testCase.leftOverStick;
            const browse = createTemporaryObject(leftOverEditComponent, testCase);
            browse.discardLeftOverEdits(t.pioneer, t.engine);
            testCase.leftOverStick = null;
        }
    }

    function test_stagedPlaylistEditsSurviveACrashAndAreKept() {
        const t = leftOverCopy();
        realAppSettings.experimentalFeaturesEnabled = false;
        const page1 = leftOverPage(t);
        verify(!findChild(page1, "leftOverEditsDialog").opened, "nothing was left over");
        const browse1 = page1.playlistEditController;
        const file = browse1.leftOverEditsFile(t.pioneer, t.engine);
        verify(file.length > 0);
        // The suite's own data directory, never the real one.
        const home = decodeURIComponent(StandardPaths.writableLocation(StandardPaths.HomeLocation).toString()
                                        .replace(/^file:\/\//, ""));
        verify(file.indexOf(home + "/Seabass/metadata/") !== 0, file);
        verify(file.indexOf("/staged-edits/") > 0, file);
        verify(!stickFixture.fileExists(file), "nothing written while nothing is staged");

        stageFive(page1, t);
        const session = leftOverSession(t);
        verify(stickFixture.fileExists(file), "kept while staged");
        const kept = stickFixture.readText(file);
        verify(kept.indexOf(t.stick) < 0, "the stick's files are kept relative to its mount point: " + kept);
        verify(kept.indexOf("\"anyway\": true") > 0, kept);
        const descriptions = JSON.stringify(session.pendingDescriptions);
        const label = findChild(page1, "saveButtonLabel").text;
        verify(label.length > 0);
        const additions = JSON.stringify(browse1.pendingAdditions);
        const moves = JSON.stringify(browse1.pendingMoves);
        const renames = JSON.stringify(browse1.pendingRenames);
        const created = JSON.stringify(browse1.newPlaylists);
        crash(page1, t, file);

        const page2 = leftOverPage(t);
        const browse2 = page2.playlistEditController;
        const dialog = findChild(page2, "leftOverEditsDialog");
        tryCompare(dialog, "opened", true);
        compare(findChild(page2, "leftOverEditsText").text,
                "Seabass last ran with 5 playlist edits staged for " + session.stickLabel
                + " and had not saved them. Keep editing them?");
        compare(session.pendingCount, 0, "nothing staged until it is answered");
        const spy = createTemporaryObject(leftOverKeptSpy, testCase, {target: browse2});
        findChild(dialog, "keepLeftOverEditsButton").clicked();
        tryCompare(dialog, "visible", false);
        tryCompare(spy, "count", 1, 60000);
        compare(spy.signalArguments[0][0], 5, "all five kept");
        compare(spy.signalArguments[0][1], 5);
        verify(!browse2.busy);
        compare(browse2.errorMessage, "");
        compare(session.pendingCount, 5);
        compare(JSON.stringify(session.pendingDescriptions), descriptions, "the same batch, in its order");
        tryCompare(findChild(page2, "saveButtonLabel"), "text", label);
        compare(JSON.stringify(browse2.pendingAdditions), additions, "the add on this mount's file");
        compare(JSON.stringify(browse2.pendingMoves), moves);
        compare(JSON.stringify(browse2.pendingRenames), renames);
        compare(JSON.stringify(browse2.newPlaylists), created);
        verify(stickFixture.fileExists(file), "kept again");

        // Crashed again, and this time discarded: gone, and not offered.
        crash(page2, t, file);
        const page3 = leftOverPage(t);
        const again = findChild(page3, "leftOverEditsDialog");
        tryCompare(again, "opened", true);
        findChild(again, "discardLeftOverEditsButton").clicked();
        tryCompare(again, "visible", false);
        compare(session.pendingCount, 0, "nothing staged");
        verify(!stickFixture.fileExists(file), "the batch is gone");
        page3.destroy();
        wait(50);
        const page4 = leftOverPage(t);
        verify(!findChild(page4, "leftOverEditsDialog").opened, "not offered again");
    }

    // "Delete playlist and its tracks" with the real controller, on the
    // fixture's stick: asked with what every library on it says, staged
    // as the playlist's delete with its tracks' behind it, taken back as
    // one, kept across a crash as one, and saved: the playlist gone, the
    // tracks no other playlist holds out of every library with their
    // files queued, the others still listed.
    function test_aPlaylistDeletedWithItsTracksOnARealStick() {
        const t = leftOverCopy();
        realAppSettings.experimentalFeaturesEnabled = false;
        const page1 = leftOverPage(t);
        const browse1 = page1.playlistEditController;
        const session = leftOverSession(t);
        const file = browse1.leftOverEditsFile(t.pioneer, t.engine);
        const dialog = findChild(page1, "deleteWithTracksDialog");

        verify(browse1.planDeleteWithTracks(t.pioneer, t.engine, t.playlist), browse1.errorMessage);
        tryCompare(dialog, "opened", true, 60000);
        compare(browse1.errorMessage, "");
        compare(session.pendingCount, 0, "asking stages nothing");
        const going = dialog.going;
        const staying = dialog.staying;
        verify(going + staying >= t.order.length, "every track OneLibrary lists there is accounted for: " + going + " + " + staying);
        verify(going > 0, "the fixture's playlist has tracks of its own: " + going + " going, " + staying + " staying");
        verify(dialog.libraries.length > 0);
        dialog.accept();
        tryCompare(browse1, "busy", false, 60000);
        compare(browse1.errorMessage, "");
        compare(session.pendingCount, 2, "the playlist's delete, and its tracks'");
        compare(browse1.isPlaylistStaged(t.playlist), true);
        compare(browse1.isTracksDeleteStaged(t.playlist), true);
        const goingFiles = t.order.filter(f => browse1.isTrackDeleteStaged(f));
        verify(goingFiles.length > 0 && goingFiles.length <= going, goingFiles.length + " of " + going);
        const stayingFiles = t.order.filter(f => !browse1.isTrackDeleteStaged(f));
        const descriptions = JSON.stringify(session.pendingDescriptions);

        // Taken back as one.
        browse1.keepPlaylist(t.playlist);
        compare(session.pendingCount, 0);
        compare(browse1.isTracksDeleteStaged(t.playlist), false);
        compare(browse1.isTrackDeleteStaged(goingFiles[0]), false);
        verify(!stickFixture.fileExists(file), "nothing staged, nothing kept");

        // More tracks than were agreed to: refused, and said.
        verify(browse1.deletePlaylistWithTracks(t.pioneer, t.engine, t.playlist, going - 1));
        tryCompare(browse1, "busy", false, 60000);
        verify(browse1.errorMessage.indexOf("more than the " + (going - 1) + " you agreed to") > 0, browse1.errorMessage);
        compare(session.pendingCount, 0, "nothing staged of it");

        // Asked for under a new name, and the name taken back: the rename,
        // the playlist's delete and its tracks' all go.
        const renamed = t.playlist.substring(0, t.playlist.lastIndexOf("/") + 1) + "Renamed Doomed";
        staged(browse1, browse1.renamePlaylist(t.pioneer, t.engine, t.playlist, "Renamed Doomed"));
        staged(browse1, browse1.deletePlaylistWithTracks(t.pioneer, t.engine, renamed, going));
        compare(session.pendingCount, 3);
        compare(browse1.isTrackDeleteStaged(goingFiles[0]), true);
        browse1.keepPlaylistName(renamed);
        compare(session.pendingCount, 0, "no delete of its tracks left behind");
        compare(browse1.isTrackDeleteStaged(goingFiles[0]), false);

        // Staged again, and kept across a crash: both changes, in order.
        staged(browse1, browse1.deletePlaylistWithTracks(t.pioneer, t.engine, t.playlist));
        compare(session.pendingCount, 2);
        compare(JSON.stringify(session.pendingDescriptions), descriptions);
        verify(stickFixture.readText(file).indexOf("\"kind\": \"deleteWithTracks\"") > 0, stickFixture.readText(file));
        crash(page1, t, file);
        const page2 = leftOverPage(t);
        const browse2 = page2.playlistEditController;
        const left = findChild(page2, "leftOverEditsDialog");
        tryCompare(left, "opened", true);
        const spy = createTemporaryObject(leftOverKeptSpy, testCase, {target: browse2});
        findChild(left, "keepLeftOverEditsButton").clicked();
        tryCompare(spy, "count", 1, 60000);
        compare(spy.signalArguments[0][0], 1, "one edit asked for, kept");
        compare(session.pendingCount, 2, "and it is two changes again");
        compare(JSON.stringify(session.pendingDescriptions), descriptions);
        compare(browse2.isTrackDeleteStaged(goingFiles[0]), true);

        // One of its tracks put into another playlist afterwards is kept:
        // the tracks' delete stays the last change of the save, behind the
        // add, and leaves alone what a playlist holds by its turn.
        const rescued = goingFiles[0];
        verify(browse2.addToPlaylist(t.pioneer, t.engine, "Playlist 000", rescued, "Rescued"), browse2.errorMessage);
        // Staged, or asked about first ("Not in every library"): the
        // question may still be opening when the lookup is done.
        const ask = findChild(page2, "missingLibrariesDialog");
        tryVerify(() => session.pendingCount === 3 || ask.opened, 60000, browse2.errorMessage);
        if (ask.opened) {
            findChild(ask, "addAnywayButton").clicked();
            tryCompare(ask, "visible", false);
        }
        tryCompare(browse2, "busy", false, 60000);
        compare(browse2.errorMessage, "");
        compare(session.pendingCount, 3);
        compare(session.pendingDescriptions[2], JSON.parse(descriptions)[1], "the tracks' delete is still last");
        compare(browse2.isTrackDeleteStaged(rescued), false, "not struck out any more");
        // Put into the playlist that goes, it is no rescue.
        if (goingFiles.length > 1 && browse2.addToPlaylist(t.pioneer, t.engine, t.playlist, goingFiles[1], "No rescue")) {
            tryVerify(() => session.pendingCount === 4 || ask.opened || browse2.errorMessage.length > 0, 60000);
            if (ask.opened) {
                findChild(ask, "addAnywayButton").clicked();
                tryCompare(ask, "visible", false);
            }
            tryCompare(browse2, "busy", false, 60000);
            compare(session.pendingCount, 4, browse2.errorMessage);
            compare(browse2.isTrackDeleteStaged(goingFiles[1]), true, "still struck out: its playlist goes");
            browse2.keepOutOfPlaylist(t.playlist, goingFiles[1]);
            compare(session.pendingCount, 3);
            compare(browse2.errorMessage, "");
        }

        // Saved.
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));
        compare(session.pendingCount, 0);
        compare(browse2.lastSavedSummary, going > 1 ? "2 playlists saved: 1 track added, 1 deleted with its tracks"
                                                    : "2 playlists saved: 1 track added, 1 deleted");
        const manifest = t.stick + "/Seabass/orphaned/pending-deletions.jsonl";
        compare(stickFixture.fileExists(manifest), going > 1, "files are queued exactly when a track went");
        const queued = stickFixture.fileExists(manifest) ? stickFixture.readText(manifest) : "";
        const rescuedName = rescued.replace(/\\/g, "/").split("/").pop();
        verify(queued.indexOf(rescuedName) < 0, rescuedName + " was put into another playlist and stays");
        goingFiles.shift();
        stayingFiles.push(rescued);
        for (const gone of goingFiles) {
            const name = gone.replace(/\\/g, "/").split("/").pop();
            verify(queued.indexOf(name) >= 0, name + " waits on the list Free Up Space deletes from");
        }
        for (const kept of stayingFiles) {
            const name = kept.replace(/\\/g, "/").split("/").pop();
            verify(queued.indexOf(name) < 0, name + " is another playlist's and stays");
        }
        // Read again, each library: no playlist of that name, none of the
        // files that went, every one that stayed.
        for (const format of ["onelibrary", "rekordbox", "engine"]) {
            const scan = createTemporaryObject(leftOverScanComponent, testCase);
            scan.scan(format, format === "engine" ? t.engine : t.pioneer);
            tryVerify(() => !scan.busy && scan.tracks.trackCount() > 0, 120000, format + " scanned");
            verify(scan.playlistNames.indexOf(t.playlist) < 0, format + " has no such playlist any more");
            const files = [];
            for (let i = 0; i < scan.tracks.trackCount(); ++i) {
                files.push(scan.tracks.trackAt(i).filePath);
            }
            for (const gone of goingFiles) {
                verify(files.indexOf(gone) < 0, format + " still lists " + gone);
            }
            if (format === "onelibrary") {
                for (const kept of stayingFiles) {
                    verify(files.indexOf(kept) >= 0, format + " lost " + kept);
                }
            }
        }
    }

    function test_aSaveThatWritesEverythingLeavesNoBatch() {
        const t = leftOverCopy();
        realAppSettings.experimentalFeaturesEnabled = false;
        const page = leftOverPage(t);
        const browse = page.playlistEditController;
        const file = browse.leftOverEditsFile(t.pioneer, t.engine);
        staged(browse, browse.createPlaylist(t.pioneer, t.engine, "Saved Picks"));
        staged(browse, browse.moveInPlaylist(t.pioneer, t.engine, t.playlist, t.order[0], "Moving", 2));
        verify(stickFixture.fileExists(file));
        const session = leftOverSession(t);
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.written, 2, JSON.stringify(summary));
        compare(session.pendingCount, 0);
        verify(!stickFixture.fileExists(file), "written whole: nothing left to keep");
    }

    function test_anEditTheStickNoLongerAllowsIsReportedAndTheRestKept() {
        const t = leftOverCopy();
        realAppSettings.experimentalFeaturesEnabled = false;
        const page1 = leftOverPage(t);
        const browse1 = page1.playlistEditController;
        const file = browse1.leftOverEditsFile(t.pioneer, t.engine);
        staged(browse1, browse1.createPlaylist(t.pioneer, t.engine, "Kept Picks"));
        staged(browse1, browse1.deletePlaylist(t.pioneer, t.engine, "Playlist 000"));
        staged(browse1, browse1.moveInPlaylist(t.pioneer, t.engine, t.playlist, t.order[0], "Moving", 2));
        crash(page1, t, file);
        // Between the crash and the next start the stick lost the playlist
        // the delete was for: the batch now names one it does not have.
        const text = stickFixture.readText(file);
        verify(text.indexOf("\"playlist\": \"Playlist 000\"") > 0, text);
        verify(stickFixture.writeText(file, text.replace("\"playlist\": \"Playlist 000\"",
                                                         "\"playlist\": \"Playlist Lost\"")));

        const page2 = leftOverPage(t);
        const browse2 = page2.playlistEditController;
        const dialog = findChild(page2, "leftOverEditsDialog");
        tryCompare(dialog, "opened", true);
        const spy = createTemporaryObject(leftOverKeptSpy, testCase, {target: browse2});
        findChild(dialog, "keepLeftOverEditsButton").clicked();
        tryCompare(spy, "count", 1, 60000);
        compare(spy.signalArguments[0][0], 2);
        compare(spy.signalArguments[0][1], 3);
        const report = "1 of 3 edits could not be kept: No library on the stick has a playlist \"Playlist Lost\".";
        compare(browse2.errorMessage, report);
        const popup = findChild(page2, "playlistEditMessage");
        tryCompare(popup, "opened", true);
        compare(popup.headline, report);
        const session = leftOverSession(t);
        compare(session.pendingCount, 2, "the rest is kept");
        verify(browse2.isNewPlaylistStaged("Kept Picks"));
        verify(browse2.isMoveStaged(t.playlist, t.order[0]));
        compare(browse2.leftOverEdits(t.pioneer, t.engine).count, 2, "and the batch is what was kept");
    }

    // Graduated 2026-11-19: a batch staged with Experimental on is offered
    // back with it off, like any other.
    function test_withoutExperimentalLeftOverEditsAreOffered() {
        const t = leftOverCopy();
        realAppSettings.experimentalFeaturesEnabled = true;
        const page1 = leftOverPage(t);
        const browse1 = page1.playlistEditController;
        const file = browse1.leftOverEditsFile(t.pioneer, t.engine);
        staged(browse1, browse1.createPlaylist(t.pioneer, t.engine, "Kept Picks"));
        crash(page1, t, file);
        realAppSettings.experimentalFeaturesEnabled = false;
        const page2 = leftOverPage(t);
        tryCompare(findChild(page2, "leftOverEditsDialog"), "opened", true);
        compare(leftOverSession(t).pendingCount, 0, "nothing staged until it is answered");
        verify(stickFixture.fileExists(file), "kept until answered");
    }

    function test_leftOverEditsAreNotOfferedIntoASessionInUse() {
        const t = leftOverCopy();
        realAppSettings.experimentalFeaturesEnabled = false;
        const page1 = leftOverPage(t);
        const browse1 = page1.playlistEditController;
        const file = browse1.leftOverEditsFile(t.pioneer, t.engine);
        staged(browse1, browse1.createPlaylist(t.pioneer, t.engine, "Kept Picks"));
        crash(page1, t, file);
        const left = stickFixture.readText(file);
        // Another page's edits in the session first. It keeps its own
        // batch in the same place, so the one left over is put back.
        const other = leftOverEditComponent.createObject(testCase);
        staged(other, other.createPlaylist(t.pioneer, t.engine, "Elsewhere"));
        verify(stickFixture.writeText(file, left));
        compare(leftOverSession(t).pendingCount, 1);
        const page2 = leftOverPage(t, true);
        verify(!findChild(page2, "leftOverEditsDialog").opened, "not offered into a session in use");
        compare(leftOverSession(t).pendingCount, 1, "nothing added to it");
        compare(stickFixture.readText(file), left, "the batch left for next time");
        verify(!page2.playlistEditController.keepLeftOverEdits(t.pioneer, t.engine), "and the controller refuses it");
        compare(leftOverSession(t).pendingCount, 1);

        // The other page gone and its batch discarded: the session is
        // clean now, and the batch left over is asked about rather than
        // left for the first new edit to overwrite.
        other.destroy();
        wait(50);
        EditSessionRegistry.discardAll();
        compare(leftOverSession(t).pendingCount, 0);
        const dialog = findChild(page2, "leftOverEditsDialog");
        tryCompare(dialog, "opened", true);
        compare(findChild(page2, "leftOverEditsText").text,
                "Seabass last ran with 1 playlist edit staged for " + leftOverSession(t).stickLabel
                + " and had not saved it. Keep editing it?");
        findChild(dialog, "discardLeftOverEditsButton").clicked();
        tryCompare(dialog, "visible", false);
        verify(!stickFixture.fileExists(file), "answered: the batch is gone");
    }

    // ---- A library that cannot be read is said in a dialog, not in a
    // red line over an empty list. ----

    Component {
        id: stackComponent
        StackView {
            width: 880; height: 660
            initialItem: Item {}
        }
    }

    function openFailingPage(pioneer, extra) {
        const stack = createTemporaryObject(stackComponent, testCase);
        verify(stack !== null);
        const props = {
            stickLabel: "REFUSED", rekordboxPath: pioneer, enginePath: "",
            playbackController: realPlayback, appSettingsController: realAppSettings};
        for (const key in (extra || {})) {
            props[key] = extra[key];
        }
        const page = stack.push(pageComponent, props);
        verify(page !== null);
        const dialog = findChild(page, "scanErrorDialog");
        verify(dialog !== null);
        tryCompare(dialog, "opened", true, 10000, "the failed read opens the dialog");
        return {stack: stack, page: page, dialog: dialog};
    }

    // Refused by the system (what macOS does to an app not allowed onto
    // removable volumes): the dialog says how to allow it, the file
    // under that, and on macOS offers the settings page. OK goes back to
    // the stick list: the page has nothing to show.
    function test_aRefusedLibraryIsExplainedInADialog() {
        if (Qt.platform.os === "windows") {
            skip("POSIX permissions only: Windows has no chmod 000, so the Linux and macOS lanes run this");
        }
        const pioneer = browseFixture.failReading(true);
        verify(pioneer.length > 0, "the catalog could not be made unreadable (is this run root?)");
        const t = openFailingPage(pioneer);
        compare(t.dialog.title, "Not allowed to read this library");
        compare(t.dialog.headline, LibraryAccess.deniedHeadline + " " + LibraryAccess.deniedAdvice);
        verify(t.dialog.detailText.indexOf("could not open") === 0, t.dialog.detailText);
        compare(findChild(t.dialog, "openPrivacySettingsButton").visible, Qt.platform.os === "osx",
                "the settings page on macOS, where there is one to open");
        wait(400);  // the dialog fades in
        saveScreenshot(t.page, "scan-page-library-refused");
        findChild(t.dialog, "scanErrorOkButton").clicked();
        tryCompare(t.stack, "depth", 1, 5000, "OK goes back where Browse was opened from");
    }

    // Any other failure says the reader's own words, still in a dialog,
    // and nothing about permissions.
    function test_aFailedReadIsSaidInADialog() {
        const pioneer = browseFixture.failReading(false);
        const t = openFailingPage(pioneer);
        compare(t.dialog.title, "Cannot read this library");
        verify(t.dialog.headline.indexOf("could not open") === 0, t.dialog.headline);
        compare(t.dialog.detailText, "");
        compare(findChild(t.dialog, "openPrivacySettingsButton").visible, false);
        findChild(t.dialog, "scanErrorOkButton").clicked();
        tryCompare(t.stack, "depth", 1, 5000);
    }

    Component {
        id: fakeCheckerComponent
        QtObject {
            property int asked: 0
            property string state: "idle"
            property string message: ""
            property string answer: "upToDate"
            readonly property string downloadPage: "https://example.org/get"
            function checkNow() {
                asked++;
                message = answer === "upToDate" ? "Seabass 9.9 is the newest." : "Seabass 9.9 is available.";
                state = answer;
            }
        }
    }

    // A library from newer player software than Seabass reads (3.0.4,
    // just above the 3.0.3 of Engine DJ 5.4; move it up when libdjinterop
    // learns a newer schema): Seabass's own words, nothing about
    // permissions, and a button that looks for a newer Seabass.
    function test_aLibraryNewerThanSeabassOffersAVersionCheck() {
        const pioneer = browseFixture.failReadingUnsupportedSchema("3.0.4");
        const checker = createTemporaryObject(fakeCheckerComponent, testCase);
        const t = openFailingPage(pioneer, {updateChecker: checker});
        compare(t.dialog.title, "This library is newer than Seabass");
        verify(t.dialog.headline.indexOf("3.0.4") >= 0, t.dialog.headline);
        verify(t.dialog.headline.indexOf("Unsupported schema") < 0, "not the reader's words");
        verify(t.dialog.headline.indexOf("\u2014") < 0 && t.dialog.headline.indexOf("--") < 0);
        compare(findChild(t.dialog, "openPrivacySettingsButton").visible, false);
        const check = findChild(t.dialog, "checkForNewVersionButton");
        verify(check !== null);
        compare(check.visible, true);
        compare(check.text, "Check for updates");
        compare(findChild(t.dialog, "scanErrorOkButton").text, "Cancel");
        compare(check.highlighted, true, "the check is the default answer");
        compare(findChild(t.dialog, "scanErrorOkButton").highlighted, false);
        verify(t.dialog.headline.indexOf("Check Now") < 0, "the button replaces the menu path");
        verify(t.dialog.headline.indexOf("Preferences") < 0, t.dialog.headline);
        verify(t.dialog.headline.endsWith("A newer Seabass may be able to read it."), t.dialog.headline);
        compare(t.dialog.detailText, "", "nothing about a check before one is asked for");
        check.clicked();
        compare(checker.asked, 1, "the button asks the checker");
        compare(t.dialog.detailText, "Seabass 9.9 is the newest.", "and the dialog says what it found");
        findChild(t.dialog, "scanErrorOkButton").clicked();
        tryCompare(t.stack, "depth", 1, 5000);
    }

    // The check is the default answer: Return in the dialog presses it,
    // not Cancel.
    function test_returnInTheNewerLibraryDialogChecksForUpdates() {
        const pioneer = browseFixture.failReadingUnsupportedSchema("3.0.4");
        const checker = createTemporaryObject(fakeCheckerComponent, testCase);
        const t = openFailingPage(pioneer, {updateChecker: checker});
        compare(t.dialog.title, "This library is newer than Seabass");
        compare(checker.asked, 0);
        tryCompare(findChild(t.dialog, "checkForNewVersionButton"), "activeFocus", true, 5000,
                   "the default button has the focus on opening");
        keyClick(Qt.Key_Return);
        compare(checker.asked, 1, "Return asks the checker");
        compare(t.dialog.detailText, "Seabass 9.9 is the newest.");
        compare(t.dialog.visible, true, "and the dialog stays open to say what it found");
        findChild(t.dialog, "scanErrorOkButton").clicked();
        tryCompare(t.stack, "depth", 1, 5000);
    }

    // A version below the oldest Seabass reads, or one between the ones it
    // reads: libdjinterop says the same words, but the library is not newer,
    // so no check for a new Seabass is offered, and the hint is another.
    function test_anOlderLibraryIsSaidSoWithoutAVersionCheck() {
        const pioneer = browseFixture.failReadingUnsupportedSchema("1.5.0");
        const checker = createTemporaryObject(fakeCheckerComponent, testCase);
        const t = openFailingPage(pioneer, {updateChecker: checker});
        compare(t.dialog.title, "This library is older than Seabass reads");
        verify(t.dialog.headline.indexOf("1.5.0") >= 0, t.dialog.headline);
        verify(t.dialog.headline.indexOf("Opening the stick once in Engine DJ") >= 0, t.dialog.headline);
        verify(t.dialog.headline.indexOf("newer than") < 0, t.dialog.headline);
        compare(findChild(t.dialog, "checkForNewVersionButton").visible, false);
        compare(findChild(t.dialog, "getNewVersionButton").visible, false);
        findChild(t.dialog, "scanErrorOkButton").clicked();
        tryCompare(t.stack, "depth", 1, 5000);
    }

    function test_aVersionInAGapIsSaidSoWithoutAVersionCheck() {
        const pioneer = browseFixture.failReadingUnsupportedSchema("2.19.0");
        const checker = createTemporaryObject(fakeCheckerComponent, testCase);
        const t = openFailingPage(pioneer, {updateChecker: checker});
        compare(t.dialog.title, "Seabass does not know this library version");
        verify(t.dialog.headline.indexOf("2.19.0") >= 0, t.dialog.headline);
        verify(t.dialog.headline.indexOf("Nothing on the stick was changed") >= 0, t.dialog.headline);
        compare(findChild(t.dialog, "checkForNewVersionButton").visible, false);
        findChild(t.dialog, "scanErrorOkButton").clicked();
        tryCompare(t.stack, "depth", 1, 5000);
    }

    // No update checker (a build or a test without one): the dialog still
    // says everything (the where-next in words, since there is no button
    // to run a check) and is closed by OK.
    function test_aNewerLibraryWithoutAnUpdateCheckerStillOpens() {
        const pioneer = browseFixture.failReadingUnsupportedSchema("3.0.4");
        const t = openFailingPage(pioneer);
        compare(t.dialog.title, "This library is newer than Seabass");
        verify(t.dialog.headline.indexOf("3.0.4") >= 0, t.dialog.headline);
        compare(findChild(t.dialog, "checkForNewVersionButton").visible, false);
        compare(findChild(t.dialog, "getNewVersionButton").visible, false);
        verify(t.dialog.headline.indexOf("Click Check Now in Preferences, System, Updates") >= 0, t.dialog.headline);
        compare(findChild(t.dialog, "scanErrorOkButton").text, "OK");
        compare(t.dialog.detailText, "");
        findChild(t.dialog, "scanErrorOkButton").clicked();
        tryCompare(t.stack, "depth", 1, 5000);
    }

    // The check found a newer Seabass: the dialog offers to get it, and
    // closing the dialog forgets the answer.
    function test_aNewSeabassFoundIsOfferedToGetAndForgottenOnClose() {
        const pioneer = browseFixture.failReadingUnsupportedSchema("3.0.4");
        const checker = createTemporaryObject(fakeCheckerComponent, testCase, {answer: "updateAvailable"});
        const t = openFailingPage(pioneer, {updateChecker: checker});
        const get = findChild(t.dialog, "getNewVersionButton");
        verify(get !== null);
        compare(get.visible, false, "nothing to get before a check");
        findChild(t.dialog, "checkForNewVersionButton").clicked();
        compare(get.visible, true);
        compare(t.dialog.detailText, "Seabass 9.9 is available.");
        findChild(t.dialog, "scanErrorOkButton").clicked();
        tryCompare(t.stack, "depth", 1, 5000);
    }

    // A newer Seabass the checker already knows of is offered at once,
    // without asking again.
    function test_aNewSeabassAlreadyKnownIsOfferedAtOnce() {
        const pioneer = browseFixture.failReadingUnsupportedSchema("3.0.4");
        const checker = createTemporaryObject(fakeCheckerComponent, testCase, {answer: "updateAvailable"});
        checker.state = "updateAvailable";
        checker.message = "Seabass 9.9 is available.";
        const t = openFailingPage(pioneer, {updateChecker: checker});
        compare(findChild(t.dialog, "getNewVersionButton").visible, true);
        compare(checker.asked, 0);
        compare(t.dialog.detailText, "", "what the check said is shown once it is asked for");
        findChild(t.dialog, "scanErrorOkButton").clicked();
        tryCompare(t.stack, "depth", 1, 5000);
    }

    // What the check said is forgotten when the dialog closes: the page
    // stays (it had a list), a second failure opens the same dialog, and
    // it starts as it did the first time.
    function test_whatTheCheckSaidIsForgottenWhenTheDialogCloses() {
        browseFixture.holdCues(3);
        const checker = createTemporaryObject(fakeCheckerComponent, testCase, {answer: "updateAvailable"});
        const stack = createTemporaryObject(stackComponent, testCase);
        const page = stack.push(pageComponent, {
            stickLabel: "TESTSTICK", rekordboxPath: "/nonexistent/TESTSTICK/PIONEER", enginePath: "",
            playbackController: realPlayback, appSettingsController: realAppSettings, updateChecker: checker});
        const controller = findChild(page, "scanController");
        tryCompare(findChild(page, "trackListView"), "count", 3);
        tryCompare(controller, "busy", false);

        browseFixture.failReadingUnsupportedSchema("3.0.4");
        page.rescan();
        const dialog = findChild(page, "scanErrorDialog");
        tryCompare(dialog, "opened", true, 10000);
        findChild(dialog, "checkForNewVersionButton").clicked();
        compare(dialog.checkAsked, true);
        compare(dialog.detailText, "Seabass 9.9 is available.");
        findChild(dialog, "scanErrorOkButton").clicked();
        tryCompare(dialog, "visible", false);
        compare(stack.currentItem, page, "the page stays");
        compare(dialog.checkAsked, false, "closing forgets the check, before anything opens it again");

        page.rescan();
        tryCompare(dialog, "opened", true, 10000);
        compare(dialog.checkAsked, false, "the same dialog starts again without the answer");
        compare(dialog.detailText, "", "nothing about a check until one is asked for");
        compare(findChild(dialog, "getNewVersionButton").visible, true, "what the checker knows is still offered");
        findChild(dialog, "scanErrorOkButton").clicked();
        tryCompare(dialog, "visible", false);
    }

    // Any other failure has no version check offered.
    function test_anotherFailureOffersNoVersionCheck() {
        const pioneer = browseFixture.failReading(false);
        const t = openFailingPage(pioneer);
        const check = findChild(t.dialog, "checkForNewVersionButton");
        verify(check !== null);
        compare(check.visible, false);
        findChild(t.dialog, "scanErrorOkButton").clicked();
        tryCompare(t.stack, "depth", 1, 5000);
    }

    // A failure once the page has had a list (a rescan, another format,
    // the cues) leaves the page where it is: going back would throw away
    // a library that was readable a moment ago.
    function test_aFailureAfterAListStaysOnThePage() {
        browseFixture.holdCues(3);
        const stack = createTemporaryObject(stackComponent, testCase);
        const page = stack.push(pageComponent, {
            stickLabel: "TESTSTICK", rekordboxPath: "/nonexistent/TESTSTICK/PIONEER", enginePath: "",
            playbackController: realPlayback, appSettingsController: realAppSettings});
        const controller = findChild(page, "scanController");
        tryCompare(findChild(page, "trackListView"), "count", 3);
        tryCompare(controller, "busy", false);

        browseFixture.failReading(false);
        page.rescan();
        const dialog = findChild(page, "scanErrorDialog");
        tryCompare(dialog, "opened", true, 10000);
        compare(dialog.title, "Cannot read this library");
        findChild(dialog, "scanErrorOkButton").clicked();
        tryCompare(dialog, "visible", false);
        wait(100);
        compare(stack.depth, 2, "the page stays");
        compare(stack.currentItem, page);
    }

    // ---- The track rows' zoom: five stops, a slider above the list ----

    readonly property var zoomRowHeights: [28, 40, 56, 80, 112]
    function zoomCover(stop) {
        return stop === 2 ? Theme.iconSizeNormal : Theme.scaled([20, 32, 40, 64, 96][stop]);
    }

    // The page at a stop, settled: the size animation done.
    function zoomTo(t, stop) {
        realAppSettings.trackRowSize = stop;
        tryCompare(t.page, "rowHeight", zoomRowHeights[stop], 3000);
        tryCompare(t.page, "coverSize", zoomCover(stop), 3000);
        verify(waitForPolish(t.page));
        waitForRendering(t.page);
    }

    // Extra large is behind the experimental setting for now.
    function makeZoomPage(count, withExtraLarge) {
        realAppSettings.experimentalFeaturesEnabled = withExtraLarge !== false;
        const t = makeHeldPage(count);
        browseFixture.releaseCues();
        tryCompare(t.controller, "cuesPending", false);
        t.page.width = 1000;
        t.page.height = 700;
        waitForRendering(t.page);
        return t;
    }

    function test_theRowsAndCoversHaveTheirSizePerStop() {
        const t = makeZoomPage(30);
        compare(realAppSettings.trackRowSize, 2, "Normal is the default");
        compare(trackRow(t, 0).height, 56, "Normal is the 56 it always was");
        compare(findChild(trackRow(t, 0), "rowCell_artwork").width, Theme.iconSizeNormal, "and its cover the icon size");
        for (let stop = 0; stop < 5; ++stop) {
            zoomTo(t, stop);
            const row = trackRow(t, 0);
            compare(row.height, zoomRowHeights[stop], "row height at stop " + stop);
            const cover = findChild(row, "rowCell_artwork");
            compare(cover.width, zoomCover(stop), "cover width at stop " + stop);
            compare(cover.height, zoomCover(stop), "cover height at stop " + stop);
            compare(findChild(t.page, "headerCell_artwork").width, cover.width, "the header's artwork cell follows");
        }
    }

    function test_theHeaderStaysOverItsColumnsAtEveryStop() {
        const t = makeZoomPage(12);
        for (let stop = 0; stop < 5; ++stop) {
            zoomTo(t, stop);
            compare(compareColumnGeometry(t.page, t.list, "stop " + stop), 7, "every column but Plays at stop " + stop);
        }
        t.page.width = 520;
        waitForRendering(t.page);
        zoomTo(t, 4);
        compare(t.page.browseTier, 1);
        compare(compareColumnGeometry(t.page, t.list, "narrow, stop 4"), 3, "artwork, title and actions");
    }

    function test_theSliderSetsTheStopAndNamesItself() {
        const t = makeZoomPage(6);
        const slider = findChild(t.page, "rowSizeSlider");
        verify(slider !== null, "a slider above the list");
        compare(slider.Accessible.name, "Track row size: Normal", "the name carries the size");
        compare(slider.value, 2);
        t.page.setRowSizeStop(4);
        compare(realAppSettings.trackRowSize, 4);
        tryCompare(slider, "value", 4);
        compare(slider.Accessible.name, "Track row size: Extra large");
        compare(slider.ToolTip.text.indexOf("--"), -1);
        compare(slider.ToolTip.text.indexOf("\u2014"), -1, "no em-dash");
        compare(slider.ToolTip.text, "Track row size: Extra large", "one wording for the tooltip and the name");
        verify(slider.ToolTip.text.indexOf("Extra large") >= 0, "the tooltip names the size");
        // Keyed by hand: a stop each key press.
        slider.forceActiveFocus();
        keyClick(Qt.Key_Left);
        compare(realAppSettings.trackRowSize, 3);
    }

    function test_theWheelOverTheSliderMovesOneStopANotch() {
        const t = makeZoomPage(40);
        const slider = findChild(t.page, "rowSizeSlider");
        const at = slider.mapToItem(testCase, slider.width / 2, slider.height / 2);
        const before = t.list.contentY;
        mouseWheel(testCase, at.x, at.y, 0, 120);
        compare(realAppSettings.trackRowSize, 3, "wheel up is larger");
        mouseWheel(testCase, at.x, at.y, 0, -120);
        mouseWheel(testCase, at.x, at.y, 0, -120);
        compare(realAppSettings.trackRowSize, 1, "wheel down is smaller");
        // A touchpad's small steps add up to a notch, not a stop each.
        for (let i = 0; i < 5; ++i) {
            mouseWheel(testCase, at.x, at.y, 0, 20);
        }
        compare(realAppSettings.trackRowSize, 1, "five twentieths of a notch move nothing");
        mouseWheel(testCase, at.x, at.y, 0, 20);
        compare(realAppSettings.trackRowSize, 2, "the sixth makes a notch");
        for (let i = 0; i < 12; ++i) {
            mouseWheel(testCase, at.x, at.y, 0, 120);
        }
        compare(realAppSettings.trackRowSize, 4, "stops at the last");
        compare(t.list.contentY, before, "the list behind did not scroll");
    }

    // Half a notch is forgotten when the wheel rests or turns the other way.
    function test_theSliderWheelForgetsAHalfNotch() {
        const t = makeZoomPage(10);
        const slider = findChild(t.page, "rowSizeSlider");
        const at = slider.mapToItem(testCase, slider.width / 2, slider.height / 2);
        for (let i = 0; i < 3; ++i) {
            mouseWheel(testCase, at.x, at.y, 0, 20);
        }
        wait(600);
        for (let i = 0; i < 4; ++i) {
            mouseWheel(testCase, at.x, at.y, 0, 20);
        }
        compare(realAppSettings.trackRowSize, 2, "the rest dropped the first three: 80 units are no notch");
        mouseWheel(testCase, at.x, at.y, 0, -20);
        for (let i = 0; i < 5; ++i) {
            mouseWheel(testCase, at.x, at.y, 0, 20);
        }
        compare(realAppSettings.trackRowSize, 2, "the flip dropped what was added up");
    }

    function test_aPlainWheelOverTheListScrollsAndCtrlWheelZoomsIt() {
        const t = makeZoomPage(80);
        zoomTo(t, 2);
        const at = t.list.mapToItem(testCase, t.list.width / 2, 200);
        mouseWheel(testCase, at.x, at.y, 0, -120);
        tryVerify(() => t.list.contentY > 0, 3000, "a plain wheel scrolls the list");
        compare(realAppSettings.trackRowSize, 2, "and leaves the size alone");
        t.list.contentY = 10 * 56 + 20;
        t.list.cancelFlick();
        const y = t.list.contentY;
        const underPointer = t.list.indexAt(0, y + 200);
        mouseWheel(testCase, at.x, at.y, 0, 120, Qt.NoButton, Qt.ControlModifier);
        compare(realAppSettings.trackRowSize, 3, "Ctrl + wheel up is one stop larger");
        tryCompare(t.page, "rowHeight", 80, 3000);
        tryCompare(t.page, "zoomAnchorIndex", -1, 3000);
        compare(t.list.indexAt(0, t.list.contentY + 200), underPointer, "the row under the pointer stayed under it");
        mouseWheel(testCase, at.x, at.y, 0, -120, Qt.NoButton, Qt.ControlModifier);
        compare(realAppSettings.trackRowSize, 2, "down is smaller");
        // A touchpad's small steps add up; a flip of direction starts over.
        tryCompare(t.page, "rowHeight", 56, 3000);
        for (let i = 0; i < 5; ++i) {
            mouseWheel(testCase, at.x, at.y, 0, 20, Qt.NoButton, Qt.ControlModifier);
        }
        compare(realAppSettings.trackRowSize, 2);
        mouseWheel(testCase, at.x, at.y, 0, -20, Qt.NoButton, Qt.ControlModifier);
        compare(realAppSettings.trackRowSize, 2, "the flip dropped what was added up");
        // The ends do not wrap.
        for (let i = 0; i < 8; ++i) {
            mouseWheel(testCase, at.x, at.y, 0, 120, Qt.NoButton, Qt.ControlModifier);
        }
        compare(realAppSettings.trackRowSize, 4);
        for (let i = 0; i < 8; ++i) {
            mouseWheel(testCase, at.x, at.y, 0, -120, Qt.NoButton, Qt.ControlModifier);
        }
        compare(realAppSettings.trackRowSize, 0);
    }

    function test_theFirstVisibleRowStaysPutWhileZooming() {
        const t = makeZoomPage(80);
        zoomTo(t, 2);
        t.list.contentY = 10 * 56;
        waitForRendering(t.page);
        const first = t.list.indexAt(0, t.list.contentY + 1);
        compare(first, 10);
        for (const stop of [3, 4, 1, 0, 2]) {
            t.page.setRowSizeStop(stop);
            tryCompare(t.page, "rowHeight", zoomRowHeights[stop], 3000);
            tryCompare(t.page, "zoomAnchorIndex", -1, 3000);
            verify(waitForPolish(t.page));
            const row = t.list.itemAtIndex(first);
            verify(row !== null && row !== undefined, "the anchored row exists at stop " + stop);
            verify(Math.abs(row.y - t.list.contentY) <= 1, "the anchored row's top is the view's top at stop " + stop
                   + ": row.y " + row.y + ", contentY " + t.list.contentY);
        }
    }

    function test_aSecondNotchInsideTheAnimationKeepsTheAnchor() {
        const t = makeZoomPage(80);
        zoomTo(t, 2);
        t.list.contentY = 10 * 56;
        waitForRendering(t.page);
        // The second notch is sent from the first animation's own tick, once
        // the height is strictly between the two stops: it is inside the
        // animation by construction, with no wait to be late under load.
        let second = -1;
        const sendSecond = function () {
            if (second < 0 && t.page.rowHeight > zoomRowHeights[2] && t.page.rowHeight < zoomRowHeights[3]) {
                second = t.page.rowHeight;
                t.page.setRowSizeStop(4);
            }
        };
        t.page.rowHeightChanged.connect(sendSecond);
        t.page.setRowSizeStop(3);
        tryVerify(() => second >= 0, 3000, "the height never was between stops 2 and 3, so the first animation was not seen running (rowHeight "
                  + t.page.rowHeight + ")");
        t.page.rowHeightChanged.disconnect(sendSecond);
        verify(second > zoomRowHeights[2] && second < zoomRowHeights[3], "second notch sent mid-animation at " + second);
        tryCompare(t.page, "rowHeight", zoomRowHeights[4], 3000);
        tryCompare(t.page, "zoomAnchorIndex", -1, 3000);
        verify(waitForPolish(t.page));
        const row = t.list.itemAtIndex(10);
        verify(row !== null && row !== undefined);
        verify(Math.abs(row.y - t.list.contentY) <= 1, "still anchored on row 10: row.y " + row.y + ", contentY " + t.list.contentY);
    }

    function test_stopTwoIsPlainAndUnclipped() {
        const t = makeZoomPage(6);
        zoomTo(t, 2);
        compare(findChild(trackRow(t, 0), "rowCell_title").clip, false, "stop 2 is as it was before the feature");
        compare(trackRow(t, 0).height, 56);
        zoomTo(t, 3);
        compare(findChild(trackRow(t, 0), "rowCell_title").clip, true);
    }

    // Compact caps the title row at 65% of its cell, and the cap follows a
    // width change (taken after the layout settled, in a Qt.callLater).
    function test_compactCapsTheTitleRowAtSixtyFivePercent() {
        const t = makeZoomPage(8);
        zoomTo(t, 0);
        const check = function (label) {
            let longTitles = 0;
            for (let i = 0; i < 4; ++i) {
                const row = trackRow(t, i);
                const cell = findChild(row, "rowCell_title");
                const title = findChild(row, "rowTitle");
                verify(cell !== null && title !== null);
                const cap = Math.round(cell.width * 0.65);
                tryCompare(cell, "titleCap", cap, 3000, label + ": row " + i + " takes its cap");
                verify(title.parent.width <= cap, label + ": row " + i + " title row " + title.parent.width
                       + " is within " + cap);
                longTitles += title.implicitWidth > cap ? 1 : 0;
            }
            return longTitles;
        };
        check("wide");
        t.page.width = 700;
        verify(waitForPolish(t.page));
        waitForRendering(t.page);
        check("narrow");
    }

    function test_extraLargeDrawsEachRowOnceFromCold() {
        const t = makeZoomPage(60);
        t.page.height = 900;
        serveWaveforms(60, 4);
        zoomTo(t, 3);
        wait(300);
        const before = rowStripHooks.renderCount();
        zoomTo(t, 4);
        let alive = 0;
        tryVerify(() => {
            alive = 0;
            for (let i = 0; i < 60; ++i) {
                const row = t.list.itemAtIndex(i);
                if (row !== null && row !== undefined) {
                    const lane = findChild(row, "rowWaveformLane");
                    if (lane !== null && lane.shown === 1) {
                        ++alive;
                    }
                }
            }
            return alive > 0 && rowStripHooks.renderCount() - before >= alive;
        }, 8000, "the rows' strips arrive");
        wait(600);
        let rows = 0;
        for (let i = 0; i < 60; ++i) {
            const row = t.list.itemAtIndex(i);
            rows += row !== null && row !== undefined ? 1 : 0;
        }
        verify(rowStripHooks.renderCount() - before <= rows, "at most one drawing per row made: "
               + (rowStripHooks.renderCount() - before) + " for " + rows + " rows");
    }

    function test_aNewRevisionOrWidthKeepsTheShownStripInPlace() {
        const t = makeZoomPage(20);
        serveWaveforms(20, 5);
        zoomTo(t, 4);
        const lane = findChild(trackRow(t, 1), "rowWaveformLane");
        tryCompare(lane, "shown", 1, 5000);
        const strip = findChild(lane, "rowWaveformStrip");
        const oldSource = strip.source.toString();
        // Other cues are another strip: held back, the old one stays.
        rowStripHooks.hold();
        lane.revision = lane.revision + 1;
        lane.cues = [];
        for (let i = 0; i < 6; ++i) {
            wait(60);
            compare(lane.shown, 1, "the strip shown stays shown while the new one is made");
            compare(strip.source.toString(), oldSource, "and is not swapped early");
        }
        rowStripHooks.release();
        tryVerify(() => strip.source.toString() !== oldSource, 5000, "the new one takes over");
        compare(lane.shown, 1, "with no gap");
        // A wider row (a window resize): the same, with the new strip held
        // back so the checks always run.
        // The number, not strip.sourceSize: a size taken from a property keeps following it.
        const wideWidth = strip.sourceSize.width;
        rowStripHooks.hold();
        t.page.width = t.page.width + 400;
        for (let i = 0; i < 8; ++i) {
            wait(60);
            compare(lane.shown, 1, "no fade-out while resizing");
            compare(strip.sourceSize.width, wideWidth, "the shown strip is not asked for at a size it was not made at");
        }
        tryVerify(() => lane.pixelSize.width > wideWidth, 3000, "the wider strip is asked for");
        rowStripHooks.release();
        tryVerify(() => strip.sourceSize.width > wideWidth, 5000, "the wider strip takes over");
        compare(lane.shown, 1, "with no gap");
    }

    function test_aRowStartingToPlayKeepsItsHeightAndTheListInPlace() {
        const t = makeZoomPage(30);
        for (const stop of [0, 2, 4]) {
            zoomTo(t, stop);
            const row = trackRow(t, 3);
            const height = row.height;
            const y = t.list.contentY;
            const next = trackRow(t, 4).y;
            playbackHooks.setCurrentTrack(realPlayback, t.page.format, row.sourceId);
            verify(row.isPlaying, "the row is the playing one");
            waitForRendering(t.page);
            compare(row.height, height, "same height playing at stop " + stop);
            compare(trackRow(t, 4).y, next, "the next row did not move at stop " + stop);
            compare(t.list.contentY, y);
            playbackHooks.setCurrentTrack(realPlayback, "", "");
        }
    }

    function test_largeShowsTheThirdLineAndTheCueStrip() {
        const t = makeZoomPage(8);
        zoomTo(t, 2);
        compare(findChild(trackRow(t, 0), "rowMetaLine").visible, false, "no third line at Normal");
        zoomTo(t, 3);
        const row = trackRow(t, 0);
        const meta = findChild(row, "rowMetaLine");
        tryCompare(meta, "opacity", 1);
        verify(meta.text.indexOf("Even Side") >= 0, "the album is in it: " + meta.text);
        compare(meta.text.indexOf("--"), -1);
        compare(meta.text.indexOf("\u2605"), -1, "the stars are their own item, not in the text");
        // Row 0 is rated three: five stars, three yellow, two dimmed.
        const stars = findChild(row, "rowStars");
        verify(stars !== null && stars.visible, "a rated row shows its stars");
        let yellow = 0;
        let dim = 0;
        let all = 0;
        for (let n = 1; n <= 5; ++n) {
            const star = findChild(row, "rowStar" + n);
            all += 1;
            if (Qt.colorEqual(star.color, Theme.warnIcon) && star.opacity === 1) {
                yellow += 1;
            } else if (star.opacity < 1) {
                dim += 1;
            }
        }
        compare(all, 5, "five stars");
        compare(yellow, 3, "as many yellow as the rating");
        compare(dim, 2, "the rest dimmed");
        // Row 1 has no rating: five grey stars, none lit.
        const unrated = trackRow(t, 1);
        compare(findChild(unrated, "rowStars").visible, true, "an unrated row shows its stars");
        for (let n = 1; n <= 5; ++n) {
            const star = findChild(unrated, "rowStar" + n);
            verify(star !== null && star.visible, "star " + n);
            compare(String(star.color), String(Theme.textMuted), "grey");
            verify(star.opacity < 1, "dimmed");
        }
        verify(findChild(unrated, "rowMetaLine").text.indexOf("Odd Side") >= 0, "its line has the album");
        const lane = findChild(row, "rowCueLane");
        tryCompare(lane, "opacity", 1);
        verify(findChild(row, "rowCueStrip") !== null);
        verify(meta.y + meta.height <= row.height, "all three lines fit the row");
        zoomTo(t, 1);
        tryCompare(findChild(trackRow(t, 0), "rowMetaLine"), "visible", false);
    }

    function test_theSliderHasAZoomLabelAndOnlyCompactIsNotBold() {
        const t = makeZoomPage(6);
        const label = findChild(t.page, "rowZoomLabel");
        verify(label !== null, "a label by the slider");
        compare(label.text, "Zoom:");
        const slider = findChild(t.page, "rowSizeSlider");
        compare(label.parent, slider.parent, "in the same row");
        for (let stop = 0; stop < 5; ++stop) {
            zoomTo(t, stop);
            compare(findChild(trackRow(t, 0), "rowTitle").font.bold, stop !== 0, "bold at stop " + stop);
        }
        zoomTo(t, 2);
    }

    function wavePoints(seed) {
        const points = [];
        for (let i = 0; i < 200; ++i) {
            points.push({low: 0.3 + (seed || 0) * 0.001, mid: 0.5, high: 0.2});
        }
        return points;
    }

    // The fixture's rows are numbered 1 up (their sourceId). Serves each a
    // waveform from the provider's test hook, no analysis files being there.
    function serveWaveforms(count, seed) {
        rowStripHooks.reset(realPlayback);
        for (let n = 1; n <= count; ++n) {
            rowStripHooks.inject(String(n), wavePoints(seed), "rekordbox-3band");
        }
    }

    function test_extraLargeFadesInALateWaveformAndShowsAReadyOneAtOnce() {
        // Three rows only: the newest request is drawn first, so in a long
        // list row 1 waits behind every other row's 700 ms.
        const t = makeZoomPage(3);
        // No strip is drawn until released: row 1's arrives late.
        serveWaveforms(3, 1);
        rowStripHooks.hold();
        zoomTo(t, 4);
        const row = trackRow(t, 1);
        const strip = findChild(row, "rowWaveformLane");
        verify(strip !== null);
        compare(strip.shown, 0, "nothing yet");
        // Let it be seen waiting for a while: the fade belongs to a late one.
        tryCompare(strip, "armed", true, 3000);
        compare(strip.shown, 0, "still nothing while held");
        const lane = findChild(row, "rowCueLane");
        const laneHeight = lane.height;
        verify(laneHeight > Theme.scaled(6), "the lane's space is there from the start");
        const ground = findChild(row, "rowCueLaneBackground");
        compare(ground.height, Theme.scaled(6), "the dark ground is only as tall as the cue strip");
        compare(ground.opacity, 1, "and there while no waveform is");
        const titleY = findChild(row, "rowTitle").y;
        compare(strip.animate, true, "a late strip fades in (the fade is on)");
        rowStripHooks.release();
        tryCompare(strip, "shown", 1, 10000);
        compare(lane.height, laneHeight, "the lane did not change");
        compare(findChild(row, "rowTitle").y, titleY, "the text did not move");
        compare(findChild(row, "rowCueStrip").opacity, 0, "the cue strip gives way to it");
        compare(findChild(row, "rowCueLaneBackground").opacity, 0, "and so does its dark ground");

        // A strip the image cache has is there at once when its row is made:
        // a second one asked for while this one is held by the first.
        const again = createTemporaryObject(rowStripComponent, testCase, {
            width: strip.width, height: strip.height, wanted: true, format: strip.format,
            libraryPath: strip.libraryPath, sourceId: strip.sourceId, durationMs: strip.durationMs,
            revision: strip.revision, cues: strip.cues});
        verify(again !== null);
        const drawn = rowStripHooks.renderCount();
        // Taken from the image cache: shown without a new drawing (how soon
        // depends on the style's image loading, so it is waited for).
        tryCompare(again, "shown", 1, 3000);
        compare(rowStripHooks.renderCount(), drawn, "ready from the cache, not drawn again");
        rowStripHooks.clear();
    }

    Component {
        id: rowStripComponent
        RowWaveformStrip {}
    }

    function test_extraLargeHasItsNextRowsWaveformReadyBeforeItScrollsIn() {
        const t = makeZoomPage(60);
        t.page.height = 900;
        serveWaveforms(60, 2);
        zoomTo(t, 4);
        // More than the default 320 px cacheBuffer below the view, and still
        // inside one more view height (what the Extra large buffer covers).
        const below = t.list.contentY + t.list.height;
        const index = Math.ceil((below + 330 - t.list.originY) / 112);
        verify(index * 112 > below + 320, "the row starts beyond the default buffer");
        verify((index + 1) * 112 < below + t.list.height, "and ends inside one more view height");
        // The list makes rows ahead of the view while idle, and each asks.
        tryVerify(() => t.list.itemAtIndex(index) !== null && t.list.itemAtIndex(index) !== undefined,
                  5000, "the row below is made ahead of the view");
        const row = t.list.itemAtIndex(index);
        tryCompare(findChild(row, "rowWaveformLane"), "shown", 1, 5000);
        t.list.contentY += t.list.height;  // scrolls in: already there
        compare(findChild(row, "rowWaveformLane").shown, 1);
        rowStripHooks.clear();
    }

    function test_extraLargeIsOnlyThereWithTheExperimentalSetting() {
        const t = makeZoomPage(6, false);
        const slider = findChild(t.page, "rowSizeSlider");
        compare(slider.to, 3);
        realAppSettings.trackRowSize = 4;
        compare(t.page.rowSizeStop, 3, "a stored Extra large reads as Large");
        t.page.setRowSizeStop(4);
        compare(t.page.rowSizeStop, 3);
        realAppSettings.experimentalFeaturesEnabled = true;
        compare(slider.to, 4);
        compare(t.page.rowSizeStop, 4);
    }

    function test_noWaveformWorkBelowExtraLarge() {
        const t = makeZoomPage(30);
        serveWaveforms(30, 3);
        zoomTo(t, 3);
        const before = rowStripHooks.renderCount();
        for (let stop = 0; stop < 4; ++stop) {
            zoomTo(t, stop);
            compare(findChild(trackRow(t, 0), "rowWaveformLane").wantedSource, "", "no strip asked for at stop " + stop);
        }
        wait(300);
        compare(rowStripHooks.renderCount(), before, "none drawn");
        rowStripHooks.clear();
    }

    function listBoundsOk(t) {
        const top = t.list.originY;
        const bottom = top + Math.max(0, t.list.contentHeight + t.list.bottomMargin - t.list.height);
        return t.list.contentY >= top - 0.5 && t.list.contentY <= bottom + 0.5;
    }

    function rowVisible(t, index) {
        const row = t.list.itemAtIndex(index);
        return row !== null && row !== undefined && row.y + row.height > t.list.contentY
            && row.y < t.list.contentY + t.list.height;
    }

    function test_zoomingOutAtTheEndStaysInsideTheList() {
        const t = makeZoomPage(60);
        zoomTo(t, 4);
        t.list.positionViewAtEnd();
        t.list.cancelFlick();
        waitForRendering(t.page);
        t.page.setRowSizeStop(0);
        for (let i = 0; i < 12; ++i) {
            wait(30);
            verify(listBoundsOk(t), "inside the list while it animates: " + t.list.contentY);
        }
        tryCompare(t.page, "rowHeight", 28, 3000);
        tryCompare(t.page, "zoomAnchorIndex", -1, 3000);
        verify(waitForPolish(t.page));
        verify(listBoundsOk(t), "inside the list at the end: " + t.list.contentY);
        verify(rowVisible(t, 59), "the last row is on screen, not a blank view");
        const last = t.list.itemAtIndex(59);
        verify(last.y + last.height <= t.list.contentY + t.list.height - t.list.bottomMargin + 1,
               "the last row ends inside the view");
        verify(last.y + last.height >= t.list.contentY + t.list.height - t.list.bottomMargin - 100,
               "and the list is not scrolled past it");
    }

    function test_ctrlWheelNearTheTopNeverScrollsAboveTheList() {
        const t = makeZoomPage(60);
        zoomTo(t, 2);
        t.list.contentY = 100;
        t.list.cancelFlick();
        const at = t.list.mapToItem(testCase, t.list.width / 2, 400);
        mouseWheel(testCase, at.x, at.y, 0, -120, Qt.NoButton, Qt.ControlModifier);
        compare(realAppSettings.trackRowSize, 1);
        for (let i = 0; i < 12; ++i) {
            wait(30);
            verify(t.list.contentY >= t.list.originY - 0.5, "not above the first row: " + t.list.contentY);
        }
        tryCompare(t.page, "rowHeight", 40, 3000);
        tryCompare(t.page, "zoomAnchorIndex", -1, 3000);
        verify(listBoundsOk(t), "inside the list: " + t.list.contentY);
        verify(rowVisible(t, 0), "the first row is on screen");
    }

    // The handler sits on the list's contentItem: the pointer's place in it
    // is not its place in the view once the list is scrolled.
    function test_ctrlWheelKeepsTheRowUnderThePointerOnAScrolledList() {
        const t = makeZoomPage(80);
        zoomTo(t, 2);
        t.list.contentY = 30 * 56 + 10;
        t.list.cancelFlick();
        waitForRendering(t.page);
        const viewY = 150;
        const at = t.list.mapToItem(testCase, t.list.width / 2, viewY);
        const under = t.list.indexAt(0, t.list.contentY + viewY);
        const frac = (t.list.contentY + viewY) / 56 - Math.floor((t.list.contentY + viewY) / 56);
        mouseWheel(testCase, at.x, at.y, 0, 120, Qt.NoButton, Qt.ControlModifier);
        tryCompare(t.page, "rowHeight", 80, 3000);
        tryCompare(t.page, "zoomAnchorIndex", -1, 3000);
        tryVerify(() => t.list.itemAtIndex(under) !== null && t.list.itemAtIndex(under) !== undefined,
                  3000, "the row is still made");
        const row = t.list.itemAtIndex(under);
        const y = row.mapToItem(t.list, 0, 0).y;
        verify(y <= viewY && viewY < y + row.height, "the row under the pointer stayed under it: " + y);
        fuzzyCompare((viewY - y) / 80, frac, 0.02, "at the same place in it");
    }
}
