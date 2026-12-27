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
    AppSettingsController { id: settings }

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
        compare(player.hasNext, false);
        saveScreenshot(page, "folder-player-no-match");
        mouseClick(findChild(nothing, "emptyStateAction"));
        compare(field.text, "");
        compare(titles(page).length, 3);
        compare(nothing.visible, false);
        compare(player.hasPrevious, true);
    }

    function test_anEmptyFolderSaysSo() {
        const page = makePage(stickFixture.scratchDirectory());
        const state = findChild(page, "noMusicState");
        tryCompare(state, "visible", true, 10000);
        compare(state.text, "No music in this folder");
        compare(state.actionText, "Choose Another Folder");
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

    // The folder opened again while a track of it plays: next works on.
    function test_openingTheFolderAgainKeepsNextGoing() {
        const first = makeListedPage();
        rowFor(first, "alpha.wav").play();
        first.destroy();
        tryCompare(player, "hasNext", false, 5000);
        const again = makeListedPage();
        compare(player.title, "alpha.wav", "leaving the page does not stop the music");
        compare(player.hasNext, true);
        player.next();
        compare(player.title, "bravo.wav");
        verify(again !== null);
    }
}
