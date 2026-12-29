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
// Playlist editing and drop-to-reorder here; the two filters and the
// two-phase read are in tst_ScanPageHeld.qml, dragging a track to a
// playlist, thumbnails and the playlist popup in tst_ScanPagePopup.qml
// (split again on 2026-12-20: one file of 133 cases took 116 s to 407 s
// per style lane, and ran past its bound under load). The drops,
// scrolling, the Matching popup, sorting, columns, left-over edits and
// zoom are in tst_ScanPageTracks.qml (split 2026-12-18).
TestCase {
    id: testCase
    name: "ScanPage"
    // Wide enough for Browse at the 1000 x 700 the column test renders.
    width: 1000
    height: 700
    visible: true
    when: windowShown

    // The window's one message card (#546): a page says what it did to the
    // nearest sayDone above it, here as Main.qml's window does.
    ToastHost {
        id: toastHost
        objectName: "toastHost"
        anchors.fill: parent
        z: 2000
    }
    function sayDone(text, options) {
        toastHost.say(text, options);
    }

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
            function reorderPlaylists(rekordboxPath, enginePath, parentTitles, orderTitles, draggedTitle) {
                calls.push(["order", rekordboxPath, enginePath, parentTitles.join("/"), orderTitles.join(","), draggedTitle]);
                return true;
            }
            function movePlaylistInOrder(rekordboxPath, enginePath, titles, parentTitles, orderTitles) {
                calls.push(["moveInOrder", rekordboxPath, enginePath, titles.join("/"), parentTitles.join("/"),
                            orderTitles.join(",")]);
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
            // The question for several tracks at once, and its answers.
            signal additionsNeedLibraries(var question)
            // Where a moved track asked about stays, in the controller's words.
            property string staying: ""
            // The playlists a track is staged to move into, not only added.
            property var movedInto: []
            function isMovedInto(playlist, filePath) { return movedInto.indexOf(playlist) >= 0; }
            function stayingNote(playlist, filePath) { return staying; }
            function addAllAnyway(ask) { calls.push(["addAllAnyway", ask]); }
            function addOnlyThoseEverywhere(ask) { calls.push(["addOnlyEverywhere", ask]); }
            function dropAdditions(ask) { calls.push(["dropAdditions", ask]); }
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
                                           withoutFile: 0, megabytes: 340, files: ["Contents/a.mp3", "Contents/b.mp3"]})
            property var tracksGoing: []
            signal deleteWithTracksPlanned(var plan)
            function planDeleteWithTracks(rekordboxPath, enginePath, playlist, titles) {
                calls.push(["planWithTracks", rekordboxPath, enginePath, playlist, titles]);
                deleteWithTracksPlanned(Object.assign({playlist: playlist, titles: titles}, nextTracksPlan));
                return true;
            }
            property var agreedFiles: []
            function deletePlaylistWithTracks(rekordboxPath, enginePath, playlist, confirmedTracks, titles, files) {
                calls.push(["deleteWithTracks", rekordboxPath, enginePath, playlist, confirmedTracks, titles]);
                agreedFiles = files;
                staged["p:" + playlist] = true;
                staged["t:" + playlist] = true;
                pendingRevision++;
                return true;
            }
            // "Delete from Stick...": the same, for one track.
            property var nextTrackPlan: ({libraries: ["DeviceLibrary", "OneLibrary", "Engine DJ"], playlists: ["Peak"],
                                          named: ["Peak"], megabytes: 12})
            property var tracksChosen: []
            signal deleteTrackPlanned(var plan)
            function preparesDeleteQuestion() { return false; }
            function planDeleteTrack(rekordboxPath, enginePath, filePath, title) {
                calls.push(["planTrack", rekordboxPath, enginePath, filePath, title]);
                deleteTrackPlanned(Object.assign({filePath: filePath, title: title}, nextTrackPlan));
                return true;
            }
            function deleteTrack(rekordboxPath, enginePath, filePath, title, named) {
                calls.push(["deleteTrack", rekordboxPath, enginePath, filePath, title, named]);
                tracksChosen = tracksChosen.concat([filePath]);
                pendingRevision++;
                return true;
            }
            function keepTrack(filePath) {
                calls.push(["keepTrack", filePath]);
                tracksChosen = tracksChosen.filter(f => f !== filePath);
                pendingRevision++;
            }
            function isTrackChosenForDelete(filePath) { return tracksChosen.indexOf(filePath) >= 0; }
            function isTracksDeleteStaged(playlist) { return staged["t:" + playlist] === true; }
            function isTrackDeleteStaged(filePath) {
                return tracksGoing.indexOf(filePath) >= 0 || isTrackChosenForDelete(filePath);
            }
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
            property bool pendingImport: false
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
        // A move is taken back whole, and the entry says so.
        page.playlistEditController.movedInto = ["Peak"];
        compare(item.text, "Don't move to \"Peak\"");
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
    // Several tracks added at once, some of which a library lacks (#564):
    // one question for them all, with its own two ways to add.
    function test_theDialogAsksOnceForSeveralTracks() {
        const page = makeEditingPage();
        const fake = page.playlistEditController;
        const dialog = findChild(page, "missingLibrariesDialog");
        const text = findChild(page, "missingLibrariesText");
        const all = findChild(page, "addAnywayButton");
        const only = findChild(page, "addEverywhereButton");
        verify(only !== null, "the button for those in every library");
        const ask = (number, more) => {
            fake.calls = [];
            fake.additionsNeedLibraries(Object.assign({
                ask: number, playlist: "Peak", tracks: 50, lacking: 5, everywhere: 45, nowhere: 0, alike: true,
                missingLibraries: ["Engine DJ"], addedLibraries: ["rekordbox", "OneLibrary"], folderLibraries: []}, more));
            tryCompare(dialog, "opened", true);
        };
        const answered = (expected) => {
            tryCompare(dialog, "visible", false);
            compare(JSON.stringify(fake.calls), JSON.stringify(expected));
        };
        ask(1, {});
        compare(dialog.title, "Not in every library");
        compare(text.text, "5 of the 50 tracks are not in Engine DJ, so they would be added to \"Peak\" in rekordbox and "
                + "OneLibrary only.");
        verify(all.visible && only.visible && findChild(page, "openSyncButton").visible);
        compare(all.text, "Add all 50 anyway");
        compare(only.text, "Add only the 45 in every library");
        all.clicked();
        answered([["addAllAnyway", 1]]);

        ask(2, {});
        only.clicked();
        answered([["addOnlyEverywhere", 2]]);

        ask(3, {});
        findChild(page, "dontAddButton").clicked();
        answered([["dropAdditions", 3]]);

        // Escape is "Don't add".
        ask(4, {});
        keyClick(Qt.Key_Escape);
        answered([["dropAdditions", 4]]);

        // None is in every library.
        ask(5, {tracks: 5, everywhere: 0});
        verify(!only.visible);
        compare(all.text, "Add all 5 anyway");
        all.clicked();
        answered([["addAllAnyway", 5]]);

        // Each lacks another library, and two are in none.
        ask(6, {lacking: 7, everywhere: 43, nowhere: 2, alike: false, missingLibraries: ["rekordbox", "Engine DJ"],
                addedLibraries: ["OneLibrary"]});
        compare(text.text, "7 of the 50 tracks are not in every library (rekordbox and Engine DJ), so each would be added "
                + "to \"Peak\" only in the libraries that have it. 2 of the 50 tracks are in no library that has \"Peak\", "
                + "so they cannot be added.");
        compare(all.text, "Add all 48 anyway");
        findChild(page, "dontAddButton").clicked();
        answered([["dropAdditions", 6]]);

        // Those that are not everywhere are nowhere: nothing to add anyway.
        ask(7, {lacking: 1, everywhere: 49, nowhere: 1, missingLibraries: ["rekordbox", "OneLibrary", "Engine DJ"],
                addedLibraries: []});
        compare(text.text, "1 of the 50 tracks is in no library that has \"Peak\", so it cannot be added.");
        verify(!all.visible && only.visible);
        only.clicked();
        answered([["addOnlyEverywhere", 7]]);

        // A folder of that name takes no tracks.
        ask(8, {lacking: 0, everywhere: 0, missingLibraries: [], folderLibraries: ["rekordbox"],
                addedLibraries: ["OneLibrary", "Engine DJ"]});
        compare(text.text, "In rekordbox, \"Peak\" is a folder, not a playlist, so the tracks would be added to the "
                + "playlist \"Peak\" in OneLibrary and Engine DJ only.");
        verify(!only.visible);
        verify(text.text.indexOf("\u2014") < 0 && text.text.indexOf("--") < 0, "no dashes on screen");
        // Void once the controller dropped it: closed, and not answered.
        fake.waitingAdditionsDropped();
        answered([]);

        // Moved, and one library lacks the playlist they go to.
        const stays = "In OneLibrary nothing is taken out of \"Chill\", because \"Peak\" is not there.";
        ask(9, {addedLibraries: ["rekordbox"], stays: stays});
        compare(text.text, "5 of the 50 tracks are not in Engine DJ, so they would be added to \"Peak\" in rekordbox "
                + "only. " + stays);
        findChild(page, "dontAddButton").clicked();
        answered([["dropAdditions", 9]]);

        // One track's question after it has its own words and buttons.
        fake.missingForNextAdd = ["Engine DJ"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/a.mp3", "A Track", -1);
        tryCompare(dialog, "opened", true);
        verify(text.text.indexOf("\"A Track\" is not in") === 0, text.text);
        compare(all.text, "Add anyway");
        verify(all.visible && !only.visible);
        verify(text.text.indexOf("taken out") < 0, "the words of the question before are gone");
        findChild(page, "dontAddButton").clicked();
        tryCompare(dialog, "visible", false);
        fake.staying = stays;
        fake.missingForNextAdd = ["Engine DJ"];
        fake.addToPlaylist(page.rekordboxPath, page.enginePath, "Peak", "/nonexistent/a.mp3", "A Track", -1, "Chill");
        tryCompare(dialog, "opened", true);
        verify(text.text.endsWith(" " + fake.staying), text.text);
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
        // Merge's two popups stay open long: the window's card holds its
        // time under them as under a dialog (#546).
        for (const name of ["mergePickerPopup", "mergeReviewPopup"]) {
            const popup = findChild(page, name);
            verify(popup !== null, name);
            popup.open();
            tryCompare(popup, "opened", true);
            verify(WindowToast.modals.includes(popup), name + " holds the card");
            popup.close();
            tryCompare(popup, "visible", false);
            verify(!WindowToast.modals.includes(popup), name + " lets it go");
        }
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
        compare(JSON.stringify(fake.agreedFiles), JSON.stringify(["Contents/a.mp3", "Contents/b.mp3"]),
                "and with which they are (#652)");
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
            {tag: "one whose file is in doubt",
             plan: {libraries: ["Engine DJ"], going: 1, staying: 0, unsure: 1, withoutFile: 0, megabytes: 0},
             headline: "Delete \"Peak\" and 1 of its 2 tracks from this stick?",
             detail: "The playlist is deleted from Engine DJ. Its track is taken out of every library on the stick, and "
                     + "the file is listed for Free Up Space to delete. 1 track stays on the stick: there may be more than "
                     + "one file of its name, with other accents or capitals, and Seabass cannot tell which one each "
                     + "library means. To delete it too, copy a missing file back to its folder or settle it in Library Health, "
                     + "then check the stick again. "
                     + "Nothing changes until you Save."},
            {tag: "one of two files that are there, and one whose file is in doubt",
             plan: {libraries: ["Engine DJ"], going: 0, staying: 0, unsure: 2, twoFiles: 1, withoutFile: 0, megabytes: 0},
             headline: "Delete \"Peak\"? None of its tracks would go with it.",
             detail: "The playlist is deleted from Engine DJ. 1 track stays on the stick: there may be more than one file "
                     + "of its name, with other accents or capitals, and Seabass cannot tell which one each library "
                     + "means. To delete it too, copy a missing file back to its folder or settle it in Library Health, then "
                     + "check the stick again. Nothing "
                     + "changes until you Save.\n"
                     + "1 track stays: two files on the stick have almost the same name, and Seabass cannot tell which "
                     + "one it means.\n"
                     + "1. Rename or remove one of them " + (Qt.platform.os === "osx" ? "on a Windows or Linux computer" : "on your computer") + ".\n"
                     + "2. Check the stick again, settle what Library Health lists as missing, and Save.\n"
                     + "3. Then delete the track."},
            {tag: "two that each have two files",
             plan: {libraries: ["Engine DJ"], going: 0, staying: 0, unsure: 2, twoFiles: 2, withoutFile: 0, megabytes: 0},
             headline: "Delete \"Peak\"? None of its tracks would go with it.",
             detail: "The playlist is deleted from Engine DJ. Nothing changes until you Save.\n"
                     + "2 tracks stay: for each, two files on the stick have almost the same name, and Seabass cannot "
                     + "tell which one it means.\n"
                     + "1. Rename or remove one of the two " + (Qt.platform.os === "osx" ? "on a Windows or Linux computer" : "on your computer") + ".\n"
                     + "2. Check the stick again, settle what Library Health lists as missing, and Save.\n"
                     + "3. Then delete the tracks."},
            {tag: "one whose file this Mac cannot open",
             plan: {libraries: ["Engine DJ"], going: 0, staying: 0, unsure: 1, cannotOpen: 1, withoutFile: 0, megabytes: 0},
             headline: "Delete \"Peak\"? None of its tracks would go with it.",
             detail: "The playlist is deleted from Engine DJ. 1 track stays on the stick: this Mac cannot open its file, "
                     + "although its folder lists it. Library Health names it. Nothing changes until you Save."},
            {tag: "Engine's playlists unread",
             plan: {libraries: ["OneLibrary"], going: 2, staying: 0, withoutFile: 0, megabytes: 0, engineUnread: "Not read, 100%1."},
             headline: "Delete \"Peak\" and its 2 tracks from this stick?",
             detail: "The playlist is deleted from OneLibrary. Not read, 100%1. 2 tracks are taken out of every library on "
                     + "the stick, and their files are listed for Free Up Space to delete. Nothing changes until you Save."},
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

    // "Delete from Stick..." in the row menu: the controller reads the
    // stick, the question says what goes and what stays, OK stages it with
    // the playlists it named, and the same entry takes it back.
    function test_deletingATrackFromTheStickAsksStagesAndKeeps() {
        const page = makeEditingPage();
        const fake = page.playlistEditController;
        const menu = findChild(page, "trackMenu");
        const item = findChild(page, "deleteTrackItem");
        const dialog = findChild(page, "deleteTrackDialog");
        const row = createTemporaryObject(fakeRowComponent, testCase);
        page.shownPlaylist = "Peak";
        page.openTrackMenu(row, page);
        tryCompare(menu, "opened", true);
        compare(item.visible, true);
        compare(item.enabled, true);
        compare(item.text, "Delete from Stick...");
        // The open menu's list places its items a polish later.
        tryVerify(() => item.y > findChild(page, "removeFromPlaylistItem").y, 5000, "below Remove from playlist");
        waitForRendering(page);
        saveScreenshot(page, "browse_delete_track_menu");
        item.triggered();
        const paths = ["/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "/nonexistent/a.mp3",
                       "A Track"];
        compare(JSON.stringify(fake.calls), JSON.stringify([["planTrack"].concat(paths)]), "read first, nothing staged");
        tryCompare(dialog, "opened", true);
        compare(findChild(dialog, "deleteTrackHeadline").text, "Delete \"A Track\" from this stick?");
        const deletes = findChild(dialog, "deleteTrackButton");
        const cancels = findChild(dialog, "deleteTrackCancelButton");
        compare(deletes.text, "Delete");
        compare(cancels.text, "Cancel");
        tryCompare(cancels, "activeFocus", true, 5000, "Return cancels");
        compare(cancels.highlighted, true);
        compare(deletes.highlighted, false);
        waitForRendering(page);
        saveScreenshot(page, "browse_delete_track_dialog");
        keyClick(Qt.Key_Return);
        tryCompare(dialog, "visible", false);
        compare(fake.calls.length, 1, "Cancel stages nothing");

        fake.planDeleteTrack(...paths);
        tryCompare(dialog, "opened", true);
        mouseClick(deletes);
        compare(fake.calls.length, 3, "Delete stages it, once");
        compare(JSON.stringify(fake.calls[2]), JSON.stringify(["deleteTrack"].concat(paths, [["Peak"]])),
                "with the playlists it named");
        tryCompare(dialog, "visible", false);
        menu.close();
        tryCompare(menu, "visible", false);

        page.openTrackMenu(row, page);
        tryCompare(menu, "opened", true);
        compare(item.text, "Keep on Stick");
        compare(item.enabled, true);
        item.triggered();
        compare(JSON.stringify(fake.calls[3]), JSON.stringify(["keepTrack", "/nonexistent/a.mp3"]));
        compare(item.text, "Delete from Stick...");
        menu.close();
        tryCompare(menu, "visible", false);

        // With all tracks shown as well.
        page.shownPlaylist = "";
        page.openTrackMenu(row, page);
        tryCompare(menu, "opened", true);
        compare(item.visible, true);
        compare(findChild(page, "removeFromPlaylistItem").visible, false);
        menu.close();
        cleanupExperimental();
    }

    // What the question says for one library, no playlist, no known size,
    // and more playlists than it names.
    function test_theDeleteTrackQuestionSaysWhatGoes_data() {
        const end = "If rekordbox still has the track, its next export can bring it back. Nothing changes until you Save.";
        return [
            {tag: "one playlist", plan: {libraries: ["DeviceLibrary", "OneLibrary", "Engine DJ"], playlists: ["Peak"], megabytes: 12},
             detail: "It is taken out of DeviceLibrary, OneLibrary and Engine DJ and out of the playlist \"Peak\". "
                     + "Its file (12 MB) stays until you run Free Up Space. " + end},
            {tag: "three", plan: {libraries: ["DeviceLibrary", "OneLibrary"], playlists: ["A", "B", "C"], megabytes: 12},
             detail: "It is taken out of DeviceLibrary and OneLibrary and out of 3 playlists: A, B, C. "
                     + "Its file (12 MB) stays until you run Free Up Space. " + end},
            {tag: "seven", plan: {libraries: ["Engine DJ"], playlists: ["A", "B", "C", "D", "E", "F", "G"], megabytes: 12},
             detail: "It is taken out of Engine DJ and out of 7 playlists: A, B, C, D, E and 2 more. "
                     + "Its file (12 MB) stays until you run Free Up Space. " + end},
            {tag: "Engine's playlists unread", plan: {libraries: ["Engine DJ"], playlists: [], megabytes: 0, engineUnread: "Not read, 100%1."},
             detail: "It is taken out of Engine DJ. Not read, 100%1. Its file stays until you run Free Up Space. " + end},
            {tag: "no playlist, no size", plan: {libraries: ["Engine DJ"], playlists: [], megabytes: 0},
             detail: "It is taken out of Engine DJ. Its file stays until you run Free Up Space. " + end},
            {tag: "one of two files of almost the same name", plan: {libraries: ["Engine DJ"], playlists: [], megabytes: 12, twin: true},
             detail: "It is taken out of Engine DJ. Its file (12 MB) stays for now: another track has almost the same file name, "
                     + "and Free Up Space keeps both files while that track is on the stick. " + end},
        ];
    }
    function test_theDeleteTrackQuestionSaysWhatGoes(data) {
        const page = makeEditingPage();
        const fake = page.playlistEditController;
        const dialog = findChild(page, "deleteTrackDialog");
        fake.nextTrackPlan = data.plan;
        fake.planDeleteTrack("", "", "/nonexistent/a.mp3", "A Track");
        tryCompare(dialog, "opened", true);
        compare(findChild(dialog, "deleteTrackDetail").text, data.detail);
        dialog.reject();
        tryCompare(dialog, "visible", false);
        cleanupExperimental();
    }

    // Rows it is not for: greyed, saying why.
    function test_deleteFromStickIsGreyedWithTheReason_data() {
        return [
            {tag: "streaming", row: {filePath: "", streamingSource: "Tidal"}, going: [],
             text: "Delete from Stick... (streaming track, no local file)"},
            {tag: "not saved yet", row: {pendingImport: true}, going: [], text: "Delete from Stick... (after saving)"},
            {tag: "goes with its playlist", row: {}, going: ["/nonexistent/a.mp3"],
             text: "Delete from Stick... (goes with its playlist)"},
        ];
    }
    function test_deleteFromStickIsGreyedWithTheReason(data) {
        const page = makeEditingPage();
        const menu = findChild(page, "trackMenu");
        const item = findChild(page, "deleteTrackItem");
        page.playlistEditController.tracksGoing = data.going;
        const row = createTemporaryObject(fakeRowComponent, testCase, data.row);
        page.shownPlaylist = "";
        page.openTrackMenu(row, page);
        tryCompare(menu, "opened", true);
        compare(item.visible, true);
        compare(item.enabled, false);
        compare(item.text, data.text);
        menu.close();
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
        tryCompare(playlists, "count", stickNames.length + 4, 20000, "All tracks, Artists, Albums, Held Playlist and the crates");
        verify(waitForPolish(playlists));

        // Two creates staged, as the dialog's OK does; before the Save they
        // are listed at the top, above the stick's.
        const fake = createTemporaryObject(fakePlaylistEditComponent, testCase);
        page.playlistEditController = fake;
        fake.createPlaylist("/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Fresh Set");
        fake.createPlaylist("/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Last Set");
        tryCompare(playlists, "count", stickNames.length + 6);
        compare(playlists.model[3], "Fresh Set", "a new one under Artists and Albums, before the stick's");
        compare(playlists.model[4], "Last Set");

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
        tryCompare(playlists, "count", 6, 20000);
        const fake = createTemporaryObject(fakePlaylistEditComponent, testCase);
        page.playlistEditController = fake;
        fake.createPlaylist("/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Taken Back");
        tryCompare(playlists, "count", 7);
        fake.dropNewPlaylist("Taken Back");
        tryCompare(playlists, "count", 6);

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
        tryCompare(playlists, "count", 6, 20000);
        const fake = createTemporaryObject(fakePlaylistEditComponent, testCase);
        page.playlistEditController = fake;
        fake.createPlaylist("/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Fresh Set");
        tryCompare(playlists, "count", 7);
        fake.aboutToSave();
        fake.newPlaylists = [];
        fake.playlistsSaved();
        tryCompare(playlists, "count", 6, 20000);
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
        tryCompare(playlists, "count", 6, 20000);
        const fake = createTemporaryObject(fakePlaylistEditComponent, testCase);
        page.playlistEditController = fake;
        fake.createPlaylist("/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Fresh Set");
        tryCompare(playlists, "count", 7);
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
        compare(addTo.itemAt(1).text, "Chill");
        fake.movedInto = ["Chill"];
        compare(last.text, "Don't move to \"Chill\"");
        compare(addTo.itemAt(1).text, "Chill (moved to it)");
        fake.movedInto = [];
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

    // Opened on a track that can't be added anywhere, the menu does without
    // "Add to..."; on the next one that can, it is back. removeMenu() had
    // destroyed it, and the page crashed as it was left (Qt 6.8.3).
    function test_addToComesBackAfterATrackWithoutIt() {
        const page = makeEditingPage();
        page.playlistEditController.newPlaylists = ["Peak", "Chill"];
        const menu = findChild(page, "trackMenu");
        const track = createTemporaryObject(fakeRowComponent, testCase);
        const streaming = createTemporaryObject(fakeRowComponent, testCase, {streamingSource: "TIDAL", filePath: ""});
        const addTo = () => {
            const last = menu.itemAt(menu.count - 1);
            return last.subMenu !== null && last.subMenu.objectName === "addToMenu" ? last.subMenu : null;
        };
        for (let i = 0; i < 3; ++i) {
            page.openTrackMenu(track, page);
            tryCompare(menu, "opened", true);
            verify(addTo() !== null, "a track that can be added, time " + i);
            compare(addTo().count, 2);
            menu.close();
            tryCompare(menu, "visible", false);

            page.openTrackMenu(streaming, page);
            tryCompare(menu, "opened", true);
            compare(addTo(), null, "a streaming track, time " + i);
            menu.close();
            tryCompare(menu, "visible", false);
            // Nothing that was let go is still about.
            wait(0);
            gc();
            wait(0);
        }
        page.openTrackMenu(track, page);
        tryCompare(menu, "opened", true);
        verify(addTo() !== null, "and once more");
        menu.close();
        tryCompare(menu, "visible", false);
        // Leaving Browse.
        page.destroy();
        wait(50);
        cleanupExperimental();
    }

    // #410: the row knows the memberships of the library shown only. With
    // other libraries on the stick a playlist that holds the track here
    // may lack it there, and "Add to..." is how it gets filled: the entry
    // stays as it is. With one library, what the row says is all of it:
    // a playlist holding the track is listed greyed, not to be picked,
    // saying why, and one the track is staged out of takes it again.
    function test_aPlaylistHoldingTheTrackIsGreyedInAddTo() {
        const page = makeEditingPage();
        const fake = page.playlistEditController;
        fake.newPlaylists = ["Peak", "Chill", "Warm"];
        const menu = findChild(page, "trackMenu");
        const addTo = findChild(page, "addToMenu");
        const last = findChild(page, "addToLastPlaylistItem");
        const row = createTemporaryObject(fakeRowComponent, testCase, {playlistNames: ["Peak", "Chill"]});
        page.shownPlaylist = "";
        fake.lastAddPlaylist = "Peak";
        verify(page.hasRekordbox && page.hasEngine, "rekordbox and Engine DJ on the stick");
        page.openTrackMenu(row, page);
        tryCompare(menu, "opened", true);
        compare(addTo.count, 3);
        compare(addTo.itemAt(0).text, "Peak", "in the library shown, maybe not in the other");
        compare(addTo.itemAt(0).enabled, true, "so it can still be filled");
        compare(addTo.itemAt(1).enabled, true);
        compare(last.text, "Add to \"Peak\"");
        compare(last.enabled, true);
        menu.close();
        tryCompare(menu, "visible", false);

        page.enginePath = "";  // rekordbox alone: the row says it all
        // Up and to the left, so the submenu is whole in the screenshot.
        page.openTrackMenu(row, Qt.point(160, 140));
        tryCompare(menu, "opened", true);
        compare(addTo.count, 3);
        compare(addTo.itemAt(0).text, "Peak (already in it)");
        compare(addTo.itemAt(0).enabled, false, "held: not to be picked");
        compare(addTo.itemAt(1).text, "Chill (already in it)");
        compare(addTo.itemAt(1).enabled, false);
        compare(addTo.itemAt(2).text, "Warm");
        compare(addTo.itemAt(2).enabled, true);
        compare(last.text, "Add to \"Peak\" (already in it)");
        compare(last.enabled, false);
        menu.itemAt(menu.count - 1).triggered();
        tryCompare(addTo, "opened", true);
        waitForRendering(page);
        saveScreenshot(page, "browse_add_to_already_in");
        menu.close();
        tryCompare(menu, "visible", false);

        // Staged out of Chill: it can go in again.
        fake.removeFromPlaylist("", "", "Chill", row.filePath, row.title, []);
        page.openTrackMenu(row, page);
        tryCompare(menu, "opened", true);
        compare(addTo.itemAt(1).text, "Chill");
        compare(addTo.itemAt(1).enabled, true, "staged out: not held any more");
        compare(addTo.itemAt(0).enabled, false);
        menu.close();
        tryCompare(menu, "visible", false);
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

    // A save that landed whole is said on the window's card (ToastHost,
    // tested on its own, #546), in the controller's words when it wrote
    // playlist edits, the save's own otherwise; one that fell short is not
    // (its summary dialog is).
    function test_aCleanSaveIsSaidOnTheWindowsCard() {
        const page = makeEditingPage();
        compare(findChild(page, "editHost").quietCleanSaves, true, "no summary dialog over the card");
        const toast = toastHost;
        compare(toast.showing, false);
        page.showSaved({written: 3, total: 3, skipped: 0, unit: "cues", verb: "added", error: "", cancelled: false});
        compare(toast.showing, true);
        compare(toast.kind, "done");
        compare(toast.title, "3 cues added", "no stick holds the page's path: the text alone");
        toast.dismiss();

        page.playlistEditController.lastSavedSummary = "2 tracks added to \"Peak\"";
        page.showSaved({written: 2, total: 2, skipped: 0, unit: "playlist entries", verb: "added", error: "",
                        cancelled: false});
        compare(toast.title, "2 tracks added to \"Peak\"");
        toast.dismiss();

        // #410: a track the playlist held already is said as such, not as
        // added, though nothing was written.
        page.playlistEditController.lastSavedSummary = "Already in \"Peak\", nothing added";
        page.showSaved({written: 0, total: 0, skipped: 0, alreadyDone: 1, unit: "playlist entries", verb: "added",
                        error: "", cancelled: false});
        compare(toast.showing, true, "found there already: said, not left silent");
        compare(toast.title, "Already in \"Peak\", nothing added");
        toast.dismiss();
        page.playlistEditController.lastSavedSummary = "";
        page.showSaved({written: 0, total: 0, skipped: 0, alreadyDone: 1, unit: "playlist entries", verb: "added",
                        error: "", cancelled: false});
        compare(toast.title, "1 playlist entry already there, nothing added", "the save's own words without the controller's");
        toast.dismiss();

        // The stick the page's library is on, where it is named for
        // certain: "Saved to" it, the count under it.
        const asked = [];
        toast.stickNameFor = path => { asked.push(path); return "WS_NEW"; };
        try {
            page.showSaved({written: 3, total: 3, skipped: 0, unit: "cues", verb: "added", error: "", cancelled: false});
            compare(asked[asked.length - 1], "/nonexistent/TESTSTICK/PIONEER", "asked for the page's own library");
            compare(toast.title, "Saved to WS_NEW");
            compare(toast.line, "3 cues added");
            toast.dismiss();
            page.showSaved({written: 3, total: 3, skipped: 0, unit: "cues", verb: "added", error: "", cancelled: false,
                            undo: true});
            compare(toast.title, "Changes undone.", "an undo saves nothing new: no Saved to");
            toast.dismiss();
        } finally {
            toast.stickNameFor = null;
        }

        page.showSaved({written: 1, total: 2, skipped: 1, unit: "playlist entries", verb: "added", error: "",
                        cancelled: false});
        compare(toast.showing, false, "a save that fell short gets the dialog, not the card");
        page.showSaved({written: 0, total: 0, skipped: 0, unit: "", verb: "", error: "", cancelled: false});
        compare(toast.showing, false, "nothing written, nothing said");
        page.showSaved({written: 2, total: 2, skipped: 0, unit: "playlist entries", verb: "added", error: "",
                        warning: "the import counter could not be set", cancelled: false});
        compare(toast.showing, false, "a warning is news the dialog carries");
        cleanupExperimental();
    }

    // The card is the window's, not the list's (#546, after #273): it
    // stands in the window's lower right corner, 20 px in, whole, with the
    // Track panel open or closed, and the panel does not move it. Here the
    // page stands for the window.
    function test_theCardIsTheWindowsWithTheTrackPanelOpenOrClosed() {
        const page = makeEditingPage();
        toastHost.anchors.fill = page;
        const toast = toastHost;
        const list = findChild(page, "trackListView");
        const title = findChild(toast.cardItem, "toastTitle");
        const margin = Theme.scaled(20);
        // A short window, as a small laptop or a split screen leaves:
        // the open panel takes the list's column down to a sliver.
        page.height = 480;
        const places = [];
        for (const open of [true, false]) {
            page.trackPanelOpen = open;
            if (open) {
                // One rendered frame does not promise that the layout has settled.
                tryVerify(() => list.width < 300, 5000, "the open panel leaves the list narrow");
            } else {
                tryVerify(() => list.width >= 300, 5000, "the closed panel gives the list its room");
            }
            page.showSaved({written: 12, total: 12, skipped: 0, unit: "cues",
                            verb: "added to \"Peak\" and 2 more playlists", error: "", cancelled: false});
            compare(toast.showing, true);
            // Risen into its place too: over the card dismissed just before,
            // it is opaque from the start.
            tryVerify(() => toast.cardItem.opacity === 1 && toast.cardItem.rise === 0, 3000, "the card settled");
            waitForPolish(toast.cardItem);
            const r = toast.cardItem.mapToItem(page, 0, 0, toast.cardItem.width, toast.cardItem.height);
            const at = "panel " + (open ? "open" : "closed") + ": card " + r.x + "," + r.y + " " + r.width + "x" + r.height;
            verify(Math.abs(r.x + r.width - (page.width - margin)) <= 1, at + ", right edge");
            verify(Math.abs(r.y + r.height - (page.height - margin)) <= 1, at + ", bottom edge");
            verify(Math.abs(r.width - Math.min(Theme.scaled(380), page.width - 2 * margin)) <= 1, at + ", width");
            compare(title.truncated, false, at + ", nothing elided");
            places.push(r);
            toast.dismiss();
        }
        verify(Math.abs(places[0].x - places[1].x) <= 1 && Math.abs(places[0].y - places[1].y) <= 1,
               "the panel does not move it: " + JSON.stringify(places));
        cleanupExperimental();
    }

    // Pictures for Sebastian (#546): the three kinds on Browse Library.
    function test_theCardsKindsInBrowse_pictures() {
        const page = makeEditingPage();
        // The page as the whole window, as the picture is of the window.
        page.width = testCase.width;
        page.height = testCase.height;
        toastHost.anchors.fill = page;
        const toast = toastHost;
        toast.stickNameFor = () => "WS_NEW";
        try {
            page.showSaved({written: 3, total: 3, skipped: 0, unit: "tracks", verb: "changed", error: "",
                            cancelled: false});
            compare(toast.title, "Saved to WS_NEW");
            for (const kind of ["done", "warning", "info"]) {
                if (kind === "warning") {
                    // The queue keeps a warning waiting behind what is up.
                    toast.dismiss();
                    toast.say("2 more were left alone. Their track details show what the stick has now, and what is "
                              + "staged again.", {kind: "warning"});
                } else if (kind === "info") {
                    toast.dismiss();
                    toast.say("USB Stick WS_NEW is back. Your staged changes are still there.", {kind: "info"});
                }
                compare(toast.kind, kind);
                // Settled: faded in and risen into its place, so the
                // picture shows where it stands, not a moment of its way.
                tryVerify(() => toast.cardItem.opacity === 1 && toast.cardItem.rise === 0, 3000, "the card settled");
                waitForRendering(page);
                saveScreenshot(testCase, "browse_card_" + kind);
            }
            toast.dismiss();
        } finally {
            toast.stickNameFor = null;
        }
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
    // #384: a folder's new order asked by the list goes to the controller
    // with the stick's paths, and so does a move with an order.
    function test_aFolderOrderAndAMoveInOrderReachTheController() {
        const page = makeEditingPage();
        const list = findChild(page, "playlistList");
        list.treeOrderRequested(["Box"], ["C", "A", "B"], "C");
        list.treeMoveInOrderRequested(["Solo"], ["Box"], ["A", "Solo", "B"]);
        const calls = page.playlistEditController.calls;
        compare(JSON.stringify(calls), JSON.stringify([
            ["order", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Box", "C,A,B", "C"],
            ["moveInOrder", "/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library", "Solo", "Box",
             "A,Solo,B"]]));
        cleanupExperimental();
    }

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

    // Browse remembers the playlist picked (lastPlaylistName), and every
    // page with a playlist picker opens on it, Sync included: a name left
    // behind here scoped tst_SyncPage, which runs after this file in the
    // same process, to a playlist none of its rows are in.
    property string lastPlaylistBefore: ""
    function init() {
        toastHost.clear();
        toastHost.anchors.fill = testCase;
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

    function saveScreenshot(item, name) {
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(item).save(screenshotDir + "/" + name + ".png");
        }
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
}
