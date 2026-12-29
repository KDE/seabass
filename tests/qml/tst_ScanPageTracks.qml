// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtCore
import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "NarrowWindow.js" as NarrowWindow

// Browse Library's header, against the real controllers the page builds
// itself. No stick: nothing is scanned.
// Spring-loaded playlists, drops, scrolling while dragging, Matching
// Tracks as a popup window, sorting, the columns, staged edits after a
// crash, an unreadable library and the row zoom; the rest of Browse is in
// tst_ScanPage.qml (split 2026-12-18).
TestCase {
    id: testCase
    name: "ScanPageTracks"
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
    // As narrow and as wide as the app's window can be.
    Component {
        id: headerWindow
        Window {
            height: 600
            visible: true
        }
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

    function cleanupExperimental() {
        realAppSettings.experimentalFeaturesEnabled = false;
    }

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

    function saveScreenshot(item, name) {
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(item).save(screenshotDir + "/" + name + ".png");
        }
    }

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

    // Escape in the popup window closes it, as its close button does: the
    // page goes back to the panel, which stays open, and the keyboard goes
    // back to Browse's list.
    function test_escapeClosesTheMatchingPopup() {
        const t = makeDragPage();
        t.page.toggleAnchor(trackRow(t, 0));
        waitForRendering(t.page);
        const matching = findChild(t.page, "matchingPage");
        mouseClick(findChild(matching, "matchingPopupButton"));
        const popup = t.page.matchingPopup;
        verify(popup !== null);
        tryCompare(popup, "visible", true);
        popup.requestActivate();
        tryCompare(popup, "active", true, 5000, "the window has the keyboard");
        keyClick(Qt.Key_Escape);
        tryVerify(() => t.page.matchingPopup === null, 5000, "Escape closed the window");
        compare(matching.parent, findChild(t.page, "matchingPanelPane"), "the page is back in the panel");
        compare(t.page.matchingPanelOpen, true, "the panel is still open");
        tryCompare(t.list, "activeFocus", true, 5000, "the keyboard is back on Browse's list");
        cleanupExperimental();
    }

    // The edit button of the Source's own row turns Matching off: with
    // the panel in its window, the window closes with it.
    function test_turningMatchingOffClosesItsPopup() {
        const t = makeDragPage();
        t.page.toggleAnchor(trackRow(t, 0));
        waitForRendering(t.page);
        const matching = findChild(t.page, "matchingPage");
        mouseClick(findChild(matching, "matchingPopupButton"));
        const popup = t.page.matchingPopup;
        verify(popup !== null);
        tryCompare(popup, "visible", true);
        t.page.toggleAnchor(trackRow(t, 0));
        compare(t.page.matchingPanelOpen, false, "Matching is off");
        compare(t.page.matchingPopup, null, "and its window closed");
        compare(popup.visible, false);
        compare(matching.parent, findChild(t.page, "matchingPanelPane"), "the page is back in the panel");
        cleanupExperimental();
    }

    // Leaving Browse with the popup open takes the window with it: it is
    // a child of the page.
    function test_leavingBrowseClosesTheMatchingPopup() {
        const t = makeDragPage();
        t.page.toggleAnchor(trackRow(t, 0));
        waitForRendering(t.page);
        mouseClick(findChild(findChild(t.page, "matchingPage"), "matchingPopupButton"));
        const popup = t.page.matchingPopup;
        verify(popup !== null);
        tryCompare(popup, "visible", true);
        compare(popup.title, "Matching Tracks");
        t.page.destroy();
        // A destroyed window's properties read as undefined.
        tryVerify(() => popup.title === undefined, 5000, "the window went with the page");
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

    // Genre in Browse (#368): the model hands it to the delegates, the
    // search matches it, and the sort orders by it, rows without one first.
    function test_genreIsShownSearchedAndSorted() {
        browseFixture.holdGenreVariants();
        const held = makeHeldPage(9);
        const tracks = held.controller.tracks;
        compare(tracks.trackAt(0).genre, "Techno");
        compare(tracks.trackAt(1).genre, "Düster Hüpfer");
        compare(tracks.trackAt(2).genre, "");
        compare(tracks.trackAt(3).genre, "techno", "spelled another way");

        held.controller.search("techno");
        tryVerify(() => tracks.trackCount() === 3);
        for (let i = 0; i < tracks.trackCount(); ++i) {
            compare(tracks.trackAt(i).genre.trim().toLowerCase(), "techno", "search row " + i);
        }
        held.controller.search("hüpfer");
        tryVerify(() => tracks.trackCount() === 3);
        held.controller.search("");
        tryVerify(() => tracks.trackCount() === 9);

        held.controller.setSort("genre", true);
        const ids = [];
        for (let i = 0; i < tracks.trackCount(); ++i) {
            ids.push(tracks.trackAt(i).sourceId);
        }
        // No genre first (scan order); then the Düster ones (one artist,
        // so by title); then "Techno", "techno" and " TECHNO " as one
        // genre, ordered by artist: Abe (4), Mia (7), Zed (1).
        compare(ids.join("|"), "3|6|9|2|5|8|4|7|1",
                "no genre first, then A to Z ignoring case, then by artist");
        held.controller.setSort("genre", false);
        const reversed = [];
        for (let i = 0; i < tracks.trackCount(); ++i) {
            reversed.push(tracks.trackAt(i).sourceId);
        }
        compare(reversed.slice(0, 3).sort().join("|"), "1|4|7", "descending: the Techno rows first");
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

    // #644: an Engine row whose cover is a link to another stick, of a song
    // rekordbox has no cover for here: the picture inside its own file, not
    // the one of a song that has the same title and artist.
    function test_anEngineRowWithItsCoverElsewhereShowsTheOneInItsFile() {
        browseFixture.holdCoversElsewhere();
        browseFixture.holdCues(3, false, true);
        const scan = createTemporaryObject(controllerComponent, testCase);
        scan.scan("engine", "/nonexistent/HELD/Engine Library", "/nonexistent/HELD/PIONEER");
        tryVerify(() => !scan.busy && scan.tracks.trackCount() === 3, 10000, "the list read");
        const track = scan.tracks.trackAt(0);
        verify(track.filePath.endsWith("/held-1000.mp3"), track.filePath);
        verify(String(track.artworkPath).endsWith("/held-1000.mp3"), track.artworkPath);
        browseFixture.releaseCues();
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

    // #506: tracks whose artist, album or key export.pdb could not read
    // are counted where Browse says what it could not read, with what to
    // do; a library without them shows no such note.
    function test_unreadNamesAreSaidInTheSidebar() {
        browseFixture.holdNamesUnread(2);
        browseFixture.holdCues(5);
        const page = makePage();
        page.playlistSidebarOpen = true;
        const controller = findChild(page, "scanController");
        tryCompare(findChild(page, "trackListView"), "count", 5, 60000, "the tracks were read");
        const notice = findChild(page, "namesUnreadNotice");
        verify(notice !== null, "the notice is in the sidebar");
        tryCompare(notice, "visible", true);
        compare(notice.text, "The title, artist, album or key of 2 tracks could not be read from export.pdb, so they "
                + "show empty here. Export your library from rekordbox again.");
        browseFixture.releaseCues();
        browseFixture.waitForScans();

        browseFixture.holdCues(3);
        const whole = makePage();
        whole.playlistSidebarOpen = true;
        tryCompare(findChild(whole, "trackListView"), "count", 3, 60000);
        compare(findChild(whole, "namesUnreadNotice").visible, false, "nothing unread, no note");
        browseFixture.releaseCues();
    }

    // #508: a damaged track or playlist entry in export.pdb no longer stops
    // the list. The tracks that read are shown; the ones left out are
    // counted, and damaged playlists are said where the playlists would be,
    // each with what to do. A whole library shows neither note.
    function test_damagedEntriesAreSaidInTheSidebar() {
        browseFixture.holdDamagedEntries(2, true);
        browseFixture.holdCues(5);
        const page = makePage();
        page.playlistSidebarOpen = true;
        tryCompare(findChild(page, "trackListView"), "count", 5, 60000, "the tracks that read are shown");
        const leftOut = findChild(page, "tracksLeftOutNotice");
        verify(leftOut !== null, "the notice is in the sidebar");
        tryCompare(leftOut, "visible", true);
        compare(leftOut.text, "2 tracks could not be read from export.pdb, because their entries are damaged, so "
                + "they are not in this list. Export your library from rekordbox again.");
        const playlists = findChild(page, "playlistsUnreadableNotice");
        tryCompare(playlists, "visible", true);
        // No list below it (the review's N2): nothing said of one.
        compare(playlists.text, "The playlists could not be read: export.pdb has a damaged playlist entry. Export "
                + "your library from rekordbox again.");
        browseFixture.releaseCues();
        browseFixture.waitForScans();

        browseFixture.holdDamagedEntries(1, false);
        browseFixture.holdCues(3);
        const one = makePage();
        one.playlistSidebarOpen = true;
        tryCompare(findChild(one, "trackListView"), "count", 3, 60000);
        tryCompare(findChild(one, "tracksLeftOutNotice"), "visible", true);
        compare(findChild(one, "tracksLeftOutNotice").text, "1 track could not be read from export.pdb, because its "
                + "entry is damaged, so it is not in this list. Export your library from rekordbox again.");
        compare(findChild(one, "playlistsUnreadableNotice").visible, false, "the playlists read");
        browseFixture.releaseCues();
        browseFixture.waitForScans();

        // Nobody knows how many (#568).
        browseFixture.holdDamagedEntries(-1, false);
        browseFixture.holdCues(3);
        const some = makePage();
        some.playlistSidebarOpen = true;
        tryCompare(findChild(some, "trackListView"), "count", 3, 60000);
        tryCompare(findChild(some, "tracksLeftOutNotice"), "visible", true);
        compare(findChild(some, "tracksLeftOutNotice").text, "Some tracks could not be read from export.pdb, because "
                + "part of its track list is damaged, so they are not in this list. Export your library from "
                + "rekordbox again.");
        browseFixture.releaseCues();
        browseFixture.waitForScans();

        browseFixture.holdCues(3);
        const whole = makePage();
        whole.playlistSidebarOpen = true;
        tryCompare(findChild(whole, "trackListView"), "count", 3, 60000);
        compare(findChild(whole, "tracksLeftOutNotice").visible, false, "nothing left out, no note");
        compare(findChild(whole, "playlistsUnreadableNotice").visible, false);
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
    // Browse's track list scrolls with the same bar as every other list;
    // it had none at all.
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
        ["details", "headerCell_details", "trackRowDetailsButton"],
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

    // What a track does not have shows one hyphen, never two.
    // The same in a playlist's popup window and on the card of a drag.
    // The library switcher stands whole in the header's corner, as wide as
    // the sort combo under it.
    function test_theLibrarySwitcherIsWholeInTheHeader() {
        const held = makeHeldPage(3);
        browseFixture.releaseCues();
        waitForRendering(held.page);
        const toggle = findChild(held.page, "librarySourceToggle");
        verify(toggle.width >= findChild(held.page, "sortCombo").width, toggle.width + " wide");
        const left = toggle.mapToItem(held.page, 0, 0).x;
        verify(left > 0 && left + toggle.width <= held.page.width - Theme.pageMargin + 0.5,
               "inside the page: " + left + " to " + (left + toggle.width) + " of " + held.page.width);
        saveScreenshot(held.page, "library_switcher_in_header");
    }

    function test_theHeaderFitsItsWindow_data() {
        const rows = [];
        for (const width of [700, 1100]) {
            for (const sidebar of [true, false]) {
                for (const search of [false, true]) {
                    for (const wordy of [false, true]) {
                        rows.push({tag: width + (sidebar ? ", sidebar" : "") + (search ? ", search" : "")
                                        + (wordy ? ", longer words" : ""),
                                   width: width, sidebar: sidebar, search: search, wordy: wordy, points: 0});
                    }
                }
            }
        }
        // A short playlist's name and a long hint: every part as narrow as it
        // gets, so the page is filled to the pixel, by widths of a font that
        // are no whole ones.
        rows.push({tag: "700, search, longer hint", width: 700, sidebar: false, search: true, wordy: true, short: true, points: 10.5});
        // A Mac's font is 13 points: everything is a third wider there.
        for (const sidebar of [true, false]) {
            rows.push({tag: "700, search, 13 points" + (sidebar ? ", sidebar" : ""), width: 700, sidebar: sidebar, search: true,
                       wordy: false, points: 13});
        }
        return rows;
    }
    // Everything in the header is inside the page and beside the next, the
    // library picker whole on the right line. With room for it, nothing is
    // left out or smaller than it is. With words half as long again, as a
    // translation may have them, it all still fits.
    function test_theHeaderFitsItsWindow(data) {
        // The wide window grows with the font as the header does: 1100 is
        // room for everything at the font the sizes were drawn for only.
        SystemFontMetrics.generalPointSizeOverride = data.points;
        const wide = data.width === 1100 ? Math.max(1100, Theme.scaled(1100)) : data.width;
        const w = createTemporaryObject(headerWindow, testCase, {width: wide});
        verify(waitForRendering(w.contentItem));
        const page = createTemporaryObject(pageComponent, w.contentItem, {
            width: wide, height: 600, stickLabel: "TESTSTICK",
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER", enginePath: "/nonexistent/TESTSTICK/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings});
        page.playlistSidebarOpen = data.sidebar;
        waitForRendering(page);
        // There is no such stick; its message is not looked at here.
        const error = findChild(page, "scanErrorDialog");
        tryCompare(error, "opened", true);
        error.close();
        tryCompare(error, "visible", false);
        if (data.search) {
            page.openSearch();
            tryCompare(findChild(page, "searchField"), "shownWidth", findChild(page, "searchField").openWidth);
        }
        if (data.wordy) {
            const longer = text => text + " " + text.substring(0, Math.ceil(text.length / 2));
            for (const name of data.short ? [] : ["playlistSidebarButton", "sortByLabel"]) {
                const worded = findChild(page, name);
                worded.text = longer(worded.text);
            }
            const field = findChild(page, "searchField");
            field.placeholderText = longer(field.placeholderText);
        }
        // Whatever has no room at 700, or for longer words, may give way.
        const givesWay = data.width === 700 || data.wordy;
        waitForPolish(w);
        saveScreenshot(page, "browse-header-" + data.tag.replace(/, /g, "-"));
        const right = page.width - Theme.pageMargin;
        const toggle = findChild(page, "librarySourceToggle");
        fuzzyCompare(toggle.mapToItem(page, toggle.width, 0).x, right, 0.5);
        verify(toggle.width >= toggle.implicitWidth, "whole");
        let end = 0;
        for (const name of ["playlistSidebarButton", "searchButton", "searchField", "sortByLabel", "sortCombo", "rowZoomLabel",
                            "rowSizeSlider"]) {
            const item = findChild(page, name);
            if (!item.visible) {
                verify(name === "searchField" ? !data.search : givesWay, name + " is there");
                continue;
            }
            const at = item.mapToItem(page, 0, 0).x;
            verify(at >= end && at + item.width <= right + 0.5, name + " from " + at + " to " + (at + item.width) + ", after " + end);
            end = at + item.width;
            const natural = name === "searchField" ? item.openWidth : item.implicitWidth;
            verify(givesWay ? item.width >= Math.min(natural, 40) : item.width >= natural - 0.5,
                   name + " is " + item.width + " wide of " + natural);
        }
    }

    // ---- The Plays column, behind a setting ----


    // Off by default: no Plays header, no Plays cell in the rows, no
    // Plays in the sort combo, and the columns beside it close up.
    // Switched on, all three are there, Cues moved left of it.
    // Sorted by Plays when the column goes: back to Playlist Order, the
    // combo and the list with it.
    // Without Plays the other columns fit sooner, and the full tier comes
    // where they do: no narrower, no wider.
    // ---- Back to the playlist's own order ----


    // A third click on the sorted header returns the list to the order the
    // playlist has on the player, and the page says so: the combo reads
    // Playlist Order and no header shows an arrow.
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

    // A playlist edit is made in the library on show: its order is the one
    // Save writes in all of them.
    function test_editsKnowTheLibraryShown() {
        const page = makePage();
        for (const format of ["engine", "rekordbox", "onelibrary"]) {
            page.format = format;
            compare(page.playlistEditController.libraryShown, format);
        }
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

    // The copy of unsaved edits that cannot be written is said once, to the
    // person and not only the log (#415).
    function test_editsThatCannotBeKeptAreSaid() {
        const t = leftOverCopy();
        const page = leftOverPage(t, false);
        const browse = page.playlistEditController;
        const file = browse.leftOverEditsFile(t.pioneer, t.engine);
        verify(stickFixture.makeDirectory(file), "a folder where the copy goes");
        const message = findChild(page, "playlistEditMessage");
        staged(browse, browse.createPlaylist(t.pioneer, t.engine, "Kept Picks"));
        tryCompare(message, "opened", true);
        compare(message.title, "Edits not backed up");
        verify(message.headline.indexOf(file) >= 0, message.headline);
        wait(500);
        saveScreenshot(message.contentItem.parent, "scan-edits-not-kept");
        message.close();
        tryCompare(message, "visible", false);
        staged(browse, browse.createPlaylist(t.pioneer, t.engine, "More Picks"));
        compare(leftOverSession(t).pendingCount, 2);
        compare(message.opened, false, "said once");
        verify(stickFixture.removePath(file));
    }

    // Kept edits that could not be read as the page opened were never
    // offered, so a new edit does not replace them once they read (#415).
    function test_editsNeverOfferedAreNotReplaced() {
        const t = leftOverCopy();
        const first = leftOverPage(t, false);
        const file = first.playlistEditController.leftOverEditsFile(t.pioneer, t.engine);
        staged(first.playlistEditController,
               first.playlistEditController.createPlaylist(t.pioneer, t.engine, "Kept Picks"));
        crash(first, t, file);
        const kept = stickFixture.readText(file);
        verify(kept.indexOf("Kept Picks") >= 0, kept);

        verify(stickFixture.moveFile(file, file + ".aside"));
        verify(stickFixture.makeDirectory(file), "a folder where the copy is read");
        const page = leftOverPage(t, false);
        verify(stickFixture.removePath(file));
        verify(stickFixture.moveFile(file + ".aside", file));

        const message = findChild(page, "playlistEditMessage");
        staged(page.playlistEditController,
               page.playlistEditController.createPlaylist(t.pioneer, t.engine, "More Picks"));
        compare(stickFixture.readText(file), kept);
        tryCompare(message, "opened", true);
        compare(message.title, "Edits not backed up");
        message.close();
        tryCompare(message, "visible", false);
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

    // "Delete playlist and its tracks" with the real controller, on the
    // fixture's stick: asked with what every library on it says, staged
    // as the playlist's delete with its tracks' behind it, taken back as
    // one, kept across a crash as one, and saved: the playlist gone, the
    // tracks no other playlist holds out of every library with their
    // files queued, the others still listed.
    // Graduated 2026-11-19: a batch staged with Experimental on is offered
    // back with it off, like any other.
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
    // Any other failure says the reader's own words, still in a dialog,
    // and nothing about permissions.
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
    // The check is the default answer: Return in the dialog presses it,
    // not Cancel.
    // A version below the oldest Seabass reads, or one between the ones it
    // reads: libdjinterop says the same words, but the library is not newer,
    // so no check for a new Seabass is offered, and the hint is another.
    // No update checker (a build or a test without one): the dialog still
    // says everything (the where-next in words, since there is no button
    // to run a check) and is closed by OK.
    // The check found a newer Seabass: the dialog offers to get it, and
    // closing the dialog forgets the answer.
    // A newer Seabass the checker already knows of is offered at once,
    // without asking again.
    // What the check said is forgotten when the dialog closes: the page
    // stays (it had a list), a second failure opens the same dialog, and
    // it starts as it did the first time.
    // Any other failure has no version check offered.
    // A failure once the page has had a list (a rescan, another format,
    // the cues) leaves the page where it is: going back would throw away
    // a library that was readable a moment ago.
    // ---- The track rows' zoom: five stops, a slider above the list ----


    readonly property var zoomRowHeights: [28, 40, 56, 80, 112]
    function zoomCover(stop) {
        // With the system's font, but always inside the row.
        return Math.min(Theme.scaled([20, 32, 40, 64, 96][stop]), zoomRowHeights[stop] - 4);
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

    // Half a notch is forgotten when the wheel rests or turns the other way.
    // Compact caps the title row at 65% of its cell, and the cap follows a
    // width change (taken after the layout settled, in a Qt.callLater).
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

    Component {
        id: rowStripComponent
        RowWaveformStrip {}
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

    // The handler sits on the list's contentItem: the pointer's place in it
    // is not its place in the view once the list is scrolled.
    // The Damaged badge on a row's waveform strip (#366) is wired to the
    // page's own import controller: it is in the row, asks that controller,
    // and shows once the damaged track's check has landed. With the badge
    // deleted from ScanPage.qml this test fails on the missing badge.
    function test_theRowDamagedBadgeIsWiredToThePagesController() {
        const url = Qt.resolvedUrl("../fixtures/testshark_t73").toString();
        const fixtureRoot = decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
        const stick = stickFixture.t73StickCopy(fixtureRoot, "m-after-R1b.db");
        verify(stick.length > 0, "the TESTSHARK stick must assemble");
        const pioneer = stick + "/PIONEER";
        const ids = stickFixture.rekordboxTrackIds(pioneer, 2);
        verify(ids.length === 2, "two track ids");
        verify(stickFixture.damageAnalysisFile(pioneer, ids[0], ".DAT"), "the first track's .DAT is damaged, so no waveform is drawn for it");

        // Extra large rows, behind the experimental setting: only they ask
        // for the overview waveform the badge sits on.
        realAppSettings.experimentalFeaturesEnabled = true;
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1000, height: 700, stickLabel: "TESTSHARK",
            rekordboxPath: pioneer, enginePath: stick + "/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings});
        verify(page !== null);
        page.setRowSizeStop(4);
        compare(page.rowSizeStop, 4, "Extra large rows, with their waveform strip");
        const list = findChild(page, "trackListView");
        tryVerify(() => list.count > 0, 120000, "the tracks were read");

        // The damaged track's row, scrolled into view.
        const index = findChild(page, "scanController").tracks.indexOfSourceId(ids[0]);
        verify(index >= 0, "the damaged track is listed");
        list.positionViewAtIndex(index, ListView.Contain);
        verify(waitForPolish(page.Window.window));
        let row = null;
        tryVerify(() => {
            row = list.itemAtIndex(index);
            if (row === null || row === undefined) {
                return false;
            }
            const top = row.mapToItem(list, 0, 0).y;
            return top >= 0 && top + row.height <= list.height;
        }, 5000, "the damaged track's row is in view");

        const badge = findChild(row, "rowDamagedWaveformBadge");
        verify(badge !== null, "the row's waveform strip carries its Damaged badge");
        compare(badge.repairer, page.trackImportController, "wired to the page's own import controller");
        tryVerify(() => badge.visible, 60000, "the badge shows on the page's row once its check lands");
        compare(badge.damageState, "damaged");
    }

    // #616: a panel opened beside the playlists has its Close button inside the
    // page at the window's least width.
    function test_anOpenPanelFitsTheLeastWidth_data() {
        const rows = [];
        for (const window of NarrowWindow.mainWindows()) {
            rows.push(Object.assign({}, window, {tag: "details, " + window.tag, details: true}));
            rows.push(Object.assign({}, window, {tag: "matching, " + window.tag, details: false}));
        }
        return rows;
    }
    function test_anOpenPanelFitsTheLeastWidth(data) {
        const t = makeDragPage();
        NarrowWindow.show(testCase, t.page, SystemFontMetrics, data);
        if (data.details) {
            findChild(t.page, "trackDetailPanel").showFor(t.controller.tracks.trackAt(1));
            t.page.trackPanelOpen = true;
        } else {
            t.page.toggleAnchor(trackRow(t, 0));
        }
        waitForRendering(t.page);
        compare(NarrowWindow.settledProblems(testCase, t.page,
                    ["playlistSidebar", data.details ? "closeTrackPanelButton" : "matchingCloseButton"], 0), "");
        verify(t.list.width >= 40, "and there is some of the list left: " + t.list.width);
    }

    // The line between two panes, dragged by dx.
    function dragPaneEdge(t, edgeX, dx) {
        const split = findChild(t.page, "browseSplit");
        verify(waitForPolish(testCase.Window.window));
        const y = split.height / 2;
        mousePress(split, edgeX, y);
        verify(split.resizing, "the line between the panes is held");
        for (const part of [0.25, 0.5, 0.75, 1]) {
            mouseMove(split, edgeX + dx * part, y);
        }
        mouseRelease(split, edgeX + dx, y);
        tryCompare(split, "resizing", false);
        verify(waitForPolish(testCase.Window.window));
    }

    // #616: a width the person gave a pane stays theirs. A narrower window or
    // another panel may take of it for as long as there is no room.
    function test_aDraggedPaneKeepsItsWidth() {
        const t = makeDragPage();
        const split = findChild(t.page, "browseSplit");
        const sidebar = findChild(t.page, "playlistSidebar");
        const details = findChild(t.page, "trackDetailPanel");
        t.page.width = 1200;
        tryCompare(sidebar, "width", 240);
        dragPaneEdge(t, sidebar.width + 2, 60);
        fuzzyCompare(sidebar.width, 300, 3, "dragged");
        const dragged = sidebar.width;

        t.page.width = 1100;
        tryVerify(() => split.width > 1000 && split.width < 1100);
        compare(sidebar.width, dragged, "in a narrower window");
        details.showFor(t.controller.tracks.trackAt(1));
        t.page.trackPanelOpen = true;
        tryCompare(details, "width", 460);
        compare(sidebar.width, dragged, "beside Track Details");

        dragPaneEdge(t, details.x - 2, -50);
        fuzzyCompare(details.width, 510, 3, "dragged");
        const draggedDetails = details.width;
        compare(sidebar.width, dragged, "beside Track Details dragged");

        NarrowWindow.show(testCase, t.page, SystemFontMetrics, {width: 640, points: 0});
        compare(NarrowWindow.settledProblems(testCase, t.page, ["playlistSidebar", "closeTrackPanelButton"], 0), "");
        verify(t.list.width >= 40, "and there is some of the list left: " + t.list.width);

        t.page.width = 1200;
        tryCompare(details, "width", draggedDetails);
        tryCompare(sidebar, "width", dragged);
        t.page.trackPanelOpen = false;
        tryCompare(details, "visible", false);
        compare(sidebar.width, dragged, "Track Details closed");
        t.page.playlistSidebarOpen = false;
        tryCompare(sidebar, "visible", false);
        t.page.playlistSidebarOpen = true;
        t.page.trackPanelOpen = true;
        tryCompare(sidebar, "width", dragged);
        tryCompare(details, "width", draggedDetails);
    }

    // The same for Matching Tracks.
    function test_aDraggedMatchingPanelKeepsItsWidth() {
        const t = makeDragPage();
        const pane = findChild(t.page, "matchingPanelPane");
        t.page.width = 1200;
        t.page.toggleAnchor(trackRow(t, 0));
        tryVerify(() => pane.visible && Math.abs(pane.width - 456) < 1);
        dragPaneEdge(t, pane.x - 2, -60);
        fuzzyCompare(pane.width, 516, 3, "dragged");
        const dragged = pane.width;
        NarrowWindow.show(testCase, t.page, SystemFontMetrics, {width: 640, points: 0});
        compare(NarrowWindow.settledProblems(testCase, t.page, ["playlistSidebar", "matchingCloseButton"], 0), "");
        t.page.width = 1250;
        tryCompare(pane, "width", dragged);
        t.page.playlistSidebarOpen = false;
        waitForRendering(t.page);
        compare(pane.width, dragged, "the playlists closed");
    }
}
