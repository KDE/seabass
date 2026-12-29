// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// FolderPlayerPage.qml on the real FolderPlayerController and player
// (#458), over a folder of generated audio of the test's own: what the
// list shows, that next is what follows on screen once it is sorted or
// searched, and what the page says when there is nothing to list. What the
// controller reads is folder_player_controller_test's.
TestCase {
    id: testCase
    name: "FolderPlayerPage"
    width: 1000
    height: 700
    visible: true
    when: windowShown

    property string folder: ""
    function initTestCase() {
        folder = stickFixture.scratchDirectory();
        verify(folder.length > 0);
        // By path: alpha, bravo, inside/charlie. By length: bravo,
        // charlie, alpha. Long enough that none ends during a test.
        verify(artworkFixture.writeBeatWav(folder + "/alpha.wav", 40, 120));
        verify(artworkFixture.writeBeatWav(folder + "/bravo.wav", 20, 120));
        verify(artworkFixture.writeBeatWav(folder + "/inside/charlie.wav", 30, 120));
    }

    PlaybackController { id: player }
    AppSettingsController { id: settings; firstSteps: "done" }

    Component {
        id: pageComponent
        FolderPlayerPage {
            width: 980
            height: 680
            playbackController: player
            appSettingsController: settings
        }
    }

    function cleanup() {
        player.stop();
    }

    function makePage(path) {
        const page = createTemporaryObject(pageComponent, testCase, {folderPath: path});
        verify(page !== null);
        waitForRendering(page);
        return page;
    }
    function makeListedPage() {
        const page = makePage(testCase.folder);
        tryVerify(() => page.controller.listed && !page.controller.readingTags, 10000);
        compare(page.controller.fileCount, 3);
        waitForRendering(page);
        return page;
    }
    function titles(page) {
        const list = findChild(page, "folderTrackList");
        list.forceLayout();
        const out = [];
        for (let i = 0; i < list.count; ++i) {
            out.push(list.itemAtIndex(i).title);
        }
        return out;
    }
    function rowFor(page, title) {
        const at = titles(page).indexOf(title);
        verify(at >= 0, title + " is listed");
        return findChild(page, "folderTrackList").itemAtIndex(at);
    }
    function saveScreenshot(page, name) {
        if (!screenshotDir || screenshotDir.length === 0) {
            return;
        }
        grabImage(page).save(screenshotDir + "/" + name + ".png");
    }

    // Files without tags go by their names, and what is missing is "-".
    function test_theFolderIsListed() {
        const page = makeListedPage();
        compare(titles(page).join(), "alpha.wav,bravo.wav,charlie.wav");
        const row = rowFor(page, "alpha.wav");
        compare(findChild(row, "rowArtist").text, "-");
        compare(findChild(row, "rowAlbum").text, "-");
        compare(findChild(row, "rowTime").text, "0:40");
        compare(findChild(page, "progressLabel").text, "3 tracks");
        compare(findChild(page, "folderPathLabel").text, testCase.folder);
        for (const state of ["cannotOpenState", "noMusicState", "noMatchState"]) {
            compare(findChild(page, state).visible, false, state);
        }
        // The headers stand over their columns.
        const x = (item) => Math.round(item.mapToItem(page, 0, 0).x);
        for (const pair of [["titleHeader", "rowTitle"], ["artistHeader", "rowArtist"], ["albumHeader", "rowAlbum"],
                            ["durationHeader", "rowTime"]]) {
            const header = findChild(page, pair[0]);
            compare(x(header), x(findChild(row, pair[1])), pair[0]);
            verify(header.implicitWidth <= header.width, pair[0] + " fits its column");
        }
        saveScreenshot(page, "folder-player");
    }

    // Where the last column ends, in the page.
    function tableEnd(page) {
        const header = findChild(page, "durationHeader");
        return Math.round(header.mapToItem(page, header.width, 0).x);
    }
    // A reading held where the test puts it: the controller's shape.
    Component {
        id: heldReadingComponent
        QtObject {
            property var tracks: ListModel {}
            property string folderPath: "/music"
            property string folderName: "music"
            property bool dropped: false
            property string dialogFolder: ""
            property bool scanning: true
            property bool readingTags: false
            property bool listed: false
            property int fileCount: 0
            property int listCount: 0
            property int tagsDone: 0
            property int tagsWanted: 0
            property var playlists: []
            property string playlistPath: ""
            property bool readingPlaylist: false
            property string playlistError: ""
            property string errorMessage: ""
            property var notes: []
            property string searchText: ""
            property string sortField: ""
            property bool sortAscending: true
            signal sortChanged()
            signal progressChanged()
            signal droppedFolder(string folderPath)
            signal droppedListed()
            function openFolder(path) {}
            function stop() {}
            function rowOf(path) { return -1; }
            function listToGoOnWith(path) { return null; }
        }
    }
    // The bar moves while files are looked for, fills up while their tags
    // are read, and goes without moving the list (#552).
    function test_aBarShowsHowFarTheReadingIs() {
        const held = createTemporaryObject(heldReadingComponent, testCase);
        const page = createTemporaryObject(pageComponent, testCase, {folderPath: "/music", controller: held});
        verify(page !== null);
        waitForRendering(page);
        const bar = findChild(page, "readingBar");
        verify(bar.visible && bar.width > 0 && bar.height > 0, "a bar while files are looked for");
        verify(bar.indeterminate, "how many there are is not known");

        held.scanning = false;
        held.listed = true;
        held.fileCount = 900;
        held.listCount = 900;
        held.tagsWanted = 900;
        held.readingTags = true;
        verify(bar.visible && !bar.indeterminate, "it counts now");
        compare(bar.value, 0);
        held.tagsDone = 225;
        compare(bar.value, 0.25);
        waitForRendering(page);
        const fill = findChild(bar, "progressFill");
        fuzzyCompare(fill.width, bar.width / 4, 1);

        const list = findChild(page, "searchField");
        verify(waitForPolish(testCase.Window.window));
        const listY = list.mapToItem(page, 0, 0).y;
        held.tagsDone = 900;
        held.readingTags = false;
        verify(waitForPolish(testCase.Window.window));
        verify(!bar.visible, "read: no bar");
        compare(list.mapToItem(page, 0, 0).y, listY, "and the list stays where it was");

        held.readingPlaylist = true;
        verify(bar.visible && bar.indeterminate, "a playlist is read");
    }

    function test_theTableIsAsWideAsThePage() {
        const page = makeListedPage();
        const end = tableEnd(page);
        verify(end > 0 && end < 980, "ends at " + end);
        for (const width of [700, 1300, 980]) {
            page.width = width;
            tryVerify(() => tableEnd(page) === end - 980 + width, 5000, "at " + width + " it ends at " + tableEnd(page));
        }
    }

    // Played as a file of a folder: no library, so nothing is looked up or
    // kept in one.
    function test_aDoubleClickPlays() {
        const page = makeListedPage();
        const row = rowFor(page, "bravo.wav");
        mouseDoubleClickSequence(row, row.width / 2, row.height / 2);
        compare(player.hasTrack, true);
        compare(player.currentFormat, "folder");
        compare(player.currentLibraryPath, "");
        compare(player.currentSourceId, testCase.folder + "/bravo.wav");
        compare(player.title, "bravo.wav");
        compare(findChild(row, "folderTrackCover").isCurrentTrack, true);
        compare(player.hasNext, true);
        compare(player.hasPrevious, true);
        tryCompare(player, "playWhenExtracted", false, 5000);
        compare(player.errorMessage, "");
        player.next();
        compare(player.currentSourceId, testCase.folder + "/inside/charlie.wav");
        compare(player.hasNext, false);
    }

    // The arrow keys choose, Enter plays.
    function test_theKeyboardPlays() {
        const page = makeListedPage();
        const list = findChild(page, "folderTrackList");
        list.forceActiveFocus();
        compare(list.currentIndex, 0);
        keyClick(Qt.Key_Down);
        compare(list.currentIndex, 1);
        compare(player.hasTrack, false, "moving is not playing");
        keyClick(Qt.Key_Return);
        compare(player.title, "bravo.wav");
    }

    // Next and previous are what follows on screen, sorted under the
    // playing track or not.
    function test_sortingChangesWhatIsNext() {
        const page = makeListedPage();
        rowFor(page, "bravo.wav").play();
        const header = findChild(page, "durationHeader");
        mouseClick(header);
        compare(titles(page).join(), "bravo.wav,charlie.wav,alpha.wav", "shortest first");
        compare(player.title, "bravo.wav", "sorting leaves the playing track alone");
        compare(player.hasPrevious, false, "alpha was before it by path");
        player.next();
        compare(player.title, "charlie.wav");
        player.next();
        compare(player.title, "alpha.wav");
        compare(player.hasNext, false);

        mouseClick(header);
        compare(titles(page).join(), "alpha.wav,charlie.wav,bravo.wav", "longest first");
        player.next();
        compare(player.title, "charlie.wav");

        mouseClick(header);
        compare(titles(page).join(), "alpha.wav,bravo.wav,charlie.wav", "by path again");
        compare(player.hasNext, false);
        player.previous();
        compare(player.title, "bravo.wav");
    }

    // A search narrows the list, and with it what comes next.
    function test_searchingChangesWhatIsNext() {
        const page = makeListedPage();
        rowFor(page, "alpha.wav").play();
        const field = findChild(page, "searchField");
        field.text = "wav a";                // every word, anywhere: charlie has an a too
        compare(titles(page).join(), "alpha.wav,bravo.wav,charlie.wav");
        field.text = "HA";
        compare(titles(page).join(), "alpha.wav,charlie.wav");
        compare(findChild(page, "progressLabel").text, "2 of 3 tracks");
        player.next();
        compare(player.title, "charlie.wav", "bravo is not shown, so it is stepped over");

        field.text = "zulu";
        const nothing = findChild(page, "noMatchState");
        compare(nothing.visible, true);
        compare(player.hasNext, false, "charlie is the last of the folder too");
        saveScreenshot(page, "folder-player-no-match");
        mouseClick(findChild(nothing, "emptyStateAction"));
        compare(field.text, "");
        compare(titles(page).length, 3);
        compare(nothing.visible, false);
        compare(player.hasPrevious, true);
    }

    // The covers inside the files, on the rows and on the player.
    function test_coversAreShown() {
        const covers = stickFixture.scratchDirectory();
        verify(artworkFixture.writeTaggedMp3(covers + "/1.mp3", "First Light", "Ada", "Mornings", "#c0392b"));
        verify(artworkFixture.writeTaggedMp3(covers + "/2 #a 50%.mp3", "Low Tide", "Bo", "Evenings", "#2980b9"));
        verify(artworkFixture.writeTaggedMp3(covers + "/3.mp3", "No Cover", "Cy", "Nights", ""));
        const page = makePage(covers);
        tryVerify(() => page.controller.listed && !page.controller.readingTags, 10000);
        const cover = (title) => findChild(rowFor(page, title), "artworkImage");
        tryCompare(cover("First Light"), "status", Image.Ready, 10000);
        tryCompare(cover("Low Tide"), "status", Image.Ready, 10000);
        compare(cover("No Cover").status, Image.Null);
        rowFor(page, "Low Tide").play();
        compare(player.artworkPath, rowFor(page, "Low Tide").artworkPath);
        player.next();
        compare(player.artworkPath, "");
        tryCompare(findChild(rowFor(page, "Low Tide"), "folderTrackCover"), "opacity", 1, 1000);
        wait(300);  // the covers fade in
        saveScreenshot(page, "folder-player-covers");
    }

    function test_anEmptyFolderSaysSo() {
        const page = makePage(stickFixture.scratchDirectory());
        const state = findChild(page, "noMusicState");
        tryCompare(state, "visible", true, 10000);
        compare(state.text, "No music in this folder");
        compare(state.actionText, "Open Music Folder…");
        compare(findChild(page, "cannotOpenState").visible, false);
        compare(findChild(page, "searchField").visible, false);
        saveScreenshot(page, "folder-player-empty");

        // Another folder from here, on the same page.
        page.openAnotherFolder(testCase.folder);
        tryVerify(() => page.controller.listed && page.controller.fileCount === 3, 10000);
        compare(state.visible, false);
    }

    function test_aFolderThatIsGoneSaysSo() {
        const gone = stickFixture.scratchDirectory() + "/gone";
        const page = makePage(gone);
        const state = findChild(page, "cannotOpenState");
        tryCompare(state, "visible", true, 10000);
        verify(state.text.indexOf(gone) >= 0, "names the folder: " + state.text);
        compare(findChild(page, "noMusicState").visible, false);
        saveScreenshot(page, "folder-player-gone");
    }

    // Made from the audio itself, a little after the music starts.
    function test_theTrackPlayingHasAWaveform() {
        const page = makeListedPage();
        rowFor(page, "alpha.wav").play();
        tryVerify(() => player.waveform.length > 0, 20000);
        compare(player.waveformLook, "engine");
        verify(player.waveform.some(column => column.low === 1 || column.mid === 1 || column.high === 1), "to its loudest");
    }

    // Each folder opened here is told to the list on the home (#553), there
    // or not; dropped files are not. What plays is told with where from.
    function test_theHomesListIsTold() {
        const media = {opened: [], openMusicFolder: function(path) {
            this.opened.push(path);
            return path === testCase.folder + "/link" ? testCase.folder : path;
        }};
        const page = createTemporaryObject(pageComponent, testCase, {folderPath: testCase.folder + "/link",
                                                                     mediaController: media});
        const told = () => page.mediaController.opened.join();
        compare(page.folderPath, testCase.folder, "a folder open under another name goes on under that one");
        compare(page.controller.folderPath, testCase.folder);
        compare(told(), testCase.folder + "/link");
        tryVerify(() => page.controller.listed && !page.controller.readingTags, 10000);
        const key = "musicFolder:" + testCase.folder;
        const from = createTemporaryObject(spyComponent, testCase, {target: page, signalName: "playsFrom"});
        rowFor(page, "alpha.wav").play();
        compare(from.signalArguments[from.count - 1][0], key);
        const closing = createTemporaryObject(spyComponent, testCase, {target: page, signalName: "closeRequested"});
        const button = findChild(page, "closeMusicButton");
        compare(button.text, "Close Music Folder");
        mouseClick(button);
        compare(closing.count, 1);
        compare(closing.signalArguments[0][0], key);
        compare(player.hasTrack, true, "the window stops it, not the page");

        from.clear();
        page.openAnotherFolder(testCase.folder + "/gone");
        compare(told(), testCase.folder + "/link," + testCase.folder + "/gone");
        compare(from.count, 0, "opened, not played");
        page.openDropped([testCase.folder + "/bravo.wav", testCase.folder + "/alpha.wav"], 0);
        tryCompare(player, "title", "bravo.wav", 10000);
        compare(from.signalArguments[from.count - 1][0], "droppedMusic");
        compare(button.text, "Close Dropped Music");
        compare(page.mediaController.opened.length, 2);
        page.openDropped([testCase.folder + "/inside"], 0);
        tryCompare(page, "folderPath", testCase.folder + "/inside", 10000);
        compare(page.mediaController.opened[2], testCase.folder + "/inside", "a folder dropped alone opens as one");
    }

    // The song playing is in this folder too: looking here does not make it
    // this folder's, so closing it does not stop the song (#553).
    function test_lookingIntoAFolderDoesNotTakeOverWhatPlays() {
        const inside = makePage(testCase.folder + "/inside");
        tryVerify(() => inside.controller.listed && !inside.controller.readingTags, 10000);
        const started = createTemporaryObject(spyComponent, testCase, {target: inside, signalName: "playsFrom"});
        rowFor(inside, "charlie.wav").play();
        compare(started.count, 1);
        const page = makePage(testCase.folder);
        const from = createTemporaryObject(spyComponent, testCase, {target: page, signalName: "playsFrom"});
        tryVerify(() => page.controller.listed && !page.controller.readingTags, 10000);
        tryCompare(page, "followed", true, 5000, "its list goes on from the song");
        compare(from.count, 0);
        rowFor(page, "alpha.wav").play();
        compare(from.count, 1);
        compare(from.signalArguments[0][0], "musicFolder:" + testCase.folder);
    }

    // Dropped files play at once, in the order they were dropped; a folder
    // opens and waits.
    function test_droppedFilesPlay() {
        const page = createTemporaryObject(pageComponent, testCase, {folderPath: "",
            droppedPaths: [testCase.folder + "/bravo.wav", testCase.folder + "/alpha.wav"]});
        tryCompare(player, "title", "bravo.wav", 10000);
        compare(titles(page).join(), "bravo.wav,alpha.wav");
        compare(findChild(page, "folderPathLabel").text, "Dropped Music");
        compare(player.hasPrevious, false);
        compare(player.hasNext, true);
        saveScreenshot(page, "folder-player-dropped");

        // More, on the same page.
        page.openDropped([testCase.folder + "/inside/charlie.wav"], 0);
        tryCompare(player, "title", "charlie.wav", 10000);
        compare(titles(page).join(), "charlie.wav");
        compare(player.hasNext, false);

        page.openDropped([testCase.folder], 0);
        tryVerify(() => page.controller.listed && page.controller.fileCount === 3, 10000);
        compare(page.folderPath, testCase.folder);
        compare(page.controller.dropped, false);
        compare(page.droppedPaths.length, 0);
        wait(100);
        compare(player.title, "charlie.wav", "a folder opens, and the music goes on");
    }

    // The page left and opened with the dropped music again: it is listed as
    // it was, and the music goes on, from where it is and in that list (#545).
    function test_droppedMusicIsListedAgain() {
        const paths = [testCase.folder + "/bravo.wav", testCase.folder + "/alpha.wav", testCase.folder + "/inside/charlie.wav"];
        const first = createTemporaryObject(pageComponent, testCase, {folderPath: ""});
        const spy = createTemporaryObject(spyComponent, testCase, {target: first, signalName: "droppedMusicListed"});
        first.openDropped(paths, 1);
        tryCompare(player, "title", "bravo.wav", 10000);
        compare(spy.count, 1, "the window is told");
        compare(spy.signalArguments[0][0].join(), paths.join());
        compare(spy.signalArguments[0][1], 1);
        rowFor(first, "alpha.wav").play();
        tryVerify(() => player.position > 300, 10000);
        first.destroy();
        wait(50);
        const at = player.position;
        const serial = player.trackSerial;

        const again = createTemporaryObject(pageComponent, testCase, {folderPath: "", droppedPaths: paths,
            droppedAddresses: 1, droppedAgain: true});
        tryVerify(() => again.controller.listed && !again.controller.readingTags, 10000);
        wait(100);
        compare(findChild(again, "folderPathLabel").text, "Dropped Music");
        compare(titles(again).join(), "bravo.wav,alpha.wav,charlie.wav");
        compare(player.trackSerial, serial, "nothing is started");
        verify(player.playing && player.position >= at, "it plays on");
        compare(player.hasPrevious, true);
        player.next();
        compare(player.title, "charlie.wav", "in the order they were dropped");

        // More dropped on it plays at once, as ever.
        again.openDropped([testCase.folder + "/bravo.wav"], 0);
        tryCompare(player, "title", "bravo.wav", 10000);
    }
    Component {
        id: spyComponent
        SignalSpy {}
    }

    // Nobody picked the first by hand: one that will not play is stepped over.
    function test_droppedFilesPlayFromTheFirstThatDoes() {
        const place = stickFixture.scratchDirectory();
        verify(stickFixture.writeText(place + "/broken.wav", "this is no music at all"));
        const page = createTemporaryObject(pageComponent, testCase, {folderPath: "",
            droppedPaths: [place + "/broken.wav", testCase.folder + "/alpha.wav"], droppedAddresses: 1});
        tryCompare(player, "title", "alpha.wav", 10000);
        tryCompare(player, "playing", true, 10000);
        compare(player.errorMessage, "");
        compare(titles(page).join(), "broken.wav,alpha.wav");
        verify(findChild(page, "notesLabel").text.startsWith("1 web or network address was left out"), findChild(page, "notesLabel").text);

        page.openDropped([place + "/broken.wav"], 0);
        tryVerify(() => player.errorMessage.indexOf("broken.wav") >= 0, 10000, "with nothing after it, it is said");
    }

    function test_droppedWithoutMusicSaysSo() {
        const page = createTemporaryObject(pageComponent, testCase, {folderPath: "", droppedPaths: [testCase.folder + "/gone.wav"]});
        const state = findChild(page, "cannotOpenState");
        tryCompare(state, "visible", true, 10000);
        verify(state.text.indexOf("no music to play") >= 0, state.text);
        compare(findChild(page, "noMusicState").visible, false);
        compare(player.hasTrack, false);
    }

    // A search that hides the playing track does not end the music: it goes
    // on as before the search, not as at some letter typed on the way.
    function test_theMusicGoesOnPastASearch() {
        const page = makeListedPage();
        mouseClick(findChild(page, "durationHeader"));
        compare(titles(page).join(), "bravo.wav,charlie.wav,alpha.wav");
        rowFor(page, "bravo.wav").play();
        const field = findChild(page, "searchField");
        field.text = "a";
        compare(titles(page).length, 3);
        field.text = "al";
        compare(titles(page).join(), "alpha.wav");
        compare(player.title, "bravo.wav");
        compare(player.hasNext, true);
        compare(player.hasPrevious, false);
        player.next();
        compare(player.title, "charlie.wav", "the next as they are sorted, though it is not shown");
        compare(player.hasPrevious, true);
        player.next();
        compare(player.title, "alpha.wav");
        compare(player.hasPrevious, false, "in sight again: the list shown is walked");
        field.text = "";
        compare(player.hasPrevious, true);
        compare(player.hasNext, false);
    }

    // Also from one search to another with as many tracks, which is told as
    // a sort is.
    function test_theMusicGoesOnPastASearchWithAsManyTracks() {
        const page = makeListedPage();
        rowFor(page, "bravo.wav").play();
        const field = findChild(page, "searchField");
        field.text = "bravo";
        compare(titles(page).join(), "bravo.wav");
        compare(player.hasNext, false, "the only one in sight");
        field.text = "alpha";
        compare(titles(page).join(), "alpha.wav");
        compare(player.hasPrevious, true, "alpha, as in the whole folder");
        compare(player.hasNext, true);
        player.next();
        compare(player.title, "charlie.wav");
    }

    // The list the player goes on with came out of a method, so it is the
    // collector's to take for as long as nobody else has it.
    function test_theListGoneOnWithIsNotCollected() {
        const page = makeListedPage();
        rowFor(page, "bravo.wav").play();
        findChild(page, "searchField").text = "alpha";
        compare(titles(page).join(), "alpha.wav");
        for (let i = 0; i < 5; ++i) {
            gc();
            wait(0);
        }
        compare(player.hasNext, true);
        player.next();
        compare(player.title, "charlie.wav");
    }

    // Sorted while the playing track is hidden, that order counts.
    function test_sortingCountsUnderASearch() {
        const page = makeListedPage();
        rowFor(page, "alpha.wav").play();
        findChild(page, "searchField").text = "r";
        compare(titles(page).join(), "bravo.wav,charlie.wav");
        compare(player.hasNext, true);
        const header = findChild(page, "durationHeader");
        mouseClick(header);
        mouseClick(header);
        compare(titles(page).join(), "charlie.wav,bravo.wav");
        compare(player.hasPrevious, false);
        player.next();
        compare(player.title, "charlie.wav");
    }

    // Also with one row in sight, which stays where it is.
    function test_sortingCountsWithOneRowInSight() {
        const page = makeListedPage();
        rowFor(page, "alpha.wav").play();
        findChild(page, "searchField").text = "bra";
        compare(titles(page).join(), "bravo.wav");
        const header = findChild(page, "durationHeader");
        mouseClick(header);
        mouseClick(header);
        compare(player.hasPrevious, false, "alpha is the longest");
        player.next();
        compare(player.title, "charlie.wav");
    }

    // A list of its own is a copy of the whole folder: not one more for the
    // rows that come in while the playing track stays hidden.
    SignalSpy { id: lists; target: player; signalName: "queueChanged" }
    SignalSpy { id: inserts; signalName: "rowsInserted" }
    function test_newRowsTakeNoCopyOfTheList() {
        const page = makeListedPage();
        inserts.target = page.controller.tracks;
        rowFor(page, "alpha.wav").play();
        const field = findChild(page, "searchField");
        field.text = "bra";
        compare(titles(page).join(), "bravo.wav");
        lists.clear();
        inserts.clear();
        field.text = "r";
        compare(titles(page).join(), "bravo.wav,charlie.wav");
        compare(inserts.count, 1);
        compare(lists.count, 0, "lists handed to the player");
        inserts.target = null;
        player.next();
        compare(player.title, "bravo.wav");
    }

    // A wider search that brings the playing track back adds rows only: the
    // list shown is walked from then on.
    function test_aWiderSearchCountsAgain() {
        const page = makeListedPage();
        const header = findChild(page, "durationHeader");
        mouseClick(header);
        mouseClick(header);
        compare(titles(page).join(), "alpha.wav,charlie.wav,bravo.wav");
        rowFor(page, "charlie.wav").play();
        const field = findChild(page, "searchField");
        field.text = "bra";
        compare(titles(page).join(), "bravo.wav");
        compare(player.hasPrevious, true, "alpha, as before the search");
        field.text = "r";
        compare(titles(page).join(), "charlie.wav,bravo.wav");
        compare(player.hasPrevious, false);
        compare(player.hasNext, true);
    }

    // Left with a search on that shows the playing track: what was shown is
    // what goes on.
    function test_theListShownGoesOnPastThePage() {
        const page = makeListedPage();
        findChild(page, "searchField").text = "r";
        compare(titles(page).join(), "bravo.wav,charlie.wav");
        rowFor(page, "bravo.wav").play();
        compare(player.hasPrevious, false);
        page.destroy();
        wait(50);
        compare(player.hasPrevious, false, "alpha was not shown");
        player.next();
        compare(player.title, "charlie.wav");
        compare(player.hasNext, false);
    }

    // Nor does another folder on the same page.
    function test_theMusicGoesOnPastAnotherFolder() {
        const page = makeListedPage();
        rowFor(page, "alpha.wav").play();
        page.openAnotherFolder(stickFixture.scratchDirectory());
        tryVerify(() => page.controller.listed, 10000);
        compare(page.controller.fileCount, 0);
        compare(player.hasNext, true);
        player.next();
        compare(player.title, "bravo.wav");
        compare(player.hasNext, true);
        compare(player.hasPrevious, true);
    }

    // A library's list, offered while the folder's music plays on, counts
    // from the first track played of it.
    ListModel { id: libraryList }
    function test_anotherPagesListWaits() {
        const page = makeListedPage();
        rowFor(page, "alpha.wav").play();
        page.destroy();
        tryVerify(() => player.hasNext, 5000);
        wait(0);
        libraryList.clear();
        for (const name of ["bravo", "alpha"]) {
            libraryList.append({sourceId: name, filePath: testCase.folder + "/" + name + ".wav", title: "of the library: " + name});
        }
        player.setQueue(null, "", "");
        player.setQueue(libraryList, "rekordbox", testCase.folder);
        player.next();
        compare(player.title, "bravo.wav", "of the folder still");
        player.load("rekordbox", testCase.folder, "bravo", testCase.folder + "/bravo.wav", "of the library: bravo", "", "", [], "");
        compare(player.hasPrevious, false);
        player.next();
        compare(player.title, "of the library: alpha");
        player.setQueue(null, "", "");
    }

    // The page left while a track of it plays, and the folder opened again.
    function test_openingTheFolderAgainKeepsNextGoing() {
        const first = makeListedPage();
        rowFor(first, "alpha.wav").play();
        first.destroy();
        wait(50);
        compare(player.title, "alpha.wav", "leaving the page does not stop the music");
        compare(player.hasNext, true, "nor what comes after");
        player.next();
        compare(player.title, "bravo.wav");
        const again = makeListedPage();
        mouseClick(findChild(again, "durationHeader"));
        compare(player.hasPrevious, false, "the list shown is walked again");
        player.next();
        compare(player.title, "charlie.wav");
        player.stop();
        compare(player.hasNext, false);
    }

    // The playlists of a folder, beside all its tracks.
    function makePlaylistPage() {
        const lists = stickFixture.scratchDirectory();
        for (const name of ["one", "two", "three"]) {
            verify(artworkFixture.writeBeatWav(lists + "/" + name + ".wav", 30, 120));
        }
        verify(stickFixture.writeText(lists + "/Friday.m3u8", "two.wav\none.wav\nlost.wav\n"));
        verify(stickFixture.writeText(lists + "/Saturday.m3u8", "three.wav\ntwo.wav\n"));
        verify(stickFixture.writeText(lists + "/Broken.xspf", "no XML"));
        const page = makePage(lists);
        tryVerify(() => page.controller.listed && !page.controller.readingTags, 10000);
        waitForRendering(page);
        return page;
    }
    function listRow(page, name) {
        const list = findChild(page, "folderPlaylistList");
        list.forceLayout();
        for (let i = 0; i < list.count; ++i) {
            if (list.itemAtIndex(i).modelData.name === name) {
                return list.itemAtIndex(i);
            }
        }
        fail(name + " is not among the playlists");
    }
    function choose(page, name) {
        mouseClick(listRow(page, name));
        tryVerify(() => !page.controller.readingPlaylist && !page.controller.readingTags, 10000);
        waitForRendering(page);
    }

    function test_aFolderWithoutPlaylistsShowsNoList() {
        const page = makeListedPage();
        compare(findChild(page, "folderPlaylistList").visible, false);
        fuzzyCompare(findChild(page, "folderTrackList").mapToItem(page, 0, 0).x, Theme.pageMargin, 0.5);
    }

    function test_aPlaylistIsListedInItsOrder() {
        const page = makePlaylistPage();
        const list = findChild(page, "folderPlaylistList");
        compare(list.visible, true);
        compare(list.count, 4);
        compare(listRow(page, "All Tracks").chosen, true);
        compare(titles(page).join(), "one.wav,three.wav,two.wav");
        const top = list.mapToItem(page, 0, 0).y;
        findChild(page, "searchField").text = "one";
        choose(page, "Friday");
        compare(listRow(page, "Friday").chosen, true);
        compare(listRow(page, "All Tracks").chosen, false);
        compare(findChild(page, "searchField").text, "");
        compare(titles(page).join(), "two.wav,one.wav");
        compare(findChild(page, "progressLabel").text, "2 tracks");
        verify(findChild(page, "notesLabel").text.startsWith("1 track of this playlist was not found: lost.wav."));
        tryVerify(() => tableEnd(page) < page.width, 5000, "the table ends at " + tableEnd(page));
        saveScreenshot(page, "folder-player-playlist");
        rowFor(page, "two.wav").play();
        compare(player.hasPrevious, false);
        player.next();
        compare(player.title, "one.wav", "the queue is the playlist");
        compare(player.hasNext, false);

        compare(list.mapToItem(page, 0, 0).y, top, "the lists stay where they are");

        choose(page, "Broken");
        const state = findChild(page, "playlistErrorState");
        compare(state.visible, true);
        compare(findChild(page, "noMatchState").visible, false);
        compare(findChild(page, "noMusicState").visible, false);
        saveScreenshot(page, "folder-player-playlist-broken");
        mouseClick(findChild(state, "emptyStateAction"));
        compare(titles(page).length, 3);
        compare(state.visible, false);
    }

    // A track from elsewhere is a row like any other, and only in its playlist.
    function test_aTrackFromElsewhereIsPlayed() {
        const page = makePlaylistPage();
        const elsewhere = stickFixture.scratchDirectory();
        verify(artworkFixture.writeBeatWav(elsewhere + "/far away.wav", 30, 120));
        verify(stickFixture.writeText(page.controller.folderPath + "/Friday.m3u8",
                                      "two.wav\n" + elsewhere + "/far away.wav\none.wav\n"));
        choose(page, "Friday");
        compare(titles(page).join(), "two.wav,far away.wav,one.wav");
        compare(findChild(page, "notesLabel").text, "");
        tryVerify(() => tableEnd(page) < page.width, 5000, "the table ends at " + tableEnd(page));
        saveScreenshot(page, "folder-player-playlist-elsewhere");
        rowFor(page, "far away.wav").play();
        compare(player.title, "far away.wav");
        compare(player.hasPrevious, true);
        choose(page, "All Tracks");
        compare(titles(page).join(), "one.wav,three.wav,two.wav");
        compare(player.title, "far away.wav");
        player.next();
        compare(player.title, "one.wav");
        compare(player.hasNext, false, "the playlist ends here");
    }

    // The playlist file goes while a track of it plays, and is chosen again.
    function test_theMusicGoesOnWithoutItsPlaylistFile() {
        const page = makePlaylistPage();
        choose(page, "Saturday");
        rowFor(page, "three.wav").play();
        verify(browseFixture.removeFile(page.controller.folderPath + "/Saturday.m3u8"));
        choose(page, "Saturday");
        compare(findChild(page, "playlistErrorState").visible, true);
        verify(page.controller.playlistError.startsWith("This playlist could not be read."), page.controller.playlistError);
        compare(player.title, "three.wav");
        compare(player.hasNext, true);
        player.next();
        compare(player.title, "two.wav");
    }

    function test_theKeyboardChoosesAPlaylist() {
        const page = makePlaylistPage();
        const list = findChild(page, "folderPlaylistList");
        list.forceActiveFocus();
        compare(list.currentIndex, 0);
        keyClick(Qt.Key_Down);
        keyClick(Qt.Key_Down);
        compare(page.controller.playlistPath, "", "moving is not choosing");
        keyClick(Qt.Key_Return);
        tryVerify(() => !page.controller.readingPlaylist, 10000);
        compare(titles(page).join(), "two.wav,one.wav");
        compare(list.currentIndex, 2, "the cursor stays");
    }

    // Looking at another list does not change what plays next; playing from
    // it does. Back on the list it plays from, that is walked as shown.
    function test_theMusicGoesOnPastAnotherList() {
        const page = makePlaylistPage();
        choose(page, "Saturday");
        rowFor(page, "three.wav").play();
        choose(page, "Friday");
        compare(player.hasNext, true);
        player.next();
        compare(player.title, "two.wav");
        compare(player.hasNext, false, "in Friday one.wav would follow");
        choose(page, "All Tracks");
        compare(player.hasNext, false);
        mouseClick(findChild(page, "titleHeader"));
        compare(player.hasPrevious, true, "a sort of another list changes nothing");
        player.previous();
        compare(player.title, "three.wav");

        choose(page, "Saturday");
        compare(player.hasPrevious, false);
        mouseClick(findChild(page, "titleHeader"));
        mouseClick(findChild(page, "titleHeader"));
        compare(titles(page).join(), "two.wav,three.wav");
        compare(player.hasPrevious, true, "its own list, sorted");
        compare(player.hasNext, false);

        choose(page, "Friday");
        rowFor(page, "two.wav").play();
        player.next();
        compare(player.title, "one.wav", "played here, so this list counts");
    }

    // Left with a playlist playing and opened again: it plays on, though the
    // page starts with all tracks.
    function test_aPlaylistGoesOnPastThePage() {
        const page = makePlaylistPage();
        const where = page.folderPath;
        choose(page, "Saturday");
        rowFor(page, "three.wav").play();
        page.destroy();
        wait(50);
        const again = makePage(where);
        tryVerify(() => again.controller.listed && !again.controller.readingTags, 10000);
        compare(titles(again).length, 3);
        compare(player.hasPrevious, false, "one.wav is before it among all tracks");
        player.next();
        compare(player.title, "two.wav");
        compare(player.hasNext, false);
    }

    // Asked once, with the first folder that has music (#553).
    function test_isItJustAPlayer() {
        const player = settings.justPlayer;
        const ask = (page) => findChild(page, "justPlayerQuestion");
        settings.firstSteps = "new";
        const none = makePage(testCase.folder + "/nothing-here");
        tryVerify(() => !none.controller.scanning);
        compare(ask(none).visible, false);
        compare(settings.firstSteps, "new");

        const page = makeListedPage();
        compare(ask(page).visible, true);
        compare(findChild(ask(page), "askStripTitle").text, "Is Seabass just your music player?");
        compare(findChild(ask(page), "askStripAccept").text, "Just a Player");
        compare(findChild(ask(page), "askStripDecline").text, "I Use DJ Sticks Too");
        saveScreenshot(page, "folder-player-question");
        mouseClick(findChild(ask(page), "askStripDecline"));
        compare(ask(page).visible, false);
        compare(settings.justPlayer, false);
        compare(settings.firstSteps, "done");

        const another = makeListedPage();
        compare(ask(another).visible, false, "answered: the next folder does not ask again");
        compare(settings.firstSteps, "done");
        // It lies over the first page, which is clicked below.
        another.visible = false;

        settings.firstSteps = "ask";
        verify(waitForPolish(testCase.Window.window));
        mouseClick(findChild(ask(page), "askStripClose"));
        compare(settings.firstSteps, "done");
        compare(settings.justPlayer, false);

        settings.firstSteps = "ask";
        verify(waitForPolish(testCase.Window.window));
        mouseClick(findChild(ask(page), "askStripAccept"));
        compare(settings.justPlayer, true);
        compare(ask(page).visible, false);
        settings.justPlayer = player;
    }
}
