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
// Playlist editing, reordering, the two filters, the two-phase read,
// dragging a track to a playlist, thumbnails and the playlist popup; the
// drops, scrolling, the Matching popup, sorting, columns, left-over edits
// and zoom are in tst_ScanPageTracks.qml (split 2026-12-18: one file took
// 407 s alone and ran past its 600 s bound under load).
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
            // The titles every edit of a playlist's tracks was asked with.
            property var titlesAsked: []
            function addToPlaylist(rekordboxPath, enginePath, playlist, filePath, title, toIndex, moveFrom, titles,
                                   moveFromTitles) {
                titlesAsked.push(["add", titles, moveFromTitles]);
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
                                           ["rekordbox", "OneLibrary", "Engine DJ"].filter(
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
                    removeFromPlaylist(rekordboxPath, enginePath, moveFrom, filePath, title, moveFromTitles);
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
            function deletePlaylist(rekordboxPath, enginePath, playlist, titles) {
                calls.push(["delete", rekordboxPath, enginePath, playlist, titles]);
                staged["p:" + playlist] = true;
                pendingRevision++;
                return true;
            }
            function removeFromPlaylist(rekordboxPath, enginePath, playlist, filePath, title, titles) {
                titlesAsked.push(["remove", titles]);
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
            property var nextTracksPlan: ({libraries: ["rekordbox", "OneLibrary", "Engine DJ"], going: 12, staying: 3,
                                           withoutFile: 0, megabytes: 340})
            property var tracksGoing: []
            signal deleteWithTracksPlanned(var plan)
            function planDeleteWithTracks(rekordboxPath, enginePath, playlist, titles) {
                calls.push(["planWithTracks", rekordboxPath, enginePath, playlist, titles]);
                deleteWithTracksPlanned(Object.assign({playlist: playlist, titles: titles}, nextTracksPlan));
                return true;
            }
            function deletePlaylistWithTracks(rekordboxPath, enginePath, playlist, confirmedTracks, titles) {
                calls.push(["deleteWithTracks", rekordboxPath, enginePath, playlist, confirmedTracks, titles]);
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
            function moveInPlaylist(rekordboxPath, enginePath, playlist, filePath, title, toIndex, titles) {
                titlesAsked.push(["move", titles]);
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

    // So do a delete, and one with its tracks: the question, and what is
    // staged on OK, about the playlist asked for (#324).
    function test_aDeleteGoesWithThePlaylistsTitles() {
        realAppSettings.experimentalFeaturesEnabled = false;
        browseFixture.holdCues(0);
        browseFixture.setPlaylistNodes([{path: "A / B", ownName: "A / B", depth: 0, folder: true},
                                        {path: "A / B/Kid", ownName: "Kid", depth: 1, folder: false}]);
        const page = makePage();
        const fake = createTemporaryObject(fakePlaylistEditComponent, testCase);
        page.playlistEditController = fake;
        tryCompare(findChild(page, "scanController"), "busy", false);
        page.openPlaylistMenu("A / B/Kid", page);
        tryCompare(findChild(page, "playlistMenu"), "opened", true);
        findChild(page, "deletePlaylistWithTracksItem").triggered();
        const dialog = findChild(page, "deleteWithTracksDialog");
        tryCompare(dialog, "opened", true);
        dialog.accept();
        findChild(page, "deletePlaylistItem").triggered();  // staged: Keep
        findChild(page, "deletePlaylistItem").triggered();
        compare(JSON.stringify(fake.calls.map(c => [c[0]].concat(c[0] === "keep" ? [] : c.slice(3)))),
                JSON.stringify([["planWithTracks", "A / B/Kid", ["A / B", "Kid"]],
                                ["deleteWithTracks", "A / B/Kid", 12, ["A / B", "Kid"]], ["keep"],
                                ["delete", "A / B/Kid", ["A / B", "Kid"]]]));
        cleanupExperimental();
    }

    // Nor is an edit of a playlist's tracks asked for by its path alone:
    // a removal, an add, a move within and one out of another playlist.
    function test_aTrackEditGoesWithThePlaylistsTitles() {
        realAppSettings.experimentalFeaturesEnabled = false;
        browseFixture.holdCues(0);
        browseFixture.setPlaylistNodes([{path: "A / B", ownName: "A / B", depth: 0, folder: true},
                                        {path: "A / B/Kid", ownName: "Kid", depth: 1, folder: false},
                                        {path: "C/D", ownName: "C/D", depth: 0, folder: false}]);
        const page = makePage();
        const fake = createTemporaryObject(fakePlaylistEditComponent, testCase);
        page.playlistEditController = fake;
        tryCompare(findChild(page, "scanController"), "busy", false);
        const row = createTemporaryObject(fakeRowComponent, testCase);
        page.shownPlaylist = "A / B/Kid";
        page.openTrackMenu(row, page);
        tryCompare(findChild(page, "trackMenu"), "opened", true);
        findChild(page, "removeFromPlaylistItem").triggered();
        const drag = findChild(page, "trackDragItem");
        drag.addChosen("C/D");
        drag.moveChosen("C/D", "A / B/Kid");
        drag.moveToEndChosen("A / B/Kid");
        findChild(page, "playlistDropGap").moveRequested("/nonexistent/a.mp3", "A Track", 0);
        const kid = ["A / B", "Kid"];
        compare(JSON.stringify(fake.titlesAsked), JSON.stringify([["remove", kid], ["add", ["C/D"], []],
                                                                  ["add", ["C/D"], kid], ["remove", kid], ["move", kid],
                                                                  ["move", kid]]), "the fake takes a move out itself");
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
    // add and asks for Sync after rekordbox Export.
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
                + "playlist \"Peak\" in OneLibrary and Engine DJ only, and a Pioneer player would not see it there.");
        compare(findChild(page, "openSyncButton").visible, false, "nothing to sync");
        findChild(page, "addAnywayButton").clicked();
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(fake.calls.slice(-1)), JSON.stringify([["addAnyway", "Peak", "/nonexistent/a.mp3"]]));

        fake.missingForNextAdd = ["Engine DJ"];
        fake.foldersForNextAdd = ["rekordbox"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/b.mp3", "B Track", -1);
        tryCompare(dialog, "opened", true);
        compare(text.text, "\"B Track\" is not in the Engine DJ library on this stick, so it would be added to \"Peak\" "
                + "in OneLibrary only, and Denon and Pioneer players would not see it there. In rekordbox, \"Peak\" is "
                + "a folder, not a playlist, so it is not added there either. Run Sync after rekordbox Export first to "
                + "bring the track into the Engine DJ library.");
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
        fake.missingForNextAdd = ["Engine DJ"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/a.mp3", "A Track", -1);
        fake.missingForNextAdd = ["Engine DJ"];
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
        fake.missingForNextAdd = ["Engine DJ"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/a.mp3", "A Track", -1);
        fake.missingForNextAdd = ["Engine DJ"];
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
        fake.missingForNextAdd = ["Engine DJ"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/a.mp3", "A Track", -1);
        fake.missingForNextAdd = ["Engine DJ"];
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
        return [{tag: "rekordbox path", property: "rekordboxPath"}, {tag: "Engine DJ path", property: "enginePath"}];
    }
    function test_aStickChangeDropsTheControllersAsks(data) {
        const page = makeEditingPage();
        const fake = page.playlistEditController;
        const dialog = findChild(page, "missingLibrariesDialog");
        fake.missingForNextAdd = ["Engine DJ"];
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

        fake.missingForNextAdd = ["Engine DJ"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/a.mp3", "A Track", -1);
        tryCompare(dialog, "opened", true);
        compare(dialog.title, "Not in every library");
        compare(text.text, "\"A Track\" is not in the Engine DJ library on this stick, so it would be added to \"Peak\" in "
                + "rekordbox and OneLibrary only, and a Denon player would not see it there. Run Sync after rekordbox "
                + "Export first to bring the track into the Engine DJ library.");
        verify(text.text.indexOf("\u2014") < 0 && text.text.indexOf("--") < 0, "no dashes on screen");
        compare(findChild(page, "openSyncButton").visible, true);
        waitForRendering(page);
        saveScreenshot(page, "browse_missing_libraries_dialog");
        findChild(page, "addAnywayButton").clicked();
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(fake.calls.slice(-1)), JSON.stringify([["addAnyway", "Peak", "/nonexistent/a.mp3"]]));

        fake.missingForNextAdd = ["Engine DJ"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/b.mp3", "B Track", -1);
        tryCompare(dialog, "opened", true);
        findChild(page, "dontAddButton").clicked();
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(fake.calls.slice(-1)), JSON.stringify([["dropAddition", "Peak", "/nonexistent/b.mp3"]]));

        fake.missingForNextAdd = ["Engine DJ"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/c.mp3", "C Track", -1);
        tryCompare(dialog, "opened", true);
        keyClick(Qt.Key_Escape);
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(fake.calls.slice(-1)), JSON.stringify([["dropAddition", "Peak", "/nonexistent/c.mp3"]]),
                "Escape is Don't add");

        fake.missingForNextAdd = ["Engine DJ"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/d.mp3", "D Track", -1);
        tryCompare(dialog, "opened", true);
        findChild(page, "openSyncButton").clicked();
        tryCompare(dialog, "visible", false);
        compare(spy.count, 1, "Sync after rekordbox Export asked for");
        compare(JSON.stringify(fake.calls.slice(-2)),
                JSON.stringify([["dropAddition", "Peak", "/nonexistent/d.mp3"], ["dropWaiting"]]),
                "and the add dropped, with any still waiting");
        const before = fake.calls.length;

        // Two left out, of both makers: both named, both players, and no
        // Open Sync when Engine has the track.
        fake.missingForNextAdd = ["rekordbox", "Engine DJ"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/e.mp3", "E Track", -1);
        tryCompare(dialog, "opened", true);
        compare(text.text, "\"E Track\" is not in the rekordbox and Engine DJ libraries on this stick, so it would be added "
                + "to \"Peak\" in OneLibrary only, and Denon and Pioneer players would not see it there. Run Sync after "
                + "rekordbox Export first to bring the track into the Engine DJ library. Export the track to this stick from rekordbox "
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
        fake.missingForNextAdd = ["Engine DJ"];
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
                JSON.stringify(["delete", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Peak", []]));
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
            ["planWithTracks", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Peak", []]]),
            "read first, nothing staged");
        tryCompare(dialog, "opened", true);
        compare(findChild(dialog, "deleteWithTracksHeadline").text, "Delete \"Peak\" and 12 of its 15 tracks from this stick?");
        compare(findChild(dialog, "deleteWithTracksDetail").text,
                "The playlist is deleted from rekordbox, OneLibrary and Engine DJ. "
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
            ["deleteWithTracks", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Peak", 12, []]),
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
             plan: {libraries: ["Engine DJ"], going: 1, staying: 0, withoutFile: 0, megabytes: 9},
             headline: "Delete \"Peak\" and its track from this stick?",
             detail: "The playlist is deleted from Engine DJ. Its track is taken out of every library on the stick, and "
                     + "the file (9 MB) is listed for Free Up Space to delete. Nothing changes until you Save."},
            {tag: "all of them, no size",
             plan: {libraries: ["rekordbox", "OneLibrary"], going: 7, staying: 0, withoutFile: 0, megabytes: 0},
             headline: "Delete \"Peak\" and its 7 tracks from this stick?",
             detail: "The playlist is deleted from rekordbox and OneLibrary. 7 tracks are taken out of every library on "
                     + "the stick, and their files are listed for Free Up Space to delete. Nothing changes until you Save."},
            {tag: "none can go",
             plan: {libraries: ["rekordbox", "OneLibrary", "Engine DJ"], going: 0, staying: 1, withoutFile: 2, megabytes: 0},
             headline: "Delete \"Peak\"? None of its tracks would go with it.",
             detail: "The playlist is deleted from rekordbox, OneLibrary and Engine DJ. 1 track stays on the stick: another "
                     + "playlist holds it. 2 streaming tracks have no file here to delete. Nothing changes until you Save."},
            {tag: "a library left alone",
             plan: {libraries: ["Engine DJ"], going: 2, staying: 0, withoutFile: 0, megabytes: 0,
                    leftAlone: "In rekordbox it is a folder, not a playlist, and it stays with everything in it."},
             headline: "Delete \"Peak\" and its 2 tracks from this stick?",
             detail: "The playlist is deleted from Engine DJ. In rekordbox it is a folder, not a playlist, and it stays "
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
    function makeDragPage(withFiles, trackCount, filesRoot) {
        const rows = trackCount === undefined ? 6 : trackCount;
        browseFixture.holdCues(rows, true, withFiles !== false, "", "", filesRoot || "");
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
    // The popup's cover plays its track as a Browse row's does: hovering
    // it shows the play key, and pressing it has the page's player load that
    // track. The row's drag area lies over the cover and must pass the click.
    function test_thePopupCoverPlaysItsTrack() {
        const t = makeDragPage();
        const p = openTestPopup(t, "Held Playlist");
        const row = p.list.itemAtIndex(1);
        const cover = findChild(row, "playlistPopupCover");
        verify(cover !== null, "the popup row has a playable cover");
        const key = findChild(cover, "rowPlayButton");
        verify(key !== null);
        compare(key.visible, false, "no key before the pointer comes");
        mouseMove(cover, cover.width / 2, cover.height / 2);
        tryCompare(key, "visible", true);
        tryCompare(key, "enabled", true);
        const wanted = row.modelData.sourceId;
        verify(wanted.length > 0);
        mouseClick(cover);
        tryCompare(realPlayback, "currentSourceId", wanted);
        tryCompare(cover, "isCurrentTrack", true, 5000, "and the popup shows it as playing");
        realPlayback.stop();
        p.popup.close();
        cleanupExperimental();
    }

    // The cover of popup row `index`, with the pointer over it so the key shows.
    function popupCover(p, index) {
        tryVerify(() => p.list.itemAtIndex(index) !== null, 5000, "the popup has row " + index);
        const row = p.list.itemAtIndex(index);
        const cover = findChild(row, "playlistPopupCover");
        verify(cover !== null);
        mouseMove(cover, cover.width / 2, cover.height / 2);
        tryCompare(findChild(cover, "rowPlayButton"), "visible", true);
        return {row: row, cover: cover, key: findChild(cover, "rowPlayButton")};
    }

    // A drag that starts on the cover and ends on it is a drag's end and
    // plays nothing, whether the drag could start (the system drag is off
    // here, the payload is made) or was refused (a track the card cannot
    // carry): the click that follows the release is not a press on the key.
    function test_aDragFromThePopupCoverPlaysNothing() {
        const t = makeDragPage();
        const p = openTestPopup(t, "Held Playlist");
        const c = popupCover(p, 1);
        const before = realPlayback.currentSourceId;
        const area = findChild(c.row, "playlistPopupRowArea");
        const far = Qt.styleHints.startDragDistance + 6;
        const x = c.cover.width / 2;
        const y = c.cover.height / 2;
        const at = c.cover.mapToItem(area, x, y);
        // Out and back onto the cover, so the release is on it.
        mousePress(area, at.x, at.y, Qt.LeftButton);
        mouseMove(area, at.x + far, at.y, 0, Qt.LeftButton);
        mouseMove(area, at.x + far, at.y + 1, 0, Qt.LeftButton);
        mouseMove(area, at.x, at.y, 0, Qt.LeftButton);
        mouseRelease(area, at.x, at.y, Qt.LeftButton);
        wait(100);
        compare(realPlayback.currentSourceId, before, "a drag ended on the cover plays nothing");
        verify(p.popup.lastDragPayload.length > 0, "and it was a drag that could start");

        // A refused drag: the same row marked unreadable, which the card will not carry.
        const rows = p.popup.tracks.slice();
        const refused = Object.assign({}, rows[1], {unreadable: true});
        rows[1] = refused;
        p.popup.tracks = rows;
        const d = popupCover(p, 1);
        const area2 = findChild(d.row, "playlistPopupRowArea");
        const at2 = d.cover.mapToItem(area2, x, y);
        p.popup.lastDragPayload = "";
        mousePress(area2, at2.x, at2.y, Qt.LeftButton);
        mouseMove(area2, at2.x + far, at2.y, 0, Qt.LeftButton);
        mouseMove(area2, at2.x + far, at2.y + 1, 0, Qt.LeftButton);
        mouseMove(area2, at2.x, at2.y, 0, Qt.LeftButton);
        mouseRelease(area2, at2.x, at2.y, Qt.LeftButton);
        wait(100);
        compare(p.popup.lastDragPayload, "", "the drag was refused");
        compare(realPlayback.currentSourceId, before, "a refused drag ended on the cover plays nothing");
        p.popup.tracks = rows.map(r => Object.assign({}, r, {unreadable: false}));

        // And a plain click on the cover still plays.
        const e = popupCover(p, 1);
        mouseClick(e.cover);
        tryCompare(realPlayback, "currentSourceId", e.row.modelData.sourceId);
        realPlayback.stop();
        p.popup.close();
        cleanupExperimental();
    }

    // A click beside the cover, on the row's text, is not a press on the key.
    function test_aClickOffThePopupCoverPlaysNothing() {
        const t = makeDragPage();
        const p = openTestPopup(t, "Held Playlist");
        const c = popupCover(p, 1);
        const before = realPlayback.currentSourceId;
        const area = findChild(c.row, "playlistPopupRowArea");
        mouseClick(area, area.width - 8, area.height / 2);
        wait(100);
        compare(realPlayback.currentSourceId, before);
        p.popup.close();
        cleanupExperimental();
    }

    // A track the popup holds and Browse's filtered list does not: it plays
    // from the popup's own playlist, as its queue, with the library's row
    // (its cues), and next goes to the popup's next track.
    function test_aPopupTrackNotInBrowsePlaysWithThePopupsQueue() {
        // The player takes only tracks whose files are there.
        const root = stickFixture.scratchDirectory() + "/popup-queue";
        verify(stickFixture.makeDirectory(root));
        for (let i = 0; i < 6; ++i) {
            verify(stickFixture.writeText(root + "/held-" + (1000 + i) + ".mp3", "x"));
        }
        const t = makeDragPage(true, 6, root);
        const p = openTestPopup(t, "Held Playlist");
        const first = p.list.itemAtIndex(0).modelData.sourceId;
        const second = p.list.itemAtIndex(1).modelData.sourceId;
        const third = p.list.itemAtIndex(2).modelData.sourceId;
        // Browse shows one other track only.
        t.controller.search("1005");
        tryCompare(t.list, "count", 1);
        compare(t.controller.tracks.indexOfSourceId(second), -1, "Browse does not hold the track");
        const c = popupCover(p, 1);
        compare(c.key.enabled, true, "the library has the track");
        mouseClick(c.cover);
        tryCompare(realPlayback, "currentSourceId", second);
        tryVerify(() => realPlayback.hasNext, 3000, "the popup queue goes on");
        verify(realPlayback.hasPrevious, "and back");
        realPlayback.next();
        tryCompare(realPlayback, "currentSourceId", third, 5000, "next is the popup's next track");
        realPlayback.previous();
        tryCompare(realPlayback, "currentSourceId", second);
        realPlayback.previous();
        tryCompare(realPlayback, "currentSourceId", first);
        realPlayback.stop();
        p.popup.close();
        cleanupExperimental();
    }

    // A big playlist in a big library plays at once: the queue is made with
    // one index lookup per track, not a scan of the library for each. The
    // old per-track scan took seconds at this size.
    function test_aBigPopupQueueIsMadeAtOnce() {
        const t = makeDragPage(true, 20000);
        const tracks = [];
        // The last rows of the library: a scan for each reaches far.
        for (let i = 16000; i < 20000; ++i) {
            tracks.push(t.controller.tracks.trackAt(i));
        }
        compare(tracks[3999].sourceId !== undefined, true, "the library has the rows");
        const started = Date.now();
        const queue = t.page.popupQueueFor(tracks);
        const took = Date.now() - started;
        console.log("popup queue of 4000 tracks in a library of 20000: " + took + " ms");
        compare(queue.count, 4000);
        queue.destroy();
        // A lookup per track by scanning the library took seconds here; the
        // bound is wide because this build is unoptimised (about 130 ms), and
        // far below any scan.
        verify(took < 500, "the queue took " + took + " ms");
        realPlayback.stop();
        cleanupExperimental();
    }

    // The key says why it is off. A popup track the library holds but the
    // stick has no audio file for (a streaming track) says so.
    function test_aStreamingPopupTrackSaysThereIsNoAudioFile() {
        const t = makeDragPage();
        const p = openTestPopup(t, "Held Playlist");
        const known = p.list.itemAtIndex(0).modelData;
        p.popup.tracks = [{sourceId: known.sourceId, title: known.title, artist: known.artist,
                           filePath: known.filePath, streamingSource: "tidal", artworkPath: ""}];
        tryVerify(() => p.list.count === 1 && p.list.itemAtIndex(0) !== null);
        const c = popupCover(p, 0);
        compare(c.key.enabled, false, "no file, no play");
        compare(c.cover.unavailableText, "No audio file for this track on the stick");
        p.popup.close();
        cleanupExperimental();
    }

    // A popup track the library has no row for cannot play: the key is
    // disabled and says why, and pressing the cover does nothing.
    function test_aPopupTrackWithNoLibraryRowHasADisabledKey() {
        const t = makeDragPage();
        const p = openTestPopup(t, "Held Playlist");
        p.popup.tracks = [{sourceId: "no-such-track", title: "Elsewhere", artist: "Nobody",
                           filePath: "/nowhere.mp3", streamingSource: "", artworkPath: ""}];
        tryVerify(() => p.list.count === 1 && p.list.itemAtIndex(0) !== null);
        const c = popupCover(p, 0);
        const before = realPlayback.currentSourceId;
        compare(c.key.enabled, false, "no row, no play");
        compare(c.cover.unavailableText, "This track is not in the library Browse has open");
        mouseClick(c.cover);
        wait(100);
        compare(realPlayback.currentSourceId, before);
        p.popup.close();
        cleanupExperimental();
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

    Component {
        id: signalSpyComponent
        SignalSpy {}
    }
    // Stages into the session from outside the page (another page's
    // edits), answering "add anyway" by itself.
    Component {
        id: leftOverEditComponent
        PlaylistEditController {
            onAdditionNeedsLibraries: (playlist, filePath) => addAnyway(playlist, filePath)
        }
    }
    // The stick copy a test left a batch for, removed by cleanup().
    property var leftOverStick: null

    // One edit asked for, looked up and staged (or refused).
    function staged(browse, accepted) {
        verify(accepted, browse.errorMessage);
        tryCompare(browse, "busy", false, 60000);
        compare(browse.errorMessage, "");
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
}
