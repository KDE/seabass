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
// The sidebar's two filters, and Browse's two-phase read against a held
// catalog cache, here; playlist editing and drop-to-reorder are in
// tst_ScanPage.qml, the rest of Browse in tst_ScanPageTracks.qml.
TestCase {
    id: testCase
    name: "ScanPageHeld"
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
        // "All tracks", "Artists" and "Albums", and the playlists.
        tryCompare(t.playlists, "count", extraPlaylist ? 6 : 5);
        waitForRendering(page);
        return t;
    }

    // The track search opened with its icon, and done growing: how much
    // of its full width it gets is up to the header row.
    function openSearch(page) {
        const search = findChild(page, "searchField");
        if (!page.searchExpanded) {
            mouseClick(findChild(page, "searchButton"));
        }
        tryCompare(search, "shownWidth", search.openWidth);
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

    // Without the rows made of the tracks' tags (tst_ArtistAlbumViews).
    function playlistNamesShown(list) {
        const names = [];
        for (let i = 0; i < list.count; ++i) {
            if (!list.isViewKey(list.model[i])) {
                names.push(list.model[i]);
            }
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
        tryCompare(t.playlists, "currentIndex", 3);
        waitForRendering(t.page);
        const tracksShown = t.tracks.count;

        typeInto(t.playlistFilter, other.slice(-4));
        tryCompare(t.playlists, "count", 2);
        compare(JSON.stringify(playlistNamesShown(t.playlists)), JSON.stringify(["All tracks", other]));
        compare(t.page.shownPlaylist, shown, "the playlist shown stays shown");
        compare(t.tracks.count, tracksShown, "and so do its tracks");
        compare(t.playlists.currentIndex, -1, "no row stands for it while it is hidden");

        t.playlistFilter.text = "";
        tryCompare(t.playlists, "count", 5);
        compare(t.playlists.currentIndex, 3, "cleared, its row is current again");
        compare(t.page.shownPlaylist, shown);
    }

    function test_theFiltersHaveNamesForScreenReaders() {
        const t = makeFilterPage();
        compare(t.playlistFilter.Accessible.name, "Filter playlists, artists and albums");
        compare(t.search.Accessible.name, "Search tracks");
    }

    // The search says what it searches (title, artist, album, genre), so
    // the whole hint has to show at the 1000 px window: a hint cut off at
    // "...album, or ge" names less than the field does.
    Component {
        id: hintMetricsComponent
        TextMetrics {}
    }

    function test_theSearchHintFitsTheOpenField_data() {
        return [{tag: "usual font", points: 0}, {tag: "13 points, as a Mac's", points: 13}];
    }
    function test_theSearchHintFitsTheOpenField(data) {
        SystemFontMetrics.generalPointSizeOverride = data.points;
        const t = makeFilterPage();
        const search = openSearch(t.page);
        const metrics = createTemporaryObject(hintMetricsComponent, testCase,
                                              {font: search.font, text: search.placeholderText});
        // The row gives the field its width a while after it asked for it:
        // measured once it holds the hint and stands still, or after 10 s.
        const roomNow = () => search.width - search.leftPadding - search.rightPadding;
        let room = -1;
        for (const until = Date.now() + 10000; Date.now() < until;) {
            waitForPolish(testCase);
            if (roomNow() === room && metrics.advanceWidth <= room) {
                break;
            }
            room = roomNow();
            wait(50);
        }
        room = roomNow();
        console.log("search hint width", metrics.advanceWidth, "room", room, "field", search.width);
        verify(metrics.advanceWidth <= room,
               "the hint '" + search.placeholderText + "' needs " + metrics.advanceWidth
               + " px, the field has " + room);
    }

    function test_theTrackSearchNarrowsTheTracksOnly() {
        const t = makeFilterPage();
        typeInto(t.search, "1003");
        tryCompare(t.tracks, "count", 1);
        compare(t.tracks.itemAtIndex(0).title, "Held Track 1003");
        compare(t.playlistFilter.text, "", "the playlist filter is left alone");
        compare(t.playlists.count, 5, "the sidebar is left alone");

        // By album too, case aside.
        t.search.text = "";
        tryCompare(t.tracks, "count", 6);
        typeInto(t.search, "ODD side");
        tryCompare(t.tracks, "count", 3);
        for (let i = 0; i < 3; ++i) {
            compare(t.tracks.itemAtIndex(i).album, "Odd Side");
        }
        compare(t.playlists.count, 5, "the sidebar is left alone");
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
        tryCompare(t.playlists, "count", 5);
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
        tryCompare(t.search, "shownWidth", t.search.openWidth);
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
        compare(t.search.shownWidth, t.search.openWidth);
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
        compare(playlistsEmpty.text, "No playlist, artist or album matches.");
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
        // Its Engine side shown: still this list's track (#397).
        const aFile = Qt.resolvedUrl("../fixtures/beat-click/beats-A-notag-44100.mp3").toString()
            .replace("file://", "").replace(/^\/([A-Za-z]:)/, "$1");
        page.playRow(Object.assign({}, row, {filePath: aFile}));
        verify(realPlayback.switchSide("engine", "/elsewhere/Engine Library", "3", aFile, "Its Engine Side", "Someone", "", []));
        compare(pane.isLoadedTrack, true, "the pane keeps showing it as the loaded one");
        page.trackPanelOpen = false;
        compare(page.canShowPlayingTrackDetails(), true);
        compare(page.showPlayingTrackDetails(), true);
        compare(pane.trackSourceId, "17", "by this library's id");
        // A recording is no track of a library: no details to show.
        realPlayback.loadFile("rekordbox", page.currentPath(), "/nonexistent/rec.wav", "Rec", "Own Recordings");
        page.trackPanelOpen = false;
        compare(page.canShowPlayingTrackDetails(), false, "a recording has none");
        realPlayback.stop();
        compare(page.showPlayingTrackDetails(), false, "nothing playing, nothing to show");
    }

    // While another library is read, the rows still listed are the last
    // one's, and one of them may have the playing track's number in the new
    // library (#573): none is opened, and why is said. The same library read
    // again, as after a save, still shows the track.
    function test_thePlayingTracksDetailsNeverComeFromTheLibraryBefore() {
        const t = makeFilterPage();
        const page = t.page;
        const pane = findChild(page, "trackDetailPanel");
        const aFile = Qt.resolvedUrl("../fixtures/beat-click/beats-A-notag-44100.mp3").toString()
            .replace("file://", "").replace(/^\/([A-Za-z]:)/, "$1");
        compare(page.format, "rekordbox");
        verify(t.controller.tracks.indexOfSourceId("2") >= 0, "rekordbox has a track of that number");
        realPlayback.load("engine", page.enginePath, "2", aFile, "Engine's Track", "Someone", "", []);
        compare(page.canShowPlayingTrackDetails(), false, "of a library that is not shown");
        page.format = "engine";
        compare(t.controller.busy, true, "being read");
        verify(t.controller.tracks.indexOfSourceId("2") >= 0, "rekordbox's rows are listed still");
        compare(page.canShowPlayingTrackDetails(), false, "none of rekordbox's rows is it");
        compare(page.showPlayingTrackDetails(), false);
        compare(page.trackPanelOpen, false);
        compare(page.whyNoPlayingTrackDetails(),
                "This library is still being read. Wait until its tracks are listed, then press the button again.");
        tryCompare(t.controller, "busy", false);
        compare(page.showPlayingTrackDetails(), true, "once it is read");
        compare(pane.trackSourceId, "2");
        compare(pane.trackFormat, "engine");
        page.trackPanelOpen = false;
        page.rescan();
        compare(t.controller.busy, true);
        compare(page.canShowPlayingTrackDetails(), true, "the same library, read again");
        tryCompare(t.controller, "busy", false);
        // Back to rekordbox: the pane that was shut shows Engine's track, of
        // the number of the one that plays now.
        realPlayback.load("rekordbox", page.rekordboxPath, "2", aFile, "rekordbox's Track", "Someone", "", []);
        page.format = "rekordbox";
        compare(t.controller.busy, true);
        compare(page.canShowPlayingTrackDetails(), false, "nor the pane's own, of the other library");
        tryCompare(t.controller, "busy", false);
        realPlayback.load("engine", page.enginePath, "2", aFile, "Engine's Track", "Someone", "", []);
        compare(page.whyNoPlayingTrackDetails(), "Open the library this track is from in Browse to see its details.",
                "read, and not the track's");
        realPlayback.stop();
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
