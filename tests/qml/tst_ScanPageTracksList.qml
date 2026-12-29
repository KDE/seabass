// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtCore
import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The track list and its chrome: scroll bars, columns, sorting, the
// left-over edits and the version-check dialogs, the row-size stops and zoom.
// The drops and the Matching popup are in tst_ScanPageTracks.qml
// (split 2026-12-20: one file of 99 cases took 130 s to 360 s per style lane).
TestCase {
    id: testCase
    name: "ScanPageTracksList"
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

    Component {
        id: scrollingComponent
        Flickable {
            width: 200
            height: 100
            contentWidth: 200
            ScrollBar.vertical: BigScrollBar {}
        }
    }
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

    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }
    Component {
        id: leftOverScanComponent
        ScanController {}
    }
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
    property var leftOverStick: null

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

    function staged(browse, accepted) {
        verify(accepted, browse.errorMessage);
        tryCompare(browse, "busy", false, 60000);
        compare(browse.errorMessage, "");
    }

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

    readonly property var zoomRowHeights: [28, 40, 56, 80, 112]
    function zoomCover(stop) {
        // With the system's font, but always inside the row.
        return Math.min(Theme.scaled([20, 32, 40, 64, 96][stop]), zoomRowHeights[stop] - 4);
    }

    function zoomTo(t, stop) {
        realAppSettings.trackRowSize = stop;
        tryCompare(t.page, "rowHeight", zoomRowHeights[stop], 3000);
        tryCompare(t.page, "coverSize", zoomCover(stop), 3000);
        verify(waitForPolish(t.page));
        waitForRendering(t.page);
    }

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

    function wavePoints(seed) {
        const points = [];
        for (let i = 0; i < 200; ++i) {
            points.push({low: 0.3 + (seed || 0) * 0.001, mid: 0.5, high: 0.2});
        }
        return points;
    }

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

    function test_theBigScrollBarThumbStaysVisibleOnALongList() {
        const f = createTemporaryObject(scrollingComponent, testCase, {contentHeight: 5000});
        const bar = f.ScrollBar.vertical;
        tryCompare(bar, "visible", true);
        waitForRendering(f);
        verify(bar.contentItem.height >= 32, "the thumb is " + bar.contentItem.height + " px");
    }

    function test_theTrackListHasAScrollBar() {
        const held = makeHeldPage(40);
        const bar = held.list.ScrollBar.vertical;
        verify(bar !== null, "a scroll bar is attached");
        tryCompare(bar, "visible", true);
        verify(bar.width > 0 && bar.contentItem.height >= 32, "and can be seen: " + bar.width + " x " + bar.contentItem.height);
    }
    function test_whatATrackDoesNotHaveShowsAHyphen() {
        const held = makeHeldPage(3);
        browseFixture.releaseCues();
        tryCompare(held.controller, "cuesPending", false);
        realAppSettings.showPlayCount = true;
        held.page.width = 1000;
        waitForRendering(held.page);
        compare(held.page.browseTier, 2);
        const row = held.list.itemAtIndex(0);
        verify(row.bpm <= 0 && row.key.length === 0 && row.playCount < 0, "a track with none of them");
        const shown = [];
        (function walk(item) {
            if (item.visible && typeof item.text === "string") {
                shown.push(item.text);
            }
            for (const child of item.children) {
                walk(child);
            }
        })(row);
        verify(shown.some((text) => text.startsWith("Held Track")), "the row's texts: " + shown.join(" | "));
        compare(shown.filter((text) => text.indexOf("--") >= 0 || text.indexOf("\u2014") >= 0).length, 0, shown.join(" | "));
        compare(findChild(row, "rowCell_bpm").text, "-");
        compare(findChild(row, "rowCell_plays").text, "-");
        const noKey = findChild(findChild(row, "rowCell_key"), "keyFallback");
        compare(noKey.visible, true);
        compare(noKey.text, "-");
        realAppSettings.showPlayCount = false;

        const bare = held.page.trackTipText("One", "Two", "", 0, 61);
        verify(bare.indexOf("--") < 0, bare);
        compare(bare, "One - Two\n- · - · " + held.page.formatDuration(61));
        compare(held.page.trackTipText("One", "Two", "Am", 128, 61), "One - Two\nAm · 128 BPM · " + held.page.formatDuration(61));
    }

    function test_aMissingTempoShowsAHyphenInThePopupAndOnTheCard() {
        const t = makeDragPage();
        const popupRow = openTestPopup(t, "Held Playlist").list.itemAtIndex(0);
        verify(popupRow.modelData.bpm <= 0, "a track without a tempo");
        const row = trackRow(t, 0);
        t.card.arm({title: "Match", bpm: 124}, row, 10, 10);
        compare(findChild(t.card, "dragBpm").text, "124");
        t.card.arm({title: "Match"}, row, 10, 10);
        for (const text of [findChild(popupRow, "playlistPopupBpm").text, findChild(t.card, "dragBpm").text]) {
            verify(text.indexOf("--") < 0, text);
            compare(text, "-");
        }
        t.page.closePlaylistPopups();
        cleanupExperimental();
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
        compare(compareColumnGeometry(held.page, held.list, "1000 wide"), 8, "every column but Plays at full width");
        realAppSettings.showPlayCount = true;
        waitForRendering(held.page);
        compare(compareColumnGeometry(held.page, held.list, "1000 wide, Plays shown"), 9, "and Plays with it");
        realAppSettings.showPlayCount = false;

        // Narrow: the numeric columns go, in the header and the rows alike.
        held.page.playlistSidebarOpen = false;
        held.page.width = 520;
        waitForRendering(held.page);
        saveScreenshot(held.page, "browse-columns-narrow");
        compare(held.page.browseTier, 1);
        compare(compareColumnGeometry(held.page, held.list, "520 wide"), 4, "artwork, title, actions and details");

        // Narrower still: the title and the menu button go too (#564).
        held.page.width = 340;
        waitForRendering(held.page);
        compare(held.page.browseTier, 0);
        compare(compareColumnGeometry(held.page, held.list, "340 wide"), 2, "artwork and details");
    }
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
        compare(compareColumnGeometry(held.page, held.list, "Plays shown"), 9);
    }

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

    function test_theFullTierComesWhereTheColumnsFit() {
        const held = makeHeldPage(6);
        browseFixture.releaseCues();
        tryCompare(held.controller, "cuesPending", false);
        held.page.playlistSidebarOpen = false;
        const page = held.page;
        const room = page.playsColumnWidth + page.trackColumnSpacing;
        // The details arrow's column, at the rows' end.
        const arrow = page.detailsColumnWidth + page.trackColumnSpacing;
        compare(page.fullTierWidth, 620 + arrow - room);
        realAppSettings.showPlayCount = true;
        compare(page.fullTierWidth, 620 + arrow);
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
        const last = findChild(page, "headerCell_details");
        const right = last.mapToItem(page, last.width, 0).x;
        verify(right <= page.width - Theme.pageMargin + 1, "the header row ends inside the page at " + page.width
               + ": " + right);
        compare(compareColumnGeometry(page, held.list, "at the threshold"), 8);
    }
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

        // One of its tracks asked for on its own as well: it goes already.
        compare(browse1.planDeleteTrack(t.pioneer, t.engine, goingFiles[0], "Going"), false);
        verify(browse1.errorMessage.indexOf("goes with its playlist already") > 0, browse1.errorMessage);
        compare(browse1.deleteTrack(t.pioneer, t.engine, goingFiles[0], "Going", [t.playlist]), false);
        verify(browse1.errorMessage.indexOf("goes with its playlist already") > 0, browse1.errorMessage);
        compare(session.pendingCount, 2, "nothing more is staged");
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

    // One of two files of almost the same name: Free Up Space keeps its file
    // beside the other, so neither the question nor the summary says it goes.
    function test_theFileOfOneOfTwoTwinsStaysForNow() {
        const t = leftOverCopy();
        const twins = stickFixture.plantTwinTracks(t.stick);
        if (twins.length === 0) {
            return;  // this disk takes both names for one file
        }
        const page = leftOverPage(t);
        const browse = page.playlistEditController;
        const dialog = findChild(page, "deleteTrackDialog");
        verify(browse.planDeleteTrack(t.pioneer, t.engine, twins[0], "Twin"), browse.errorMessage);
        tryCompare(dialog, "opened", true, 60000);
        compare(dialog.plan.twin, true);
        verify(findChild(dialog, "deleteTrackDetail").text.indexOf(" stays for now: another track has almost the same") > 0,
               findChild(dialog, "deleteTrackDetail").text);
        dialog.accept();
        tryCompare(browse, "busy", false, 60000);
        compare(browse.errorMessage, "");
        const session = leftOverSession(t);
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));
        compare(browse.lastSavedSummary, "\"Twin\" deleted from the stick, its file stays for now");
    }

    // Both of them: neither keeps the other's file, in the question, the
    // summary and the toast. Chosen one after the other as well.
    function test_theFilesOfBothTwinsGoWithFreeUpSpace() {
        const t = leftOverCopy();
        const twins = stickFixture.plantTwinTracks(t.stick);
        if (twins.length === 0) {
            return;  // this disk takes both names for one file
        }
        const page = leftOverPage(t);
        const browse = page.playlistEditController;
        const dialog = findChild(page, "deleteTracksDialog");
        const both = twins.map(file => ({filePath: file, title: "Twin"}));
        verify(browse.planDeleteTracks(t.pioneer, t.engine, both), browse.errorMessage);
        verify(browse.preparesDeleteQuestion());
        compare(browse.planDeleteTrack(t.pioneer, t.engine, twins[0], "Twin"), false, "one question at a time");
        tryCompare(dialog, "opened", true, 60000);
        compare(browse.preparesDeleteQuestion(), false);
        compare(dialog.plan.twins, 0);
        compare(dialog.plan.twinsGoing, 2);
        verify(dialog.detailText.indexOf("both files go with Free Up Space") > 0, dialog.detailText);
        dialog.reject();
        tryCompare(dialog, "visible", false);

        verify(browse.deleteTrack(t.pioneer, t.engine, twins[0], "Twin", []), browse.errorMessage);
        tryCompare(browse, "busy", false, 60000);
        const single = findChild(page, "deleteTrackDialog");
        verify(browse.planDeleteTrack(t.pioneer, t.engine, twins[1], "Twin"), browse.errorMessage);
        tryCompare(single, "opened", true, 60000);
        compare(single.plan.twin, false, "the other goes too");
        single.accept();
        tryCompare(browse, "busy", false, 60000);
        compare(browse.errorMessage, "");
        const session = leftOverSession(t);
        compare(session.pendingCount, 2);
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));
        compare(browse.lastSavedSummary, "2 tracks deleted from the stick, their files stay until you run Free Up Space");
    }

    // "Delete from Stick..." on one track, with the real controller: asked,
    // staged behind its other edits, taken back, kept over a crash, saved.
    function test_aTrackDeletedFromARealStick() {
        const t = leftOverCopy();
        realAppSettings.experimentalFeaturesEnabled = false;
        const page1 = leftOverPage(t);
        const browse1 = page1.playlistEditController;
        const session = leftOverSession(t);
        const file = browse1.leftOverEditsFile(t.pioneer, t.engine);
        const dialog = findChild(page1, "deleteTrackDialog");
        const gone = t.order[1];

        // A move and a new name of its playlist, staged before.
        staged(browse1, browse1.moveInPlaylist(t.pioneer, t.engine, t.playlist, gone, "Going", 3));
        const renamed = t.playlist + " Kept";
        staged(browse1, browse1.renamePlaylist(t.pioneer, t.engine, t.playlist, renamed.split("/").pop()));
        compare(session.pendingCount, 2);

        verify(browse1.planDeleteTrack(t.pioneer, t.engine, gone, "Going"), browse1.errorMessage);
        tryCompare(dialog, "opened", true, 60000);
        compare(browse1.errorMessage, "");
        compare(session.pendingCount, 2, "asking stages nothing");
        verify(dialog.plan.libraries.indexOf("OneLibrary") >= 0, JSON.stringify(dialog.plan));
        verify(dialog.plan.playlists.indexOf(renamed) >= 0, "by the name the list shows: " + JSON.stringify(dialog.plan));
        verify(dialog.plan.playlists.indexOf(t.playlist) < 0, "not by the old one");
        verify(dialog.plan.named.indexOf(t.playlist) >= 0, "Save goes by the stick's name");
        dialog.accept();
        tryCompare(browse1, "busy", false, 60000);
        compare(browse1.errorMessage, "");
        compare(session.pendingCount, 3);
        compare(browse1.isTrackChosenForDelete(gone), true);
        compare(browse1.isTrackDeleteStaged(gone), true, "struck out");
        compare(browse1.isTrackDeleteStaged(t.order[0]), false);

        // Nothing of it changes in a playlist while it waits to go.
        compare(browse1.addToPlaylist(t.pioneer, t.engine, "Playlist 000", gone, "Going"), false);
        verify(browse1.errorMessage.indexOf("Keep on Stick") > 0, browse1.errorMessage);
        compare(browse1.moveInPlaylist(t.pioneer, t.engine, renamed, gone, "Going", 0), false);
        verify(browse1.errorMessage.indexOf("Keep on Stick") > 0, browse1.errorMessage);
        compare(browse1.planDeleteTrack(t.pioneer, t.engine, gone, "Going"), false);
        verify(browse1.errorMessage.indexOf("is to be deleted from the stick already") > 0, browse1.errorMessage);
        compare(session.pendingCount, 3);

        // Kept: its other edits stay as they were.
        browse1.keepTrack(gone);
        compare(session.pendingCount, 2);
        compare(browse1.isTrackDeleteStaged(gone), false);
        compare(browse1.isMoveStaged(renamed, gone), true, "the move is still there");

        // Staged again, and kept across a crash.
        staged(browse1, browse1.deleteTrack(t.pioneer, t.engine, gone, "Going", [t.playlist]));
        const descriptions = JSON.stringify(session.pendingDescriptions);
        verify(stickFixture.readText(file).indexOf("\"kind\": \"deleteTrack\"") > 0, stickFixture.readText(file));
        crash(page1, t, file);
        const page2 = leftOverPage(t);
        const browse2 = page2.playlistEditController;
        const left = findChild(page2, "leftOverEditsDialog");
        tryCompare(left, "opened", true);
        const spy = createTemporaryObject(leftOverKeptSpy, testCase, {target: browse2});
        findChild(left, "keepLeftOverEditsButton").clicked();
        tryCompare(spy, "count", 1, 60000);
        compare(spy.signalArguments[0][0], 3, JSON.stringify(spy.signalArguments[0][2]));
        compare(JSON.stringify(session.pendingDescriptions), descriptions);
        compare(browse2.isTrackChosenForDelete(gone), true);

        // Saved. While the save writes nothing more can be asked for.
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => session.writing || summary !== null, 60000);
        verify(session.writing, "the save is still writing");
        compare(browse2.planDeleteTrack(t.pioneer, t.engine, t.order[0], "Another"), false, "refused while a save writes");
        verify(browse2.errorMessage.length > 0);
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));
        compare(session.pendingCount, 0);
        verify(browse2.lastSavedSummary.endsWith("\"Going\" deleted from the stick, its file stays until you run Free Up Space"),
               browse2.lastSavedSummary);
        const name = gone.replace(/\\/g, "/").split("/").pop();
        const queued = stickFixture.readText(t.stick + "/Seabass/orphaned/pending-deletions.jsonl");
        verify(queued.indexOf(name) >= 0, name + " waits on the list Free Up Space deletes from");
        for (const format of ["onelibrary", "rekordbox", "engine"]) {
            const scan = createTemporaryObject(leftOverScanComponent, testCase);
            scan.scan(format, format === "engine" ? t.engine : t.pioneer);
            tryVerify(() => !scan.busy && scan.tracks.trackCount() > 0, 120000, format + " scanned");
            const files = [];
            for (let i = 0; i < scan.tracks.trackCount(); ++i) {
                files.push(scan.tracks.trackAt(i).filePath);
            }
            verify(files.indexOf(gone) < 0, format + " still lists it");
            if (format === "onelibrary") {
                scan.filterByPlaylist(renamed);
                const rest = [];
                for (let i = 0; i < scan.tracks.trackCount(); ++i) {
                    rest.push(scan.tracks.trackAt(i).filePath);
                }
                compare(JSON.stringify(rest), JSON.stringify(t.order.filter(f => f !== gone)), "the others in their order");
            }
        }
    }

    // Which file a row means cannot be told: the track stays, said as a
    // decision. What went wrong or is not to be done keeps the error's look.
    function test_aTrackInDoubtStaysAndIsNotAnError() {
        const t = leftOverCopy();
        realAppSettings.experimentalFeaturesEnabled = false;
        // One file of two no library names, and a row in capitals of no file.
        const composed = stickFixture.plantEnginePlaylistWithItsOwnTrack(t.stick, ["Twins"], "Caf\u00e9.mp3");
        verify(composed.length > 0);
        const other = composed.replace("Caf\u00e9", "Cafe\u0301");
        if (stickFixture.fileExists(other) || stickFixture.fileExists(composed.replace("Caf\u00e9", "CAF\u00c9"))) {
            return; // one name on this disk (macOS, Windows): there are no two files
        }
        const capitals = stickFixture.plantEnginePlaylistWithItsOwnTrack(t.stick, ["Twins too"], "CAF\u00c9.mp3");
        verify(capitals.length > 0);
        verify(stickFixture.removePath(capitals));
        verify(stickFixture.writeText(other, "another"));
        const page = leftOverPage(t);
        const browse = page.playlistEditController;
        const message = findChild(page, "playlistEditMessage");

        verify(browse.planDeleteTrack(t.pioneer, t.engine, composed, "Twin"), browse.errorMessage);
        tryCompare(message, "opened", true, 60000);
        verify(browse.errorMessage.indexOf("\"Twin\" is not deleted") === 0, browse.errorMessage);
        compare(browse.trackStays, true);
        compare(message.title, "This track stays on the stick");
        compare(message.severity, SeabassDialog.Info);
        compare(message.headline, browse.errorMessage);
        compare(findChild(page, "deleteTrackDialog").visible, false, "nothing is asked");
        message.close();
        tryCompare(message, "visible", false);

        // One no library lists: that did not work.
        verify(browse.planDeleteTrack(t.pioneer, t.engine, t.stick + "/Contents/nowhere.mp3", "Nowhere"), browse.errorMessage);
        tryCompare(message, "opened", true, 60000);
        verify(browse.errorMessage.indexOf("no library on the stick lists it") > 0, browse.errorMessage);
        compare(browse.trackStays, false);
        compare(message.title, "That did not work");
        compare(message.severity, SeabassDialog.Error);
        message.close();
        tryCompare(message, "visible", false);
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

    function test_anotherFailureOffersNoVersionCheck() {
        const pioneer = browseFixture.failReading(false);
        const t = openFailingPage(pioneer);
        const check = findChild(t.dialog, "checkForNewVersionButton");
        verify(check !== null);
        compare(check.visible, false);
        findChild(t.dialog, "scanErrorOkButton").clicked();
        tryCompare(t.stack, "depth", 1, 5000);
    }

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
            compare(compareColumnGeometry(t.page, t.list, "stop " + stop), 8, "every column but Plays at stop " + stop);
        }
        t.page.width = 520;
        waitForRendering(t.page);
        zoomTo(t, 4);
        compare(t.page.browseTier, 1);
        compare(compareColumnGeometry(t.page, t.list, "narrow, stop 4"), 4, "artwork, title, actions and details");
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

    // Its other library's side shown by the player: still this row's track
    // (#397).
    function test_aRowStaysMarkedWhileTheOtherSideIsShown() {
        const t = makeZoomPage(5);
        const row = trackRow(t, 3);
        const aFile = Qt.resolvedUrl("../fixtures/beat-click/beats-A-notag-44100.mp3").toString()
            .replace("file://", "").replace(/^\/([A-Za-z]:)/, "$1");
        realPlayback.load(t.page.format, t.page.currentPath(), row.sourceId, aFile, "", "", "", [], "", false);
        compare(row.isPlaying, true);
        const other = t.page.format === "engine" ? "rekordbox" : "engine";
        verify(realPlayback.switchSide(other, "/other/library", "another-id", aFile, "", "", "", []), "the same file");
        compare(row.isPlaying, true, "still the track playing");
        compare(trackRow(t, 4).isPlaying, false);
        realPlayback.stop();
        compare(row.isPlaying, false);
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

    // The buttons at a row's end stay in it at every zoom, and do not push
    // the rest of the row off its middle; a click at a button's edge is its
    // own row's (#564).
    // Also with a larger system font (13 points, a Mac's number, makes every
    // Theme.scaled() length 1.3 times as long at 96 dpi), and with a cell
    // higher than the row.
    function test_aRowsButtonsStayInTheirRow_data() {
        const rows = [];
        for (const points of [0, 13]) {
            ["Compact", "Small", "Normal", "Large", "Extra large"].forEach((name, stop) => rows.push(
                {tag: name + (points > 0 ? ", " + points + " points" : ""), stop: stop, points: points}));
        }
        return rows;
    }
    // What is not in its place in `row`, all of it, "" for nothing.
    function misplacedCells(row, stop) {
        const wrong = [];
        const inside = ["trackRowMenuButton", "trackRowDetailsButton", "rowCell_artwork", "rowCell_key"];
        const centred = inside.concat(["rowCell_title", "rowCell_bpm", "rowCell_duration", "cueCountLabel"],
                                      stop === 0 ? ["rowTitle"] : []);
        for (const name of centred) {
            const cell = findChild(row, name);
            if (cell === null || !cell.visible || cell.height <= 0) {
                wrong.push(name + " is not shown");
                continue;
            }
            const top = cell.mapToItem(row, 0, 0).y;
            const middle = top + cell.height / 2;
            if (inside.includes(name) && (top < 0 || top + cell.height > row.height)) {
                wrong.push(name + " is not in its row: " + top + " to " + (top + cell.height));
            }
            if (Math.abs(middle - row.height / 2) > 1) {
                wrong.push(name + " is not centred: " + middle);
            }
        }
        return wrong.length > 0 ? "row of " + row.height + ": " + wrong.join("; ") : "";
    }
    function test_aRowsButtonsStayInTheirRow(data) {
        SystemFontMetrics.generalPointSizeOverride = data.points;
        const t = makeZoomPage(6);
        zoomTo(t, data.stop);
        const row = trackRow(t, 1);
        const asItIs = misplacedCells(row, data.stop);
        // Text higher than the row, whatever the font of this machine.
        const bpm = findChild(row, "rowCell_bpm");
        bpm.font.pixelSize = row.height + 10;
        verify(waitForPolish(t.page));
        waitForRendering(t.page);
        verify(bpm.implicitHeight > row.height, "a cell higher than the row");
        const withATallCell = misplacedCells(row, data.stop);
        compare([asItIs, withATallCell].filter(text => text.length > 0).join("\nwith a tall cell, "), "");

        const arrow = findChild(row, "trackRowDetailsButton");
        compare(arrow.width, t.page.detailsColumnWidth);
        if (data.stop === 0) {
            compare(arrow.height, row.height, "the whole height of a Compact row");
        }
        const panel = findChild(t.page, "trackDetailPanel");
        for (const edge of ["top", "bottom"]) {
            mouseClick(arrow, arrow.width / 2, edge === "top" ? 1 : arrow.height - 2);
            compare(t.page.trackPanelOpen, true, "a click at its " + edge);
            compare(panel.trackSourceId, row.sourceId, "opens its own row's details");
            verify(t.page.closeDetails());
            verify(waitForPolish(t.page));
            waitForRendering(t.page);
        }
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
