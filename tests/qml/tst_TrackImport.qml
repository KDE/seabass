// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtCore
import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Browse's ways into the track import, against a stand-in controller
// that records what the page asks of it. The import itself is
// track_import_controller_test's.
TestCase {
    id: testCase
    name: "TrackImport"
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
    function init() {
        toastHost.clear();
    }

    PlaybackController { id: realPlayback }
    AppSettingsController { id: realAppSettings }

    Component {
        id: pageComponent
        ScanPage {}
    }

    // As much of a session that writes as the import panel looks at.
    Component {
        id: waitingSessionComponent
        QtObject {
            property bool stickPresent: true
            property int writeCurrent: 3
            property int writeTotal: 12
            property string writeNotice: ""
            property bool waitingToPutBack: false
        }
    }
    Component {
        id: realImportComponent
        TrackImportController {}
    }

    // tests/qml/ -> tests/fixtures/anonymized_library (see tst_JunkCuePage).
    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    Component { id: spyComponent; SignalSpy {} }

    Component {
        id: fakeImportComponent
        QtObject {
            property var calls: []
            property bool busy: false
            property string progressStep: ""
            property int progressDone: 0
            property int progressTotal: 0
            property string progressFile: ""
            property var progressFiles: []
            property real progressFraction: 0
            property bool progressPlanned: false
            function cancel() { calls.push(["cancel"]); }
            // An import's Save copying in the background.
            property bool savesInBackground: false
            property bool copying: false
            property string copyText: ""
            property int copyTrackCount: 0
            property int copyAnalysisCount: 0
            property string copyRefusal: ""
            function cancelCopy() { calls.push(["cancelCopy"]); }
            // Offers waiting their turn behind the work in hand.
            property var queue: []
            property bool queuePaused: false
            function dropQueued(id) { calls.push(["dropQueued", id]); return true; }
            function resumeQueue() { calls.push(["resumeQueue"]); }
            // Import now: the tracks copied while they are analysed.
            property bool canImportNow: false
            property int importNowCount: 0
            property bool copyingAhead: false
            property int aheadOnStick: 0
            property int aheadTotal: 0
            property bool aheadAwaitingAnswer: false
            property bool aheadFlushing: false
            property bool aheadSaveAsked: false
            property bool aheadSaving: false
            function importNow() { calls.push(["importNow"]); return true; }
            // The look for playlists (#461): off unless a case hands it a
            // model, so the other cases offer as before.
            property var playlistImport: null
            property bool lookAnswer: true
            property string lookRefusal: ""
            property bool lookingForPlaylists: false
            property bool importWaiting: false
            property bool withPlaylistsAnswer: true
            signal playlistLookFinished()
            signal playlistsTakenBack(var playlists, string note)
            function lookForPlaylists(rekordboxPath, enginePath, files) {
                calls.push(["lookForPlaylists", files]);
                if (!lookAnswer) {
                    errorMessage = lookRefusal;
                }
                return lookAnswer;
            }
            function cancelPlaylistLook() { calls.push(["cancelPlaylistLook"]); }
            function importWithPlaylists() { calls.push(["importWithPlaylists"]); return withPlaylistsAnswer; }
            // Held while a result is open; counted apart from calls, so
            // the tests that compare calls need not know of it.
            property bool queueWaitsForResult: false
            property int resultsClosed: 0
            function resultClosed() { resultsClosed++; }
            function releaseLanded() {
                calls.push(["releaseLanded"]);
                if ((stagedImport.landed ?? []).length > 0) {
                    stagedImport = Object.assign({}, stagedImport, {landed: []});
                }
            }
            property string errorMessage: ""
            property string errorSource: "import"
            property int pendingRevision: 0
            property var stagedImport: ({})
            // A case's own word on a track taken out (playlistsTakenBack).
            property var onDrop: null
            function dropStagedTrack(changeId) {
                calls.push(["dropTrack", changeId]);
                if (onDrop) {
                    onDrop(changeId);
                }
                return true;
            }
            // How often it was asked, for however many tracks.
            property int drops: 0
            function dropStagedTracks(changeIds) {
                drops++;
                for (const changeId of changeIds) {
                    dropStagedTrack(changeId);
                }
                return true;
            }
            property int stagedCount: 0
            property string stagedPlaylist: ""
            property bool stagedPlaylistIsNew: false
            property var lastResult: ({})
            signal resultReady()
            // Not every track fits (#359): asked, and the two answers.
            property var noRoom: ({})
            signal noRoomAsked()
            function importWhatFits() { calls.push(["importWhatFits"]); return true; }
            function importNothing() { calls.push(["importNothing"]); }
            signal tracksImported()
            // The playlist's titles, as the last import named them (#324).
            property var titlesAsked: null
            function importFiles(rekordboxPath, enginePath, files, playlist, create, atIndex, titles) {
                titlesAsked = titles;
                calls.push(["import", rekordboxPath, enginePath, files.map(f => f.toString()), playlist, create, atIndex]);
                return true;
            }
            function importPossibleDuplicates() { calls.push(["duplicates"]); return true; }
            // How many results had closed when Analyse again was asked: it
            // must come before the close, which saves the tracks copied ahead.
            property int closedAtAgain: -1
            function analyseUnanalysedAgain() {
                calls.push(["analyseUnanalysedAgain"]);
                closedAtAgain = resultsClosed;
                return true;
            }
            function dropStaged() {
                calls.push(["drop"]);
                stagedCount = 0;
                pendingRevision++;
            }
            // The new tracks "All tracks" grows by.
            property int newTracks: 0
            function trackCountChange(playlist) {
                return playlist.length > 0 && playlist === stagedPlaylist ? stagedCount : playlist.length === 0 ? newTracks : 0;
            }
            function suggestedPlaylistName(files) { return files.length === 1 ? "Crate" : ""; }
            function fileDialogFilter() { return "*.mp3 *.wav"; }
            // Analyse again.
            property string reanalysingPlaylist: ""
            property bool reanalysingAllTracks: false
            property string reanalysingTrack: ""
            property var lastReanalysis: ({})
            property var reanalysed: ({})
            signal reanalysisReady()
            property var titlesAnalysed: []
            function analyseAgain(rekordboxPath, enginePath, playlist, titles) {
                titlesAnalysed = titles;
                calls.push(["analyseAgain", rekordboxPath, enginePath, playlist]);
                return true;
            }
            function analyseTrackAgain(rekordboxPath, enginePath, file) {
                calls.push(["analyseTrackAgain", rekordboxPath, enginePath, file]);
                return true;
            }
            function replaceUnreadableAnalyses() {
                calls.push(["replaceUnreadableAnalyses"]);
                return true;
            }
            property var titlesDropped: []
            property var titlesCounted: []
            function dropReanalysis(playlist, titles) {
                titlesDropped = titles;
                calls.push(["dropReanalysis", playlist]);
                delete reanalysed[playlist];
                pendingRevision++;
            }
            function reanalysisCount(playlist, titles) {
                if (playlist.length > 0) {
                    titlesCounted.push(JSON.stringify(titles));
                }
                return reanalysed[playlist] ?? 0;
            }
            property var cueReview: []
            property var cueReviewTooDifferent: []
            signal moveCuesChanged(string changeId, bool move)
            // The choices made since the list was, by id, and which of
            // them the person made (as the controller: the threshold
            // leaves those alone).
            property var choices: ({})
            property var byHand: ({})
            property bool saveWriting: false
            function movesCues(id) {
                if (id in choices) {
                    return choices[id];
                }
                const track = cueReview.find(t => t.id === id);
                return track ? track.moveCues : false;
            }
            function setMoveCues(id, move) {
                calls.push(["moveCues", id, move]);
                choices[id] = move;
                byHand[id] = true;
                moveCuesChanged(id, move);
                return true;
            }
            function setMoveCuesForAll(move) {
                calls.push(["moveCuesForAll", move]);
                for (const track of cueReview) {
                    choices[track.id] = move;
                    byHand[track.id] = true;
                    moveCuesChanged(track.id, move);
                }
                return true;
            }
            property int cueFollowThresholdMs: 10
            function applyCueThreshold(ms) {
                calls.push(["applyCueThreshold", ms]);
                cueFollowThresholdMs = ms;
                let kept = 0;
                for (const track of cueReview) {
                    const follows = track.largestMoveMs < ms;
                    if (byHand[track.id]) {
                        kept += movesCues(track.id) !== follows ? 1 : 0;
                        continue;
                    }
                    choices[track.id] = follows;
                    moveCuesChanged(track.id, follows);
                }
                return kept;
            }
        }
    }

    // Just enough of the playlist edits for the menu to tell a playlist
    // staged to be made from one on the stick.
    Component {
        id: fakePlaylistEditComponent
        QtObject {
            property int pendingRevision: 0
            property string errorMessage: ""
            property var newPlaylists: []
            property var pendingMoves: ({})
            property var pendingAdditions: ({})
            property string lastAddPlaylist: ""
            signal pendingChanged()
            function isNewPlaylistStaged(name) { return newPlaylists.indexOf(name) >= 0; }
            function isPlaylistStaged(name) { return false; }
            function isRemovalStaged() { return false; }
            function isAdditionStaged() { return false; }
            function isRenameStaged() { return false; }
            function isPlaylistEdited() { return false; }
            function trackCountChange() { return 0; }
        }
    }

    function makePage(experimental) {
        realAppSettings.experimentalFeaturesEnabled = experimental;
        // A library that reads, with nothing in it (see tst_ScanPage).
        browseFixture.holdCues(0);
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 880, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER", enginePath: "/nonexistent/TESTSTICK/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings});
        verify(page !== null);
        page.trackImportController = createTemporaryObject(fakeImportComponent, testCase);
        waitForRendering(page);
        return page;
    }

    function cleanup() {
        realAppSettings.experimentalFeaturesEnabled = false;
        // The playlist a test picked is remembered: not for the next.
        realAppSettings.lastPlaylistName = "";
        browseFixture.restore();
    }

    readonly property var crate: ["file:///home/dj/Crate"]
    readonly property var twoFiles: ["file:///home/dj/a.mp3", "file:///home/dj/b.wav"]
    readonly property var stick: ["/nonexistent/TESTSTICK/PIONEER", "/nonexistent/TESTSTICK/Engine Library"]

    // Rows for the playlist list, which an empty library has none of.
    Component {
        id: rowsComponent
        QtObject {
            property var playlistTreeRows: []
            property var playlistNames: playlistTreeRows.filter(r => r.playlist).map(r => r.path)
            property var playlistTrackCounts: ({})
        }
    }

    // Experimental off: no menu entry, and neither list takes a file.
    function test_withoutExperimentalThereIsNoWayIn() {
        const page = makePage(false);
        page.openPlaylistMenu("Peak", page);
        const menu = findChild(page, "playlistMenu");
        tryCompare(menu, "opened", true);
        compare(findChild(page, "importTracksItem").visible, false);
        compare(findChild(page, "importFolderItem").visible, false);
        compare(findChild(page, "takeBackImportItem").visible, false);
        compare(findChild(page, "playlistImportSeparator").visible, false);
        // The keys never land on a hidden item, where Return would
        // trigger what is not shown.
        // (The import's and Analyse again's items; the menu's own are not
        // this test's.)
        const imports = ["importTracksItem", "importFolderItem", "takeBackImportItem", "playlistAnalyseAgainItem",
                         "takeBackReanalysisItem", "restoreOriginalAnalysisItem"];
        menu.forceActiveFocus();
        const visited = [];
        for (let i = 0; i < 2 * menu.count; ++i) {
            keyClick(Qt.Key_Down);
            const item = menu.itemAt(menu.currentIndex);
            verify(item !== null, "an item is current");
            visited.push(item.objectName);
            verify(imports.indexOf(item.objectName) < 0, "the keys landed on the hidden " + item.objectName);
        }
        verify(visited.indexOf("renamePlaylistItem") >= 0, visited.join(" "));
        menu.close();
        const list = findChild(page, "playlistList");
        compare(list.fileDropsEnabled, false);
        // The list's own drop area is on for a track drop (Browse's, not
        // the import's), but takes no file drag, so no file reaches the
        // "New Playlist..." row.
        compare(findChild(page, "newPlaylistFileDropArea").enabled, true, "on for track drops");
        compare(list.takesThisDrag({hasUrls: true, source: null}), false, "a file drag is not taken");
        compare(list.takesThisDrag({hasUrls: false, source: {sourceId: "1"}}), true, "a track drag is taken");
        compare(findChild(page, "trackFileDropArea").enabled, false);
    }

    // Files held at the lower edge of a list longer than its room scroll
    // it down to "New Playlist..."; at the end the edge is no scroll
    // zone any more, so the row under it takes the drop.
    function test_filesHeldAtAnEdgeScrollTheList() {
        const page = makePage(true);
        const list = findChild(page, "playlistList");
        const down = findChild(page, "edgeScrollDown");
        const up = findChild(page, "edgeScrollUp");
        // Short: nothing to scroll to, no zone in the rows' way.
        compare(down.enabled, false);
        compare(up.enabled, false);
        const names = [];
        for (let i = 0; i < 60; ++i) {
            names.push("New " + i);
        }
        list.newPlaylists = names;
        tryVerify(() => list.contentHeight > list.height * 2);
        compare(down.enabled, true);
        compare(up.enabled, false);
        const start = list.contentY;
        list.edgeScrollStep(1);
        verify(list.contentY > start, "a step scrolls down");
        compare(up.enabled, true);
        for (let i = 0; i < 1000; ++i) {
            list.edgeScrollStep(1);
        }
        fuzzyCompare(list.contentY, list.edgeScrollBottom, 0.5);
        compare(down.enabled, false);
        const create = findChild(list, "createPlaylistRow");
        const bottom = create.mapToItem(list, 0, create.height).y;
        verify(bottom <= list.height + 1, "the row to create a playlist is in view: " + bottom + " of " + list.height);
        for (let i = 0; i < 1000; ++i) {
            list.edgeScrollStep(-1);
        }
        fuzzyCompare(list.contentY, list.edgeScrollTop, 0.5);
        compare(up.enabled, false);
    }

    // On: the playlist's menu offers files and a folder, and what the
    // file dialog gives goes into that playlist, at its end.
    function test_thePlaylistMenuImportsIntoThePlaylist() {
        const page = makePage(true);
        page.openPlaylistMenu("Peak", page);
        const menu = findChild(page, "playlistMenu");
        tryCompare(menu, "opened", true);
        compare(findChild(page, "importTracksItem").visible, true);
        compare(findChild(page, "importFolderItem").visible, true);
        compare(findChild(page, "importTracksItem").text, "Import tracks...");
        menu.close();
        compare(findChild(page, "trackFileDropArea").enabled, true);
        compare(findChild(page, "newPlaylistFileDropArea").enabled, true);
        page.importFiles(testCase.twoFiles, "Peak", false, -1);
        compare(JSON.stringify(page.trackImportController.calls),
                JSON.stringify([["import"].concat(testCase.stick, [testCase.twoFiles, "Peak", false, -1])]));
    }

    // Files dropped on a playlist row go into it; on "All tracks", into
    // no playlist.
    function test_aDropOnARowGoesIntoThatPlaylist() {
        const page = makePage(true);
        const list = findChild(page, "playlistList");
        compare(list.fileDropsEnabled, true);
        list.filesDropped("Peak", testCase.twoFiles, -1);
        // "All tracks", the first row, takes files as well, for no
        // playlist: asked of the row itself, as its drop area asks.
        let allTracks = null;
        (function walk(item) {
            if (allTracks === null && item.acceptsFileDrop !== undefined && item.index === 0) {
                allTracks = item;
            }
            for (let i = 0; allTracks === null && i < item.children.length; ++i) {
                walk(item.children[i]);
            }
        })(list.contentItem);
        verify(allTracks !== null, "the list has its first row");
        compare(allTracks.name, "All tracks");
        compare(allTracks.acceptsFileDrop, true);
        allTracks.filesDropped(testCase.crate);
        compare(JSON.stringify(page.trackImportController.calls),
                JSON.stringify([["import"].concat(testCase.stick, [testCase.twoFiles, "Peak", false, -1]),
                                ["import"].concat(testCase.stick, [testCase.crate, "", false, -1])]));
    }

    // Two rows that read the same: Analyse again and Restore original
    // analysis are for the one the menu was opened on, a drop for the one
    // it was let go on (#324).
    function test_theMenuAndADropNameTheRowTheyAreOn() {
        const page = makePage(true);
        const list = findChild(page, "playlistList");
        const row = (name, depth, folder, path) => ({path: path, key: path, name: name, depth: depth, folder: folder,
                                                     playlist: !folder, parent: ""});
        list.scanController = createTemporaryObject(rowsComponent, testCase, {playlistTreeRows: [
            row("Odd/Kid", 0, false, "Odd/Kid"), row("Odd", 0, true, "Odd"), row("Kid", 1, false, "Odd/Kid")]});
        const menu = findChild(page, "playlistMenu");
        for (const [index, titles] of [[0, ["Odd/Kid"]], [2, ["Odd", "Kid"]]]) {
            list.filesDropped("Odd/Kid", testCase.twoFiles, index);
            compare(JSON.stringify(page.trackImportController.titlesAsked), JSON.stringify(titles));
            menu.playlist = "Odd/Kid";
            menu.treeIndex = index;
            findChild(page, "playlistAnalyseAgainItem").triggered();
            compare(JSON.stringify(page.trackImportController.titlesAnalysed), JSON.stringify(titles));
            compare(JSON.stringify(findChild(page, "restoreOriginalAnalysisItem").titles), JSON.stringify(titles));
            compare(page.trackImportController.titlesCounted.slice(-1)[0], JSON.stringify(titles));
            findChild(page, "takeBackReanalysisItem").triggered();
            compare(JSON.stringify(page.trackImportController.titlesDropped), JSON.stringify(titles));
        }
    }

    // An import says which playlist it is for by its titles (#324): from
    // the row asked on, and none where two rows read the same.
    function test_anImportNamesItsPlaylistByTitles() {
        const page = makePage(true);
        const list = findChild(page, "playlistList");
        const row = (path, name, depth, folder) => ({path: path, key: path, name: name, depth: depth, folder: folder,
                                                     playlist: !folder, parent: ""});
        list.scanController = createTemporaryObject(rowsComponent, testCase, {playlistTreeRows: [
            row("Odd/Kid", "Odd/Kid", 0, false), row("Odd", "Odd", 0, true), row("Odd/Kid", "Kid", 1, false),
            row("Odd/Same", "Same", 1, false), row("Up/Down", "Up/Down", 0, false)]});
        const asked = () => JSON.stringify(page.trackImportController.titlesAsked);
        list.filesDropped("Odd/Same", testCase.twoFiles, -1);
        compare(asked(), JSON.stringify(["Odd", "Same"]));
        list.filesDropped("Up/Down", testCase.twoFiles, -1);
        compare(asked(), JSON.stringify(["Up/Down"]));
        list.filesDropped("Odd/Kid", testCase.twoFiles, -1);
        compare(asked(), "[]", "two rows: the import looks, and refuses when it cannot tell");
        for (const [index, titles] of [[0, ["Odd/Kid"]], [2, ["Odd", "Kid"]]]) {
            compare(JSON.stringify(page.playlistTitles("Odd/Kid", index)), JSON.stringify(titles));
            page.importFiles(testCase.twoFiles, "Odd/Kid", false, -1, page.playlistTitles("Odd/Kid", index));
            compare(asked(), JSON.stringify(titles));
        }
        page.importFiles(testCase.twoFiles, "New", true, -1);
        compare(asked(), "[]", "one to be made is at the top level");
    }

    // Dropped on the empty part of the list, the files go into a new
    // playlist: its name is asked for, a dropped folder's proposed, and
    // nothing is asked of the controller before OK.
    function test_aDropOnTheEmptyPartAsksForANewPlaylist() {
        const page = makePage(true);
        const list = findChild(page, "playlistList");
        list.filesDroppedForNew(testCase.crate);
        const dialog = findChild(page, "importPlaylistDialog");
        tryCompare(dialog, "opened", true);
        const field = findChild(page, "importPlaylistNameField");
        tryCompare(field, "activeFocus", true);
        compare(field.text, "Crate");
        compare(page.trackImportController.calls.length, 0);
        field.text = "  ";
        compare(dialog.standardButton(Dialog.Ok).enabled, false, "spaces are no name");
        field.text = " Friday Set ";
        keyClick(Qt.Key_Return);
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(page.trackImportController.calls),
                JSON.stringify([["import"].concat(testCase.stick, [testCase.crate, "Friday Set", true, -1])]));
    }

    Component {
        id: entranceComponent
        EntranceAct {}
    }

    // A name typed while the dialog is still coming in is typed on, not
    // selected and typed over (#237).
    function test_aNameTypedDuringTheEntranceStays() {
        const page = makePage(true);
        const dialog = findChild(page, "importPlaylistDialog");
        const field = findChild(page, "importPlaylistNameField");
        dialog.enter = createTemporaryObject(entranceComponent, testCase, {dialog: dialog, act: () => {
            mouseClick(field);
            keyClick(Qt.Key_End);
            keyClick("a");
        }});
        findChild(page, "playlistList").filesDroppedForNew(testCase.crate);
        tryCompare(dialog, "opened", true);
        compare(dialog.enter.actedWhileEntering, true);
        wait(50);
        keyClick("b");
        compare(field.text, "Crateab");
        compare(dialog.footerDefaultButton, dialog.standardButton(Dialog.Ok), "Return is still OK");
        dialog.close();
        tryCompare(dialog, "visible", false);
    }

    // More files for the playlist an import that waits will make: asked
    // of the controller as for that new playlist, which joins the two.
    function test_aDropOnTheImportsOwnNewPlaylistJoinsIt() {
        const page = makePage(true);
        page.trackImportController.stagedPlaylist = "Fresh";
        page.trackImportController.stagedCount = 2;
        page.trackImportController.stagedPlaylistIsNew = true;
        verify(page.newPlaylistNames.indexOf("Fresh") >= 0, "the import's new playlist is listed as new");
        page.importFiles(testCase.twoFiles, "Fresh", false, 3);
        compare(findChild(page, "playlistEditMessage").opened, false);
        compare(JSON.stringify(page.trackImportController.calls),
                JSON.stringify([["import"].concat(testCase.stick, [testCase.twoFiles, "Fresh", true, -1])]));
    }

    // While an offer is prepared a strip under the playlists says how
    // far it is; it opens to the steps and the file in hand, and Cancel
    // there stops the preparing. Idle, it takes no room.
    // An import's Save copies in the background: no modal dialog, the
    // copy in the import panel, with its Cancel, and a moment of "Imported
    // 12 tracks" once it landed whole.
    function test_theBackgroundCopyShowsInThePanel() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const strip = findChild(page, "importProgress");
        compare(strip.visible, false);
        fake.savesInBackground = true;
        compare(findChild(page, "editHost").savesInBackground, true, "the page's Save copies in the background");
        fake.copyTrackCount = 12;
        fake.stagedCount = 12;
        fake.copyText = "Copying track 3 of 12 to USB Stick TESTSTICK";
        fake.copying = true;
        tryCompare(strip, "visible", true);
        compare(findChild(strip, "passiveProgressSummary").text, "Copying track 3 of 12 to USB Stick TESTSTICK");
        compare(strip.steps.length, 0, "no preparing steps for the copy");
        if (!strip.expanded) {
            mouseClick(strip, 20, 8);
        }
        const cancel = findChild(strip, "passiveProgressCancel");
        tryCompare(cancel, "visible", true);
        mouseClick(cancel);
        compare(JSON.stringify(fake.calls.slice(-1)), JSON.stringify([["cancelCopy"]]),
                "Cancel stops the copy, not the preparing");
        fake.copying = false;
        page.showSaved({passive: true, written: 13, total: 13, unit: "changes", verb: "written",
                        cancelled: false, error: ""});
        compare(strip.visible, true, "the end shows for a moment");
        compare(findChild(strip, "passiveProgressSummary").text, "Imported 12 tracks");
        compare(findChild(strip, "passiveProgressCancel").visible, false, "nothing to cancel once it is done");
        compare(toastHost.showing, false, "said in the panel, not on the window's card");
        findChild(page, "copyDoneTimer").interval = 10;
        findChild(page, "copyDoneTimer").restart();
        tryCompare(strip, "visible", false);
    }

    // While a copy writes, an import is still offered: it waits its turn.
    function test_importItemsStayOpenWhileCopying() {
        const page = makePage(true);
        page.trackImportController.copying = true;
        page.openPlaylistMenu("Peak", page);
        tryCompare(findChild(page, "playlistMenu"), "opened", true);
        compare(findChild(page, "renamePlaylistItem").enabled, false, "edits still wait");
        compare(findChild(page, "importTracksItem").enabled, true);
        compare(findChild(page, "importFolderItem").enabled, true);
        findChild(page, "playlistMenu").close();
    }

    // The queue: a row each under the copy, one taken out by its button;
    // with only the queue left the panel says what it waits for.
    function test_theQueueShowsInThePanel() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const strip = findChild(page, "importProgress");
        fake.copyText = "Copying track 3 of 12 to USB Stick TESTSTICK";
        fake.copying = true;
        fake.queue = [{id: 4, name: "Crate", playlist: "Peak"}, {id: 5, name: "a.mp3 and 1 more", playlist: ""}];
        tryCompare(strip, "visible", true);
        if (!strip.expanded) {
            mouseClick(strip, 20, 8);
        }
        tryCompare(strip, "expanded", true);
        compare(JSON.stringify(strip.waiting.map(w => w.text)),
                JSON.stringify(["Crate, into \"Peak\"", "a.mp3 and 1 more"]));
        const heading = findChild(strip, "passiveProgressWaitingHeading");
        tryCompare(heading, "visible", true);
        compare(findChild(strip, "passiveProgressWaitingLine").text, "Crate, into \"Peak\"");
        const drop = findChild(strip, "passiveProgressWaitingDrop_5");
        verify(drop !== null, "each waiting row has its button");
        tryCompare(drop, "visible", true);
        // In the panel's scrolled list, perhaps below its fold: pressed
        // from the keyboard, as it may be.
        drop.forceActiveFocus();
        tryCompare(drop, "activeFocus", true);
        keyClick(Qt.Key_Return);
        compare(JSON.stringify(fake.calls.slice(-1)), JSON.stringify([["dropQueued", 5]]));
        fake.copying = false;
        fake.queue = [{id: 4, name: "Crate", playlist: "Peak"}];
        tryCompare(findChild(strip, "passiveProgressSummary"), "text", "The next import starts after Save: 1 waiting");
        // Held by a result still open, it says so, and its bar has no
        // count to show.
        fake.queueWaitsForResult = true;
        tryCompare(findChild(strip, "passiveProgressSummary"), "text",
                   "The next import starts when the last one's result is closed: 1 waiting");
        compare(strip.total, 0, "nothing counted: the bar shows it waits");
        fake.queueWaitsForResult = false;
        compare(strip.visible, true, "the queue keeps the panel up");
        compare(findChild(strip, "passiveProgressCancel").visible, false, "nothing runs to cancel");
        fake.queue = [];
        tryCompare(strip, "visible", false);
    }

    // A background copy that waits for a file another program has open says
    // so in the panel, and cannot be cancelled while it puts the stick back
    // (#271). The session's own words, as the save's dialog shows them.
    function test_aCopyThatWaitsForAnOpenFileSaysSo() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const strip = findChild(page, "importProgress");
        const session = createTemporaryObject(waitingSessionComponent, testCase);
        strip.writeSession = session;
        fake.copyText = "Copying track 3 of 12 to USB Stick TESTSTICK";
        fake.copying = true;
        tryCompare(strip, "visible", true);
        strip.minimise();
        compare(strip.expanded, false);
        const note = findChild(strip, "passiveProgressNote");
        const cancel = findChild(strip, "passiveProgressCancel");
        compare(note.text, "Do not remove the stick until the copy is done. Edits wait until then.");
        session.writeNotice = "Another program has m.db open.";
        tryCompare(strip, "expanded", true, 5000, "the panel opens to say it");
        compare(note.text, "Another program has m.db open.");
        compare(cancel.visible, true);
        session.waitingToPutBack = true;
        compare(cancel.visible, false, "putting back has to finish");
        session.waitingToPutBack = false;
        session.writeNotice = "";
        compare(note.text, "Do not remove the stick until the copy is done. Edits wait until then.");
        compare(cancel.visible, true);
        fake.copying = false;
    }

    // A queue stopped by a failure or a cancel is started again from the
    // panel.
    function test_aStoppedQueueStartsAgain() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const strip = findChild(page, "importProgress");
        fake.queuePaused = true;
        fake.queue = [{id: 7, name: "Crate", playlist: ""}];
        tryCompare(strip, "visible", true);
        compare(findChild(strip, "passiveProgressSummary").text, "The queue stopped: 1 waiting");
        const resume = findChild(strip, "passiveProgressAction_resumeQueue");
        verify(resume !== null, "Start again is offered");
        compare(resume.text, "Start again");
        mouseClick(resume);
        compare(JSON.stringify(fake.calls.slice(-1)), JSON.stringify([["resumeQueue"]]));
        fake.queuePaused = false;
        tryVerify(() => strip.actions.length === 0, 5000, "nothing to start once it runs");
    }

    // While the tracks are analysed, Import now copies them to the stick
    // and saves them once the analysis is done; the note then counts the
    // tracks on the stick instead of saying nothing is written.
    function test_importNowCopiesWhileAnalysing() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const strip = findChild(page, "importProgress");
        fake.busy = true;
        fake.progressStep = "analysis";
        tryCompare(strip, "visible", true);
        compare(findChild(strip, "passiveProgressAction_importNow"), null, "not before the files are planned");
        fake.importNowCount = 3;
        fake.canImportNow = true;
        tryVerify(() => findChild(strip, "passiveProgressAction_importNow") !== null, 5000, "Import now is offered");
        const importNow = findChild(strip, "passiveProgressAction_importNow");
        compare(importNow.text, "Import 3 tracks");
        mouseClick(importNow);
        compare(JSON.stringify(fake.calls.slice(-1)), JSON.stringify([["importNow"]]));
        fake.importNowCount = 1;
        tryVerify(() => findChild(strip, "passiveProgressAction_importNow").text === "Import 1 track", 5000,
                  "one track in the singular");
        fake.importNowCount = 3;
        fake.canImportNow = false;
        fake.copyingAhead = true;
        fake.aheadTotal = 3;
        fake.aheadOnStick = 1;
        tryVerify(() => strip.actions.length === 0, 5000, "offered once");
        const note = findChild(strip, "passiveProgressNote");
        compare(note.text, "1 of 3 tracks copied to the stick. They are saved as soon as the analysis is done. "
                           + "Do not remove the stick until then.");
        verify(note.text.indexOf("\u2014") < 0 && note.text.indexOf("--") < 0, "no dashes on screen");
        fake.aheadTotal = 1;
        fake.aheadOnStick = 0;
        compare(note.text, "0 of 1 track copied to the stick. It is saved as soon as the analysis is done. "
                           + "Do not remove the stick until then.");
        fake.aheadTotal = 3;
        fake.aheadOnStick = 3;
        compare(note.text.indexOf("3 of 3"), 0);
        // A Save pressed during the analysis is answered on screen.
        fake.aheadOnStick = 1;
        fake.aheadSaveAsked = true;
        compare(note.text, "1 of 3 tracks copied to the stick. You pressed Save: it runs as soon as the analysis "
                           + "is done, with these tracks. Do not remove the stick until then.");
        verify(note.text.indexOf("\u2014") < 0 && note.text.indexOf("--") < 0, "no dashes on screen");
        fake.aheadTotal = 1;
        fake.aheadOnStick = 0;
        compare(note.text, "0 of 1 track copied to the stick. You pressed Save: it runs as soon as the analysis "
                           + "is done, with this track. Do not remove the stick until then.");
        fake.aheadSaveAsked = false;
        fake.aheadTotal = 3;
        fake.aheadOnStick = 3;
        // Cancel stops the analysis and its copy alike.
        mouseClick(findChild(strip, "passiveProgressCancel"));
        compare(JSON.stringify(fake.calls.slice(-1)), JSON.stringify([["cancel"]]));
        // Analysed: the copy is written out before its save. The progress
        // stays, and Cancel with it.
        fake.busy = false;
        fake.progressStep = "";
        wait(50);
        verify(strip.visible, "the progress stays while the copied tracks are written out");
        compare(findChild(strip, "passiveProgressNote").text,
                "3 of 3 tracks copied to the stick. They are saved in a moment. Do not remove the stick until then.");
        compare(strip.summary, "Import: saving the tracks copied to the stick");
        compare(strip.steps.length, 0);
        const cancelWhileEnding = findChild(strip, "passiveProgressCancel");
        verify(cancelWhileEnding !== null && cancelWhileEnding.visible, "Cancel is offered while they are written out");
        mouseClick(cancelWhileEnding);
        compare(JSON.stringify(fake.calls.slice(-1)), JSON.stringify([["cancel"]]));
        fake.copyingAhead = false;
        fake.busy = false;
        fake.progressStep = "";
        fake.importNowCount = 0;
        fake.aheadTotal = 0;
        fake.aheadOnStick = 0;
    }

    // A queue stopped by a failure or a cancel keeps Start again, never
    // Import now, as its action.
    function test_aStoppedQueueOffersNoImportNow() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const strip = findChild(page, "importProgress");
        fake.queuePaused = true;
        fake.canImportNow = true;
        fake.importNowCount = 2;
        fake.queue = [{id: 8, name: "Import 2 more tracks", playlist: ""}];
        tryCompare(strip, "visible", true);
        compare(strip.actions.map(a => a.key).join("|"), "resumeQueue");
        fake.queuePaused = false;
        fake.canImportNow = false;
        fake.importNowCount = 0;
        fake.queue = [];
    }

    // A background copy that fell short (failed, cancelled, the stick
    // pulled) or landed with notes ends in the summary dialog: the panel
    // never says "Imported N" for it.
    function test_aCopyThatFellShortOrHasNotesSaysNoCount() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const summaries = [
            {passive: true, written: 4, total: 13, unit: "changes", verb: "written", cancelled: false,
             error: "USB Stick TESTSTICK was removed while Seabass wrote to it."},
            {passive: true, written: 4, total: 13, unit: "changes", verb: "written", cancelled: true, error: ""},
            {passive: true, written: 13, total: 13, unit: "changes", verb: "written", cancelled: false, error: "",
             notes: "One imported track went onto the stick without its analysis: its file was changed on the "
                    + "computer after it was analysed."}];
        for (const summary of summaries) {
            fake.copyTrackCount = 12;
            fake.stagedCount = 12;
            fake.copying = true;
            fake.copying = false;
            page.showSaved(summary);
            compare(page.copyDoneText, "", JSON.stringify(summary));
        }
    }

    // An import and new analyses copied in one save: the end counts both.
    function test_aMixedCopyCountsBothKinds() {
        const page = makePage(true);
        const fake = page.trackImportController;
        fake.copyTrackCount = 5;
        fake.copyAnalysisCount = 2;
        fake.stagedCount = 3;
        fake.copying = true;
        fake.copying = false;
        page.showSaved({passive: true, written: 9, total: 9, unit: "changes", verb: "written",
                        cancelled: false, error: ""});
        compare(page.copyDoneText, "Imported 3 tracks and wrote the new analyses of 2 tracks");
    }

    // Only tracks the stick already has, put on a playlist: none is a new
    // analysis, so the end says they were imported.
    function test_aCopyOfTracksTheStickHasSaysImported() {
        const page = makePage(true);
        const fake = page.trackImportController;
        fake.copyTrackCount = 2;
        fake.copyAnalysisCount = 0;
        fake.stagedCount = 0;
        fake.copying = true;
        fake.copying = false;
        page.showSaved({passive: true, written: 4, total: 4, unit: "changes", verb: "written",
                        cancelled: false, error: ""});
        compare(page.copyDoneText, "Imported 2 tracks");
    }

    // While the tracks are copied the session takes no edit: the items that
    // would stage one are greyed out, and each edit menu says why.
    function test_editItemsAreGreyedOutWhileCopying() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const names = ["renamePlaylistItem", "deletePlaylistItem", "removeFromPlaylistItem",
                       "keepPositionItem", "addToLastPlaylistItem", "dontImportItem"];
        for (const name of names) {
            compare(findChild(page, name).enabled, true, name + " before");
        }
        const refusal = "Not changed: Seabass is copying tracks to USB Stick TESTSTICK and writes one change at a time. "
            + "Try again when the copy is done, or cancel the copy.";
        fake.copyRefusal = refusal;
        fake.copying = true;
        for (const name of names) {
            compare(findChild(page, name).enabled, false, name + " while copying");
        }
        // A track's details write nothing: they open while it copies.
        const trackMenu = findChild(page, "trackMenu");
        page.openTrackMenu({sourceId: "1", title: "A Track", filePath: "/nonexistent/a.mp3", streamingSource: "",
                            playlistNames: [], unreadable: false, recording: false}, page);
        tryCompare(trackMenu, "opened", true);
        compare(findChild(page, "trackDetailsItem").enabled, true, "Track Details while copying");
        trackMenu.close();
        tryCompare(trackMenu, "visible", false);
        const menu = findChild(page, "playlistMenu");
        const note = findChild(menu, "copyingNote");
        verify(note !== null, "the menu says why");
        // The imports of the same menu take files meanwhile: the note says
        // so after the refusal, not only "try again".
        compare(note.contentItem.text, refusal + " Import tracks and Import a folder still take files: they wait in "
            + "the import panel and start after the copy.");
        const trackNote = findChild(findChild(page, "allTracksMenu"), "copyingNote");
        verify(trackNote !== null, "All tracks' menu says why too");
        compare(trackNote.contentItem.text, refusal, "a menu without imports says only why");
        fake.copying = false;
        fake.copyRefusal = "";
        for (const name of names) {
            compare(findChild(page, name).enabled, true, name + " after");
        }
    }

    function test_theProgressStripShowsThePreparing() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const strip = findChild(page, "importProgress");
        const list = findChild(page, "playlistList");
        compare(strip.visible, false);
        const fullHeight = list.height;
        fake.progressStep = "files";
        fake.progressDone = 11;
        fake.progressTotal = 40;
        fake.progressFile = "b two.wav";
        fake.progressFiles = ["b two.wav"];
        fake.progressFraction = 0.2;
        fake.progressPlanned = true;
        fake.busy = true;
        tryCompare(strip, "visible", true);
        compare(findChild(strip, "passiveProgressSummary").text, "Import: reading file 12 of 40");
        const bar = findChild(strip, "passiveProgressBar");
        compare(bar.indeterminate, false);
        // The whole run's bar, not the step's count.
        fuzzyCompare(bar.value, 0.2, 0.0001);
        // It starts as the panel (test_aRunStartsProminent): the strip.
        compare(strip.expanded, true);
        mouseClick(findChild(strip, "passiveProgressMinimise"));
        compare(strip.expanded, false);
        tryVerify(() => list.height < fullHeight, 1000, "the list makes room for the strip");
        compare(findChild(strip, "passiveProgressCancel").visible, false);
        compare(findChild(strip, "passiveProgressDetail").visible, false);
        const closedHeight = strip.height;
        mouseClick(strip, 20, 8);
        compare(strip.expanded, true);
        // Open, it names the file in hand and counts the step.
        compare(strip.activity.join("|"), "Reading b two.wav");
        compare(findChild(strip, "passiveProgressDetail").visible, false);
        compare(strip.steps.map(s => s.count).join("|"), "|11 of 40 done||");
        compare(findChild(strip, "passiveProgressNote").text, "Nothing is written until you save.");
        tryVerify(() => strip.height > closedHeight * 4, 1000, "the open panel takes room to read");
        verify(waitForPolish(page.Window.window), "the open panel is laid out");
        const sidebar = findChild(page, "playlistSidebar");
        verify(strip.width > sidebar.width + 100, "open, it is wider than the sidebar: " + strip.width);
        compare(strip.steps.map(s => s.state).join(" "), "done now later later");
        waitForRendering(page);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(page).save(screenshotDir + "/browse_import_progress.png");
        }
        const cancel = findChild(strip, "passiveProgressCancel");
        compare(cancel.visible, true);
        mouseClick(cancel);
        compare(JSON.stringify(fake.calls), JSON.stringify([["cancel"]]));
        fake.progressStep = "check";
        fake.progressTotal = 0;
        fake.progressFraction = 0.3;
        compare(bar.indeterminate, false);
        fuzzyCompare(bar.value, 0.3, 0.0001);
        compare(findChild(strip, "passiveProgressSummary").text, "Import: checking against the stick");
        // The analysis, the last step, counts its tracks.
        fake.progressStep = "analysis";
        fake.progressDone = 2;
        fake.progressTotal = 5;
        fake.progressFile = "c three.wav";
        fake.progressFiles = ["d four.wav", "e five.wav"];
        compare(findChild(strip, "passiveProgressSummary").text, "Import: analysing track 3 of 5");
        // A screen reader hears what runs, as a button that opens the steps.
        compare(strip.Accessible.role, Accessible.Button);
        compare(strip.Accessible.name, "Import: analysing track 3 of 5");
        // Two are analysed at once: both named, and the one last done.
        compare(strip.activity.join("|"), "Analysing d four.wav|Analysing e five.wav");
        compare(findChild(strip, "passiveProgressDetail").text, "Last done: c three.wav");
        compare(findChild(strip, "passiveProgressDetail").visible, true);
        compare(strip.steps.map(s => s.state).join(" "), "done done done now");
        // The step done keeps its count.
        compare(strip.steps.map(s => s.count).join("|"), "|40 of 40 done||2 of 5 done");
        compare(bar.indeterminate, false);
        fake.busy = false;
        tryCompare(strip, "visible", false);
        compare(strip.expanded, false);
        verify(waitForPolish(page.Window.window), "the closed strip is laid out");
        compare(strip.width, findChild(page, "playlistSidebar").width);
        tryCompare(list, "height", fullHeight);
    }

    // Import now: the result opens while the tracks copied ahead are
    // saved. It does not send the person to Save, neither while that save
    // writes nor once it has ended; a copy taken off again waits for Save.
    function test_theResultOfAnImportNowSaysNoSaveIsNeeded() {
        const page = makePage(true);
        const fake = page.trackImportController;
        fake.lastResult = {staged: 2, megabytes: 10.5, playlist: "", note: "", notImported: [], possibleDuplicates: 0};
        fake.stagedCount = 2;
        // As the controller has it: the result opens, then the flush
        // starts, which counts as waiting for an answer too.
        fake.copyingAhead = true;
        fake.resultReady();
        fake.aheadFlushing = true;
        fake.aheadAwaitingAnswer = true;
        const dialog = findChild(page, "importResultDialog");
        tryCompare(dialog, "opened", true);
        const savePress = "Save copies them";
        verify(dialog.detailText.indexOf(savePress) < 0, dialog.detailText);
        verify(dialog.detailText.indexOf("They are being copied to the stick (11 MB) and saved to every library on it, "
                                         + "with no Save to press") === 0, dialog.detailText);
        // The flush is done and the save writes.
        fake.aheadSaving = true;
        fake.copyingAhead = false;
        fake.aheadFlushing = false;
        fake.aheadAwaitingAnswer = false;
        verify(dialog.detailText.indexOf(savePress) < 0, dialog.detailText);
        verify(dialog.detailText.indexOf("with no Save to press") > 0, dialog.detailText);
        // Saved: told as done.
        fake.stagedCount = 0;
        fake.aheadSaving = false;
        verify(dialog.detailText.indexOf("They are copied to the stick (11 MB) and listed in every library on it.")
               === 0, dialog.detailText);
        verify(dialog.detailText.indexOf("\u2014") < 0 && dialog.detailText.indexOf("--") < 0, "no dashes on screen");
        dialog.close();
        tryCompare(dialog, "opened", false);
        // A copy taken off again before its save: the tracks wait for Save.
        fake.stagedCount = 2;
        fake.copyingAhead = true;
        fake.resultReady();
        tryCompare(dialog, "opened", true);
        fake.copyingAhead = false;
        verify(dialog.detailText.indexOf(savePress) === 0, dialog.detailText);
        dialog.close();
        tryCompare(dialog, "opened", false);
        // Without a copy ahead, as before.
        fake.resultReady();
        tryCompare(dialog, "opened", true);
        verify(dialog.detailText.indexOf(savePress) === 0, dialog.detailText);
        dialog.close();
    }

    // Music taken from the stick itself (#494): nothing is said to be copied
    // that is not.
    function test_theResultOfFilesOnTheStickAlready() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const dialog = findChild(page, "importResultDialog");
        const says = (staged, inPlace) => {
            fake.lastResult = {staged: staged, inPlace: inPlace, megabytes: staged === inPlace ? 0 : 10.5, playlist: "", note: "",
                               notImported: [], possibleDuplicates: 0};
            fake.stagedCount = staged;
            fake.resultReady();
            tryCompare(dialog, "opened", true);
            const text = dialog.detailText;
            dialog.close();
            tryCompare(dialog, "opened", false);
            return text;
        };
        let text = says(3, 3);
        verify(text.indexOf("Their files are on the stick already and stay where they are: nothing is copied. Save lists "
                            + "them in every library on the stick. ") === 0, text);
        text = says(1, 1);
        verify(text.indexOf("Its file is on the stick already and stays where it is: nothing is copied. ") === 0, text);
        text = says(3, 2);
        verify(text.indexOf("Save copies them to the stick (11 MB) and lists them in every library on it. 2 of them are on the "
                            + "stick already and are not copied. ") === 0, text);
        text = says(3, 0);
        verify(text.indexOf("already") < 0, text);
    }

    // The footer's buttons stay inside the dialog's padding with every
    // optional one shown: "Discard import" stuck out past the right edge
    // once "Analyse again" and the duplicates button sat before it.
    function test_theResultButtonsStayInsideTheDialog() {
        const page = makePage(true);
        const fake = page.trackImportController;
        fake.lastResult = {staged: 3, megabytes: 41.2, playlist: "Peak", playlistIsNew: false, note: "",
                           notImported: [],
                           unanalysedTracks: [{name: "a.flac", why: "no beat could be found", againMayHelp: true}],
                           possibleDuplicates: 1};
        fake.stagedCount = 3;
        fake.resultReady();
        const dialog = findChild(page, "importResultDialog");
        tryCompare(dialog, "opened", true);
        tryVerify(() => dialog.opacity === 1 && dialog.scale === 1);
        for (const name of ["importAnalyseAgainButton", "importDuplicatesButton", "importTakeBackButton",
                            "importResultOkButton"]) {
            compare(findChild(page, name).visible, true, name);
        }
        for (const name of ["importAnalyseAgainButton", "importDuplicatesButton", "importTakeBackButton",
                            "importResultOkButton"]) {
            const button = findChild(page, name);
            const frame = dialog.background;
            const right = () => button.mapToItem(null, button.width, 0).x;
            const limit = () => frame.mapToItem(null, frame.width, 0).x - dialog.rightPadding;
            tryVerify(() => right() <= limit() + 0.5 && button.mapToItem(null, 0, 0).x >= frame.mapToItem(null, 0, 0).x,
                      2000, name + ": right edge " + right() + ", limit " + limit());
        }
    }

    // What the import came to: how many wait for Save, every file left
    // out with its reason, the possible duplicates on request, and the
    // whole batch taken back.
    function test_theResultNamesWhatWaitsAndWhatWasLeftOut() {
        const page = makePage(true);
        const fake = page.trackImportController;
        fake.lastResult = {staged: 3, megabytes: 41.2, playlist: "Peak", playlistIsNew: false, note: "",
                           notImported: [{name: "notes.txt", why: "is not a format every library on this stick lists"},
                                         {name: "old.mp3", why: "may be the track the stick has as Contents/A/old.mp3"}],
                           possibleDuplicates: 1};
        fake.stagedCount = 3;
        fake.stagedPlaylist = "Peak";
        fake.resultReady();
        const dialog = findChild(page, "importResultDialog");
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "3 tracks ready to import into \"Peak\".");
        verify(dialog.detailText.indexOf("42 MB") > 0, dialog.detailText);
        verify(dialog.detailText.indexOf("no beat grid or waveform yet") > 0, dialog.detailText);
        verify(dialog.detailText.indexOf("copied ahead") < 0, dialog.detailText);
        // Import now: the copy waits for the answer, and the stick with it.
        fake.aheadTotal = 2;
        fake.aheadAwaitingAnswer = true;
        verify(dialog.detailText.indexOf("They are copied ahead to the stick (42 MB). Saved once you answer about "
                                         + "the possible duplicates.") === 0, dialog.detailText);
        verify(dialog.detailText.indexOf("The 2 tracks copied ahead are on the stick and wait for this answer: "
                                         + "they are saved when you close this") > 0, dialog.detailText);
        // One track: said as one.
        fake.aheadTotal = 1;
        verify(dialog.detailText.indexOf("The track copied ahead is on the stick and waits for this answer: "
                                         + "it is saved when you close this") > 0, dialog.detailText);
        verify(dialog.detailText.indexOf("other tasks cannot write to the stick") > 0, dialog.detailText);
        verify(dialog.detailText.indexOf("\u2014") < 0 && dialog.detailText.indexOf("--") < 0, "no dashes on screen");
        fake.aheadAwaitingAnswer = false;
        fake.aheadTotal = 0;
        // The files left out are counted; which ones, on request.
        const lines = findChild(page, "importNotImportedList");
        const scroll = findChild(page, "importNotImportedScroll");
        compare(findChild(page, "importNotImportedHeading").visible, true);
        compare(findChild(page, "importNotImportedHeading").text, "2 files left out.");
        compare(scroll.visible, false);
        // The dialog comes in with a movement: the click waits for it.
        const toggle = findChild(page, "importNotImportedToggle");
        tryVerify(() => dialog.opacity === 1 && dialog.scale === 1);
        waitForRendering(page);
        mouseClick(toggle);
        tryCompare(scroll, "visible", true);
        compare(lines.count, 2);
        compare(findChild(page, "importDuplicatesButton").visible, true);
        compare(findChild(page, "importTakeBackButton").visible, true);
        compare(findChild(page, "importTakeBackButton").text, "Discard import", "says what it drops");
        waitForRendering(page);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(page).save(screenshotDir + "/browse_import_result.png");
        }
        // The playlist's menu takes the batch back as well.
        findChild(page, "importTakeBackButton").clicked();
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(fake.calls), JSON.stringify([["drop"]]));
        compare(fake.resultsClosed, 1, "a closed result lets the queue go on");

        fake.resultReady();
        tryCompare(dialog, "opened", true);
        findChild(page, "importDuplicatesButton").clicked();
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(fake.calls), JSON.stringify([["drop"], ["duplicates"]]));

        // Experimental switched off while the import ran: the import of the
        // possible duplicates is not offered, as it would be refused.
        realAppSettings.experimentalFeaturesEnabled = false;
        fake.resultReady();
        tryCompare(dialog, "opened", true);
        compare(findChild(page, "importDuplicatesButton").visible, false);
        compare(findChild(page, "importTakeBackButton").visible, true);
        dialog.close();
        tryCompare(dialog, "visible", false);
        realAppSettings.experimentalFeaturesEnabled = true;

        // Tracks the stick already has, on their way into the playlist:
        // said beside the new ones, and alone when there are no new ones.
        fake.lastResult = {staged: 1, addedToPlaylist: 2, analysed: 1, withGrid: 1, followedGrids: ["live.flac"],
                           megabytes: 3, playlist: "Peak",
                           playlistIsNew: false, note: "",
                           notImported: [], possibleDuplicates: 0};
        fake.resultReady();
        tryCompare(dialog, "opened", true);
        verify(dialog.detailText.indexOf("2 more are on the stick already") > 0, dialog.detailText);
        verify(dialog.detailText.indexOf("each has a beat grid and waveforms") > 0, dialog.detailText);
        // Counted, not named: a playlist of hundreds has dozens of them.
        verify(dialog.detailText.indexOf("The tempo of 1 of them moves") > 0, dialog.detailText);
        verify(dialog.detailText.indexOf("live.flac") < 0, dialog.detailText);
        dialog.close();
        tryCompare(dialog, "visible", false);
        fake.lastResult = {staged: 0, addedToPlaylist: 2, megabytes: 0, playlist: "Peak", playlistIsNew: false, note: "",
                           notImported: [], possibleDuplicates: 0};
        fake.resultReady();
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "2 tracks of the stick ready to go into \"Peak\".");
        compare(findChild(page, "importTakeBackButton").visible, true);
        dialog.close();
        tryCompare(dialog, "visible", false);

        // Nothing staged: said, with no Take back.
        fake.lastResult = {staged: 0, megabytes: 0, playlist: "", playlistIsNew: false, note: "",
                           notImported: [{name: "notes.txt", why: "is not a format every library on this stick lists"}],
                           possibleDuplicates: 0};
        fake.resultReady();
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "None of these files can be imported.");
        compare(findChild(page, "importTakeBackButton").visible, false);
        compare(findChild(page, "importDuplicatesButton").visible, false);
        dialog.close();
        tryCompare(dialog, "visible", false);

        // The same folder offered again: every file is on the stick, which
        // is not "cannot be imported", and no warning.
        fake.lastResult = {staged: 0, megabytes: 0, playlist: "Peak", playlistIsNew: false, note: "",
                           notImported: [{name: "a.wav", why: "it is in \"Peak\" already", onStick: true},
                                         {name: "b.wav", why: "it is in \"Peak\" already", onStick: true}],
                           possibleDuplicates: 0};
        fake.resultReady();
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "Nothing to import: 2 files on the stick already.");
        compare(dialog.severity, SeabassDialog.Info);
        dialog.close();
        tryCompare(dialog, "visible", false);

        // The folder also held something that is no track.
        fake.lastResult = {staged: 0, megabytes: 0, playlist: "Peak", playlistIsNew: false, note: "",
                           notImported: [{name: "a.wav", why: "it is in \"Peak\" already", onStick: true},
                                         {name: "notes.txt", why: "is not a format every library on this stick lists"}],
                           possibleDuplicates: 0};
        fake.resultReady();
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "1 file on the stick already. 1 other file not imported.");
        compare(dialog.severity, SeabassDialog.Warning);
        dialog.close();
    }

    // A refusal from the controller is shown.
    readonly property real mib: 1024 * 1024

    // Not every track fits (#359): asked before anything is staged, with
    // sizes that add up. Import nothing is the default, and what Escape
    // and Free Up Space do.
    function test_notEverythingFitsIsAskedFirst() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const question = findChild(page, "importNoRoomDialog");
        verify(question !== null, "there is a question");
        const nothing = findChild(page, "importNoRoomNothingButton");
        const whatFits = findChild(page, "importNoRoomWhatFitsButton");
        const freeUp = findChild(page, "importNoRoomFreeUpButton");
        const freeUpSpy = createTemporaryObject(spyComponent, testCase,
                                                {target: page, signalName: "freeUpSpaceRequested"});
        fake.noRoom = {fit: 30, left: 12, needBytes: 1.4 * 1024 * mib, roomLeftBytes: 300 * mib,
                       reserveBytes: 40 * mib, anythingFits: true};
        const ask = () => {
            fake.calls = [];
            fake.noRoomAsked();
            tryCompare(question, "opened", true);
            // The step `opened` queues gives the default the focus; a key
            // sent before it goes nowhere.
            tryCompare(question, "focusSettled", true);
            tryCompare(nothing, "activeFocus", true, 5000, "the default has the focus");
        };
        ask();
        compare(question.headline, "Not everything fits on TESTSTICK.");
        verify(question.detailText.indexOf("30 of 42 tracks fit. The other 12 need 1.4 GiB, and the stick has "
                                           + "300.0 MiB left after the ones that fit.") === 0, question.detailText);
        verify(question.detailText.indexOf("keeps 40.0 MiB free") > 0, question.detailText);
        verify(question.detailText.indexOf("\u2014") < 0 && question.detailText.indexOf("--") < 0,
               "no dashes on screen");
        compare(question.footerDefaultButton, nothing, "Import nothing is the default");
        compare(whatFits.visible, true);
        compare(freeUp.visible, true);
        // Footer buttons in sentence case, as everywhere in Seabass.
        compare(nothing.text, "Import nothing");
        compare(whatFits.text, "Import what fits");
        compare(freeUp.text, "Free up space");
        verify(question.detailText.indexOf("Free up space shows") > 0, question.detailText);
        compare(fake.calls.length, 0, "nothing before the answer");

        keyClick(Qt.Key_Escape);
        tryCompare(question, "visible", false);
        compare(JSON.stringify(fake.calls), JSON.stringify([["importNothing"]]), "Escape imports nothing");

        ask();
        keyClick(Qt.Key_Return);
        tryCompare(question, "visible", false);
        compare(JSON.stringify(fake.calls), JSON.stringify([["importNothing"]]), "Return takes the default");

        ask();
        whatFits.clicked();
        tryCompare(question, "visible", false);
        compare(JSON.stringify(fake.calls), JSON.stringify([["importWhatFits"]]));

        ask();
        freeUp.clicked();
        tryCompare(question, "visible", false);
        compare(freeUpSpy.count, 1, "the Free Up Space page");
        compare(JSON.stringify(fake.calls), JSON.stringify([["importNothing"]]));
    }

    // Nothing fits at all: no Import what fits.
    function test_nothingFitsOffersNoSecondChoice() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const question = findChild(page, "importNoRoomDialog");
        fake.noRoom = {fit: 0, left: 3, needBytes: 3 * mib, roomLeftBytes: 500 * 1024, reserveBytes: 40 * mib,
                       anythingFits: false};
        fake.calls = [];
        fake.noRoomAsked();
        tryCompare(question, "opened", true);
        compare(question.headline, "None of the tracks fit on TESTSTICK.");
        verify(question.detailText.indexOf("The 3 tracks need 3.0 MiB, and the stick has 500.0 KiB free.") === 0,
               question.detailText);
        verify(question.detailText.indexOf("Import what fits") < 0, question.detailText);
        compare(findChild(page, "importNoRoomWhatFitsButton").visible, false);
        // The step `opened` queues gives the default the focus; a key sent
        // before it goes nowhere (seen on the Mac, where it is slower).
        tryCompare(question, "focusSettled", true);
        tryCompare(findChild(page, "importNoRoomNothingButton"), "activeFocus", true, 5000,
                   "the default has the focus");
        keyClick(Qt.Key_Return);
        tryCompare(question, "visible", false);
        compare(JSON.stringify(fake.calls), JSON.stringify([["importNothing"]]));
    }

    // No new track fits, but some are on the stick already: Import what
    // fits adds those to the playlist, and the text says just that.
    function test_onlyTracksOnTheStickFit() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const question = findChild(page, "importNoRoomDialog");
        fake.noRoom = {fit: 0, onStick: 2, left: 1, needBytes: 3 * mib, roomLeftBytes: 500 * 1024,
                       reserveBytes: 40 * mib, anythingFits: true};
        fake.calls = [];
        fake.noRoomAsked();
        tryCompare(question, "opened", true);
        compare(question.headline, "Not everything fits on TESTSTICK.");
        verify(question.detailText.indexOf("1 track does not fit. It needs 3.0 MiB, and the stick has 500.0 KiB "
                                           + "free. 2 tracks are on the stick already.") === 0, question.detailText);
        verify(question.detailText.indexOf("Import what fits adds the tracks on the stick already to the playlist "
                                           + "and imports nothing else.") > 0, question.detailText);
        verify(question.detailText.indexOf("imports the tracks that fit") < 0, question.detailText);
        verify(question.detailText.indexOf("does not fit on") < 0, question.detailText);
        const whatFits = findChild(page, "importNoRoomWhatFitsButton");
        compare(whatFits.visible, true);
        whatFits.clicked();
        tryCompare(question, "visible", false);
        compare(JSON.stringify(fake.calls), JSON.stringify([["importWhatFits"]]));
    }

    // Imported what fits: the result says, with sizes, what did not fit.
    function test_theResultSaysWhatDidNotFit() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const freeUpSpy = createTemporaryObject(spyComponent, testCase,
                                                {target: page, signalName: "freeUpSpaceRequested"});
        fake.lastResult = {staged: 30, megabytes: 300, playlist: "Peak", playlistIsNew: false, note: "",
                           notImported: [{name: "a.wav", why: "does not fit", noRoom: true, needBytes: 100 * mib},
                                         {name: "b.wav", why: "does not fit", noRoom: true, needBytes: 100 * mib}],
                           noRoom: {fit: 30, left: 2, needBytes: 200 * mib, roomLeftBytes: 10 * mib,
                                    reserveBytes: 40 * mib}};
        fake.stagedCount = 30;
        fake.resultReady();
        const dialog = findChild(page, "importResultDialog");
        tryCompare(dialog, "opened", true);
        const said = findChild(page, "importNoRoomText");
        compare(said.visible, true);
        compare(said.text, "2 tracks did not fit on the stick. They need 200.0 MiB, and the stick has 10.0 MiB left.");
        const freeUp = findChild(page, "importFreeUpSpaceButton");
        compare(freeUp.visible, true);
        compare(freeUp.text, "Free up space");
        freeUp.clicked();
        tryCompare(dialog, "visible", false);
        compare(freeUpSpy.count, 1);

        // Everything fitted: nothing said of room.
        fake.lastResult = {staged: 3, megabytes: 30, playlist: "Peak", playlistIsNew: false, note: "",
                           notImported: [], noRoom: {}};
        fake.resultReady();
        tryCompare(dialog, "opened", true);
        compare(findChild(page, "importNoRoomText").visible, false);
    }

    function test_aRefusalIsShown() {
        const page = makePage(true);
        page.trackImportController.errorMessage = "This stick has no library to import tracks into.";
        const message = findChild(page, "playlistEditMessage");
        tryCompare(message, "opened", true);
        compare(message.headline, "This stick has no library to import tracks into.");
        message.close();
    }

    // The playlist an import waits for offers to take it back in its menu.
    function test_thePlaylistMenuTakesTheImportBack() {
        const page = makePage(true);
        page.trackImportController.stagedPlaylist = "Peak";
        page.trackImportController.stagedCount = 2;
        page.trackImportController.pendingRevision++;
        page.openPlaylistMenu("Peak", page);
        const menu = findChild(page, "playlistMenu");
        tryCompare(menu, "opened", true);
        const item = findChild(page, "takeBackImportItem");
        compare(item.visible, true);
        compare(item.text, "Don't import the 2 tracks");
        item.triggered();
        compare(JSON.stringify(page.trackImportController.calls), JSON.stringify([["drop"]]));
        menu.close();
    }

    // Analyse again: offered beside the import for a playlist on the stick,
    // not for one the save is still to make, and not while something runs.
    function test_thePlaylistMenuAnalysesAgain() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const menu = findChild(page, "playlistMenu");
        page.openPlaylistMenu("Peak", page);
        tryCompare(menu, "opened", true);
        const item = findChild(page, "playlistAnalyseAgainItem");
        compare(item.visible, true);
        compare(item.enabled, true);
        compare(item.text, "Analyse again");
        compare(findChild(page, "takeBackReanalysisItem").visible, false);
        item.triggered();
        compare(JSON.stringify(fake.calls), JSON.stringify([["analyseAgain"].concat(testCase.stick, ["Peak"])]));
        menu.close();
        tryCompare(menu, "visible", false);
        // While an import or an analysis runs it waits.
        fake.busy = true;
        page.openPlaylistMenu("Peak", page);
        tryCompare(menu, "opened", true);
        compare(item.visible, true);
        compare(item.enabled, false);
        menu.close();
        tryCompare(menu, "visible", false);
        fake.busy = false;
        // A playlist the save is still to make has no tracks on the stick.
        const edits = createTemporaryObject(fakePlaylistEditComponent, testCase);
        edits.newPlaylists = ["Fresh"];
        page.playlistEditController = edits;
        page.openPlaylistMenu("Fresh", page);
        tryCompare(menu, "opened", true);
        compare(item.visible, false);
        compare(findChild(page, "importTracksItem").visible, false);
        menu.close();
        tryCompare(menu, "visible", false);
        page.openPlaylistMenu("Peak", page);
        tryCompare(menu, "opened", true);
        compare(item.visible, true);
        menu.close();
    }

    // "All tracks" has its own menu: Analyse again for the whole library
    // (an empty playlist, as the controller takes it), and the taking back
    // of what waits. Not offered with Experimental off.
    function test_allTracksMenuAnalysesTheWholeLibraryAgain() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const list = findChild(page, "playlistList");
        list.fixedRowContextRequested("all", page);
        const menu = findChild(page, "allTracksMenu");
        tryCompare(menu, "opened", true);
        const item = findChild(page, "allTracksAnalyseAgainItem");
        compare(item.visible, true);
        compare(item.enabled, true);
        compare(item.text, "Analyse again");
        compare(findChild(page, "allTracksTakeBackReanalysisItem").visible, false);
        // Triggered, it asks first; accepting runs the whole library's.
        item.triggered();
        const dialog = findChild(page, "allTracksAnalyseAgainDialog");
        tryCompare(dialog, "opened", true);
        dialog.standardButton(Dialog.Ok).clicked();
        tryCompare(dialog, "opened", false);
        compare(JSON.stringify(fake.calls), JSON.stringify([["analyseAgain"].concat(testCase.stick, [""])]));
        menu.close();
        tryCompare(menu, "visible", false);
        // While something runs it waits.
        fake.busy = true;
        list.fixedRowContextRequested("all", page);
        tryCompare(menu, "opened", true);
        compare(item.enabled, false);
        menu.close();
        tryCompare(menu, "visible", false);
        fake.busy = false;
        // The take-back, when the whole library's tracks wait.
        fake.reanalysed = {"": 4};
        fake.pendingRevision++;
        list.fixedRowContextRequested("all", page);
        tryCompare(menu, "opened", true);
        const back = findChild(page, "allTracksTakeBackReanalysisItem");
        compare(back.visible, true);
        compare(back.text, "Don't analyse the 4 tracks again");
        back.triggered();
        const lastCall = JSON.stringify(fake.calls.slice(-1));
        const expected = JSON.stringify([["dropReanalysis", ""]]);
        compare(lastCall, expected);
        menu.close();
        tryCompare(menu, "visible", false);
        // Experimental off: no entry.
        const offPage = makePage(false);
        offPage.trackImportController.reanalysed = {"": 4};
        offPage.trackImportController.pendingRevision++;
        findChild(offPage, "playlistList").fixedRowContextRequested("all", offPage);
        const offMenu = findChild(offPage, "allTracksMenu");
        tryCompare(offMenu, "opened", true);
        compare(findChild(offPage, "allTracksAnalyseAgainItem").visible, false);
        // The way back stays, as a playlist's menu keeps it.
        compare(findChild(offPage, "allTracksTakeBackReanalysisItem").visible, true);
        offMenu.close();
    }

    // "All tracks" > Analyse again asks first, because a stick can hold
    // thousands of tracks: the confirmation names how many it will analyse
    // (the count the "All tracks" row shows), Cancel is the safe default
    // and asks nothing, and only accepting analyses the whole library.
    function test_allTracksAnalyseAgainAsksFirst() {
        const page = makeHeldPage();
        const fake = page.trackImportController;
        const list = findChild(page, "playlistList");
        const menu = findChild(page, "allTracksMenu");
        const dialog = findChild(page, "allTracksAnalyseAgainDialog");
        verify(dialog !== null, "the page has the confirmation");
        list.fixedRowContextRequested("all", page);
        tryCompare(menu, "opened", true);
        findChild(page, "allTracksAnalyseAgainItem").triggered();
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "Analyse all 4 tracks on this stick again?");
        compare(fake.calls.length, 0, "nothing asked before the answer");
        // Cancel, the safe default: no analysis is asked for.
        dialog.standardButton(Dialog.Cancel).clicked();
        tryCompare(dialog, "opened", false);
        compare(fake.calls.length, 0);
        // Accepting analyses the whole library: the empty playlist.
        list.fixedRowContextRequested("all", page);
        tryCompare(menu, "opened", true);
        findChild(page, "allTracksAnalyseAgainItem").triggered();
        tryCompare(dialog, "opened", true);
        dialog.standardButton(Dialog.Ok).clicked();
        tryCompare(dialog, "opened", false);
        compare(JSON.stringify(fake.calls), JSON.stringify([["analyseAgain"].concat(testCase.stick, [""])]));
    }

    // All tracks' Analyse again run in the progress strip: its own two
    // steps and its own words, counting the whole library.
    function test_theProgressStripShowsAllTracksAnalyseAgain() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const strip = findChild(page, "importProgress");
        fake.reanalysingAllTracks = true;
        fake.progressStep = "stick";
        fake.busy = true;
        tryCompare(strip, "visible", true);
        compare(findChild(strip, "passiveProgressSummary").text, "Analysing all the tracks again");
        compare(strip.steps.map(s => s.label).join("|"), "Read the stick|Analyse the tracks");
        compare(strip.steps.map(s => s.state).join(" "), "now later");
        fake.progressStep = "analysis";
        fake.progressDone = 1;
        fake.progressTotal = 900;
        fake.progressFiles = ["b two.wav"];
        compare(findChild(strip, "passiveProgressSummary").text, "Analysing all the tracks again: track 2 of 900");
        compare(strip.activity.join("|"), "Analysing b two.wav");
        compare(strip.steps.map(s => s.state).join(" "), "done now");
        compare(strip.steps.map(s => s.count).join("|"), "|1 of 900 done");
        fake.busy = false;
        fake.reanalysingAllTracks = false;
        tryCompare(strip, "visible", false);
    }

    // The result of an all-tracks run names "All tracks" when nothing could
    // be analysed, and its Take back drops the whole library's.
    function test_theAllTracksAnalyseAgainResult() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const dialog = findChild(page, "reanalysisResultDialog");
        fake.lastReanalysis = {playlist: "", analysed: 0, leftAlone: 2};
        fake.reanalysisReady();
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "No track of \"All tracks\" could be analysed again.");
        compare(dialog.detailText, "2 tracks left as they are.");
        dialog.close();
        tryCompare(dialog, "visible", false);
        fake.lastReanalysis = {playlist: "", analysed: 7, leftAlone: 0};
        fake.reanalysisReady();
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "7 tracks analysed again.");
        compare(findChild(page, "reanalysisTakeBackButton").visible, true);
        compare(findChild(page, "reanalysisTakeBackButton").text, "Discard new analysis", "says what it drops");
        findChild(page, "reanalysisTakeBackButton").clicked();
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(fake.calls), JSON.stringify([["dropReanalysis", ""]]));
    }

    // ---- Restore original analysis on the page: the real menus and
    // dialog, a stand-in controller recording what they ask. ----

    Component {
        id: fakeOriginalComponent
        QtObject {
            id: fakeOriginal
            property var calls: []
            property bool busy: false
            property var lastRestore: ({})
            property var cueReview: []
            property string errorMessage: ""
            // What keptOriginalOf() answers, by file.
            property var keptOf: ({})
            signal restoreReady()
            signal restoreRefused(string message)
            function warmKeptCounts(rekordbox, engine) {}
            function refreshKeptCount(rekordbox, engine, playlist) {}
            function cachedKeptCount(rekordbox, engine, playlist) { return playlist === "Peak" ? 2 : -1; }
            function cachedKeptWhose(rekordbox, engine, playlist) { return ""; }
            function keptOriginalOf(rekordbox, engine, file) { return fakeOriginal.keptOf[file] ?? ""; }
            function restoreOriginalAnalysisOfTrack(rekordbox, engine, file) {
                fakeOriginal.calls.push(["track", rekordbox, engine, file]);
                return true;
            }
            function restoreOriginalAnalysis(rekordbox, engine, playlist) {
                fakeOriginal.calls.push(["playlist", rekordbox, engine, playlist]);
                return true;
            }
            function setMoveCuesBack(id, move) { return true; }
            function setMoveCuesBackForAll(move) { return true; }
            function dropStaged() {}
        }
    }
    readonly property string keptTrack: "/nonexistent/TESTSTICK/Contents/Artist/kept one.mp3"
    function keptRow() {
        return {sourceId: "7", title: "Kept One", artist: "Someone", key: "8A", bpm: 124, filePath: testCase.keptTrack,
                streamingSource: "", artworkPath: "", fallbackArtworkPath: "", playlistNames: ["Peak"]};
    }
    function pageWithOriginal(experimental) {
        const page = makePage(experimental);
        const fake = createTemporaryObject(fakeOriginalComponent, testCase);
        const kept = {};
        kept[testCase.keptTrack] = "both";
        fake.keptOf = kept;
        page.originalAnalysisController = fake;
        return page;
    }

    // A track row's menu offers the track's restore, named by whose
    // original is kept; triggered, the controller is asked for that row's
    // file; its answer opens the page's dialog, a refusal too.
    function test_theRowMenuRestoresTheTracksOriginal() {
        const page = pageWithOriginal(true);
        const fake = page.originalAnalysisController;
        const menu = findChild(page, "trackMenu");
        page.openTrackMenu(keptRow(), page);
        tryCompare(menu, "opened", true);
        const item = findChild(page, "restoreTrackAnalysisItem");
        verify(item !== null, "the row menu has the item");
        openAnalysisSubmenu(page);
        compare(item.visible, true, "something kept: offered");
        compare(item.text, "Restore original analysis", "both libraries' originals: plainly");
        item.triggered();
        compare(JSON.stringify(fake.calls), JSON.stringify([["track"].concat(testCase.stick, [testCase.keptTrack])]),
                "the row's own file is restored");
        menu.close();
        tryCompare(menu, "visible", false);
        const kept = {};
        kept[testCase.keptTrack] = "rekordbox";
        fake.keptOf = kept;
        page.openTrackMenu(keptRow(), page);
        tryCompare(menu, "opened", true);
        compare(item.text, "Restore original rekordbox analysis");
        menu.close();
        tryCompare(menu, "visible", false);
        const other = keptRow();
        other.filePath = "/nonexistent/TESTSTICK/Contents/Artist/nothing kept.mp3";
        page.openTrackMenu(other, page);
        tryCompare(menu, "opened", true);
        openAnalysisSubmenu(page);
        compare(item.visible, false, "nothing kept: absent");
        menu.close();
        tryCompare(menu, "visible", false);

        const dialog = findChild(page, "restoreOriginalAnalysisDialog");
        verify(dialog !== null, "the page has the dialog");
        fake.lastRestore = {playlist: "", track: "kept one.mp3", staged: 1, tracks: 1, leftAlone: []};
        fake.restoreReady();
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "\"kept one.mp3\" will get back the analysis rekordbox or the player made.");
        mouseClick(findChild(dialog, "restoreOkButton"));
        tryCompare(dialog, "opened", false);
        fake.restoreRefused("This track has no original analysis that Analyse again kept.");
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "This track has no original analysis that Analyse again kept.", "a refusal is shown");
        mouseClick(findChild(dialog, "restoreOkButton"));
        tryCompare(dialog, "opened", false);
    }

    // ---- Track Analysis in a row's menu: Analyse this track (the
    // playlist's Analyse again for one track) and Restore, in a submenu
    // that is there only while one of them shows. ----

    function analysisSubmenuAt(page) {
        const menu = findChild(page, "trackMenu");
        const submenu = findChild(page, "trackAnalysisMenu");
        verify(submenu !== null, "the page has the submenu");
        for (let i = 0; i < menu.count; ++i) {
            const item = menu.itemAt(i);
            if (item && item.subMenu === submenu) {
                return i;
            }
        }
        return -1;
    }
    // Opens Track Analysis from the open row menu, as picking it does:
    // its entries are visible only then.
    function openAnalysisSubmenu(page) {
        const menu = findChild(page, "trackMenu");
        const submenu = findChild(page, "trackAnalysisMenu");
        const at = analysisSubmenuAt(page);
        verify(at >= 0, "Track Analysis is in the row menu");
        menu.itemAt(at).triggered();
        tryCompare(submenu, "opened", true);
        return submenu;
    }
    function findMatchingAt(page) {
        const menu = findChild(page, "trackMenu");
        for (let i = 0; i < menu.count; ++i) {
            if (menu.itemAt(i) && menu.itemAt(i).objectName === "findMatchingItem") {
                return i;
            }
        }
        return -1;
    }

    // Experimental on: the submenu follows Find matching tracks, its
    // Analyse this track asks the controller for the row's own file, and
    // waits while an import or an analysis runs.
    function test_theRowMenuAnalysesTheTrackAgain() {
        const page = pageWithOriginal(true);
        const fake = page.trackImportController;
        const menu = findChild(page, "trackMenu");
        page.openTrackMenu(keptRow(), page);
        tryCompare(menu, "opened", true);
        const at = analysisSubmenuAt(page);
        verify(at >= 0, "Track Analysis is in the row menu");
        compare(at, findMatchingAt(page) + 1, "right after Find matching tracks");
        compare(menu.itemAt(at).text, "Track Analysis");
        const item = findChild(page, "trackAnalyseAgainItem");
        verify(item !== null);
        compare(item.menu, findChild(page, "trackAnalysisMenu"), "in the submenu");
        compare(findChild(page, "restoreTrackAnalysisItem").menu, findChild(page, "trackAnalysisMenu"),
                "Restore is in the submenu too");
        openAnalysisSubmenu(page);
        compare(item.visible, true);
        compare(item.enabled, true);
        compare(item.text, "Analyse this track");
        compare(findChild(page, "restoreTrackAnalysisItem").visible, true, "something kept: Restore beside it");
        item.triggered();
        compare(JSON.stringify(fake.calls),
                JSON.stringify([["analyseTrackAgain"].concat(testCase.stick, [testCase.keptTrack])]),
                "the row's own file is analysed again");
        menu.close();
        tryCompare(menu, "visible", false);
        fake.busy = true;
        page.openTrackMenu(keptRow(), page);
        tryCompare(menu, "opened", true);
        openAnalysisSubmenu(page);
        compare(item.visible, true);
        compare(item.enabled, false, "waits while a run is in hand");
        menu.close();
        tryCompare(menu, "visible", false);
        fake.busy = false;
        // Nothing kept: Restore absent, the submenu stays for Analyse.
        const other = keptRow();
        other.filePath = "/nonexistent/TESTSTICK/Contents/Artist/nothing kept.mp3";
        page.openTrackMenu(other, page);
        tryCompare(menu, "opened", true);
        openAnalysisSubmenu(page);
        compare(findChild(page, "restoreTrackAnalysisItem").visible, false);
        compare(item.visible, true);
        menu.close();
        tryCompare(menu, "visible", false);
    }

    // A row waiting for its import and a streaming row: offered, but not
    // to be picked, and told why, as their neighbours are.
    function test_theRowMenuAnalyseWaitsForAFile_data() {
        return [{tag: "pending import", pendingImport: true, streaming: "",
                 text: "Analyse this track (after saving)"},
                {tag: "streaming", pendingImport: false, streaming: "spotify",
                 text: "Analyse this track (streaming track, no local file)"}];
    }
    function test_theRowMenuAnalyseWaitsForAFile(data) {
        const page = makePage(true);
        const menu = findChild(page, "trackMenu");
        const row = keptRow();
        row.pendingImport = data.pendingImport;
        row.streamingSource = data.streaming;
        page.openTrackMenu(row, page);
        tryCompare(menu, "opened", true);
        openAnalysisSubmenu(page);
        const item = findChild(page, "trackAnalyseAgainItem");
        compare(item.visible, true);
        compare(item.enabled, false);
        compare(item.text, data.text);
        menu.close();
        tryCompare(menu, "visible", false);
    }

    // Experimental off: neither entry, so no submenu; on again, it is back.
    function test_withoutExperimentalTheRowMenuHasNoTrackAnalysis() {
        const page = pageWithOriginal(false);
        const menu = findChild(page, "trackMenu");
        page.openTrackMenu(keptRow(), page);
        tryCompare(menu, "opened", true);
        compare(analysisSubmenuAt(page), -1, "no Track Analysis");
        compare(findChild(page, "trackAnalyseAgainItem").visible, false);
        menu.close();
        tryCompare(menu, "visible", false);
        realAppSettings.experimentalFeaturesEnabled = true;
        page.openTrackMenu(keptRow(), page);
        tryCompare(menu, "opened", true);
        compare(analysisSubmenuAt(page), findMatchingAt(page) + 1, "back in its place");
        menu.close();
        tryCompare(menu, "visible", false);
        realAppSettings.experimentalFeaturesEnabled = false;
        page.openTrackMenu(keptRow(), page);
        tryCompare(menu, "opened", true);
        compare(analysisSubmenuAt(page), -1, "taken out again");
        menu.close();
        tryCompare(menu, "visible", false);
    }

    // One track's run: the strip names the track, the result's headline
    // too when nothing could be analysed, and Take back hands the run's
    // own key back.
    function test_aTracksAnalyseAgainIsNamed() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const strip = findChild(page, "importProgress");
        fake.reanalysingTrack = "kept one.mp3";
        fake.progressStep = "stick";
        fake.busy = true;
        tryCompare(strip, "visible", true);
        compare(findChild(strip, "passiveProgressSummary").text, "Analysing \"kept one.mp3\" again");
        compare(strip.steps.map(s => s.label).join("|"), "Read the stick|Analyse the tracks");
        fake.busy = false;
        fake.reanalysingTrack = "";
        tryCompare(strip, "visible", false);
        const dialog = findChild(page, "reanalysisResultDialog");
        fake.lastReanalysis = {playlist: "\u001fkept", track: "kept one.mp3", analysed: 0, leftAlone: 1,
                               leftAloneTracks: [{name: "kept one.mp3", why: "is not on the stick"}]};
        fake.reanalysisReady();
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "\"kept one.mp3\" could not be analysed again.");
        dialog.close();
        tryCompare(dialog, "visible", false);
        fake.lastReanalysis = {playlist: "\u001fkept", track: "kept one.mp3", analysed: 1, leftAlone: 0};
        fake.reanalysisReady();
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "1 track analysed again.");
        findChild(page, "reanalysisTakeBackButton").clicked();
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(fake.calls), JSON.stringify([["dropReanalysis", "\u001fkept"]]));
    }

    // Experimental off: no row menu item; the playlist's stays, as always.
    function test_withoutExperimentalTheRowMenuHasNoRestore() {
        const page = pageWithOriginal(false);
        const menu = findChild(page, "trackMenu");
        page.openTrackMenu(keptRow(), page);
        tryCompare(menu, "opened", true);
        compare(findChild(page, "restoreTrackAnalysisItem").visible, false);
        compare(findChild(page, "restoreTrackAnalysisItem").whose, "", "not even decided as kept");
        menu.close();
        tryCompare(menu, "visible", false);
        const playlistMenu = findChild(page, "playlistMenu");
        page.openPlaylistMenu("Peak", page);
        tryCompare(playlistMenu, "opened", true);
        const playlistItem = findChild(page, "restoreOriginalAnalysisItem");
        compare(playlistItem.visible, true, "the way back stays");
        compare(playlistItem.text, "Restore original analysis (2 tracks)");
        playlistItem.triggered();
        compare(JSON.stringify(page.originalAnalysisController.calls),
                JSON.stringify([["playlist"].concat(testCase.stick, ["Peak"])]));
        playlistMenu.close();
    }

    // Experimental off: no Analyse again either.
    function test_withoutExperimentalNoAnalyseAgain() {
        const page = makePage(false);
        page.openPlaylistMenu("Peak", page);
        const menu = findChild(page, "playlistMenu");
        tryCompare(menu, "opened", true);
        compare(findChild(page, "playlistAnalyseAgainItem").visible, false);
        menu.close();
    }

    // While it runs the import's panel shows it, with its own two steps.
    function test_theProgressStripShowsAnalyseAgain() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const strip = findChild(page, "importProgress");
        fake.reanalysingPlaylist = "Peak";
        fake.progressStep = "stick";
        fake.busy = true;
        tryCompare(strip, "visible", true);
        compare(findChild(strip, "passiveProgressSummary").text, "Analysing the tracks of \"Peak\" again");
        compare(strip.steps.map(s => s.label).join("|"), "Read the stick|Analyse the tracks");
        compare(strip.steps.map(s => s.state).join(" "), "now later");
        fake.progressStep = "analysis";
        fake.progressDone = 1;
        fake.progressTotal = 4;
        fake.progressFiles = ["b two.wav"];
        compare(findChild(strip, "passiveProgressSummary").text, "Analysing the tracks of \"Peak\" again: track 2 of 4");
        compare(strip.activity.join("|"), "Analysing b two.wav");
        compare(strip.steps.map(s => s.state).join(" "), "done now");
        compare(strip.steps.map(s => s.count).join("|"), "|1 of 4 done");
        fake.busy = false;
        fake.reanalysingPlaylist = "";
        tryCompare(strip, "visible", false);
    }

    // Every run starts as a panel a third of the page high, over the
    // tracks: hard to miss. Its button top right, or Escape, makes it the
    // strip under the playlists; a click on the strip brings the panel
    // back; the next run starts as the panel again (#207).
    function test_aRunStartsProminent_data() {
        return [{tag: "import", playlist: ""}, {tag: "analyse again", playlist: "Peak"}];
    }
    function test_aRunStartsProminent(data) {
        const page = makePage(true);
        // A window's size: a third of it is room for the panel's lines.
        // The window too, so that the screenshots show the whole page.
        page.Window.window.width = Math.max(page.Window.window.width, 1200);
        page.Window.window.height = Math.max(page.Window.window.height, 900);
        page.width = 1200;
        page.height = 900;
        verify(waitForPolish(page.Window.window));
        const fake = page.trackImportController;
        const strip = findChild(page, "importProgress");
        const tracks = findChild(page, "trackListView");
        const tracksWidth = tracks.width;
        // Where the keyboard is when the run starts.
        tracks.forceActiveFocus();
        for (let run = 0; run < 2; ++run) {
            fake.reanalysingPlaylist = data.playlist;
            fake.progressStep = "stick";
            fake.busy = true;
            tryCompare(strip, "visible", true);
            compare(strip.expanded, true, "run " + run + " starts as the panel");
            verify(waitForPolish(page.Window.window), "the panel is laid out");
            fuzzyCompare(strip.height, Math.max(strip.openHeight, page.height * 0.4), 1, "one height");
            verify(strip.height >= page.height / 3);
            verify(strip.width >= page.width / 3 - 1, "at least a third wide: " + strip.width);
            const sidebar = findChild(page, "playlistSidebar");
            verify(strip.width > sidebar.width, "it reaches over the tracks");
            compare(tracks.width, tracksWidth, "over the tracks, not pushing them");
            tryVerify(() => strip.activeFocus, 1000, "the keyboard is on the panel, so Escape makes it small");
            if (run === 0 && data.playlist === "" && screenshotDir && screenshotDir.length > 0) {
                waitForRendering(page);
                grabImage(page).save(screenshotDir + "/browse_import_panel.png");
            }

            // The button top right.
            const minimise = findChild(strip, "passiveProgressMinimise");
            verify(minimise !== null && minimise.visible, "a minimise button");
            compare(minimise.iconName, "go-down");
            compare(minimise.ToolTip.text, "Minimise");
            mouseClick(minimise);
            compare(strip.expanded, false, "minimised to the strip");
            verify(waitForPolish(page.Window.window));
            verify(strip.height < page.height / 6, "the strip is small: " + strip.height);
            compare(strip.width, sidebar.width, "the strip as it always was");
            verify(tracks.activeFocus, "the keyboard back where it was");
            if (run === 0 && data.playlist === "" && screenshotDir && screenshotDir.length > 0) {
                waitForRendering(page);
                grabImage(page).save(screenshotDir + "/browse_import_strip.png");
            }

            // A click on the strip: the panel again, and the keyboard on it.
            mouseClick(findChild(strip, "passiveProgressArea"), 10, 4);
            compare(strip.expanded, true, "the strip opens to the panel");
            verify(waitForPolish(page.Window.window));
            fuzzyCompare(strip.height, Math.max(strip.openHeight, page.height * 0.4), 1, "one height");
            verify(strip.height >= page.height / 3);
            verify(strip.activeFocus);
            keyClick(Qt.Key_Escape);
            compare(strip.expanded, false, "Escape minimises too");
            verify(tracks.activeFocus, "the keyboard back where it was");

            fake.busy = false;
            fake.reanalysingPlaylist = "";
            tryCompare(strip, "visible", false);
        }
    }

    // Open, the panel keeps one size through a run, however many files are
    // in hand and whatever it says of the last one; lines that do not fit
    // scroll, by the keyboard too.
    function test_theOpenPanelKeepsItsSize_data() {
        // The panel is a share of the page while its lines scale with the
        // font; Windows' 9pt Arial lines are taller, so 8 files need a
        // page of about 1165 to fit without a scroll bar.
        return [{tag: "a small page", height: 620}, {tag: "a large page", height: 1200}];
    }
    function test_theOpenPanelKeepsItsSize(data) {
        const page = makePage(true);
        page.Window.window.width = Math.max(page.Window.window.width, 1200);
        page.Window.window.height = Math.max(page.Window.window.height, data.height);
        page.width = 1200;
        page.height = data.height;
        const fake = page.trackImportController;
        const strip = findChild(page, "importProgress");
        const view = findChild(strip, "passiveProgressActivity");
        fake.progressStep = "stick";
        fake.busy = true;
        tryCompare(strip, "visible", true);
        verify(waitForPolish(page.Window.window));
        const size = strip.width + "x" + strip.height;
        const room = view.y + "+" + view.height;
        fake.progressStep = "analysis";
        fake.progressTotal = 40;
        for (const count of [0, 1, 2, 8, 16, 3]) {
            const files = [];
            for (let i = 0; i < count; ++i) {
                files.push("track number " + i + ".wav");
            }
            fake.progressFiles = files;
            fake.progressFile = count > 1 ? "the last one.wav" : "";
            verify(waitForPolish(page.Window.window));
            compare(strip.width + "x" + strip.height, size, count + " files in hand: the panel's size");
            compare(view.y + "+" + view.height, room, count + " files in hand: the room for them");
            const line = findChild(strip, "passiveProgressActivityLine");
            verify(count === 0 || line.mapToItem(view, 0, line.height).y <= view.height,
                   "every step and a line of what is in hand are in view: " + view.height);
            compare(view.contentY, 0);
            if (count <= 8 && data.height >= 1000) {
                compare(view.interactive, false, count + " files in hand fit without a scroll bar: "
                        + view.contentHeight + " in " + view.height);
            }
            if (count === 16) {
                compare(view.interactive, true, "more than fit: they scroll");
                if (screenshotDir && screenshotDir.length > 0) {
                    waitForRendering(page);
                    grabImage(page).save(screenshotDir + "/browse_import_panel_many_" + data.height + ".png");
                }
                strip.forceActiveFocus();
                for (let i = 0; i < 40; ++i) {
                    keyClick(Qt.Key_Down);
                }
                const end = view.contentHeight - view.height;
                fuzzyCompare(view.contentY, end, 1, "Down goes to the end, not past it");
                keyClick(Qt.Key_Home);
                compare(view.contentY, 0, "Home");
                keyClick(Qt.Key_PageDown);
                fuzzyCompare(view.contentY, Math.min(end, view.height), 1, "Page Down");
                keyClick(Qt.Key_End);
                fuzzyCompare(view.contentY, end, 1, "End");
                mouseClick(view, 20, view.height / 2);
                compare(strip.expanded, false, "a click on the lines closes the panel");
                strip.open();
                verify(waitForPolish(page.Window.window));
                view.contentY = 0;
            }
        }
        fake.busy = false;
        tryCompare(strip, "visible", false);
    }

    // The copy of a save has nothing to list: the panel is only as high as
    // its title, bar, note and Cancel, and what waits its turn is in view.
    function test_theOpenPanelIsLowWhileASaveCopies() {
        const page = makePage(true);
        page.Window.window.width = Math.max(page.Window.window.width, 1200);
        page.Window.window.height = Math.max(page.Window.window.height, 1000);
        page.width = 1200;
        page.height = 1000;
        const fake = page.trackImportController;
        const strip = findChild(page, "importProgress");
        fake.copying = true;
        tryCompare(strip, "visible", true);
        strip.open();
        verify(waitForPolish(page.Window.window));
        compare(strip.expanded, true);
        const bar = findChild(strip, "passiveProgressBar");
        const note = findChild(strip, "passiveProgressNote");
        const cancel = findChild(strip, "passiveProgressCancel");
        verify(strip.height < page.height / 5, "no empty room: " + strip.height);
        const under = item => item.mapToItem(strip, 0, item.height).y;
        const top = item => item.mapToItem(strip, 0, 0).y;
        verify(note.text.length > 0);
        verify(top(note) >= under(bar), "the note is under the bar");
        verify(top(cancel) >= under(bar), "and so is Cancel: " + top(cancel) + ", " + under(bar));
        verify(under(note) <= strip.height, "the note is inside the panel");
        verify(top(note) - under(bar) < Theme.scaled(60), "and close to it: " + (top(note) - under(bar)));
        compare(findChild(strip, "passiveProgressActivity").visible, false, "no empty list");
        if (screenshotDir && screenshotDir.length > 0) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/browse_import_panel_copying.png");
        }
        fake.copying = false;
    }

    function findAll(item, objectName) {
        const found = [];
        const seen = [];
        const walk = function(node) {
            if (seen.indexOf(node) >= 0) return;
            seen.push(node);
            if (node.objectName === objectName) found.push(node);
            for (let i = 0; i < node.children.length; ++i) walk(node.children[i]);
        };
        walk(item);
        return found;
    }

    // On a low page the open panel stays within the sidebar, under the
    // playlists, its title and Cancel in reach.
    function test_theOpenPanelOnALowPage() {
        const page = makePage(true);
        page.height = 540;
        const fake = page.trackImportController;
        const strip = findChild(page, "importProgress");
        const sidebar = findChild(page, "playlistSidebar");
        const playlists = findChild(page, "playlistList");
        fake.progressStep = "stick";
        fake.busy = true;
        tryCompare(strip, "visible", true);
        verify(waitForPolish(page.Window.window));
        verify(strip.y >= Theme.scaled(100) - 1, "room for the playlists above it: " + strip.y);
        verify(playlists.height >= playlists.usableHeight - 2 * playlists.rowHeight - 1,
               "the first playlist stays in sight: " + playlists.height);
        fuzzyCompare(strip.y + strip.height, sidebar.availableHeight, 1, "down to the sidebar's end");
        verify(playlists.mapToItem(sidebar, 0, playlists.height).y <= strip.y + 1, "no playlist over it");
        const view = findChild(strip, "passiveProgressActivity");
        const cancel = findChild(strip, "passiveProgressCancel");
        verify(view.height > 0, "room for the steps: " + view.height);
        verify(view.mapToItem(strip, 0, view.height).y <= cancel.y, "none of them under Cancel");
        if (screenshotDir && screenshotDir.length > 0) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/browse_import_panel_540.png");
        }

        // Lower still, the step in hand is kept in view, until the person
        // scrolls.
        strip.height = strip.height - view.height + 40;
        verify(waitForPolish(page.Window.window));
        const inView = index => {
            const step = strip.steps[index].label;
            const label = findAll(strip, "passiveProgressStep").find(l => l.text === step);
            const y = label.mapToItem(view, 0, 0).y;
            return y >= -1 && y + label.height <= view.height + 1;
        };
        fake.progressStep = "analysis";
        tryVerify(() => inView(3), 2000, "the last step, in hand");
        fake.progressStep = "stick";
        tryVerify(() => inView(0), 2000, "the first, in hand again");
        strip.forceActiveFocus();
        keyClick(Qt.Key_End);
        const left = view.contentY;
        verify(left > 1);
        fake.progressStep = "files";
        wait(50);
        compare(view.contentY, left, "left where the person scrolled it");
        fake.busy = false;
        tryCompare(strip, "visible", false);
    }

    // The result: counts only, the note about Save, and Take back; the
    // playlist's menu takes them back too.
    function test_theAnalyseAgainResult() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const dialog = findChild(page, "reanalysisResultDialog");
        fake.lastReanalysis = {playlist: "Peak", analysed: 5, leftAlone: 2};
        fake.reanalysed = {"Peak": 5};
        fake.pendingRevision++;
        fake.reanalysisReady();
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "5 tracks analysed again.");
        compare(dialog.detailText, "2 tracks left as they are. Nothing is written until you save.");
        compare(findChild(page, "reanalysisTakeBackButton").visible, true);
        findChild(page, "reanalysisTakeBackButton").clicked();
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(fake.calls), JSON.stringify([["dropReanalysis", "Peak"]]));

        // None left alone: not said.
        fake.lastReanalysis = {playlist: "Peak", analysed: 3, leftAlone: 0};
        fake.reanalysisReady();
        tryCompare(dialog, "opened", true);
        compare(dialog.detailText, "Nothing is written until you save.");
        dialog.close();
        tryCompare(dialog, "visible", false);

        // Nothing analysed: said, no Take back.
        // The playlist goes by its name: the key has characters nobody can read.
        fake.lastReanalysis = {playlist: "\u001eOdd\u001eKid", playlistName: "Odd/Kid", analysed: 0, leftAlone: 4};
        fake.reanalysisReady();
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "No track of \"Odd/Kid\" could be analysed again.");
        compare(dialog.detailText, "4 tracks left as they are.");
        compare(findChild(page, "reanalysisTakeBackButton").visible, false);
        dialog.close();
        tryCompare(dialog, "visible", false);

        fake.reanalysed = {"Peak": 3};
        fake.pendingRevision++;
        page.openPlaylistMenu("Peak", page);
        const menu = findChild(page, "playlistMenu");
        tryCompare(menu, "opened", true);
        const item = findChild(page, "takeBackReanalysisItem");
        compare(item.visible, true);
        compare(item.text, "Don't analyse the 3 tracks again");
        item.triggered();
        compare(JSON.stringify(fake.calls.slice(-1)), JSON.stringify([["dropReanalysis", "Peak"]]));
        menu.close();
    }

    // Tracks analysed again whose rekordbox rows name no analysis file: Engine's row takes the analysis and
    // theirs stay as they are, which the result says, with what to do (#153).
    function test_theAnalyseAgainResultSaysWhereTheAnalysisFilesAreMissing() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const dialog = findChild(page, "reanalysisResultDialog");
        fake.lastReanalysis = {playlist: "Peak", analysed: 1, leftAlone: 0, leftAloneTracks: [],
                               pioneerWithoutFiles: [{name: "a.wav"}]};
        fake.reanalysisReady();
        tryCompare(dialog, "opened", true);
        verify(dialog.detailText.indexOf("1 track has no analysis files in the Pioneer libraries") >= 0, dialog.detailText);
        verify(dialog.detailText.indexOf("import the track again to give it files.") >= 0, dialog.detailText);
        dialog.close();
        tryCompare(dialog, "visible", false);
        fake.lastReanalysis = {playlist: "Peak", analysed: 2, leftAlone: 0, leftAloneTracks: [],
                               pioneerWithoutFiles: [{name: "a.wav"}, {name: "b.wav"}]};
        fake.reanalysisReady();
        tryCompare(dialog, "opened", true);
        verify(dialog.detailText.indexOf("2 tracks have no analysis files in the Pioneer libraries") >= 0, dialog.detailText);
        dialog.close();
        tryCompare(dialog, "visible", false);
        fake.lastReanalysis = {playlist: "Peak", analysed: 1, leftAlone: 0, leftAloneTracks: []};
        fake.reanalysisReady();
        tryCompare(dialog, "opened", true);
        compare(dialog.detailText, "Nothing is written until you save.");
        dialog.close();
        tryCompare(dialog, "visible", false);
    }

    // The tracks left as they are, with their reasons (#176): counted beside
    // a toggle, listed on request, hidden again; none, no list.
    function test_theAnalyseAgainResultNamesTheTracksLeftAlone() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const dialog = findChild(page, "reanalysisResultDialog");
        const heading = findChild(page, "reanalysisLeftAloneHeading");
        const toggle = findChild(page, "reanalysisLeftAloneToggle");
        const scroll = findChild(page, "reanalysisLeftAloneScroll");
        const lines = findChild(page, "reanalysisLeftAloneList");
        fake.lastReanalysis = {playlist: "Peak", analysed: 1, leftAlone: 0, leftAloneTracks: []};
        fake.reanalysisReady();
        tryCompare(dialog, "opened", true);
        compare(toggle.visible, false);
        compare(scroll.visible, false);
        compare(dialog.detailText, "Nothing is written until you save.");
        dialog.close();
        tryCompare(dialog, "visible", false);

        const why = "its analysis file /PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT is also the analysis file of "
            + "\"Other, Someone\", so analysing it again would change that track's beat grid and waveform too; "
            + "Seabass leaves both as they are";
        fake.lastReanalysis = {playlist: "Peak", analysed: 1, leftAlone: 2,
                               leftAloneTracks: [{name: "a.wav", why: why}, {name: "b.wav", why: "is not on the stick"}]};
        fake.reanalysisReady();
        tryCompare(dialog, "opened", true);
        compare(heading.visible, true);
        compare(heading.text, "2 tracks left as they are.");
        compare(dialog.detailText, "Nothing is written until you save.");
        compare(scroll.visible, false);
        tryVerify(() => dialog.opacity === 1 && dialog.scale === 1);
        waitForRendering(page);
        mouseClick(toggle);
        tryCompare(scroll, "visible", true);
        compare(lines.count, 2);
        const texts = [];
        for (let i = 0; i < lines.count; ++i) {
            lines.currentIndex = i;
            texts.push(lines.currentItem.text);
        }
        compare(texts, ["a.wav: " + why, "b.wav: is not on the stick"]);
        mouseClick(toggle);
        tryCompare(scroll, "visible", false);
        dialog.close();
        tryCompare(dialog, "visible", false);
        // Opened again: the list starts hidden.
        fake.reanalysisReady();
        tryCompare(dialog, "opened", true);
        compare(scroll.visible, false);
        dialog.close();
        tryCompare(dialog, "visible", false);
    }

    // The tracks analysed from the readable part of damaged audio, in both
    // results: the controller's counted note beside a toggle, each track
    // named with where on request, hidden again; none, no note and no list.
    function checkDamagedList(page, dialog, prefix, open) {
        const heading = findChild(page, prefix + "DamagedHeading");
        const toggle = findChild(page, prefix + "DamagedToggle");
        const scroll = findChild(page, prefix + "DamagedScroll");
        const lines = findChild(page, prefix + "DamagedList");
        compare(toggle.visible, true);
        compare(heading.text, "2 tracks have damaged audio; analysed from the readable part.");
        compare(scroll.visible, false);
        tryVerify(() => dialog.opacity === 1 && dialog.scale === 1);
        waitForRendering(page);
        mouseClick(toggle);
        tryCompare(scroll, "visible", true);
        compare(lines.count, 2);
        const texts = [];
        for (let i = 0; i < lines.count; ++i) {
            lines.currentIndex = i;
            texts.push(lines.currentItem.text);
        }
        compare(texts, ["a.flac: audio damaged at 1:42: the beat grid after it may be off",
                        "b.flac: audio unreadable from 4:13: analysed up to there"]);
        mouseClick(toggle);
        tryCompare(scroll, "visible", false);
        // Shown again and closed so: opened again, the list starts hidden.
        mouseClick(toggle);
        tryCompare(scroll, "visible", true);
        dialog.close();
        tryCompare(dialog, "visible", false);
        open();
        tryCompare(dialog, "opened", true);
        compare(scroll.visible, false);
        dialog.close();
        tryCompare(dialog, "visible", false);
    }

    readonly property var damagedTracks: [
        {name: "a.flac", why: "audio damaged at 1:42: the beat grid after it may be off"},
        {name: "b.flac", why: "audio unreadable from 4:13: analysed up to there"}]
    readonly property string damagedNote: "2 tracks have damaged audio; analysed from the readable part."

    function test_theImportResultNamesTheDamagedTracks() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const dialog = findChild(page, "importResultDialog");
        fake.lastResult = {staged: 2, analysed: 2, withGrid: 2, megabytes: 20, playlist: "", note: "", notImported: []};
        fake.stagedCount = 2;
        fake.resultReady();
        tryCompare(dialog, "opened", true);
        compare(findChild(page, "importDamagedToggle").visible, false);
        compare(findChild(page, "importDamagedScroll").visible, false);
        dialog.close();
        tryCompare(dialog, "visible", false);

        fake.lastResult = {staged: 2, analysed: 2, withGrid: 2, megabytes: 20, playlist: "", note: "", notImported: [],
                           damagedTracks: testCase.damagedTracks, damagedNote: testCase.damagedNote};
        fake.resultReady();
        tryCompare(dialog, "opened", true);
        checkDamagedList(page, dialog, "import", () => fake.resultReady());
    }

    // The tracks that would go onto the stick without a beat grid: counted
    // beside a toggle, each named with why on request (and, where trying
    // again cannot help, why not), and Analyse again offered where it may
    // help one of them (not where it can help none, nor with Experimental
    // switched off).
    function test_theImportResultNamesTheTracksWithoutAGrid() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const dialog = findChild(page, "importResultDialog");
        const again = findChild(page, "importAnalyseAgainButton");
        fake.lastResult = {staged: 3, analysed: 3, withGrid: 3, megabytes: 20, playlist: "", note: "", notImported: []};
        fake.stagedCount = 3;
        fake.resultReady();
        tryCompare(dialog, "opened", true);
        compare(findChild(page, "importUnanalysedHeading").visible, false);
        compare(findChild(page, "importUnanalysedNote").visible, false);
        compare(findChild(page, "importUnanalysedScroll").visible, false);
        compare(again.visible, false);
        dialog.close();
        tryCompare(dialog, "visible", false);

        fake.lastResult = {staged: 3, analysed: 2, withGrid: 1, megabytes: 20, playlist: "", note: "", notImported: [],
                           unanalysedNote: "2 tracks are imported without being analysed. They play, but have no beat grid or waveform there.",
                           unanalysedTracks: [{name: "a.flac", why: "the audio stopped coming while it was read",
                                               againMayHelp: true, againCannotHelp: ""},
                                              {name: "b.wav", why: "no beat could be found", againMayHelp: false,
                                               againCannotHelp: "analysing again cannot help: the whole file was read and no beat was found in it"}]};
        fake.resultReady();
        tryCompare(dialog, "opened", true);
        const heading = findChild(page, "importUnanalysedHeading");
        const toggle = findChild(page, "importUnanalysedToggle");
        const scroll = findChild(page, "importUnanalysedScroll");
        const lines = findChild(page, "importUnanalysedList");
        compare(heading.visible, true);
        compare(heading.text, "2 tracks go onto the stick without a beat grid.");
        compare(findChild(page, "importUnanalysedNote").visible, true);
        verify(findChild(page, "importUnanalysedNote").text.indexOf("They play, but have no beat grid or waveform there.") >= 0);
        compare(scroll.visible, false);
        tryVerify(() => dialog.opacity === 1 && dialog.scale === 1);
        waitForRendering(page);
        mouseClick(toggle);
        tryCompare(scroll, "visible", true);
        compare(lines.count, 2);
        const texts = [];
        for (let i = 0; i < lines.count; ++i) {
            lines.currentIndex = i;
            texts.push(lines.currentItem.text);
        }
        compare(texts, ["a.flac: the audio stopped coming while it was read",
                        "b.wav: no beat could be found; analysing again cannot help: the whole file was read and no beat was found in it"]);
        compare(again.visible, true);
        compare(again.text, "Analyse again");
        const closedBefore = fake.resultsClosed;
        again.clicked();
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(fake.calls), JSON.stringify([["analyseUnanalysedAgain"]]));
        // Asked while the result was still open: the copy ahead is let go
        // before the close could save it.
        compare(fake.closedAtAgain, closedBefore);
        verify(fake.resultsClosed > closedBefore);

        // Not offered with Experimental switched off: it would be refused.
        realAppSettings.experimentalFeaturesEnabled = false;
        fake.resultReady();
        tryCompare(dialog, "opened", true);
        compare(again.visible, false);
        dialog.close();
        tryCompare(dialog, "visible", false);
        realAppSettings.experimentalFeaturesEnabled = true;

        // Nothing that trying again can help: named, not offered.
        fake.lastResult = {staged: 1, analysed: 1, withGrid: 0, megabytes: 5, playlist: "", note: "", notImported: [],
                           unanalysedTracks: [{name: "b.wav", why: "no beat could be found", againMayHelp: false,
                                               againCannotHelp: "analysing again cannot help: the whole file was read and no beat was found in it"}]};
        fake.resultReady();
        tryCompare(dialog, "opened", true);
        compare(findChild(page, "importUnanalysedHeading").visible, true);
        compare(again.visible, false);
        dialog.close();
        tryCompare(dialog, "visible", false);
    }

    function test_theAnalyseAgainResultNamesTheDamagedTracks() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const dialog = findChild(page, "reanalysisResultDialog");
        fake.lastReanalysis = {playlist: "Peak", analysed: 2, leftAlone: 0, leftAloneTracks: []};
        fake.reanalysisReady();
        tryCompare(dialog, "opened", true);
        compare(findChild(page, "reanalysisDamagedToggle").visible, false);
        compare(findChild(page, "reanalysisDamagedScroll").visible, false);
        compare(dialog.detailText, "Nothing is written until you save.");
        dialog.close();
        tryCompare(dialog, "visible", false);

        fake.lastReanalysis = {playlist: "Peak", analysed: 2, leftAlone: 0, leftAloneTracks: [],
                               damagedTracks: testCase.damagedTracks, damagedNote: testCase.damagedNote};
        fake.reanalysisReady();
        tryCompare(dialog, "opened", true);
        // Beside the left-alone list, not in the text above it.
        compare(dialog.detailText, "Nothing is written until you save.");
        checkDamagedList(page, dialog, "reanalysis", () => fake.reanalysisReady());
    }

    // Analysis files that cannot be read: offered, asked about first, and
    // nothing done on Cancel.
    function test_unreadableAnalysisFilesAreAskedAbout() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const result = findChild(page, "reanalysisResultDialog");
        const question = findChild(page, "replaceUnreadableDialog");
        const repair = findChild(page, "reanalysisReplaceUnreadableButton");
        fake.lastReanalysis = {playlist: "Peak", analysed: 2, leftAlone: 1,
                               leftAloneTracks: [{name: "a.wav", why: "its cue points could not be read."}]};
        fake.reanalysisReady();
        tryCompare(result, "opened", true);
        compare(repair.visible, false);
        result.close();
        tryCompare(result, "visible", false);

        fake.calls = [];
        for (const answer of ["replaceUnreadableCancelButton", "replaceUnreadableConfirmButton"]) {
            fake.lastReanalysis = {playlist: "Peak", analysed: 2, leftAlone: 1, unreadableTracks: 1,
                                   leftAloneTracks: [{name: "a.wav", why: "its analysis file cannot be read."}]};
            fake.reanalysisReady();
            tryCompare(result, "opened", true);
            compare(repair.visible, true);
            repair.clicked();
            tryCompare(question, "opened", true);
            compare(question.headline, "Make a new analysis file for 1 track?");
            verify(question.detailText.indexOf("may be lost") >= 0, question.detailText);
            compare(fake.calls.length, 0, "nothing before the answer");
            findChild(page, answer).clicked();
            tryCompare(question, "visible", false);
        }
        compare(JSON.stringify(fake.calls), JSON.stringify([["replaceUnreadableAnalyses"]]));
    }

    // The cues on the old grid: the result counts them and offers the
    // review; the review lists the track, its cue with both times, a strip
    // with both grids and both places, and the switches reach the
    // controller.
    function test_theCueReview() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const strip = {spanMs: 2000, columns: [{low: 0.2, mid: 0.1, high: 0.05}, {low: 0.9, mid: 0.3, high: 0.1}],
                       oldBeats: [200, 700, 1200, 1700], newBeats: [240, 740, 1240, 1740],
                       oldCueMs: 700, newCueMs: 740};
        fake.cueReview = [{id: "addcue:reanalyse-track:/contents/a.wav", title: "Opener, Somebody", gridShiftMs: 40,
                           oldBpm: 120, newBpm: 120.5, moveCues: false, largestMoveMs: 40.4, offBeat: 2,
                           rows: [{label: "Hot cue 1", name: "drop", color: "#00FF00", isLoop: false,
                                   oldText: "0:04.247", newText: "0:04.287", diffMs: 40, strip: strip}]}];
        fake.cueReviewTooDifferent = ["Closer, Somebody Else"];
        fake.lastReanalysis = {playlist: "Peak", analysed: 2, leftAlone: 0, cueTracks: 1, cuesToMove: 1,
                               autoCueTracks: 0, autoCues: 0, askedCueTracks: 1, askedCues: 1,
                               cueFollowThresholdMs: 10, gridChangedTooMuch: 1};
        fake.reanalysisReady();
        const result = findChild(page, "reanalysisResultDialog");
        tryCompare(result, "opened", true);
        verify(result.detailText.indexOf("On 1 track cue points or loops would move by 10 ms or more. They stay "
                                         + "where they are unless you choose to move them (cue points: 1).") >= 0,
               result.detailText);
        verify(result.detailText.indexOf("On 1 track the grid changed too much to carry cue points") >= 0,
               result.detailText);
        const reviewButton = findChild(page, "reanalysisReviewCuesButton");
        compare(reviewButton.visible, true);
        reviewButton.clicked();
        const review = findChild(page, "cueReviewDialog");
        tryCompare(review, "opened", true);
        tryVerify(() => review.opacity === 1 && review.scale === 1);
        // The track's section, made by the review's Repeater.
        const tracks = findChild(page, "cueReviewTracks");
        compare(tracks.count, 1);
        const section = tracks.itemAt(0);
        compare(findChild(section, "cueReviewTrackTitle").text, "Opener, Somebody");
        compare(findChild(section, "cueReviewTrackShift").text,
                "The cue points move by up to 40 ms. Tempo 120.00 BPM before, 120.50 BPM now.");
        // No track under the threshold: no such section; the asked ones
        // are headed by the size of their moves.
        compare(findChild(page, "cueReviewOwnHeading").visible, false);
        compare(findChild(page, "cueReviewAskedHeading").visible, true);
        compare(findChild(page, "cueReviewAskedHeading").text, "Moves of 10 ms or more: 1 track");
        compare(findChild(section, "cueReviewRowLabel").text, "Hot cue 1, drop");
        compare(findChild(section, "cueReviewRowTimes").text, "0:04.247 now, 0:04.287 on the new grid (+40 ms)");
        compare(findChild(section, "cueReviewOffBeat").text, "2 cue points not on a beat stay where they are.");
        compare(findChild(page, "cueReviewTooDifferentList").text, "Closer, Somebody Else");
        const cueStrip = findChild(section, "cueReviewStrip");
        verify(waitForPolish(review.contentItem.Window.window), "the review is laid out");
        verify(cueStrip.width > 100, "the strip has room: " + cueStrip.width);
        // Both grids and both places, in order and inside the strip.
        for (const beats of [cueStrip.oldBeats, cueStrip.newBeats]) {
            compare(beats.length, 4);
            for (let i = 0; i < beats.length; ++i) {
                verify(beats[i] >= 0 && beats[i] <= cueStrip.spanMs);
                verify(i === 0 || beats[i] > beats[i - 1]);
            }
        }
        compare(cueStrip.oldCueMs, 700);
        compare(cueStrip.newCueMs, 740);
        verify(cueStrip.xOf(cueStrip.oldCueMs) < cueStrip.xOf(cueStrip.newCueMs));
        verify(cueStrip.xOf(cueStrip.newCueMs) <= cueStrip.width);
        // Old and new are said in words beside their markers, old first.
        const oldLabel = findChild(cueStrip, "cueStripOldLabel");
        const newLabel = findChild(cueStrip, "cueStripNewLabel");
        compare(oldLabel.text, "old");
        compare(newLabel.text, "new");
        verify(oldLabel.x < newLabel.x);
        compare(findChild(cueStrip, "cueStripWaveform").waveformData.length, 2);
        waitForRendering(page);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(page).save(screenshotDir + "/browse_cue_review.png");
        }
        // Off by default; the switch and the two buttons reach the
        // controller.
        const moveSwitch = findChild(section, "moveCuesSwitch");
        compare(moveSwitch.checked, false);
        mouseClick(moveSwitch);
        findChild(page, "cueReviewAllOn").clicked();
        findChild(page, "cueReviewAllOff").clicked();
        compare(JSON.stringify(fake.calls), JSON.stringify([["moveCues", "addcue:reanalyse-track:/contents/a.wav", true],
                                                            ["moveCuesForAll", true], ["moveCuesForAll", false]]));
        review.close();
        tryCompare(review, "visible", false);

        // Nothing on the old grid: no review offered, nothing said.
        fake.lastReanalysis = {playlist: "Peak", analysed: 2, leftAlone: 0, cueTracks: 0, cuesToMove: 0,
                               gridChangedTooMuch: 0};
        fake.reanalysisReady();
        tryCompare(result, "opened", true);
        compare(reviewButton.visible, false);
        compare(result.detailText, "Nothing is written until you save.");
        result.close();
    }

    // Cue points only Engine holds that stay are named under their track.
    function test_cuesOnlyEngineHoldsThatStayAreNamed() {
        const page = makePage(true);
        const strip = {spanMs: 2000, columns: [], oldBeats: [200], newBeats: [240], oldCueMs: 700, newCueMs: 740};
        const track = {id: "a", title: "A", oldBpm: 120, newBpm: 120, moveCues: false, largestMoveMs: 40, offBeat: 0,
                       engineStays: ["Hot cue 6, Break, 1:01.200", "Hot cue 7, 2:00.000"],
                       rows: [{label: "Hot cue 1", name: "", color: "", isLoop: false, oldText: "0:01.000",
                               newText: "0:01.040", diffMs: 40, strip: strip}]};
        page.trackImportController.cueReview = [track];
        const review = findChild(page, "cueReviewDialog");
        review.open();
        tryCompare(review, "opened", true);
        tryVerify(() => findChild(review.contentItem, "cueReviewEngineStays") !== null);
        const stays = findChild(review.contentItem, "cueReviewEngineStays");
        compare(stays.visible, true);
        compare(stays.text, "Only in Engine, and staying where they are: Hot cue 6, Break, 1:01.200; Hot cue 7, 2:00.000");
        page.trackImportController.cueReview = [Object.assign({}, track, {engineStays: []})];
        tryVerify(() => {
            const label = findChild(review.contentItem, "cueReviewEngineStays");
            return label !== null && !label.visible;
        });
        review.close();
    }

    // Each reviewed track shows its cover, the one Browse shows for the
    // same track, asked for through the same provider, and the play key
    // while the pointer is on the cover (#304).
    function test_theCueReviewShowsTheTracksCover() {
        const page = makePage(true);
        // A cover that is really there, so the source stays the one asked
        // for (a file that is not there is given up on, and the source
        // falls back).
        const artwork = browseFixture.presentArtworkUrl();
        const strip = {spanMs: 2000, columns: [], oldBeats: [200], newBeats: [240], oldCueMs: 700, newCueMs: 740};
        const track = {id: "a", title: "Opener", artist: "Somebody", filePath: "/TESTSTICK/Contents/a.wav",
                       sourceIds: {rekordbox: "42", onelibrary: "77", engine: "900"},
                       artworkPaths: {rekordbox: artwork}, oldBpm: 120, newBpm: 120, moveCues: false,
                       largestMoveMs: 40, offBeat: 0,
                       rows: [{label: "Hot cue 1", name: "", color: "", isLoop: false, oldText: "0:01.000",
                               newText: "0:01.040", diffMs: 40, strip: strip}]};
        page.trackImportController.cueReview = [track];
        const review = findChild(page, "cueReviewDialog");
        review.open();
        tryCompare(review, "opened", true);
        verify(waitForPolish(page.Window.window), "the review is laid out");
        const tracks = findChild(page, "cueReviewTracks");
        compare(tracks.count, 1);
        const section = tracks.itemAt(0);
        const cover = findChild(section, "cueReviewCover");
        verify(cover !== null, "the reviewed track's cover is on the page");
        // The same provider URL Browse's row asks for, not an empty source.
        const image = findChild(cover, "artworkImage");
        compare(image.source.toString(), "image://cover/" + encodeURIComponent(artwork));
        // The play key, as on every other track row: hidden at rest, shown
        // while the pointer is on the cover, gone once it has left.
        const key = findChild(cover, "rowPlayButton");
        verify(!key.visible, "no key at rest");
        // Sent to the window, mapped through the cover, as a dialog's
        // items take their moves (tst_DialogPlacement).
        const at = cover.mapToItem(testCase, cover.width / 2, cover.height / 2);
        mouseMove(testCase, at.x, at.y);
        tryVerify(() => key.visible, 2000, "the play key while the pointer is on the cover");
        mouseMove(testCase, 2, 2);
        tryVerify(() => !key.visible, 2000, "and gone once the pointer has left");
        // The id belongs to the library the page browses: rekordbox's here,
        // Engine's once the page browses Engine (the ids are not one space).
        compare(cover.playSource.sourceId, "42");
        page.format = "engine";
        compare(cover.playSource.sourceId, "900");
        // The other library's cover stands in when this one has none.
        compare(image.source.toString(), "image://cover/" + encodeURIComponent(artwork));
        review.close();
    }

    // A track the browsed library does not list has no id: playing one
    // review row does not mark the other as the current track (#304).
    function test_reviewRowsWithoutAnIdAreNotMarkedCurrent() {
        const page = makePage(true);
        const strip = {spanMs: 2000, columns: [], oldBeats: [200], newBeats: [240], oldCueMs: 700, newCueMs: 740};
        const make = function(id) {
            return {id: id, title: id, artist: "Somebody", filePath: "/TESTSTICK/Contents/" + id + ".wav",
                    sourceIds: {}, artworkPaths: {}, oldBpm: 120, newBpm: 120, moveCues: false,
                    largestMoveMs: 40, offBeat: 0,
                    rows: [{label: "Hot cue 1", name: "", color: "", isLoop: false, oldText: "0:01.000",
                            newText: "0:01.040", diffMs: 40, strip: strip}]};
        };
        page.trackImportController.cueReview = [make("a"), make("b")];
        const review = findChild(page, "cueReviewDialog");
        review.open();
        tryCompare(review, "opened", true);
        verify(waitForPolish(page.Window.window), "the review is laid out");
        const tracks = findChild(page, "cueReviewTracks");
        compare(tracks.count, 2);
        const first = findChild(tracks.itemAt(0), "cueReviewCover");
        const second = findChild(tracks.itemAt(1), "cueReviewCover");
        first.playRequested();
        compare(first.isCurrentTrack, false, "an id-less row is never the current track");
        compare(second.isCurrentTrack, false, "nor does playing one mark the other");
        realPlayback.stop();
        review.close();
    }

    // A short loop puts its four labels within a few pixels of each
    // other: none of them overlaps another. A loop end outside the strip
    // has no marker, so it has no label either (#306).
    function test_theCueReviewStripKeepsAllFourLabelsApartAndHidesEndsOutside() {
        const page = makePage(true);
        const columns = [{low: 0.2, mid: 0.1, high: 0.05}, {low: 0.9, mid: 0.3, high: 0.1}];
        const beats = [200, 700, 1200, 1700];
        const shortLoop = {spanMs: 2000, columns: columns, oldBeats: beats, newBeats: beats,
                           oldCueMs: 700, newCueMs: 720, oldEndMs: 740, newEndMs: 760};
        const endOutside = {spanMs: 2000, columns: columns, oldBeats: beats, newBeats: beats,
                            oldCueMs: 700, newCueMs: 740, oldEndMs: 2400, newEndMs: 2440};
        const row = function(strip) {
            return {label: "Loop", name: "", color: "#00FF00", isLoop: true, oldText: "0:00.700", newText: "0:00.720",
                    diffMs: 20, oldEndText: "0:00.740", newEndText: "0:00.760", strip: strip};
        };
        page.trackImportController.cueReview = [
            {id: "short", title: "Short", gridShiftMs: 20, oldBpm: 120, newBpm: 120, moveCues: false,
             largestMoveMs: 20, offBeat: 0, rows: [row(shortLoop)]},
            {id: "outside", title: "Outside", gridShiftMs: 40, oldBpm: 120, newBpm: 120, moveCues: false,
             largestMoveMs: 40, offBeat: 0, rows: [row(endOutside)]}
        ];
        const review = findChild(page, "cueReviewDialog");
        review.open();
        tryCompare(review, "opened", true);
        tryVerify(() => review.opacity === 1 && review.scale === 1);
        const tracks = findChild(page, "cueReviewTracks");
        compare(tracks.count, 2);
        verify(waitForPolish(testCase.Window.window), "the review is laid out");
        waitForRendering(page);

        const names = ["cueStripOldLabel", "cueStripNewLabel", "cueStripOldEndLabel", "cueStripNewEndLabel"];
        const shortStrip = findChild(tracks.itemAt(0), "cueReviewStrip");
        verify(shortStrip.width > 100, "the strip has room: " + shortStrip.width);
        const labels = names.map(name => findChild(shortStrip, name));
        for (let i = 0; i < labels.length; ++i) {
            verify(labels[i] !== null && labels[i].visible, names[i] + " is shown");
        }
        for (let i = 0; i < labels.length; ++i) {
            for (let j = i + 1; j < labels.length; ++j) {
                const a = labels[i];
                const b = labels[j];
                const overlap = a.x < b.x + b.width && b.x < a.x + a.width
                    && a.y < b.y + b.height && b.y < a.y + a.height;
                verify(!overlap, names[i] + " and " + names[j] + " overlap: "
                       + JSON.stringify([a.x, a.y, a.width, a.height]) + " "
                       + JSON.stringify([b.x, b.y, b.width, b.height]));
            }
        }

        const outsideStrip = findChild(tracks.itemAt(1), "cueReviewStrip");
        verify(findChild(outsideStrip, "cueStripOldLabel").visible, "the start labels stay");
        verify(findChild(outsideStrip, "cueStripNewLabel").visible, "the start labels stay");
        verify(!findChild(outsideStrip, "cueStripOldEndLabel").visible, "no old end label for an end outside the strip");
        verify(!findChild(outsideStrip, "cueStripNewEndLabel").visible, "no new end label for an end outside the strip");
        review.close();
    }

    // The picture's marker labels: when the old and the new place sit a
    // few pixels apart, their labels stack instead of overlapping, and a
    // loop's end markers carry labels like the cue's own.
    function test_theCueReviewStripLabelsStackAndLoopEndsAreLabelled() {
        const page = makePage(true);
        const fake = page.trackImportController;
        // 5 ms and 10 ms into a 2000 ms span: a few pixels apart at the
        // strip's left edge, where the old label clamps to it.
        const closeStrip = {spanMs: 2000, columns: [{low: 0.2, mid: 0.1, high: 0.05}, {low: 0.9, mid: 0.3, high: 0.1}],
                            oldBeats: [200, 700, 1200, 1700], newBeats: [240, 740, 1240, 1740],
                            oldCueMs: 5, newCueMs: 10};
        const loopStrip = {spanMs: 2000, columns: [{low: 0.2, mid: 0.1, high: 0.05}, {low: 0.9, mid: 0.3, high: 0.1}],
                           oldBeats: [200, 700, 1200, 1700], newBeats: [240, 740, 1240, 1740],
                           oldCueMs: 700, newCueMs: 740, oldEndMs: 1700, newEndMs: 1740};
        fake.cueReview = [
            {id: "close", title: "Close, Somebody", gridShiftMs: 5, oldBpm: 120, newBpm: 120, moveCues: false,
             largestMoveMs: 40, offBeat: 0,
             rows: [{label: "Hot cue 1", name: "", color: "", isLoop: false, oldText: "0:00.005",
                     newText: "0:00.010", diffMs: 5, strip: closeStrip}]},
            {id: "loop", title: "Reeves", gridShiftMs: 40, oldBpm: 120, newBpm: 120, moveCues: false,
             largestMoveMs: 40, offBeat: 1,
             rows: [{label: "Loop", name: "", color: "#00FF00", isLoop: true, oldText: "0:00.700",
                     newText: "0:00.740", diffMs: 40, oldEndText: "0:01.700", newEndText: "0:01.740",
                     strip: loopStrip}]}
        ];
        const review = findChild(page, "cueReviewDialog");
        review.open();
        tryCompare(review, "opened", true);
        tryVerify(() => review.opacity === 1 && review.scale === 1);
        const tracks = findChild(page, "cueReviewTracks");
        compare(tracks.count, 2);
        verify(waitForPolish(testCase.Window.window), "the review is laid out");
        waitForRendering(page);
        // The two places a few pixels apart: their labels do not overlap.
        const closeStripItem = findChild(tracks.itemAt(0), "cueReviewStrip");
        verify(closeStripItem.width > 100, "the strip has room: " + closeStripItem.width);
        const oldLabel = findChild(closeStripItem, "cueStripOldLabel");
        const newLabel = findChild(closeStripItem, "cueStripNewLabel");
        verify(oldLabel !== null && newLabel !== null, "the markers have no labels");
        const oldRect = Qt.rect(oldLabel.x, oldLabel.y, oldLabel.width, oldLabel.height);
        const newRect = Qt.rect(newLabel.x, newLabel.y, newLabel.width, newLabel.height);
        const overlap = oldRect.x < newRect.x + newRect.width && newRect.x < oldRect.x + oldRect.width
            && oldRect.y < newRect.y + newRect.height && newRect.y < oldRect.y + oldRect.height;
        verify(!overlap, "the labels of the two close markers overlap: old="
               + JSON.stringify(oldRect) + " new=" + JSON.stringify(newRect));
        // A loop's end markers are labelled like the cue's own.
        const loopStripItem = findChild(tracks.itemAt(1), "cueReviewStrip");
        const oldEndLabel = findChild(loopStripItem, "cueStripOldEndLabel");
        const newEndLabel = findChild(loopStripItem, "cueStripNewEndLabel");
        verify(oldEndLabel !== null, "the loop's old end marker has no label");
        verify(newEndLabel !== null, "the loop's new end marker has no label");
        compare(oldEndLabel.text, "old end");
        compare(newEndLabel.text, "new end");
        verify(oldEndLabel.visible && newEndLabel.visible, "the loop end labels are not visible");
        // The singular count reads "1 cue point", not "1 cue point(s)".
        compare(findChild(tracks.itemAt(1), "cueReviewOffBeat").text,
                "1 cue point not on a beat stays where it is.");
        review.close();
    }

    // A switch turned, or all of them: only the switches follow; the list,
    // its pictures and where it is scrolled to stay as they are.
    function test_aCueChoiceKeepsTheReviewWhereItIs() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const strip = {spanMs: 2000, columns: [{low: 0.5, mid: 0.2, high: 0.1}], oldBeats: [200, 700],
                       newBeats: [240, 740], oldCueMs: 700, newCueMs: 740};
        const tracks = [];
        for (let t = 0; t < 6; ++t) {
            tracks.push({id: "track" + t, title: "Track " + t, gridShiftMs: 40, oldBpm: 120, newBpm: 120,
                         moveCues: false, largestMoveMs: 40, offBeat: 0,
                         rows: [{label: "Hot cue 1", name: "", color: "", isLoop: false, oldText: "0:01.000",
                                 newText: "0:01.040", diffMs: 40, strip: strip}]});
        }
        fake.cueReview = tracks;
        const review = findChild(page, "cueReviewDialog");
        review.open();
        tryCompare(review, "opened", true);
        tryVerify(() => review.opacity === 1 && review.scale === 1);
        // The dialog hands its default button the focus in a call it puts
        // off when it opens. A key pressed on a switch before that call ran
        // loses the focus between press and release, and the switch never
        // turns. Calls put off run in the order they were asked for, so
        // this one runs after the dialog's.
        let dialogSettled = false;
        Qt.callLater(() => { dialogSettled = true; });
        tryVerify(() => dialogSettled);
        compare(findChild(page, "cueReviewDoneButton").activeFocus, true);
        const scroll = findChild(page, "cueReviewScroll");
        const flick = scroll.contentItem;
        tryVerify(() => flick.contentHeight > flick.height + 100, 2000, "the review scrolls");
        flick.contentY = 120;
        const repeater = findChild(page, "cueReviewTracks");
        const sections = [];
        for (let t = 0; t < 6; ++t) {
            sections.push(repeater.itemAt(t));
        }
        const firstStrip = findChild(sections[0], "cueReviewStrip");
        const switchOf = t => findChild(sections[t], "moveCuesSwitch");
        // Turned by hand (the keyboard: it may sit outside the scrolled
        // view), as onToggled sends it on.
        switchOf(2).forceActiveFocus();
        keyClick(Qt.Key_Space);
        compare(JSON.stringify(fake.calls), JSON.stringify([["moveCues", "track2", true]]));
        compare(switchOf(2).checked, true);
        compare(switchOf(1).checked, false);
        fake.setMoveCuesForAll(true);
        for (let t = 0; t < 6; ++t) {
            compare(switchOf(t).checked, true);
        }
        fake.setMoveCuesForAll(false);
        compare(switchOf(4).checked, false);
        compare(flick.contentY, 120);
        for (let t = 0; t < 6; ++t) {
            verify(repeater.itemAt(t) === sections[t], "section " + t + " not made again");
        }
        verify(findChild(sections[0], "cueReviewStrip") === firstStrip, "the picture not made again");
        review.close();
    }

    // Many tracks in the app's default height and in a low window: one
    // thing scrolls, the list, or the whole dialog where the list would
    // have no room left.
    function test_theCueReviewHasOneScrollArea_data() {
        return [{tag: "720", height: 720}, {tag: "600", height: 600}, {tag: "420", height: 420}];
    }
    function test_theCueReviewHasOneScrollArea(row) {
        const page = makePage(true);
        const win = testCase.Window.window;
        const was = win.height;
        win.height = row.height;
        page.height = row.height;
        const review = findChild(page, "cueReviewDialog");
        tryVerify(() => review.parent && review.parent.height === row.height, 5000, "the window is " + row.height);
        const strip = {spanMs: 2000, columns: [{low: 0.5, mid: 0.2, high: 0.1}], oldBeats: [200, 700],
                       newBeats: [240, 740], oldCueMs: 700, newCueMs: 740};
        const tracks = [];
        for (let t = 0; t < 12; ++t) {
            tracks.push({id: "track" + t, title: "Track " + t, gridShiftMs: 40, oldBpm: 120, newBpm: 120,
                         moveCues: false, largestMoveMs: 40, offBeat: 0,
                         rows: [{label: "Hot cue 1", name: "", color: "", isLoop: false, oldText: "0:01.000",
                                 newText: "0:01.040", diffMs: 40, strip: strip}]});
        }
        page.trackImportController.cueReview = tracks;
        review.open();
        tryCompare(review, "opened", true);
        waitForPolish(win);
        const outer = findChild(review, "seabassDialogScroller");
        const inner = findChild(page, "cueReviewScroll");
        const list = inner.contentItem;
        const numbers = () => "dialog " + outer.contentHeight + " in " + outer.height + ", list "
            + list.contentHeight + " in " + list.height;
        tryVerify(() => outer.interactive !== (list.contentHeight > list.height + 1), 2000, numbers());
        if (row.height >= 720) {
            compare(outer.interactive, false, "the list scrolls, not the dialog: " + numbers());
        }
        review.close();
        tryCompare(review, "visible", false);
        win.height = was;
        tryVerify(() => review.parent.height === was || !review.parent);
    }

    // The threshold: the result says apart what follows on its own and
    // what waits for a choice; the review asks first, then holds the
    // tracks under the threshold in a section closed until opened, their
    // switches on; "Apply to all" sends the spin box's value, and the
    // spin box alone sends nothing.
    function test_theCueThreshold() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const result = findChild(page, "reanalysisResultDialog");
        const reviewButton = findChild(page, "reanalysisReviewCuesButton");
        const ownSentence = "3 cue points or loops will follow the new grid on their own when you save, as they "
            + "move by less than 10 ms (tracks: 2).";
        const askedSentence = "On 1 track cue points or loops would move by 10 ms or more. They stay where they "
            + "are unless you choose to move them (cue points: 2).";
        const showResult = outcome => {
            fake.lastReanalysis = outcome;
            fake.reanalysisReady();
            tryCompare(result, "opened", true);
        };
        const closeResult = () => {
            result.close();
            tryCompare(result, "visible", false);
        };
        // Only tracks under the threshold: said, and the review offered all
        // the same, to look and switch off.
        showResult({playlist: "Peak", analysed: 2, leftAlone: 0, cueTracks: 2, cuesToMove: 3, autoCueTracks: 2,
                    autoCues: 3, askedCueTracks: 0, askedCues: 0, cueFollowThresholdMs: 10, gridChangedTooMuch: 0});
        compare(result.detailText, "Nothing is written until you save.\n\n" + ownSentence);
        compare(reviewButton.visible, true);
        closeResult();
        // Only tracks over it.
        showResult({playlist: "Peak", analysed: 1, leftAlone: 0, cueTracks: 1, cuesToMove: 2, autoCueTracks: 0,
                    autoCues: 0, askedCueTracks: 1, askedCues: 2, cueFollowThresholdMs: 10, gridChangedTooMuch: 0});
        compare(result.detailText, "Nothing is written until you save.\n\n" + askedSentence);
        compare(reviewButton.visible, true);
        closeResult();
        // Both, each its own sentence, and the grid that changed too much.
        showResult({playlist: "Peak", analysed: 4, leftAlone: 0, cueTracks: 3, cuesToMove: 5, autoCueTracks: 2,
                    autoCues: 3, askedCueTracks: 1, askedCues: 2, cueFollowThresholdMs: 10, gridChangedTooMuch: 1});
        compare(result.detailText, "Nothing is written until you save.\n\n" + ownSentence + "\n\n" + askedSentence
                + "\n\nOn 1 track the grid changed too much to carry cue points; it stays where it is.");
        closeResult();
        // A threshold of 0 asks about every track, and says no threshold.
        showResult({playlist: "Peak", analysed: 1, leftAlone: 0, cueTracks: 1, cuesToMove: 2, autoCueTracks: 0,
                    autoCues: 0, askedCueTracks: 1, askedCues: 2, cueFollowThresholdMs: 0, gridChangedTooMuch: 0});
        compare(result.detailText, "Nothing is written until you save.\n\nOn 1 track cue points or loops sat on a "
                + "beat of the old grid, which the new one has elsewhere. They stay where they are unless you choose "
                + "to move them (cue points: 2).");
        closeResult();

        const strip = {spanMs: 2000, columns: [{low: 0.5, mid: 0.2, high: 0.1}, {low: 0.9, mid: 0.3, high: 0.1}],
                       oldBeats: [200, 700, 1200, 1700], newBeats: [205, 705, 1205, 1705], oldCueMs: 700, newCueMs: 705};
        const track = (id, title, largest, on) => ({
            id: id, title: title, gridShiftMs: Math.round(largest), oldBpm: 120, newBpm: 120, moveCues: on,
            largestMoveMs: largest, offBeat: 0,
            rows: [{label: "Hot cue 1", name: "", color: "#00FF00", isLoop: false, oldText: "0:01.000",
                    newText: "0:01.005", diffMs: Math.round(largest), strip: strip}]});
        fake.cueReview = [track("far", "Far, Somebody", 40.2, false), track("near", "Near, Somebody", 4.6, true),
                          track("edge", "Edge, Somebody", 9.9, true)];
        fake.calls = [];
        const review = findChild(page, "cueReviewDialog");
        review.open();
        tryCompare(review, "opened", true);
        tryVerify(() => review.opacity === 1 && review.scale === 1);
        // The dialog gives Done the focus once open; a key before that
        // would land there.
        tryVerify(() => findChild(page, "cueReviewDoneButton").activeFocus);
        // and once more when the footer is first laid out.
        waitForRendering(page);
        // Asked first: the track over the threshold.
        const asked = findChild(page, "cueReviewTracks");
        compare(asked.count, 1);
        compare(findChild(asked.itemAt(0), "cueReviewTrackTitle").text, "Far, Somebody");
        compare(findChild(asked.itemAt(0), "moveCuesSwitch").checked, false);
        // Then the tracks under it, closed, counted in the heading.
        const heading = findChild(page, "cueReviewOwnHeading");
        const own = findChild(page, "cueReviewOwnTracks");
        compare(heading.visible, true);
        compare(heading.text, "Moves of less than 10 ms: 2 tracks");
        compare(findChild(page, "cueReviewAskedHeading").text, "Moves of 10 ms or more: 1 track");
        const keptLine = findChild(page, "cueReviewKeptByHand");
        compare(keptLine.visible, false);
        compare(own.count, 0);
        // A choice made while it is closed is what its switch shows once
        // opened, not the list as it was made.
        fake.setMoveCues("edge", false);
        fake.calls = [];
        // By the keyboard: below the first track it may sit outside the
        // scrolled view.
        heading.forceActiveFocus();
        // The count below says the key reached it, not another item.
        tryVerify(() => heading.activeFocus, 1000, "the heading has the focus");
        keyClick(Qt.Key_Space);
        tryCompare(own, "count", 2);
        compare(findChild(own.itemAt(0), "cueReviewTrackTitle").text, "Near, Somebody");
        compare(findChild(own.itemAt(0), "moveCuesSwitch").checked, true);
        compare(findChild(own.itemAt(1), "moveCuesSwitch").checked, false);
        verify(findChild(own.itemAt(1), "cueReviewStrip") !== null, "its cue has its picture");
        // The largest move, rounded down: 9.9 is under 10 and says so.
        compare(findChild(own.itemAt(1), "cueReviewTrackShift").text, "The cue points move by up to 9 ms.");
        waitForRendering(page);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(page).save(screenshotDir + "/browse_cue_review_threshold.png");
        }
        // The spin box alone changes nothing; Apply to all sends its value.
        const spin = findChild(page, "cueReviewThresholdSpin");
        compare(spin.value, 10);
        compare(spin.displayText, "10 ms");
        compare(spin.from, 0);
        compare(spin.to, 100);
        spin.forceActiveFocus();
        for (let i = 0; i < 5; ++i) {
            keyClick(Qt.Key_Up);
        }
        compare(spin.value, 15);
        compare(JSON.stringify(fake.calls), JSON.stringify([]));
        spin.value = 50;
        findChild(page, "cueReviewApplyThreshold").clicked();
        compare(JSON.stringify(fake.calls), JSON.stringify([["applyCueThreshold", 50]]));
        // Every track is under 50 now: all in the section, under a heading
        // that says the size of their moves. Those the threshold decides
        // are on; the one switched off by hand stays off, and a line
        // under the buttons says one track kept its choice.
        tryCompare(asked, "count", 0);
        compare(findChild(page, "cueReviewAskedHeading").visible, false);
        compare(heading.text, "Moves of less than 50 ms: 3 tracks");
        tryCompare(own, "count", 3);
        const ownSwitch = title => {
            for (let t = 0; t < own.count; ++t) {
                if (findChild(own.itemAt(t), "cueReviewTrackTitle").text === title) {
                    return findChild(own.itemAt(t), "moveCuesSwitch");
                }
            }
            return null;
        };
        compare(ownSwitch("Far, Somebody").checked, true);
        compare(ownSwitch("Near, Somebody").checked, true);
        compare(ownSwitch("Edge, Somebody").checked, false);
        compare(keptLine.visible, true);
        compare(keptLine.text, "1 track kept the choice you made by hand.");
        verify(waitForPolish(page.Window.window));
        verify(keptLine.width > 0 && keptLine.height > 0, "the line has room: " + keptLine.width + "x" + keptLine.height);
        const applyButton = findChild(page, "cueReviewApplyThreshold");
        verify(keptLine.mapToItem(null, 0, 0).y >= applyButton.mapToItem(null, 0, applyButton.height).y,
               "the line sits under the buttons");
        // A choice made in the section stays the section's: the switch
        // turns, the list is not made again.
        const first = own.itemAt(0);
        findChild(first, "moveCuesSwitch").forceActiveFocus();
        keyClick(Qt.Key_Space);
        compare(JSON.stringify(fake.calls.slice(-1)), JSON.stringify([["moveCues", "far", false]]));
        verify(own.itemAt(0) === first, "the section not made again");
        compare(findChild(first, "moveCuesSwitch").checked, false);
        // Move all is the person's choice for every track: the line goes.
        findChild(page, "cueReviewAllOn").clicked();
        compare(keptLine.visible, false);
        compare(ownSwitch("Edge, Somebody").checked, true);
        // While a save writes, no switch or button can be used.
        fake.saveWriting = true;
        for (const name of ["cueReviewApplyThreshold", "cueReviewAllOn", "cueReviewAllOff"]) {
            compare(findChild(page, name).enabled, false, name);
        }
        for (let t = 0; t < own.count; ++t) {
            compare(findChild(own.itemAt(t), "moveCuesSwitch").enabled, false);
        }
        fake.saveWriting = false;
        compare(findChild(first, "moveCuesSwitch").enabled, true);
        compare(applyButton.enabled, true);
        review.close();
        tryCompare(review, "visible", false);
    }

    // ---- The staged batch in the track list, one bar, the keyboard ----

    // A picture, as the import's covers come: a small JPEG in a folder of
    // the computer's, by its path.
    readonly property string tinyCover: browseFixture.distinctArtwork(7)
    readonly property string newOneId: "addcue:import-track:/Contents/Newcomer/First/new one.mp3"
    readonly property string newTwoId: "addcue:import-track:/Contents/Newcomer/First/new two.mp3"
    function newRow(id, title, seconds, bpm, key, cover) {
        return {changeId: id, existing: false, filePath: "/nonexistent/HELD" + id.substring(id.indexOf("/")),
                title: title, artist: "Newcomer", album: "First", durationSeconds: seconds, bpm: bpm, key: key,
                artworkPath: cover, bitrate: 320};
    }

    // A page on a library of four tracks with files, all in "Held
    // Playlist", its scan done, a stand-in import controller on it.
    function makeHeldPage() {
        realAppSettings.experimentalFeaturesEnabled = true;
        browseFixture.holdCues(4, false, true);
        browseFixture.releaseCues();
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1000, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER", enginePath: "/nonexistent/TESTSTICK/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings});
        verify(page !== null);
        page.trackImportController = createTemporaryObject(fakeImportComponent, testCase);
        tryCompare(findChild(page, "trackListView"), "count", 4);
        const scan = findChild(page, "scanController");
        tryVerify(() => scan.playlistNames.indexOf("Held Playlist") >= 0 && !scan.busy && !scan.cuesPending);
        // "All tracks", whatever an earlier test left remembered.
        page.selectPlaylist(0, "");
        return page;
    }

    // Two new tracks staged into "Held Playlist" at its second place.
    function stageTwoIntoHeld(fake) {
        fake.stagedPlaylist = "Held Playlist";
        fake.stagedCount = 2;
        fake.newTracks = 2;
        fake.stagedImport = {playlist: "Held Playlist", isNew: false, atIndex: 1, landed: [],
                             rows: [newRow(testCase.newOneId, "New One", 301, 125.5, "8A", testCase.tinyCover),
                                    newRow(testCase.newTwoId, "New Two", 299, 0, "", "")]};
        fake.pendingRevision++;
    }

    function sidebarRow(page, name) {
        const list = findChild(page, "playlistList");
        let found = null;
        (function walk(item) {
            if (found === null && item.acceptsFileDrop !== undefined && item.name === name) {
                found = item;
            }
            for (let i = 0; found === null && i < item.children.length; ++i) {
                walk(item.children[i]);
            }
        })(list.contentItem);
        return found;
    }

    function titles(page) {
        const tracks = findChild(page, "scanController").tracks;
        const shown = [];
        for (let i = 0; i < tracks.trackCount(); ++i) {
            shown.push(tracks.trackAt(i).title);
        }
        return shown.join("|");
    }

    // The tracks of a staged import show in their playlist before Save,
    // at the place the save gives them, with what is known of them, in
    // the staged look and marked new; the playlist's count and "All
    // tracks" count them. In "All tracks" they come last.
    function test_stagedTracksShowInTheList() {
        const page = makeHeldPage();
        const fake = page.trackImportController;
        const list = findChild(page, "trackListView");
        page.selectPlaylist(1, "Held Playlist");
        tryCompare(list, "count", 4);
        stageTwoIntoHeld(fake);
        tryCompare(list, "count", 6);
        compare(titles(page), "Held Track 1000|New One|New Two|Held Track 1001|Held Track 1002|Held Track 1003");
        const tracks = findChild(page, "scanController").tracks;
        const one = tracks.trackAt(1);
        compare(one.pendingImport, true);
        compare(one.importChangeId, testCase.newOneId);
        compare(one.artist, "Newcomer");
        compare(one.album, "First");
        compare(one.durationSeconds, 301);
        compare(one.bpm, 125.5);
        compare(one.key, "8A");
        // The list is handed the file, as a stick track's cover: a short
        // string, not the picture.
        verify(one.artworkPath.startsWith("file:") && one.artworkPath.endsWith("/a7.jpg"), one.artworkPath);
        compare(tracks.trackAt(0).pendingImport, false);
        compare(tracks.trackAt(0).importChangeId, "");
        verify(waitForPolish(page.Window.window), "the rows are laid out");
        const stagedRow = list.itemAtIndex(1);
        const savedRow = list.itemAtIndex(0);
        verify(stagedRow !== null && savedRow !== null);
        compare(findChild(stagedRow, "pendingImportBadge").visible, true);
        compare(findChild(savedRow, "pendingImportBadge").visible, false);
        const stagedTitle = findChild(stagedRow, "rowTitle");
        compare(stagedTitle.font.italic, true, "the staged look, as a staged add has it");
        compare(String(stagedTitle.color), String(Theme.textMuted));
        verify(String(findChild(savedRow, "rowTitle").color) !== String(Theme.textMuted));
        compare(findChild(savedRow, "rowTitle").font.italic, false);
        tryCompare(findChild(stagedRow, "rowArtwork"), "drawn", true, 5000, "the file's cover shows");
        // Counted where staged adds are: the playlist's count, and "All
        // tracks" by the new tracks.
        const held = sidebarRow(page, "Held Playlist");
        verify(held !== null);
        compare(findChild(held, "playlistRowCount").text, "4 (6)");
        const all = sidebarRow(page, "All tracks");
        verify(all !== null);
        compare(findChild(all, "playlistRowCount").text, "4 (6)");
        // The pointer off the rows: the picture shows them as they rest.
        mouseMove(page, 2, page.height - 2);
        waitForRendering(page);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(page).save(screenshotDir + "/browse_import_staged_rows.png");
        }
        page.selectPlaylist(0, "");
        tryCompare(list, "count", 6);
        compare(titles(page), "Held Track 1000|Held Track 1001|Held Track 1002|Held Track 1003|New One|New Two");
        // Taken back: gone.
        fake.stagedImport = ({});
        fake.stagedCount = 0;
        fake.newTracks = 0;
        fake.pendingRevision++;
        tryCompare(list, "count", 4);
        compare(findChild(all, "playlistRowCount").text, "4");
    }

    // After Save the rows the save wrote stay as they were until the page
    // has read the stick again, and one the stick's read already lists is
    // never shown twice.
    function test_savedRowsStayUntilTheStickIsReadAgain() {
        const page = makeHeldPage();
        const fake = page.trackImportController;
        const list = findChild(page, "trackListView");
        const written = newRow(testCase.newOneId, "New One", 301, 125.5, "8A", "");
        const alreadyRead = newRow("addcue:import-track:/Contents/held-1001.mp3", "Held Track 1001", 201, 0, "", "");
        compare(alreadyRead.filePath, "/nonexistent/HELD/Contents/held-1001.mp3");
        fake.stagedImport = {playlist: "", isNew: false, atIndex: -1, rows: [], landed: [written, alreadyRead]};
        fake.pendingRevision++;
        tryCompare(list, "count", 5);
        compare(titles(page), "Held Track 1000|Held Track 1001|Held Track 1002|Held Track 1003|New One");
        page.rescan();
        tryVerify(() => !findChild(page, "scanController").busy, 10000);
        tryCompare(list, "count", 4);
        compare(titles(page), "Held Track 1000|Held Track 1001|Held Track 1002|Held Track 1003");
    }

    // A row not on the stick yet does not play, open its details or drag
    // until Save, and says so; its menu has what waits disabled, and
    // "Don't import", which takes that one track back.
    function test_aStagedRowWaitsForTheSave() {
        const page = makeHeldPage();
        const fake = page.trackImportController;
        const list = findChild(page, "trackListView");
        page.selectPlaylist(1, "Held Playlist");
        stageTwoIntoHeld(fake);
        tryCompare(list, "count", 6);
        verify(waitForPolish(page.Window.window), "the rows are laid out");
        const row = list.itemAtIndex(1);
        const saved = list.itemAtIndex(0);
        compare(row.pendingImport, true);
        compare(page.trackDragCard.canDrag(row), false, "it is not dragged");
        compare(page.trackDragCard.canDrag(saved), true);
        mouseClick(findChild(row, "rowTitle"));
        compare(findChild(page, "scanController").tracks.isSelected(row.sourceId), true, "a click selects it");
        mouseDoubleClickSequence(findChild(row, "rowTitle"));
        compare(page.trackPanelOpen, false, "no details of the stick's for it yet");
        mouseClick(findChild(row, "rowArtwork"));
        compare(realPlayback.hasTrack, false, "nothing plays");
        mouseMove(findChild(row, "rowTitle"));
        tryCompare(row, "waitTipShown", true);
        compare(page.afterSaveText, "Not on the stick yet. Playing, editing and dragging it are available after saving.");
        mouseMove(findChild(row, "rowArtwork"));
        tryCompare(findChild(row, "rowPlayButton"), "visible", true);
        compare(findChild(row, "rowPlayButton").enabled, false, "Play there, and not to be pressed");
        compare(page.dontImportText(row), "Don't import", "what its menu button says");

        const menu = findChild(page, "trackMenu");
        page.openTrackMenu(row, row);
        tryCompare(menu, "opened", true);
        compare(findChild(page, "trackDetailsItem").enabled, false);
        compare(findChild(page, "trackDetailsItem").text, "Track Details (after saving)");
        compare(findChild(row, "trackRowDetailsButton").enabled, false, "nor by the arrow");
        compare(findChild(page, "mergeTrackItem").enabled, false);
        compare(findChild(page, "mergeTrackItem").text, "Merge with another track... (after saving)");
        compare(findChild(page, "findMatchingItem").enabled, false);
        compare(findChild(page, "addToAfterSaveItem").visible, true);
        compare(findChild(page, "addToAfterSaveItem").enabled, false);
        compare(findChild(page, "removeFromPlaylistItem").visible, false);
        const dontImport = findChild(page, "dontImportItem");
        compare(dontImport.visible, true);
        compare(dontImport.text, "Don't import");
        dontImport.triggered();
        compare(JSON.stringify(fake.calls), JSON.stringify([["dropTrack", testCase.newOneId]]));
        menu.close();
        tryCompare(menu, "visible", false);
        // A track of the stick's keeps its own menu.
        page.openTrackMenu(saved, saved);
        tryCompare(menu, "opened", true);
        compare(findChild(page, "dontImportItem").visible, false);
        compare(findChild(page, "removeFromPlaylistItem").visible, true);
        compare(findChild(page, "addToAfterSaveItem").visible, false);
        compare(findChild(page, "findMatchingItem").enabled, true);
        menu.close();
    }

    // Several selected, some of them the import's (#564): those are taken
    // out of it in one call, and whatever else is done with the selection
    // says that they stay as they are.
    function test_severalWithRowsOfTheImport() {
        const page = makeHeldPage();
        const fake = page.trackImportController;
        const list = findChild(page, "trackListView");
        const tracks = findChild(page, "scanController").tracks;
        page.selectPlaylist(1, "Held Playlist");
        stageTwoIntoHeld(fake);
        tryCompare(list, "count", 6);
        verify(waitForPolish(page.Window.window), "the rows are laid out");
        tracks.selectAll();
        compare(tracks.selectedCount, 6);
        const row = list.itemAtIndex(0);
        compare(row.pendingImport, false);

        const said = "2 of the 6 selected tracks stay as they are: 2 waiting to be imported.";
        const actionBefore = realAppSettings.deleteKeyAction;
        realAppSettings.deleteKeyAction = "ask";
        page.deleteSelected();
        realAppSettings.deleteKeyAction = actionBefore;
        const question = findChild(page, "deleteKeyDialog");
        tryCompare(question, "opened", true);
        compare(question.headline, "Take 4 of the 6 selected tracks out of \"Held Playlist\", or delete 4 of the 6 "
                + "from the stick?");
        verify(question.detailText.indexOf(said) === 0, question.detailText);
        question.reject();
        tryCompare(question, "visible", false);

        const card = findChild(page, "trackDragItem");
        card.arm(row, row, 1, 1);
        page.takeSelectedAlong(row);
        compare(card.tracks.length, 4);
        compare(card.leftOut, said);

        page.openMenuOf(row, row);
        const menu = findChild(page, "tracksMenu");
        tryCompare(menu, "opened", true);
        compare(findChild(page, "tracksRemoveItem").text, "Remove 4 of 6 Tracks from \"Held Playlist\"");
        const dontImport = findChild(page, "tracksDontImportItem");
        compare(dontImport.visible, true);
        compare(dontImport.text, "Don't Import 2 of 6 Tracks");
        fake.calls = [];
        dontImport.triggered();
        compare(fake.drops, 1, "one call");
        compare(JSON.stringify(fake.calls), JSON.stringify([["dropTrack", testCase.newOneId], ["dropTrack", testCase.newTwoId]]));
        menu.close();
        tryCompare(menu, "visible", false);
    }

    // Browse's track search and playlist filter (#106) over a staged
    // batch: a staged row is shown when it matches the search and hidden
    // when it does not, as the stick's rows are; the list counts what it
    // shows, the playlist's count in the sidebar stays the playlist's;
    // "Don't import" takes back a row found by the search; the playlist
    // filter narrows the sidebar alone and leaves the batch in the list.
    function test_aStagedRowUnderTheSearchAndTheFilter() {
        const page = makeHeldPage();
        const fake = page.trackImportController;
        const list = findChild(page, "trackListView");
        const search = findChild(page, "searchField");
        const playlistFilter = findChild(page, "playlistFilterField");
        verify(search !== null && playlistFilter !== null);
        page.selectPlaylist(1, "Held Playlist");
        stageTwoIntoHeld(fake);
        tryCompare(list, "count", 6);

        // By its title: that staged row alone.
        search.text = "new two";
        tryCompare(list, "count", 1);
        compare(titles(page), "New Two");
        const tracks = findChild(page, "scanController").tracks;
        compare(tracks.trackCount(), list.count, "the list counts what it shows");
        compare(tracks.trackAt(0).pendingImport, true);
        compare(tracks.trackAt(0).importChangeId, testCase.newTwoId);
        compare(findChild(sidebarRow(page, "Held Playlist"), "playlistRowCount").text, "4 (6)",
                "the playlist's count is the playlist's, not the search's");
        // "Don't import" on the row the search found.
        verify(waitForPolish(page.Window.window), "the rows are laid out");
        const row = list.itemAtIndex(0);
        verify(row !== null && row.pendingImport === true);
        const menu = findChild(page, "trackMenu");
        page.openTrackMenu(row, row);
        tryCompare(menu, "opened", true);
        const dontImport = findChild(page, "dontImportItem");
        compare(dontImport.visible, true);
        compare(dontImport.text, "Don't import");
        dontImport.triggered();
        compare(JSON.stringify(fake.calls), JSON.stringify([["dropTrack", testCase.newTwoId]]));
        menu.close();
        tryCompare(menu, "visible", false);

        // By the artist both new rows have: both, in their staged places.
        search.text = "newcomer";
        tryCompare(list, "count", 2);
        compare(titles(page), "New One|New Two");
        // By a title of the stick's: no staged row.
        search.text = "held track 1001";
        tryCompare(list, "count", 1);
        compare(titles(page), "Held Track 1001");
        compare(tracks.trackAt(0).pendingImport, false);
        // Nothing matches: the list says so, in this playlist.
        search.text = "nothing is called this";
        tryCompare(list, "count", 0);
        const empty = findChild(page, "trackListEmptyState");
        tryCompare(empty, "visible", true);
        compare(empty.text, "No tracks in this playlist match.");
        search.text = "";
        tryCompare(list, "count", 6);

        // The playlist filter narrows the sidebar, not the tracks.
        playlistFilter.text = "held";
        tryVerify(() => sidebarRow(page, "Held Playlist") !== null);
        compare(findChild(sidebarRow(page, "Held Playlist"), "playlistRowCount").text, "4 (6)");
        playlistFilter.text = "zzz";
        tryVerify(() => sidebarRow(page, "Held Playlist") === null);
        compare(list.count, 6, "the batch stays in the list the filter does not narrow");
        playlistFilter.text = "";

        // Under "All tracks" the search finds the new rows at the end.
        page.selectPlaylist(0, "");
        search.text = "new";
        tryCompare(list, "count", 2);
        compare(titles(page), "New One|New Two");
        compare(findChild(sidebarRow(page, "All tracks"), "playlistRowCount").text, "4 (6)");
        search.text = "";
        tryCompare(list, "count", 6);
    }

    // Into a playlist the save makes: a track of the stick's shows as an
    // add does, and the last row's "Don't import" says the playlist goes
    // with it.
    function test_theLastRowTakesTheNewPlaylistBack() {
        const page = makeHeldPage();
        const fake = page.trackImportController;
        const list = findChild(page, "trackListView");
        fake.stagedPlaylist = "Fresh";
        fake.stagedPlaylistIsNew = true;
        fake.stagedCount = 1;
        fake.newTracks = 0;
        fake.stagedImport = {playlist: "Fresh", isNew: true, atIndex: -1, landed: [],
                             rows: [{changeId: "addcue:import:add-to-playlist:Fresh", existing: true,
                                     filePath: "/nonexistent/HELD/Contents/held-1002.mp3", title: "Held Track 1002"}]};
        fake.pendingRevision++;
        page.selectPlaylist(-1, "Fresh");
        tryCompare(list, "count", 1);
        const tracks = findChild(page, "scanController").tracks;
        compare(tracks.trackAt(0).title, "Held Track 1002");
        compare(tracks.trackAt(0).pendingAddition, true, "the stick's track, staged into it");
        compare(tracks.trackAt(0).pendingImport, false);
        compare(tracks.trackAt(0).importChangeId, "addcue:import:add-to-playlist:Fresh");
        verify(waitForPolish(page.Window.window), "the row is laid out");
        const menu = findChild(page, "trackMenu");
        page.openTrackMenu(list.itemAtIndex(0), list.itemAtIndex(0));
        tryCompare(menu, "opened", true);
        compare(findChild(page, "dontImportItem").text, "Don't add to \"Fresh\" (the new playlist is not made either)");
        compare(findChild(page, "removeFromPlaylistItem").visible, false);
        menu.close();
        tryCompare(menu, "visible", false);
        fake.stagedImport = {playlist: "Fresh", isNew: true, atIndex: -1, landed: [],
                             rows: [newRow(testCase.newOneId, "New One", 301, 125.5, "8A", "")]};
        fake.pendingRevision++;
        tryVerify(() => tracks.trackAt(0).title === "New One");
        verify(waitForPolish(page.Window.window), "the row is laid out");
        page.openTrackMenu(list.itemAtIndex(0), list.itemAtIndex(0));
        tryCompare(menu, "opened", true);
        tryCompare(findChild(page, "dontImportItem"), "text", "Don't import (the new playlist \"Fresh\" is not made either)");
        menu.close();
    }

    // One bar for the whole run, as the strip shows it from what the
    // controller says: busy, with no share, until the run's work is
    // counted (progressPlanned); then the run's share (progressFraction),
    // never the step's count, which starts again at each step. The steps
    // done keep their counts in the panel.
    function test_oneBarAcrossTheSteps() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const strip = findChild(page, "importProgress");
        const bar = findChild(strip, "passiveProgressBar");
        fake.progressStep = "stick";
        fake.busy = true;
        tryCompare(strip, "visible", true);
        compare(bar.indeterminate, true, "the stick being read: how far cannot be told yet");
        fake.progressStep = "files";
        fake.progressDone = 3;
        fake.progressTotal = 10;
        compare(bar.indeterminate, true, "the files counted, the run not planned yet");
        fake.progressPlanned = true;
        fake.progressFraction = 0.12;
        compare(bar.indeterminate, false, "planned: a bar with an end");
        fuzzyCompare(bar.value, 0.12, 0.0001);
        fake.progressDone = 10;
        fake.progressFraction = 0.2;
        fuzzyCompare(bar.value, 0.2, 0.0001, "the run's share, not the step's 10 of 10");
        fake.progressStep = "check";
        fake.progressDone = 0;
        fake.progressTotal = 0;
        fake.progressFraction = 0.25;
        compare(bar.indeterminate, false, "a step that cannot count is still on the run's bar");
        fuzzyCompare(bar.value, 0.25, 0.0001);
        fake.progressStep = "analysis";
        fake.progressDone = 2;
        fake.progressTotal = 5;
        fake.progressFraction = 0.55;
        fuzzyCompare(bar.value, 0.55, 0.0001, "not the step's 2 of 5");
        compare(strip.expanded, true, "a run starts as the panel");
        fake.progressFiles = ["d four.wav", "e five.wav"];
        fake.progressFile = "c three.wav";
        compare(strip.steps.map(s => s.count).join("|"), "|10 of 10 done||2 of 5 done");
        verify(waitForPolish(page.Window.window), "the open panel is laid out");
        waitForRendering(page);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(page).save(screenshotDir + "/browse_import_one_bar.png");
        }
        fake.busy = false;
        tryCompare(strip, "visible", false);
    }

    // The same with the real controller and the real work, on a copy of
    // the fixture stick and three made-up WAV files: sampled on every move
    // from the drop to what is staged.
    function test_oneBarWithTheRealController() {
        realAppSettings.experimentalFeaturesEnabled = true;
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1000, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings});
        verify(page !== null);
        const controller = createTemporaryObject(realImportComponent, testCase);
        page.trackImportController = controller;
        tryVerify(() => !findChild(page, "scanController").busy, 30000, "the stick is read");
        const computer = stickFixture.scratchDirectory();
        verify(computer.length > 0);
        const files = [];
        for (let i = 0; i < 3; ++i) {
            const file = computer + "/bar " + i + ".wav";
            verify(artworkFixture.writeNoiseWav(file, 4 + 3 * i, 0, 11 + i));
            // A file: address on Windows too ("file://" + "C:/..." names a host).
            files.push(file.startsWith("/") ? "file://" + file : "file:///" + file);
        }
        const strip = findChild(page, "importProgress");
        const bar = findChild(strip, "passiveProgressBar");
        const samples = [];
        const stepsSeen = [];
        // The bar while the files are analysed: it moves there too.
        const analysing = [];
        // Whether the run had its plan, at each move.
        const planned = [];
        const record = () => {
            if (controller.busy) {
                samples.push(controller.progressFraction);
                if (controller.progressStep === "analysis" && controller.progressFraction < 1) {
                    analysing.push(controller.progressFraction);
                }
                if (stepsSeen.indexOf(controller.progressStep) < 0) {
                    stepsSeen.push(controller.progressStep);
                }
                // The strip shows the same: busy until the run is planned.
                planned.push(controller.progressPlanned);
                if (strip.running) {
                    compare(bar.indeterminate, !controller.progressPlanned);
                    if (controller.progressPlanned) {
                        fuzzyCompare(bar.value, controller.progressFraction, 0.0001);
                    }
                }
            }
        };
        controller.progressChanged.connect(record);
        page.importFiles(files, "", false, -1);
        verify(controller.busy, controller.errorMessage);
        tryCompare(controller, "busy", false, 120000);
        controller.progressChanged.disconnect(record);
        compare(controller.errorMessage, "");
        compare(controller.stagedCount, 3);
        verify(stepsSeen.indexOf("files") >= 0 && stepsSeen.indexOf("analysis") >= 0, stepsSeen.join(" "));
        verify(samples.length > 5, "sampled through the run: " + samples.length);
        for (let i = 1; i < samples.length; ++i) {
            verify(samples[i] >= samples[i - 1], "the bar never goes back: " + samples.join(" "));
        }
        fuzzyCompare(samples[samples.length - 1], 1, 0.0001);
        verify(samples.filter(v => v >= 1).length === 1, "it reaches the end once, at the end: " + samples.join(" "));
        verify(planned[0] === false, "the stick being read: no plan yet");
        const firstPlanned = planned.indexOf(true);
        verify(firstPlanned > 0 && planned.slice(firstPlanned).every(p => p), "planned once, and from then on: "
               + planned.join(" "));
        verify(samples.slice(0, firstPlanned).every(v => v === 0), "no share before the plan: " + samples.join(" "));
        verify(analysing.length > 1 && analysing[analysing.length - 1] > analysing[0],
               "the analysis moves the bar: " + analysing.join(" "));
        const dialog = findChild(page, "importResultDialog");
        tryCompare(dialog, "opened", true);
        dialog.close();
        tryCompare(dialog, "visible", false);
        controller.dropStaged();
        compare(controller.stagedCount, 0);
    }

    // Analyse again's refusals are headed as Analyse again's, the import's
    // as the import's.
    function test_analyseAgainHasItsOwnHeadings() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const message = findChild(page, "playlistEditMessage");
        fake.errorSource = "reanalysis";
        fake.errorMessage = "Tracks are being analysed again already.";
        tryCompare(message, "opened", true);
        compare(message.title, "Not analysed again");
        compare(message.headline, "Tracks are being analysed again already.");
        message.close();
        tryCompare(message, "visible", false);
        fake.errorSource = "import";
        fake.errorMessage = "An import is being prepared already.";
        tryCompare(message, "opened", true);
        compare(message.title, "Not imported");
        message.close();
    }

    // By keyboard: Tab reaches the strip and, open, its Cancel; Return,
    // Enter and Space open and close it, Escape closes it. Escape anywhere
    // else on the page stops the run, but not in the search field, and not
    // over a dialog, which keeps its Escape.
    function test_theImportByKeyboard() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const strip = findChild(page, "importProgress");
        fake.progressStep = "files";
        fake.progressDone = 1;
        fake.progressTotal = 4;
        fake.busy = true;
        tryCompare(strip, "visible", true);
        // It starts as the panel, the keyboard on it: Escape, the strip.
        tryCompare(strip, "activeFocus", true);
        compare(strip.expanded, true);
        keyClick(Qt.Key_Escape);
        compare(strip.expanded, false);
        verify(waitForPolish(page.Window.window), "the strip is laid out");
        findChild(page, "trackListView").forceActiveFocus();
        let presses = 0;
        while (!strip.activeFocus && presses < 80) {
            keyClick(Qt.Key_Tab);
            ++presses;
        }
        verify(strip.activeFocus, "Tab reaches the strip");
        keyClick(Qt.Key_Space);
        compare(strip.expanded, true);
        keyClick(Qt.Key_Return);
        compare(strip.expanded, false);
        keyClick(Qt.Key_Enter);
        compare(strip.expanded, true);
        const cancel = findChild(strip, "passiveProgressCancel");
        keyClick(Qt.Key_Tab);
        tryCompare(findChild(strip, "passiveProgressMinimise"), "activeFocus", true);
        keyClick(Qt.Key_Tab);
        tryCompare(cancel, "activeFocus", true);
        // Escape on the open panel closes it, and stops nothing.
        keyClick(Qt.Key_Escape);
        compare(strip.expanded, false);
        compare(JSON.stringify(fake.calls), "[]");
        // Return on Cancel stops the run.
        strip.forceActiveFocus();
        keyClick(Qt.Key_Space);
        compare(strip.expanded, true);
        keyClick(Qt.Key_Tab);
        keyClick(Qt.Key_Tab);
        tryCompare(cancel, "activeFocus", true);
        keyClick(Qt.Key_Return);
        compare(JSON.stringify(fake.calls), JSON.stringify([["cancel"]]));
        keyClick(Qt.Key_Escape);
        compare(strip.expanded, false);
        // Escape in the search field is the field's.
        const search = findChild(page, "searchField");
        page.openSearch();
        tryCompare(search, "activeFocus", true);
        keyClick(Qt.Key_Escape);
        compare(JSON.stringify(fake.calls), JSON.stringify([["cancel"]]), "no cancel from a text field");
        // Anywhere else on the page it stops the run.
        findChild(page, "trackListView").forceActiveFocus();
        keyClick(Qt.Key_Escape);
        compare(JSON.stringify(fake.calls), JSON.stringify([["cancel"], ["cancel"]]));
        // A dialog over the page keeps its Escape.
        fake.lastResult = {staged: 1, megabytes: 1, playlist: "", playlistIsNew: false, note: "", notImported: [],
                           possibleDuplicates: 0};
        fake.resultReady();
        const dialog = findChild(page, "importResultDialog");
        tryCompare(dialog, "opened", true);
        keyClick(Qt.Key_Escape);
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(fake.calls), JSON.stringify([["cancel"], ["cancel"]]), "the dialog's Escape, not the run's");
        // Its buttons by Tab and Return: Take back.
        fake.resultReady();
        tryCompare(dialog, "opened", true);
        const takeBack = findChild(page, "importTakeBackButton");
        presses = 0;
        while (!takeBack.activeFocus && presses < 20) {
            keyClick(Qt.Key_Tab);
            ++presses;
        }
        verify(takeBack.activeFocus, "Tab reaches Take back");
        keyClick(Qt.Key_Return);
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(fake.calls), JSON.stringify([["cancel"], ["cancel"], ["drop"]]));
        // Idle, Escape stops nothing.
        fake.busy = false;
        tryCompare(strip, "visible", false);
        findChild(page, "trackListView").forceActiveFocus();
        keyClick(Qt.Key_Escape);
        compare(fake.calls.length, 3);
    }

    // ---- Escape, the stick's tracks of a batch, the rows a save wrote ----

    Component {
        id: commentEditorComponent
        TrackCommentEditor {}
    }

    // The drag card's parts as tst_ScanPage drives them: a press on a row,
    // moved past the threshold onto a sidebar row in steps, let go there.
    function dropRow(page, name) {
        const list = findChild(page, "playlistList");
        let found = null;
        (function walk(item) {
            if (found === null && item.acceptsTrackDrop !== undefined && item.name === name) {
                found = item;
            }
            for (let i = 0; found === null && i < item.children.length; ++i) {
                walk(item.children[i]);
            }
        })(list.contentItem);
        verify(found !== null, "a sidebar row for " + name);
        // The open panel leaves the first playlist in sight: not scrolled to.
        const top = found.mapToItem(list, 0, 0).y;
        verify(top >= 0 && top + found.height <= list.height + 0.5, name + " can be seen whole: " + top + " of " + list.height);
        return found;
    }
    function dragAndDrop(row, target) {
        const start = Qt.point(Theme.iconSizeNormal + 3 * Theme.rowSpacing, row.height / 2);
        mousePress(row, start.x, start.y, Qt.LeftButton);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(row, start.x - 6 * i, start.y + 2 * i, 0, Qt.LeftButton);
        }
        const p = target.mapToItem(row, target.width / 2, target.height / 2);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(row, p.x + (4 - i) * 12, p.y + (4 - i) * 6, 0, Qt.LeftButton);
        }
        mouseRelease(row, p.x + 1, p.y, Qt.LeftButton);
    }

    // In a window of the size Seabass opens with (720 high), "Artists",
    // "Albums" and three playlists are in sight above the open panel (#554).
    function test_playlistsStayInSightAboveTheOpenPanel() {
        const page = makeHeldPage();
        page.height = 720;
        const fake = page.trackImportController;
        fake.progressStep = "files";
        fake.progressTotal = 4;
        fake.busy = true;
        tryCompare(findChild(page, "importProgress"), "expanded", true);
        verify(waitForPolish(page.Window.window), "the panel is laid out");
        const row = dropRow(page, "Held Playlist");
        const list = findChild(page, "playlistList");
        const top = row.mapToItem(list, 0, 0).y;
        verify(top + 3 * row.height <= list.height, "room for three playlists: " + top + " of " + list.height);
        fake.busy = false;
    }

    // The open panel lies over the foot of the tracks: the last row can be
    // scrolled clear of it, seen whole and picked up there. Minimised, the
    // list is back where it can be.
    function test_theLastRowsScrollClearOfTheOpenPanel() {
        const page = makeHeldPage();
        const fake = page.trackImportController;
        const list = findChild(page, "trackListView");
        tryCompare(list, "count", 4);
        compare(list.interactive, false, "all of it fits");
        fake.progressStep = "files";
        fake.progressTotal = 4;
        fake.busy = true;
        const panel = findChild(page, "importProgress");
        tryCompare(panel, "expanded", true);
        verify(waitForPolish(page.Window.window), "the panel is laid out");
        const last = list.itemAtIndex(3);
        const under = () => last.mapToItem(panel, 0, last.height).y;
        verify(under() > 0, "the panel covers the last row: " + under());
        mouseWheel(list, list.width - 40, last.height / 2, 0, -1200);
        tryVerify(() => under() <= 0.5, 3000, "scrolled clear of it");
        tryCompare(list, "moving", false);
        fuzzyCompare(under(), 0, 1, "right above the panel, not further up than it has to go");
        if (screenshotDir && screenshotDir.length > 0) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/browse_import_panel_last_row.png");
        }
        const card = findChild(page, "trackDragItem");
        dragAndDrop(last, dropRow(page, "Held Playlist"));
        compare(card.confirming, true, "and picked up from there");
        keyClick(Qt.Key_Escape);
        tryCompare(card, "confirming", false);

        panel.minimise();
        tryCompare(panel, "expanded", false);
        tryVerify(() => Math.abs(list.contentY - list.originY) < 1, 1000, "no empty room left in view");
        compare(list.interactive, false);
    }

    // While an import is prepared, Escape is still what it was for
    // whatever has the keyboard and does something with it: the card
    // asking what a drop should do lets the drop go, the comment being
    // edited is put back, a menu and a dialog close. Only an Escape
    // nothing takes stops the run: on the list, or with the keyboard on
    // no item of the page at all.
    function test_anEscapeSomethingTakesStopsNothing() {
        const page = makeHeldPage();
        const fake = page.trackImportController;
        const list = findChild(page, "trackListView");
        tryCompare(list, "count", 4);
        fake.progressStep = "files";
        fake.progressTotal = 4;
        fake.busy = true;
        verify(waitForPolish(page.Window.window), "the rows are laid out");
        const cancels = () => fake.calls.filter(call => call[0] === "cancel").length;

        // The drag card.
        const card = findChild(page, "trackDragItem");
        // The first row: the open panel lies over the left of the last
        // ones, where this presses (a press there is the panel's).
        const row = list.itemAtIndex(0);
        const panel = findChild(page, "importProgress");
        const grip = row.mapToItem(panel, Theme.iconSizeNormal + 3 * Theme.rowSpacing, row.height / 2);
        verify(!panel.contains(grip), "the row is picked up beside the open panel");
        dragAndDrop(row, dropRow(page, "Held Playlist"));
        compare(card.confirming, true, "the card asks");
        tryCompare(card, "activeFocus", true);
        keyClick(Qt.Key_Escape);
        compare(card.confirming, false, "Escape lets the drop go");
        tryCompare(card, "visible", false);
        compare(cancels(), 0, "and the run goes on");

        // A comment being edited (the details pane's editor, on the page).
        const editor = createTemporaryObject(commentEditorComponent, page, {
            width: 300, text: "as it was", commitFn: () => true,
            limit: {known: true, editable: true, limited: false, units: 0, asciiOnly: false, reason: ""}});
        editor.startEditing();
        verify(editor.editing);
        keyClick(Qt.Key_A);
        keyClick(Qt.Key_Escape);
        compare(editor.editing, false, "Escape puts the comment back");
        compare(editor.text, "as it was");
        compare(cancels(), 0, "and the run goes on");

        // The track's menu.
        const menu = findChild(page, "trackMenu");
        page.openTrackMenu(list.itemAtIndex(0), list.itemAtIndex(0));
        tryCompare(menu, "opened", true);
        keyClick(Qt.Key_Escape);
        tryCompare(menu, "visible", false);
        compare(cancels(), 0, "the menu's Escape");

        // The zoomed waveform of the details pane.
        const zoom = findChild(page, "waveformZoomPopup");
        verify(zoom !== null);
        zoom.open();
        tryCompare(zoom, "opened", true);
        keyClick(Qt.Key_Escape);
        tryCompare(zoom, "visible", false);
        compare(cancels(), 0, "the zoomed waveform's Escape");

        // Nothing takes it: the run stops, from the list, and before the
        // list deselects its row.
        const tracks = findChild(page, "scanController").tracks;
        tracks.selectOnly(tracks.sourceIdAt(1));
        list.forceActiveFocus();
        keyClick(Qt.Key_Escape);
        compare(cancels(), 1, "an Escape nobody takes stops the run");
        compare(tracks.selectedCount, 1, "with a row selected too, which stays");
        // ...and with the keyboard on no item of the page (as on the
        // player bar, which is the window's).
        testCase.forceActiveFocus();
        verify(page.Window.activeFocusItem === testCase);
        keyClick(Qt.Key_Escape);
        compare(cancels(), 2, "nor there");
        fake.busy = false;
    }

    // When the run ends with the keyboard on the strip, the keyboard goes
    // back where it came from, or to the page when that is gone; never
    // with the strip out of sight.
    function test_theKeyboardComesBackWhenTheRunEnds() {
        const page = makePage(true);
        const fake = page.trackImportController;
        const strip = findChild(page, "importProgress");
        const list = findChild(page, "trackListView");
        fake.busy = true;
        tryCompare(strip, "visible", true);
        verify(waitForPolish(page.Window.window), "the strip is laid out");
        list.forceActiveFocus();
        let presses = 0;
        let cameFrom = null;
        while (!strip.activeFocus && presses < 80) {
            cameFrom = page.Window.activeFocusItem;
            keyClick(Qt.Key_Tab);
            ++presses;
        }
        verify(strip.activeFocus, "Tab reaches the strip");
        verify(cameFrom !== null && cameFrom.visible);
        fake.busy = false;
        tryCompare(strip, "visible", false);
        tryVerify(() => page.Window.activeFocusItem === cameFrom, 1000,
                  "back where it came from: " + page.Window.activeFocusItem + " " + cameFrom);

        // Come from an item that is hidden by the end: the page has it.
        const field = createTemporaryObject(commentEditorComponent, page, {width: 100});
        fake.busy = true;
        tryCompare(strip, "visible", true);
        field.forceActiveFocus();
        verify(field.activeFocus);
        strip.forceActiveFocus();
        verify(strip.activeFocus);
        field.visible = false;
        fake.busy = false;
        tryCompare(strip, "visible", false);
        const item = page.Window.activeFocusItem;
        verify(item !== null && item.visible, "the keyboard is on something that shows: " + item);
        verify(page.within(item, page) || item === page, "on the page: " + item);
        verify(!page.within(item, strip), "not on the strip");
    }

    // A track of the stick's that the batch puts into its playlist is the
    // batch's there and only there: in another playlist that holds it, and
    // in "All tracks", it is the stick's track with its own menu. Its path
    // is matched as the save matches it, whatever its case.
    function test_aStickTrackOfTheBatchIsOrdinaryElsewhere() {
        const page = makeHeldPage();
        const fake = page.trackImportController;
        const list = findChild(page, "trackListView");
        const tracks = findChild(page, "scanController").tracks;
        const entryId = "addcue:import:add-to-playlist:Fresh";
        fake.stagedPlaylist = "Fresh";
        fake.stagedPlaylistIsNew = true;
        fake.stagedCount = 1;
        // The stick's own spelling is ".../held-1002.mp3".
        fake.stagedImport = {playlist: "Fresh", isNew: true, atIndex: -1, landed: [],
                             rows: [{changeId: entryId, existing: true,
                                     filePath: "/nonexistent/HELD/Contents/HELD-1002.MP3", title: "Held Track 1002"}]};
        fake.pendingRevision++;
        const menu = findChild(page, "trackMenu");
        const ordinary = (where) => {
            const index = tracks.indexOfSourceId("3");
            verify(index >= 0, where + ": listed");
            compare(tracks.trackAt(index).importChangeId, "", where + ": not the batch's");
            compare(tracks.trackAt(index).pendingAddition, false, where);
            verify(waitForPolish(page.Window.window), "the rows are laid out");
            const row = list.itemAtIndex(index);
            const button = findChild(row, "trackRowMenuButton");
            verify(button.ToolTip.text.startsWith("Merge, find matching tracks"), where + ": " + button.ToolTip.text);
            page.openTrackMenu(row, row);
            tryCompare(menu, "opened", true);
            compare(findChild(page, "dontImportItem").visible, false, where + ": no \"Don't add\"");
            compare(findChild(page, "removeFromPlaylistItem").visible, page.shownPlaylist.length > 0,
                    where + ": its own actions");
            compare(findChild(page, "findMatchingItem").enabled, true, where);
            menu.close();
            tryCompare(menu, "visible", false);
        };
        page.selectPlaylist(1, "Held Playlist");
        tryCompare(list, "count", 4);
        ordinary("another playlist");
        page.selectPlaylist(0, "");
        tryCompare(list, "count", 4);
        ordinary("All tracks");
        // In the batch's playlist it is the batch's entry, found by its key.
        page.selectPlaylist(-1, "Fresh");
        tryCompare(list, "count", 1);
        compare(tracks.trackAt(0).title, "Held Track 1002", "the path in another case is the same file");
        compare(tracks.trackAt(0).importChangeId, entryId);
        compare(tracks.trackAt(0).pendingAddition, true);
    }

    // Nothing staged and nothing saved waiting for the read: the import
    // costs a list of thousands nothing per track on any rebuild. With a
    // batch, the scan's paths are made into keys once, not per rebuild,
    // and the same revision again is not read again.
    function test_theImportCostsNothingUntilItIsThere() {
        realAppSettings.experimentalFeaturesEnabled = true;
        browseFixture.holdCues(3000, false, true);
        browseFixture.releaseCues();
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1000, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER", enginePath: "/nonexistent/TESTSTICK/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings});
        verify(page !== null);
        const fake = createTemporaryObject(fakeImportComponent, testCase);
        page.trackImportController = fake;
        const list = findChild(page, "trackListView");
        const scan = findChild(page, "scanController");
        tryCompare(list, "count", 3000, 30000);
        tryVerify(() => !scan.busy && !scan.cuesPending, 30000);
        const rebuildAll = () => {
            page.selectPlaylist(1, "Held Playlist");
            scan.search("Held Track 2");
            scan.setSort("title", false);
            scan.search("");
            scan.setSort("playlist", true);
            page.selectPlaylist(0, "");
        };
        rebuildAll();
        compare(scan.importPathKeysComputed(), 0, "nothing staged: no key made for a single track");
        stageTwoIntoHeld(fake);
        tryCompare(list, "count", 3002);
        compare(scan.importPathKeysComputed(), 3000 + 2, "the scan's tracks and the batch's rows, once");
        rebuildAll();
        rebuildAll();
        compare(scan.importPathKeysComputed(), 3002, "rebuilds look the rows up");
        // The controller's revision: the same one again is no change.
        const revised = Object.assign({revision: 424242}, fake.stagedImport);
        scan.setStagedImport(revised);
        compare(scan.importPathKeysComputed(), 3004, "a new revision: its two rows read");
        scan.setStagedImport(revised);
        compare(scan.importPathKeysComputed(), 3004, "the same revision: nothing read");
        // Taken back: nothing per track again.
        fake.stagedImport = ({});
        tryCompare(list, "count", 3000);
        const after = scan.importPathKeysComputed();
        rebuildAll();
        compare(scan.importPathKeysComputed(), after, "taken back: no keys made");
    }

    // Many tracks added to a playlist at once (#564): found by one index of
    // the scan's files, not by a walk through the library for each, and
    // shown in the order they were added.
    function test_manyStagedAddsAreFoundByOneIndex() {
        browseFixture.holdCues(3000, false, true);
        browseFixture.releaseCues();
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1000, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER", enginePath: "/nonexistent/TESTSTICK/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings});
        verify(page !== null);
        const scan = findChild(page, "scanController");
        tryCompare(findChild(page, "trackListView"), "count", 3000, 30000);
        tryVerify(() => !scan.busy && !scan.cuesPending, 30000);
        const files = [];
        for (let i = 2999; i >= 2500; --i) {
            files.push("/nonexistent/HELD/Contents/held-" + (1000 + i) + ".mp3");
        }
        scan.filterByPlaylist("Nobody's Yet");
        compare(scan.tracks.trackCount(), 0);
        compare(scan.filePathIndexesMade(), 0, "nothing staged: no index");
        const shown = () => {
            const listed = [];
            for (let i = 0; i < scan.tracks.trackCount(); ++i) {
                listed.push(scan.tracks.trackAt(i).filePath);
            }
            return listed;
        };
        // One that no library lists shows nowhere, as before.
        scan.setPendingEdits({"Nobody's Yet": files.concat(["/nonexistent/HELD/Contents/gone.mp3"])}, {});
        compare(JSON.stringify(shown()), JSON.stringify(files), "all of them, in the order added");
        verify(scan.tracks.trackAt(0).pendingAddition);
        compare(scan.filePathIndexesMade(), 1);
        scan.setPendingEdits({"Nobody's Yet": files.slice(0, 400)}, {});
        compare(scan.tracks.trackCount(), 400);
        compare(scan.filePathIndexesMade(), 1, "the same library: the same index");
        // Another read of the stick is another library to look in.
        page.rescan();
        tryVerify(() => !scan.busy && !scan.cuesPending, 30000);
        scan.filterByPlaylist("Nobody's Yet");
        scan.setPendingEdits({"Nobody's Yet": files.slice(0, 300)}, {});
        compare(JSON.stringify(shown()), JSON.stringify(files.slice(0, 300)));
        verify(scan.filePathIndexesMade() >= 2, "made again");
        scan.setPendingEdits({}, {});
    }

    // The rows a save wrote, until the stick is read again: saved, not
    // new; nothing plays, opens, drags or edits them, the player's queue
    // included, and "All tracks" counts them. Read again, they are the
    // stick's; a read that fails drops them with the rest.
    function test_savedRowsWaitForTheRead() {
        const page = makeHeldPage();
        const fake = page.trackImportController;
        const list = findChild(page, "trackListView");
        const scan = findChild(page, "scanController");
        const tracks = scan.tracks;
        // A file that is there, as the copy the save made is.
        const written = newRow(testCase.newOneId, "New One", 301, 125.5, "8A", "");
        written.filePath = browseFixture.presentArtwork();
        fake.stagedImport = {playlist: "", isNew: false, atIndex: -1, rows: [], landed: [written]};
        tryCompare(list, "count", 5);
        const landed = tracks.trackAt(4);
        compare(landed.title, "New One");
        compare(landed.awaitingRead, true);
        compare(landed.unreadable, true);
        compare(landed.pendingImport, false, "saved: not new");
        compare(landed.importChangeId, "", "nothing of it waits for Save");
        const all = sidebarRow(page, "All tracks");
        compare(findChild(all, "playlistRowCount").text, "5", "counted as listed");
        verify(waitForPolish(page.Window.window), "the rows are laid out");
        const row = list.itemAtIndex(4);
        compare(findChild(row, "pendingImportBadge").visible, false);
        compare(findChild(row, "awaitingReadLabel").visible, true);
        compare(findChild(row, "awaitingReadLabel").text, "saved, reading the stick again");
        mouseMove(findChild(row, "rowTitle"));
        tryCompare(row, "waitTipShown", true);
        compare(row.ToolTip.text, "Saved to the stick. Playing, editing and dragging it are available once the "
                + "stick has been read again.");
        mouseClick(findChild(row, "rowTitle"));
        compare(tracks.isSelected(row.sourceId), true, "a click selects it");
        mouseDoubleClickSequence(findChild(row, "rowTitle"));
        compare(page.trackPanelOpen, false, "no details for it");
        mouseClick(findChild(row, "rowArtwork"));
        compare(realPlayback.hasTrack, false, "nothing plays");
        compare(page.trackDragCard.canDrag(row), false, "nor drags");
        const menu = findChild(page, "trackMenu");
        page.openTrackMenu(row, row);
        waitForRendering(page);
        compare(menu.opened, false, "no menu of edits");
        compare(findChild(row, "trackRowMenuButton").enabled, false);
        compare(findChild(row, "trackRowDetailsButton").enabled, false);
        // The player: the queue steps over it, and refuses it outright.
        page.playRow(list.itemAtIndex(3));
        compare(realPlayback.currentSourceId, "4");
        compare(realPlayback.hasNext, false, "the row waiting for the read is no next track");
        realPlayback.next();
        compare(realPlayback.currentSourceId, "4", "the queue does not go on to a row waiting for the read");
        realPlayback.load(page.format, page.currentPath(), landed.sourceId, landed.filePath, landed.title,
                          landed.artist, "", []);
        compare(realPlayback.currentSourceId, "4", "nor does the player load it");
        realPlayback.stop();
        // Read again: the stick's rows, and the controller lets go of them.
        page.rescan();
        tryVerify(() => !scan.busy, 10000);
        tryCompare(list, "count", 4);
        verify(fake.calls.some(call => call[0] === "releaseLanded"), JSON.stringify(fake.calls));
        compare(findChild(all, "playlistRowCount").text, "4");

        // A read that fails drops them with the rest.
        fake.stagedImport = {playlist: "", isNew: false, atIndex: -1, rows: [], landed: [written]};
        tryCompare(list, "count", 5);
        fake.calls = [];
        browseFixture.failReading(false);
        page.rescan();
        const dialog = findChild(page, "scanErrorDialog");
        tryCompare(dialog, "opened", true, 10000);
        compare(list.count, 4, "not listed past a read that failed");
        compare(scan.importAwaitingReadCount, 0);
        verify(fake.calls.some(call => call[0] === "releaseLanded"), JSON.stringify(fake.calls));
        dialog.close();
    }

    // What the look for playlists found (#461): a stand-in for
    // PlaylistImportModel, empty until a case fills it.
    Component {
        id: foundPlaylistsComponent
        ListModel {
            property string refusal: ""
            property bool ready: true
            property int outsideCount: 0
            property real outsideBytes: 0
            property bool outsideTicked: false
            function setTicked(row, ticked) { setProperty(row, "ticked", ticked); }
            function setAnswer(row, answer) { setProperty(row, "answer", answer); }
            function setOutsideTicked(ticked) { outsideTicked = ticked; }
            function addPlaylist(name, tracks) {
                append({name: name, wantedName: name, file: "/home/dj/Crate/" + name + ".m3u", ticked: true,
                        tickable: true, refusal: "", tracks: tracks, outside: 0, problems: 0, clash: false,
                        clashIsFolder: false, clashSpelledTwoWays: false, answer: 0, secondName: "",
                        alreadyOnStick: false, nothingToAdd: false, notFound: 0, guessed: 0, guessedFiles: ""});
            }
        }
    }

    function lookingPage() {
        const page = makePage(true);
        page.trackImportController.playlistImport = createTemporaryObject(foundPlaylistsComponent, testCase);
        return page;
    }

    // A folder into no playlist: its playlists are looked for before
    // anything is imported, and asked about when there are some. Tracks
    // Only imports the folder as before; Import with Playlists hands over.
    function test_aFolderIsLookedAtForPlaylistsFirst() {
        const page = lookingPage();
        const fake = page.trackImportController;
        page.importFiles(testCase.crate, "", false, -1);
        compare(JSON.stringify(fake.calls), JSON.stringify([["lookForPlaylists", testCase.crate]]));
        fake.playlistImport.addPlaylist("Warm up", 24);
        fake.playlistImport.addPlaylist("Peak", 9);
        fake.playlistLookFinished();
        const dialog = findChild(page, "playlistImportDialog");
        tryCompare(dialog, "opened", true);
        verify(dialog.headline.indexOf("2 playlists") >= 0, dialog.headline);
        mouseClick(findChild(dialog.footer, "playlistImportTracksOnly"));
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(fake.calls.slice(1)),
                JSON.stringify([["cancelPlaylistLook"], ["import"].concat(testCase.stick)
                                .concat([testCase.crate, "", false, -1])]));
        // Again, with its playlists.
        fake.calls = [];
        page.importFiles(testCase.crate, "", false, -1);
        fake.playlistLookFinished();
        tryCompare(dialog, "opened", true);
        mouseClick(findChild(dialog.footer, "playlistImportWithPlaylists"));
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(fake.calls), JSON.stringify([["lookForPlaylists", testCase.crate], ["importWithPlaylists"]]));
        // Cancel: the look is dropped, nothing imported.
        fake.calls = [];
        page.importFiles(testCase.crate, "", false, -1);
        fake.playlistLookFinished();
        tryCompare(dialog, "opened", true);
        mouseClick(findChild(dialog.footer, "playlistImportCancel"));
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(fake.calls), JSON.stringify([["lookForPlaylists", testCase.crate], ["cancelPlaylistLook"]]));
        // A late word from a look nobody waits for opens nothing.
        fake.playlistLookFinished();
        wait(50);
        compare(dialog.visible, false);
    }

    // No playlists in it: imported as before, with no question. A look
    // that is refused says so where the page's refusals are. Audio files
    // alone, an import into a playlist, or a look that does not start:
    // no look at all.
    function test_withoutPlaylistsTheImportIsAsBefore() {
        const page = lookingPage();
        const fake = page.trackImportController;
        const dialog = findChild(page, "playlistImportDialog");
        page.importFiles(testCase.crate, "", false, -1);
        fake.playlistLookFinished();
        compare(dialog.opened, false);
        compare(JSON.stringify(fake.calls),
                JSON.stringify([["lookForPlaylists", testCase.crate], ["cancelPlaylistLook"],
                                ["import"].concat(testCase.stick).concat([testCase.crate, "", false, -1])]));
        fake.calls = [];
        page.importFiles(testCase.crate, "", false, -1);
        fake.playlistImport.refusal = "Seabass could not read \"Warm up.m3u\": the file is not there any more. Drop the folder again.";
        fake.playlistLookFinished();
        const message = findChild(page, "playlistEditMessage");
        tryCompare(message, "opened", true);
        compare(message.title, "Not imported");
        compare(message.headline, fake.playlistImport.refusal);
        compare(dialog.opened, false);
        compare(fake.calls.length, 1, "nothing imported: " + JSON.stringify(fake.calls));
        message.close();
        tryCompare(message, "visible", false);
        fake.playlistImport.refusal = "";
        fake.calls = [];
        page.importFiles(testCase.twoFiles, "", false, -1);
        page.importFiles(testCase.crate, "Peak", false, -1);
        compare(fake.calls.filter(call => call[0] === "lookForPlaylists").length, 0, JSON.stringify(fake.calls));
        compare(fake.calls.filter(call => call[0] === "import").length, 2);
        // A look refused (edits waiting, a save writing): said why, and
        // nothing imported without its playlists (review S8).
        fake.calls = [];
        fake.lookAnswer = false;
        fake.lookRefusal = "Save or discard the edits that are waiting first: an import is checked against the stick "
            + "as it is now.";
        page.importFiles(["file:///home/dj/Set.m3u8"], "", false, -1);
        compare(JSON.stringify(fake.calls.map(call => call[0])), JSON.stringify(["lookForPlaylists"]));
        tryCompare(message, "opened", true);
        compare(message.headline, fake.lookRefusal);
        compare(message.title, "Not imported");
        message.close();
        tryCompare(message, "visible", false);
        // Nothing waits for that look: the next drop is looked at again.
        fake.calls = [];
        fake.lookAnswer = true;
        page.importFiles(testCase.crate, "", false, -1);
        compare(JSON.stringify(fake.calls.map(call => call[0])), JSON.stringify(["lookForPlaylists"]));
        page.stopPlaylistLook();
    }

    // Tracks taken out of a waiting import left a folder's playlist with
    // none: said on its own, the import's result not opened again.
    function test_aPlaylistTakenBackIsSaidOnItsOwn() {
        const page = lookingPage();
        const fake = page.trackImportController;
        fake.lastResult = {staged: 3, megabytes: 1, playlist: "", note: "", notImported: [], possibleDuplicates: 0};
        fake.playlistsTakenBack(["Both"], "The playlist \"Both\" is not made either: none of its tracks is left in the import.");
        const message = findChild(page, "playlistEditMessage");
        tryCompare(message, "opened", true);
        verify(message.headline.indexOf("\"Both\" is not made either") >= 0, message.headline);
        compare(findChild(page, "importResultDialog").opened, false);
        message.close();
    }

    // The result of a folder with playlists: the playlists Save writes,
    // the entries that do not go in and why, the playlists not made.
    function test_theResultNamesThePlaylists() {
        const page = lookingPage();
        const fake = page.trackImportController;
        fake.lastResult = {staged: 3, megabytes: 1, playlist: "", note: "", notImported: [], possibleDuplicates: 0,
                           playlistsWritten: ["Warm up", "Peak"],
                           entriesLeftOut: [{playlist: "Warm up", name: "gone.mp3", why: "not found"},
                                            {playlist: "Peak", name: "a.mp3", why: "you took it out of the import"}],
                           playlistsNotMade: [{playlist: "Empty", why: "none of its tracks is imported"}]};
        fake.stagedCount = 3;
        fake.resultReady();
        const dialog = findChild(page, "importResultDialog");
        tryCompare(dialog, "opened", true);
        verify(dialog.detailText.indexOf("They go into 2 playlists: Warm up, Peak.") >= 0, dialog.detailText);
        compare(findChild(dialog, "importPlaylistsNotMade").text, "\"Empty\" is not made: none of its tracks is imported.");
        compare(findChild(dialog, "importEntriesLeftOutHeading").text, "2 entries of the playlists do not go in.");
        const scroll = findChild(dialog, "importEntriesLeftOutScroll");
        compare(scroll.visible, false);
        // The dialog comes in with a movement: the click waits for it.
        tryVerify(() => dialog.opacity === 1 && dialog.scale === 1);
        waitForRendering(page);
        mouseClick(findChild(dialog, "importEntriesLeftOutToggle"));
        tryCompare(scroll, "visible", true);
        const list = findChild(dialog, "importEntriesLeftOutList");
        tryCompare(list, "count", 2);
        verify(waitForPolish(page.Window.window));
        compare(list.itemAtIndex(0).text, "gone.mp3 in \"Warm up\": not found");
        compare(list.itemAtIndex(1).text, "a.mp3 in \"Peak\": you took it out of the import");
        if (screenshotDir) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/461-s5-result-left-out.png");
        }
        dialog.close();
        tryCompare(dialog, "visible", false);
        // One playlist: named, singular.
        fake.lastResult = {staged: 1, megabytes: 1, playlist: "", note: "", notImported: [], possibleDuplicates: 0,
                           playlistsWritten: ["Solo"], entriesLeftOut: [], playlistsNotMade: []};
        fake.resultReady();
        tryCompare(dialog, "opened", true);
        verify(dialog.detailText.indexOf("They go into the playlist \"Solo\".") >= 0, dialog.detailText);
        compare(findChild(dialog, "importPlaylistsNotMade").visible, false);
        compare(findChild(dialog, "importEntriesLeftOutHeading").visible, false);
        dialog.close();
    }

    // One row a track (#461): a track of the stick's in two of the
    // folder's playlists is one row, "Don't add" names both and takes it
    // out of both; a track in one names that one.
    function test_aTrackInTwoPlaylistsIsOneRow() {
        const page = lookingPage();
        const fake = page.trackImportController;
        fake.stagedImport = {playlist: "", isNew: false, atIndex: -1, landed: [],
                             rows: [{changeId: "add:P:x", existing: true, filePath: "/stick/x.mp3", title: "x",
                                     playlists: ["P", "R"], changeIds: ["add:P:x", "add:R:x"]},
                                    {changeId: "add:P:y", existing: true, filePath: "/stick/y.mp3", title: "y",
                                     playlists: ["P"], changeIds: ["add:P:y"]},
                                    {changeId: "import:z", existing: false, filePath: "/home/dj/z.mp3", title: "z",
                                     playlists: ["P", "R"], changeIds: ["add:P:z", "add:R:z"]}]};
        compare(page.dontImportText({importChangeId: "add:R:x", pendingImport: false}), "Don't add to \"P\" and \"R\"");
        compare(page.dontImportText({importChangeId: "add:P:y", pendingImport: false}), "Don't add to \"P\"");
        compare(page.dontImportText({importChangeId: "import:z", pendingImport: true}), "Don't import");
        fake.calls = [];
        page.dropStagedRow("add:R:x");
        compare(JSON.stringify(fake.calls), JSON.stringify([["dropTrack", "add:P:x"], ["dropTrack", "add:R:x"]]));
        fake.calls = [];
        page.dropStagedRow("import:z");
        compare(JSON.stringify(fake.calls), JSON.stringify([["dropTrack", "import:z"]]),
                "a new track goes with its entries in one");
    }

    // While a folder's playlists are looked for or asked about, another
    // drop is refused with why, never put in its place (review S2).
    function test_aDropDuringTheLookIsRefusedWithWhy() {
        const page = lookingPage();
        const fake = page.trackImportController;
        const message = findChild(page, "playlistEditMessage");
        page.importFiles(testCase.crate, "", false, -1);
        fake.lookingForPlaylists = true;
        fake.calls = [];
        page.importFiles(["file:///home/dj/Other"], "", false, -1);
        page.importFiles(testCase.twoFiles, "", false, -1);
        compare(fake.calls.length, 0, JSON.stringify(fake.calls));
        tryCompare(message, "opened", true);
        verify(message.headline.indexOf("still looking for playlists in the folder dropped before") >= 0, message.headline);
        message.close();
        tryCompare(message, "visible", false);
        // Its answer comes for the first folder, and the dialog is about it.
        fake.lookingForPlaylists = false;
        fake.playlistImport.addPlaylist("Warm up", 3);
        fake.playlistLookFinished();
        const dialog = findChild(page, "playlistImportDialog");
        tryCompare(dialog, "opened", true);
        page.importFiles(["file:///home/dj/Other"], "", false, -1);
        compare(fake.calls.length, 0, JSON.stringify(fake.calls));
        tryVerify(() => message.opened && message.headline.indexOf("Answer the question about the playlists") === 0);
        message.close();
        tryCompare(message, "visible", false);
        compare(dialog.visible, true, "the question stays");
        dialog.reject();
        tryCompare(dialog, "visible", false);
        compare(JSON.stringify(fake.calls), JSON.stringify([["cancelPlaylistLook"]]));
    }

    // The look shows on the import's strip, and its Cancel and Escape
    // stop it (review S1).
    function test_theLookShowsAndStops() {
        const page = lookingPage();
        const fake = page.trackImportController;
        const strip = findChild(page, "importProgress");
        page.importFiles(testCase.crate, "", false, -1);
        fake.lookingForPlaylists = true;
        tryCompare(strip, "running", true);
        compare(strip.summary, "Looking for playlists in the folder");
        verify(strip.cancellable);
        if (screenshotDir) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/461-s5b-looking.png");
        }
        fake.calls = [];
        strip.cancelRequested();
        compare(JSON.stringify(fake.calls), JSON.stringify([["cancelPlaylistLook"]]));
        tryCompare(strip, "running", false);
        // The end of the stopped look opens nothing.
        fake.lookingForPlaylists = false;
        fake.playlistImport.addPlaylist("Warm up", 3);
        fake.playlistLookFinished();
        wait(50);
        compare(findChild(page, "playlistImportDialog").visible, false);
        // Escape, from the page.
        page.importFiles(testCase.crate, "", false, -1);
        fake.lookingForPlaylists = true;
        tryCompare(page, "importCancellableByEscape", true);
        page.forceActiveFocus();
        fake.calls = [];
        keyClick(Qt.Key_Escape);
        compare(JSON.stringify(fake.calls), JSON.stringify([["cancelPlaylistLook"]]));
        compare(page.playlistLookOffer.length, 0);
        fake.lookingForPlaylists = false;
    }

    // An import waiting (only the stick's own tracks, say) or running: no
    // look, and the folder's playlists are said to be left aside (S4, S7).
    function test_playlistsLeftAsideAreSaid() {
        const page = lookingPage();
        const fake = page.trackImportController;
        fake.importWaiting = true;
        page.importFiles(testCase.crate, "", false, -1);
        compare(JSON.stringify(fake.calls.map(call => call[0])), JSON.stringify(["import"]));
        fake.lastResult = {staged: 0, addedToPlaylist: 2, megabytes: 0, playlist: "", note: "", notImported: [],
                           possibleDuplicates: 0};
        fake.resultReady();
        const dialog = findChild(page, "importResultDialog");
        tryCompare(dialog, "opened", true);
        const aside = findChild(dialog, "importPlaylistsLeftAside");
        verify(aside.visible);
        compare(aside.text, "This folder's playlists were not looked for, because an import was waiting. Save, then "
                + "drop the folder again to import any it holds.");
        dialog.close();
        tryCompare(dialog, "visible", false);
        fake.resultReady();
        tryCompare(dialog, "opened", true);
        compare(aside.visible, false, "said once, with its own result");
        dialog.close();
        tryCompare(dialog, "visible", false);
        // Running: said at once, the folder queued as before.
        fake.importWaiting = false;
        fake.busy = true;
        fake.calls = [];
        page.importFiles(testCase.crate, "", false, -1);
        compare(JSON.stringify(fake.calls.map(call => call[0])), JSON.stringify(["import"]));
        const message = findChild(page, "playlistEditMessage");
        tryCompare(message, "opened", true);
        compare(message.title, "Playlists not looked for");
        verify(message.headline.indexOf("because an import was running") >= 0, message.headline);
        message.close();
        fake.busy = false;
        // Into a playlist: no words about playlists.
        fake.importWaiting = true;
        page.importFiles(testCase.crate, "Peak", false, -1);
        fake.resultReady();
        tryCompare(dialog, "opened", true);
        compare(aside.visible, false);
        dialog.close();
    }

    // Import with Playlists refused: the dialog and its answers stay, the
    // refusal over them (review S9).
    function test_aRefusedImportKeepsTheQuestion() {
        const page = lookingPage();
        const fake = page.trackImportController;
        page.importFiles(testCase.crate, "", false, -1);
        fake.playlistImport.addPlaylist("Warm up", 3);
        fake.playlistLookFinished();
        const dialog = findChild(page, "playlistImportDialog");
        tryCompare(dialog, "opened", true);
        fake.withPlaylistsAnswer = false;
        mouseClick(findChild(dialog.footer, "playlistImportWithPlaylists"));
        fake.errorMessage = "The stick changed since its playlists were looked at. Drop the folder again.";
        wait(50);
        verify(dialog.visible, "the question stays");
        compare(page.playlistLookOffer.length, 1);
        const message = findChild(page, "playlistEditMessage");
        tryCompare(message, "opened", true);
        message.close();
        tryCompare(message, "visible", false);
        fake.errorMessage = "";
        fake.withPlaylistsAnswer = true;
        mouseClick(findChild(dialog.footer, "playlistImportWithPlaylists"));
        tryCompare(dialog, "visible", false);
        compare(page.playlistLookOffer.length, 0);
    }

    // A track taken out of two playlists at once: what goes with it said
    // once, together (review N1).
    function test_takenBackFromTwoIsSaidOnce() {
        const page = lookingPage();
        const fake = page.trackImportController;
        fake.stagedImport = {playlist: "", isNew: false, atIndex: -1, landed: [],
                             rows: [{changeId: "add:P:x", existing: true, filePath: "/stick/x.mp3", title: "x",
                                     playlists: ["P", "R"], changeIds: ["add:P:x", "add:R:x"]}]};
        const said = id => fake.playlistsTakenBack([id === "add:P:x" ? "P" : "R"],
                                                   "The playlist \"" + (id === "add:P:x" ? "P" : "R")
                                                   + "\" is not made either: none of its tracks is left in the import.");
        fake.onDrop = said;
        page.dropStagedRow("add:P:x");
        const message = findChild(page, "playlistEditMessage");
        tryCompare(message, "opened", true);
        verify(message.headline.indexOf("\"P\" is not made") >= 0 && message.headline.indexOf("\"R\" is not made") > 0,
               message.headline);
        message.close();
    }

    // A track of the stick's put into two of a folder's playlists: a row
    // of its own under "All tracks", naming them, with "Don't add" for
    // both (review S4).
    function test_aStickTrackInTheFoldersPlaylistsHasARow() {
        const page = makeHeldPage();
        const fake = page.trackImportController;
        const list = findChild(page, "trackListView");
        fake.stagedCount = 0;
        fake.importWaiting = true;
        fake.stagedImport = {playlist: "", isNew: false, atIndex: -1, landed: [],
                             rows: [{changeId: "add:P:1002", existing: true, filePath: "/nonexistent/HELD/Contents/held-1002.mp3",
                                     title: "Held Track 1002", playlists: ["P", "R"],
                                     changeIds: ["add:P:1002", "add:R:1002"]}]};
        fake.pendingRevision++;
        const scan = findChild(page, "scanController");
        tryCompare(scan, "importNamesPlaylists", true);
        let at = -1;
        tryVerify(() => {
            for (let i = 0; i < scan.tracks.trackCount(); ++i) {
                if (scan.tracks.trackAt(i).title === "Held Track 1002") {
                    at = i;
                }
            }
            return at >= 0 && scan.tracks.trackAt(at).importChangeId === "add:P:1002";
        });
        compare(scan.tracks.trackAt(at).pendingAddition, true);
        compare(list.count, 4, "the row it has, no second one");
        verify(waitForPolish(page.Window.window));
        const row = list.itemAtIndex(at);
        compare(findChild(row, "rowCell_folderPlaylist").text, "P +1");
        const menu = findChild(page, "trackMenu");
        page.openTrackMenu(row, row);
        tryCompare(menu, "opened", true);
        const dontAdd = findChild(page, "dontImportItem");
        verify(dontAdd.visible);
        compare(dontAdd.text, "Don't add to \"P\" and \"R\"");
        fake.calls = [];
        dontAdd.triggered();
        compare(JSON.stringify(fake.calls), JSON.stringify([["dropTrack", "add:P:1002"], ["dropTrack", "add:R:1002"]]));
        menu.close();
    }

    // The real controller and model, on a copy of the fixture stick: a
    // folder with a playlist (one entry found by its folder's name, not
    // where it says) and a file that is no playlist. Asked, imported with
    // its playlist, a row a track naming it.
    function importedWithPlaylistsPage(listName, secondName) {
        const name = listName === undefined ? "Set Real" : listName;
        const two = secondName !== undefined;
        realAppSettings.experimentalFeaturesEnabled = true;
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1000, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings});
        verify(page !== null);
        const controller = createTemporaryObject(realImportComponent, testCase);
        page.trackImportController = controller;
        tryVerify(() => !findChild(page, "scanController").busy, 30000, "the stick is read");
        const folder = stickFixture.scratchDirectory();
        verify(folder.length > 0);
        // Two in a folder of their own, which the playlist names from where
        // it was before: found by their folder's name.
        verify(stickFixture.makeDirectory(folder + "/Sub"));
        for (let i = 0; i < 3; ++i) {
            verify(artworkFixture.writeNoiseWav(folder + (i === 0 ? "/" : "/Sub/") + "set " + i + ".wav", 4 + i, 0, 41 + i));
        }
        verify(stickFixture.writeText(folder + "/" + name + ".m3u",
                                      "set 0.wav\n/old/place/Sub/set 1.wav\n/old/place/Sub/set 2.wav\ngone.wav\n"));
        if (two) {
            verify(stickFixture.writeText(folder + "/" + secondName + ".m3u",
                                          "set 0.wav\n/old/place/Sub/set 1.wav\n/old/place/Sub/set 2.wav\ngone.wav\n"));
        }
        verify(stickFixture.writeText(folder + "/Broken.pls", "no playlist here\n"));
        const url = folder.startsWith("/") ? "file://" + folder : "file:///" + folder;
        page.importFiles([url], "", false, -1);
        verify(page.playlistLookOffer.length === 1, controller.errorMessage);
        const dialog = findChild(page, "playlistImportDialog");
        tryCompare(dialog, "opened", true, 120000);
        tryCompare(dialog, "tickable", two ? 2 : 1);
        if (!two) {
            compare(dialog.headline, "The folder holds 2 playlists, 1 of them can be imported. Import it as well?");
        }
        const rows = rowsOfDialog(dialog);
        compare(rows.length, two ? 3 : 2);
        const ticks = rows.map(row => findChild(row, "playlistImportTick").text).sort();
        if (!two) {
            compare(JSON.stringify(ticks), JSON.stringify(["Broken.pls: can't be read", name + ", 3 tracks"]));
        }
        const set = rows.find(row => findChild(row, "playlistImportTick").text === name + ", 3 tracks");
        // One missing entry: counted once, as not found.
        compare(findChild(set, "playlistImportRowNote").text, "1 track not found: left out.");
        compare(findChild(set, "playlistImportGuessed").text, "2 tracks were found in another place than the playlist says.");
        verify(findChild(set, "playlistImportGuessedFiles").text.indexOf("set 2.wav") > 0);
        mouseClick(findChild(dialog.footer, "playlistImportWithPlaylists"));
        tryCompare(dialog, "visible", false);
        tryCompare(controller, "busy", false, 120000);
        compare(controller.errorMessage, "");
        const result = findChild(page, "importResultDialog");
        tryCompare(result, "opened", true);
        if (!two) {
            verify(result.detailText.indexOf("They go into the playlist \"" + name + "\".") >= 0, result.detailText);
        }
        result.close();
        tryCompare(result, "visible", false);
        return page;
    }

    function test_aFolderWithPlaylistsAndTheRealController() {
        const page = importedWithPlaylistsPage();
        const controller = page.trackImportController;
        const staged = controller.stagedImport.rows;
        compare(staged.length, 3);
        verify(staged.every(row => JSON.stringify(row.playlists) === JSON.stringify(["Set Real"])),
               JSON.stringify(staged.map(row => row.playlists)));
        compare(controller.importWaiting, true);
        controller.dropStaged();
        compare(controller.importWaiting, false);
    }

    // The playlist the import makes is in the left list at once, in italics
    // with "new", and shown selected with its tracks (#547), before any save.
    function test_theImportsPlaylistIsListedNewAndSelected() {
        const page = importedWithPlaylistsPage();
        const controller = page.trackImportController;
        compare(controller.importWaiting, true);
        const list = findChild(page, "playlistList");
        let row = null;
        tryVerify(() => {
            row = findRowNamed(list, "Set Real");
            return row !== null;
        }, 5000, "the playlist the import makes is in the list");
        compare(row.font.italic, true);
        compare(page.shownPlaylist, "Set Real");
        compare(page.selectedPlaylistIndex, -1);
        controller.dropStaged();
        tryVerify(() => findRowNamed(list, "Set Real") === null, 5000, "taken back, it is gone from the list");
    }

    // An import of several playlists shows the first of them (#547): the
    // save reveals that one, not the last imported.
    function test_theSaveRevealsTheShownImportedPlaylist() {
        const page = importedWithPlaylistsPage("Set A", "Set B");
        const names = page.newPlaylistNames;
        verify(names.length >= 2, JSON.stringify(names));
        const shown = page.shownPlaylist;
        verify(names.indexOf(shown) >= 0, "the shown playlist is an imported one: " + shown);
        verify(shown !== names[names.length - 1], "the shown one is not the last: " + JSON.stringify(names));
        page.playlistEditController.aboutToSave();
        compare(page.createdBySave, shown);
        page.trackImportController.dropStaged();
    }

    // The staged playlist opens and lists its tracks in the staged order,
    // not an empty list for a name the stick does not have (#547).
    function test_theImportsPlaylistOpensWithItsTracksInOrder() {
        const page = importedWithPlaylistsPage();
        const scan = findChild(page, "scanController");
        tryVerify(() => scan.tracks.trackCount() === 3, 10000);
        const titles = [];
        for (let i = 0; i < scan.tracks.trackCount(); ++i) {
            titles.push(String(scan.tracks.trackAt(i).filePath));
        }
        verify(titles[0].endsWith("set 0.wav"), JSON.stringify(titles));
        verify(titles[1].endsWith("set 1.wav"), JSON.stringify(titles));
        verify(titles[2].endsWith("set 2.wav"), JSON.stringify(titles));
        page.trackImportController.dropStaged();
    }

    // The row is listed once, however often the lists are rebuilt: the
    // import's name and a Browse-made one of the same name are one row. (A
    // name with a slash cannot come from a file name; that case is in
    // playlist_edit_import_new_test.)
    function test_theImportsPlaylistIsListedOnce() {
        const page = importedWithPlaylistsPage();
        const list = findChild(page, "playlistList");
        let count = 0;
        const walk = item => {
            for (let i = 0; i < item.children.length; ++i) {
                const child = item.children[i];
                if (child.objectName === "playlistRowName" && child.text === "Set Real") {
                    ++count;
                }
                walk(child);
            }
        };
        walk(list.contentItem);
        compare(count, 1);
        page.trackImportController.dropStaged();
    }

    // Rename and delete on a playlist the save has not made yet say to save
    // first, visibly (#547).
    function test_renameAndDeleteOfTheImportsPlaylistSaySaveFirst() {
        const page = importedWithPlaylistsPage();
        const edits = page.playlistEditController;
        // The refusal comes from the lookup, so it arrives a moment after
        // the call: the message is what the person sees.
        edits.renamePlaylist(page.rekordboxPath, page.enginePath, "Set Real", "Other");
        tryVerify(() => edits.errorMessage.indexOf("Save first, then rename it") >= 0, 10000);
        edits.deletePlaylist(page.rekordboxPath, page.enginePath, "Set Real");
        tryVerify(() => edits.errorMessage.indexOf("Save first, then delete it") >= 0, 10000);
        page.trackImportController.dropStaged();
    }

    function findRowNamed(list, name) {
        const walk = item => {
            for (let i = 0; i < item.children.length; ++i) {
                const child = item.children[i];
                if (child.objectName === "playlistRowName" && child.text === name) {
                    return child;
                }
                const inner = walk(child);
                if (inner !== null) {
                    return inner;
                }
            }
            return null;
        };
        return walk(list.contentItem);
    }

    function rowsOfDialog(dialog) {
        const found = [];
        const walk = item => {
            for (let i = 0; i < item.children.length; ++i) {
                const child = item.children[i];
                if (child.objectName === "playlistImportRow") {
                    found.push(child);
                }
                walk(child);
            }
        };
        walk(dialog.contentItem);
        return found;
    }
}
