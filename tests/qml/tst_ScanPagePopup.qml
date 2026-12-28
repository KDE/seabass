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
// Dragging a track to a playlist, the sidebar thumbnails and the playlist
// popup here; playlist editing and drop-to-reorder are in tst_ScanPage.qml,
// the two filters and the two-phase read in tst_ScanPageHeld.qml.
TestCase {
    id: testCase
    name: "ScanPagePopup"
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

    // The row's details, by the arrow at its end.
    function openRowDetails(row) {
        verify(waitForPolish(row.Window.window), "the rows are laid out");
        const arrow = findChild(row, "trackRowDetailsButton");
        verify(arrow.enabled && arrow.width > 0, "the row's arrow can be clicked");
        mouseClick(arrow);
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
        // Hover is the summary's again once the drag is over and the
        // pointer has moved: more than one move, as a hand does it.
        const other = playlistRow(t, "Held Reversed");
        mouseMove(other, 30, other.height / 2);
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
        const clicked = createTemporaryObject(signalSpyComponent, testCase,
                                              {target: findChild(row, "rowMouseArea"), signalName: "clicked"});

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
        compare(t.controller.tracks.isSelected("1"), true, "the dragged row is the selected one");
        compare(t.controller.tracks.selectedCount, 1);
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
        compare(clicked.count, 0, "a drag is no click");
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
    // one index lookup per track, not a scan of the library for each. A scan
    // is cheap for the first rows and dear for the last; a lookup costs the
    // same for both. So the test compares the two in the same run rather than
    // holding either to a clock, which a slow or busy machine missed (#419).
    function test_aBigPopupQueueIsMadeAtOnce() {
        const t = makeDragPage(true, 20000);
        function rows(from) {
            const tracks = [];
            for (let i = from; i < from + 4000; ++i) {
                tracks.push(t.controller.tracks.trackAt(i));
            }
            return tracks;
        }
        // The lower of two runs: one pause on the machine does not decide.
        function fastest(tracks) {
            let best = Infinity;
            for (let run = 0; run < 2; ++run) {
                const started = Date.now();
                const queue = t.page.popupQueueFor(tracks);
                best = Math.min(best, Date.now() - started);
                compare(queue.count, tracks.length);
                queue.destroy();
            }
            return best;
        }
        const first = rows(0);
        const last = rows(16000);
        compare(last[3999].sourceId !== undefined, true, "the library has the rows");
        const firstTook = fastest(first);
        const lastTook = fastest(last);
        console.log("popup queue of 4000 tracks in a library of 20000: first rows "
                    + firstTook + " ms, last rows " + lastTook + " ms");
        verify(lastTook <= 3 * firstTook + 200,
               "the last rows took " + lastTook + " ms against " + firstTook
               + " ms for the first: a scan per track, not a lookup");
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
        compare(t.controller.tracks.isSelected(trackRow(t, 3).sourceId), false, "the click only let the card go");
        compare(t.controller.tracks.isSelected(trackRow(t, 4).sourceId), true, "the dragged row stays selected");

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
    // cover says why, and a click there selects the row as one on the rest
    // of it does (#133, #564).
    function test_aCoverWithoutAFileSaysWhyAndSelectsTheRow() {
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
        compare(t.page.trackPanelOpen, false, "the click opens nothing");
        compare(t.controller.tracks.isSelected(row.sourceId), true, "and selects the row");
        mouseDoubleClickSequence(cover);
        compare(t.page.trackPanelOpen, true, "a double click opens the details pane");
        compare(findChild(t.page, "trackDetailPanel").trackSourceId, row.sourceId);
        compare(realPlayback.hasTrack, false, "and plays nothing");
        cleanupExperimental();
    }

    // With drags on, a row's arrow still opens the details pane and its
    // menu on a right click or a press and hold, and its cover still plays.
    function test_aDraggableRowStillClicks() {
        const t = makeDragPage();
        const row = trackRow(t, 2);
        const at = grabPoint(row);
        openRowDetails(row);
        compare(t.page.trackPanelOpen, true, "the arrow opens the details pane");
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

    // Two quick clicks on a cover are two clicks on its play key.
    function test_aDoubleClickOnACoverPressesItTwice() {
        const t = makeDragPage();
        const row = trackRow(t, 1);
        const wav = stickFixture.scratchDirectory() + "/cover-twice.wav";
        verify(artworkFixture.writeNoiseWav(wav, 20, 0, 7));
        realPlayback.load(t.page.format, t.page.currentPath(), row.sourceId, wav, row.title, row.artist, "", [], "", true);
        tryCompare(realPlayback, "playing", true, 5000);
        const paused = createTemporaryObject(signalSpyComponent, testCase, {target: realPlayback, signalName: "playingChanged"});
        mouseDoubleClickSequence(findChild(row, "rowCell_artwork"));
        tryCompare(realPlayback, "playing", true, 5000, "paused and playing again");
        verify(paused.count >= 2, "by both clicks: " + paused.count);
        compare(t.controller.tracks.selectedCount, 0, "and nothing is selected");
        realPlayback.stop();
        cleanupExperimental();
    }

    // A drag takes the row it began on: selected when the drag starts where
    // it was not, and still selected after it where it was. The details stay
    // on the track they show.
    function test_aDragSelectsItsRow() {
        const t = makeDragPage();
        const target = playlistRow(t, "Held Playlist");
        const row = trackRow(t, 1);
        const start = grabPoint(row);
        for (const what of ["not selected before", "selected before"]) {
            const before = t.controller.tracks.selectedCount;
            mousePress(row, start.x, start.y, Qt.LeftButton);
            compare(t.controller.tracks.selectedCount, before, what + ": nothing at the press");
            for (let i = 1; i <= 4; ++i) {
                mouseMove(row, start.x - 6 * i, start.y + 2 * i, 0, Qt.LeftButton);
            }
            moveOnto(row, target);
            compare(t.page.dragging, true);
            compare(t.controller.tracks.selectedCount, 1, what);
            compare(t.controller.tracks.isSelected("2"), true, what);
            dropOnto(row, target);
            compare(t.controller.tracks.isSelected("2"), true, what + ", dropped");
            t.card.close();
            tryCompare(t.card, "visible", false);
            compare(t.page.trackPanelOpen, false);
        }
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

    function saveScreenshot(item, name) {
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(item).save(screenshotDir + "/" + name + ".png");
        }
    }

}
