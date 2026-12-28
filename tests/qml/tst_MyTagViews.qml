// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// rekordbox's My Tags in Browse (#369): the sidebar's folder and what a click
// and Ctrl+click on a tag list, the tags in the track details, the search, the
// column, and what is said where they could not be read. The held tracks 1000
// to 1005 have, by browseFixture.holdMyTags(): Zulu 1000 1002 1004, Alpha 1000
// 1003, Never none (Genre), Peak 1001 (Mood); 1005 has none.
TestCase {
    id: testCase
    name: "MyTagViews"
    width: 1400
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
    Component {
        id: lateMenuComponent
        Menu {
            property int needs: 90
            enter: Transition {}
            implicitWidth: needs
            MenuItem { text: "Entry" }
        }
    }

    property string lastPlaylistBefore: ""
    function init() {
        toastHost.clear();
        testCase.lastPlaylistBefore = realAppSettings.lastPlaylistName;
        realAppSettings.lastPlaylistName = "";
        realAppSettings.showMyTags = false;
    }
    function cleanup() {
        realPlayback.stop();
        realAppSettings.lastPlaylistName = testCase.lastPlaylistBefore;
        realAppSettings.showMyTags = false;
        browseFixture.restore();
        mouseMove(testCase, testCase.width - 1, testCase.height - 1);
    }

    // `how` as holdMyTags() takes it, "" for a library without My Tags.
    // `cuesHeld`: the cues are still being read.
    function makePage(how, trackCount, cuesHeld) {
        const count = trackCount ?? 6;
        if (how.length > 0) {
            browseFixture.holdMyTags(how);
        }
        browseFixture.holdCues(count, false, true, "", "Some@0-1");
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1400, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER", enginePath: "/nonexistent/TESTSTICK/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings});
        const controller = findChild(page, "scanController");
        const t = {page: page, controller: controller, tracks: controller.tracks,
                   list: findChild(page, "trackListView"), sidebar: findChild(page, "playlistList"),
                   chips: findChild(page, "shownMyTags"), panel: findChild(page, "trackDetailPanel"),
                   notice: findChild(page, "myTagsUnreadNotice")};
        tryCompare(t.list, "count", count, 60000);
        if (cuesHeld !== true) {
            browseFixture.releaseCues();
            tryCompare(controller, "cuesPending", false, 60000);
        }
        waitForRendering(page);
        return t;
    }
    function nameOf(t, key) {
        return t.sidebar.isViewKey(key) ? t.controller.viewRow(key).name : key;
    }
    function names(t) {
        return t.sidebar.model.map(key => nameOf(t, key)).join("|");
    }
    function sidebarRow(t, name) {
        const at = t.sidebar.model.findIndex(key => nameOf(t, key) === name);
        verify(at >= 0, name + " is listed");
        t.sidebar.positionViewAtIndex(at, ListView.Contain);
        verify(waitForPolish(t.page.Window.window), "laid out");
        const row = t.sidebar.itemAtIndex(at);
        verify(row !== null, name + " has a row");
        return row;
    }
    function clickSidebar(t, name, modifiers) {
        const row = sidebarRow(t, name);
        mouseClick(row, row.width * 0.5, row.height / 2, Qt.LeftButton, modifiers ?? Qt.NoModifier);
    }
    function openGenre(t) {
        clickSidebar(t, "My Tags");
        clickSidebar(t, "Genre");
    }
    function titles(t) {
        const shown = [];
        for (let i = 0; i < t.tracks.trackCount(); ++i) {
            shown.push(t.tracks.trackAt(i).title.replace("Held Track ", ""));
        }
        return shown.join(",");
    }
    function all(item, name, found) {
        found = found ?? [];
        for (const child of item.children) {
            if (child.objectName === name && child.visible) {
                found.push(child);
            }
            all(child, name, found);
        }
        return found;
    }
    function chipNames(t) {
        return all(t.chips, "shownMyTag").map(chip => chip.category + ":" + chip.name).join("|");
    }

    // ---- The sidebar ----

    function test_categoriesAndTagsInRekordboxsOrder() {
        const t = makePage("read");
        compare(names(t), "All tracks|Artists|Albums|My Tags|Held Playlist|Some");
        compare(sidebarRow(t, "My Tags").count, 4, "the number of tags");
        openGenre(t);
        compare(names(t), "All tracks|Artists|Albums|My Tags|Genre|Zulu|Alpha|Never|Mood|Held Playlist|Some");
        compare(sidebarRow(t, "Zulu").depth, 2);
        compare(sidebarRow(t, "Zulu").count, 3);
        compare(sidebarRow(t, "Never").count, 0, "one no track has");
        compare(t.notice.visible, false, "nothing to say");
        compare(t.chips.visible, false);
    }

    function test_aTagListsItsTracks() {
        const t = makePage("read");
        openGenre(t);
        clickSidebar(t, "Zulu");
        tryCompare(t.list, "count", 3);
        compare(titles(t), "1000,1002,1004");
        verify(sidebarRow(t, "Zulu").isCurrent);
        compare(chipNames(t), "Genre:Zulu");
        // A plain click is that tag alone.
        clickSidebar(t, "Alpha");
        tryCompare(t.list, "count", 2);
        compare(titles(t).split(",").sort().join(","), "1000,1003");
        compare(chipNames(t), "Genre:Alpha");
        verify(!sidebarRow(t, "Zulu").isCurrent);
        clickSidebar(t, "Never");
        tryCompare(t.list, "count", 0);
        const empty = findChild(t.page, "trackListEmptyState");
        tryCompare(empty, "visible", true);
        compare(empty.text, "No track has this tag.");
    }

    function test_ctrlClickAddsATag() {
        const t = makePage("read");
        openGenre(t);
        clickSidebar(t, "Zulu", Qt.ControlModifier);
        compare(chipNames(t), "Genre:Zulu", "the first");
        clickSidebar(t, "Alpha", Qt.ControlModifier);
        tryCompare(t.list, "count", 1);
        compare(titles(t), "1000", "the track with both");
        compare(chipNames(t), "Genre:Zulu|Genre:Alpha");
        compare(t.page.currentPlaylistLabel, "Zulu + Alpha");
        verify(sidebarRow(t, "Zulu").isCurrent && sidebarRow(t, "Alpha").isCurrent, "both are marked");
        verify(!sidebarRow(t, "Never").isCurrent);
        clickSidebar(t, "Never", Qt.ControlModifier);
        tryCompare(t.list, "count", 0);
        compare(findChild(t.page, "trackListEmptyState").text, "No track has all of these tags.");
        clickSidebar(t, "Never", Qt.ControlModifier);
        tryCompare(t.list, "count", 1);
        clickSidebar(t, "Zulu", Qt.ControlModifier);
        tryCompare(t.list, "count", 2);
        compare(chipNames(t), "Genre:Alpha", "taken out again");
        clickSidebar(t, "Alpha", Qt.ControlModifier);
        tryCompare(t.list, "count", 6);
        compare(t.page.viewShown, false, "the last one out: all tracks");
        verify(sidebarRow(t, "All tracks").isCurrent);
    }

    function test_ctrlClickElsewhereIsAClick() {
        const t = makePage("read");
        openGenre(t);
        clickSidebar(t, "Zulu");
        const key = t.controller.viewsListed([t.controller.viewsListed([], "")[1]], "")[2];
        compare(t.controller.viewRow(key).name, "Even Side");
        compare(t.controller.viewWith(t.page.shownView, key), key, "an album stands alone");
        clickSidebar(t, "Some", Qt.ControlModifier);
        tryCompare(t.list, "count", 2);
        compare(t.page.viewShown, false);
        compare(t.chips.visible, false);
    }

    function test_theChipsTakeTagsOut() {
        const t = makePage("read");
        openGenre(t);
        clickSidebar(t, "Zulu");
        clickSidebar(t, "Alpha", Qt.ControlModifier);
        tryCompare(t.list, "count", 1);
        verify(waitForPolish(t.page.Window.window), "laid out");
        mouseClick(all(t.chips, "shownMyTag")[0]);
        tryCompare(t.list, "count", 2);
        compare(chipNames(t), "Genre:Alpha");
        clickSidebar(t, "Zulu", Qt.ControlModifier);
        tryCompare(t.list, "count", 1);
        mouseClick(findChild(t.page, "clearMyTagsButton"));
        tryCompare(t.list, "count", 6);
        compare(t.chips.visible, false);
        compare(t.page.viewShown, false);
    }

    // What Ctrl+click does, from the row's menu: by touch as well.
    function test_theMenuAddsATag() {
        const t = makePage("read");
        const menu = findChild(t.page, "myTagMenu");
        const item = findChild(menu, "myTagMenuItem") ?? menu.itemAt(0);
        const choose = (name, text) => {
            const row = sidebarRow(t, name);
            mouseClick(row, row.width * 0.5, row.height / 2, Qt.RightButton);
            tryCompare(menu, "opened", true);
            compare(item.text, text);
            mouseClick(item);
            tryCompare(menu, "visible", false);
        };
        openGenre(t);
        choose("Zulu", "Show the tracks with this tag");
        tryCompare(t.list, "count", 3);
        choose("Alpha", "Only tracks that also have this tag");
        tryCompare(t.list, "count", 1);
        compare(chipNames(t), "Genre:Zulu|Genre:Alpha");
        choose("Zulu", "Take this tag out");
        tryCompare(t.list, "count", 2);
        compare(chipNames(t), "Genre:Alpha");
        // By touch the menu comes with holding the row.
        const row = sidebarRow(t, "Zulu");
        mousePress(row, row.width * 0.5, row.height / 2);
        tryCompare(menu, "opened", true);
        verify(menu.x > row.width * 0.5, "beside the finger, not under it: letting go would choose the entry");
        mouseRelease(row, row.width * 0.5, row.height / 2);
        compare(chipNames(t), "Genre:Alpha", "holding picks nothing");
        menu.close();
        tryCompare(menu, "visible", false);
        // A category has none.
        const folder = sidebarRow(t, "Genre");
        mouseClick(folder, folder.width * 0.5, folder.height / 2, Qt.RightButton);
        compare(menu.visible, false);
    }

    // A menu a long press opened is never under the finger, also where it has
    // no room at its right.
    function test_aHeldRowsMenuIsBesideTheFinger_data() {
        return [{tag: "a playlist", from: 0.5}, {tag: "a track", from: 0.2}, {tag: "a track at the right", from: 0.85}];
    }
    function test_aHeldRowsMenuIsBesideTheFinger(data) {
        const t = makePage("read");
        const playlist = data.tag === "a playlist";
        const menu = findChild(t.page, playlist ? "playlistMenu" : "trackMenu");
        verify(menu !== null);
        const row = playlist ? sidebarRow(t, "Some") : t.list.itemAtIndex(0);
        const x = row.width * data.from;
        mousePress(row, x, row.height / 2);
        tryCompare(menu, "opened", true);
        verify(menu.x > x || menu.x + menu.width < x, "at " + menu.x + ", " + menu.width + " wide, held at " + x);
        mouseRelease(row, x, row.height / 2);
        wait(200);
        compare(menu.opened, true, "letting go chooses nothing");
        menu.close();
        tryCompare(menu, "visible", false);
    }

    // What a menu's entries need is known only once they are laid out, and
    // how early that is differs between the looks: here after it opened.
    function test_aHeldRowsMenuIsBesideTheFingerAlsoOnceItIsWider() {
        const t = makePage("read");
        const menu = createTemporaryObject(lateMenuComponent, t.page);
        const row = t.list.itemAtIndex(0);
        const x = row.width * 0.85;
        t.page.popUpAt(menu, row, {x: x, y: row.height / 2, held: true});
        tryCompare(menu, "opened", true);
        menu.needs = 320;
        tryVerify(() => menu.width >= 320);
        verify(menu.x + menu.width < x, "at " + menu.x + ", " + menu.width + " wide, held at " + x);
        menu.close();
        tryCompare(menu, "visible", false);
        // Opened from the keyboard next, it stays where it was put.
        t.page.popUpAt(menu, row, Qt.point(40, 10));
        tryCompare(menu, "opened", true);
        menu.needs = 340;
        tryVerify(() => menu.width >= 340);
        compare(menu.x, 40);
        // And at the right edge it is all in the window, wider or not.
        menu.close();
        tryCompare(menu, "visible", false);
        menu.needs = 60;
        t.page.popUpAt(menu, row, Qt.point(row.width - 20, 10));
        tryCompare(menu, "opened", true);
        menu.needs = 320;
        tryVerify(() => menu.width >= 320);
        const end = row.mapToItem(null, menu.x + menu.width, 0).x;
        verify(end <= testCase.Window.width + 1, "ends at " + end + " of " + testCase.Window.width);
        menu.close();
        tryCompare(menu, "visible", false);
    }

    function test_theKeyboardAddsATag() {
        const t = makePage("read");
        const keys = findChild(t.sidebar, "playlistRowKeys") ?? findChild(t.page, "playlistRowKeys");
        compare(keys.activeFocusOnTab, true);
        keys.forceActiveFocus(Qt.TabFocusReason);
        const down = name => {
            for (let i = 0; i < 12 && nameOf(t, t.sidebar.model[t.sidebar.keyboardRow]) !== name; ++i) {
                keyClick(Qt.Key_Down);
            }
            compare(nameOf(t, t.sidebar.model[t.sidebar.keyboardRow]), name);
            compare(findChild(sidebarRow(t, name), "playlistRowKeyboardRing").visible, true);
        };
        // The rows are replaced as a folder opens, and another becomes the
        // current one as a tag is picked: the keyboard stays where it was.
        down("My Tags");
        keyClick(Qt.Key_Return);
        compare(names(t), "All tracks|Artists|Albums|My Tags|Genre|Mood|Held Playlist|Some");
        tryCompare(keys, "activeFocus", true);
        down("Genre");
        keyClick(Qt.Key_Return);
        tryCompare(keys, "activeFocus", true);
        down("Zulu");
        keyClick(Qt.Key_Return);
        tryCompare(t.list, "count", 3);
        tryCompare(keys, "activeFocus", true);
        down("Alpha");
        compare(chipNames(t), "Genre:Zulu", "going there picks nothing");
        keyClick(Qt.Key_Space, Qt.ControlModifier);
        tryCompare(t.list, "count", 1);
        compare(chipNames(t), "Genre:Zulu|Genre:Alpha");
        keyClick(Qt.Key_Return, Qt.ControlModifier);
        tryCompare(t.list, "count", 3);
        compare(chipNames(t), "Genre:Zulu", "and out again");
    }

    function test_severalTagsStayOverAReread() {
        const t = makePage("read");
        openGenre(t);
        clickSidebar(t, "Zulu");
        clickSidebar(t, "Alpha", Qt.ControlModifier);
        tryCompare(t.list, "count", 1);
        t.page.rescan();
        tryCompare(t.controller, "busy", false, 30000);
        compare(chipNames(t), "Genre:Zulu|Genre:Alpha");
        tryCompare(t.list, "count", 1);
        browseFixture.releaseCues();
        tryCompare(t.controller, "cuesPending", false, 30000);
        compare(titles(t), "1000", "with the cues in");
    }

    // Read again from a stick that now has `how`.
    function readAgain(t, how) {
        browseFixture.holdMyTags(how);
        browseFixture.holdCues(6, false, true, "", "Some@0-1");
        t.page.rescan();
        tryCompare(t.controller, "busy", false, 30000);
        browseFixture.releaseCues();
        tryCompare(t.controller, "cuesPending", false, 30000);
    }

    function test_aDeletedTagLeavesTheOthers() {
        const t = makePage("read");
        openGenre(t);
        clickSidebar(t, "Zulu");
        clickSidebar(t, "Alpha", Qt.ControlModifier);
        tryCompare(t.list, "count", 1);
        readAgain(t, "fewer");
        compare(chipNames(t), "Genre:Zulu");
        tryCompare(t.list, "count", 3);
        const gone = findChild(t.page, "myTagsGoneNotice");
        compare(gone.visible, true);
        compare(gone.text, "The tag \"Alpha\" was not found in this library.");
        compare(toastHost.text, "", "nothing on the window's card");
        // There until another list is chosen, and not again after that.
        readAgain(t, "fewer");
        compare(gone.visible, true);
        clickSidebar(t, "Some");
        compare(gone.visible, false);
        t.page.selectPlaylist(0, "");
        compare(gone.visible, false);
    }

    function test_theOnlyTagDeletedIsSaid() {
        const t = makePage("read");
        openGenre(t);
        clickSidebar(t, "Alpha");
        tryCompare(t.list, "count", 2);
        readAgain(t, "fewer");
        compare(t.page.viewShown, false);
        tryCompare(t.list, "count", 6);
        const gone = findChild(t.page, "myTagsGoneNotice");
        compare(gone.visible, true);
        compare(gone.text, "The tag \"Alpha\" was not found in this library.");
        compare(toastHost.text, "", "nothing on the window's card");
        // There until another list is chosen, and not again after that.
        readAgain(t, "fewer");
        compare(gone.visible, true);
        clickSidebar(t, "Some");
        compare(gone.visible, false);
        t.page.selectPlaylist(0, "");
        compare(gone.visible, false);
    }

    // ---- Search ----

    function test_theSearchFindsTagNames() {
        const t = makePage("read");
        t.controller.search("zUL");
        compare(titles(t), "1000,1002,1004", "part of a name, case aside");
        t.controller.search("peak");
        compare(titles(t), "1001");
        t.controller.search("mood");
        compare(titles(t), "", "a tag's name, not its category's");
        t.controller.search("");
        compare(t.list.count, 6);
        // Within the tag shown.
        openGenre(t);
        clickSidebar(t, "Alpha");
        t.controller.search("zulu");
        compare(titles(t), "1000");
        t.controller.search("");
    }

    // 30,000 tracks with five tags each, for each letter typed. Beside a
    // search that finds nothing: a slow machine alone is no failure.
    function test_aLargeLibraryIsSearchedAtOnce() {
        const t = makePage("five", 30000);
        let start = Date.now();
        t.controller.search("zzz");
        const none = Math.max(1, Date.now() - start);
        compare(t.tracks.trackCount(), 0);
        start = Date.now();
        t.controller.search("tag 39");
        const found = Date.now() - start;
        compare(t.tracks.trackCount(), 3750);
        t.controller.search("");
        console.log("30000 tracks searched for nothing in", none, "ms, for a tag in", found, "ms");
        verify(found < 1000 || found < 3 * none, "searched in " + found + " ms");
    }

    // ---- The track details ----

    function details(t, index) {
        verify(t.page.openDetails(t.tracks.trackAt(index)));
        verify(waitForPolish(t.page.Window.window), "laid out");
        return findChild(t.panel, "trackMyTags");
    }

    function test_theDetailsShowTheTagsByCategory() {
        const t = makePage("read");
        const section = details(t, 0);
        compare(section.visible, true);
        compare(all(section, "trackMyTagCategoryName").map(label => label.text).join("|"), "Genre");
        compare(all(section, "trackMyTag").map(chip => chip.name).join("|"), "Zulu|Alpha");
        compare(findChild(section, "trackMyTagsUnread").visible, false);
        // A click shows the tag's tracks.
        mouseClick(all(section, "trackMyTag")[1]);
        tryCompare(t.list, "count", 2);
        compare(chipNames(t), "Genre:Alpha");
        compare(t.page.trackPanelOpen, true, "the details stay");
        t.page.selectPlaylist(0, "");
        compare(details(t, 5).visible, false, "a track without tags has no such part");
    }

    // ---- Not read, and not there ----

    function test_unreadIsSaidOnceAndNeverNone() {
        const t = makePage("unread");
        compare(names(t), "All tracks|Artists|Albums|Held Playlist|Some");
        compare(t.notice.visible, true);
        verify(t.notice.text.startsWith("The My Tags on this stick could not be read."), t.notice.text);
        compare(t.list.count, 6, "the tracks are there");
        const section = details(t, 0);
        compare(section.visible, true, "not as if it had none");
        compare(findChild(section, "trackMyTagsUnread").text, "Could not be read.");
        compare(t.tracks.trackAt(0).myTagNames, "Not read");
    }

    function test_someUnread() {
        const t = makePage("partly");
        verify(t.notice.text.startsWith("Not all My Tags of 2 tracks could be read."), t.notice.text);
        verify(names(t).indexOf("|My Tags|") > 0, "those that did are listed");
        compare(t.tracks.trackAt(2).myTagNames, "Zulu, not all read");
        compare(t.tracks.trackAt(5).myTagNames, "Not read");
        const section = details(t, 2);
        compare(all(section, "trackMyTag").length, 1);
        compare(findChild(section, "trackMyTagsUnread").text, "Its other tags could not be read.");
        compare(findChild(details(t, 5), "trackMyTagsUnread").text, "Could not be read.");
        compare(details(t, 1).visible, true);
        compare(findChild(t.panel, "trackMyTagsUnread").visible, false, "another track's are all there");
    }

    // A track whose tags did not read may have the tag looked for.
    function test_anEmptyListSaysSomeWereNotRead() {
        const t = makePage("partly");
        const empty = findChild(t.page, "trackListEmptyState");
        const field = findChild(t.page, "searchField");
        openGenre(t);
        clickSidebar(t, "Never");
        tryCompare(empty, "visible", true);
        compare(empty.text, "No track found with this tag. Some tags could not be read.");
        clickSidebar(t, "Zulu", Qt.ControlModifier);
        tryCompare(t.list, "count", 0);
        compare(empty.text, "No track found with all of these tags. Some tags could not be read.");
        t.page.selectPlaylist(0, "");
        tryCompare(t.list, "count", 6);
        field.text = "never";
        tryCompare(t.list, "count", 0);
        compare(empty.text, "No tracks match. Some tags could not be read.");
        field.text = "";
        tryCompare(t.list, "count", 6);
    }

    function test_unreadIsSaidWithTheSidebarClosed() {
        const t = makePage("partly");
        const over = findChild(t.page, "myTagsUnreadListNotice");
        compare(t.notice.visible, true);
        compare(over.visible, false, "said once");
        t.page.playlistSidebarOpen = false;
        compare(t.notice.visible, false);
        compare(over.visible, true);
        compare(over.text, t.controller.myTagsUnreadNote);
    }

    function test_openDetailsNoticeAnUnreadReread() {
        const t = makePage("read");
        const section = details(t, 5);
        compare(section.visible, false, "a track without tags");
        const revision = t.controller.viewsRevision;
        readAgain(t, "partly");
        compare(t.controller.viewsRevision, revision, "the lists are the same");
        compare(t.page.trackPanelOpen, true);
        compare(section.visible, true);
        compare(findChild(section, "trackMyTagsUnread").text, "Could not be read.");
    }

    function test_engineHasNoneAndSaysNothing() {
        const t = makePage("read");
        openGenre(t);
        clickSidebar(t, "Zulu");
        tryCompare(t.list, "count", 3);
        realAppSettings.showMyTags = true;
        compare(t.page.myTagsColumnShown, true);
        t.page.format = "engine";
        tryCompare(t.controller, "busy", false, 30000);
        tryCompare(t.list, "count", 6);
        compare(names(t), "All tracks|Artists|Albums|Held Playlist|Some");
        compare(t.notice.visible, false);
        compare(t.chips.visible, false);
        compare(t.page.myTagsColumnShown, false);
        compare(details(t, 0).visible, false);
    }

    // ---- The column ----

    function underItsHeader(t, when) {
        const head = findChild(t.page, "headerCell_myTags");
        const cell = findChild(t.list.itemAtIndex(0), "rowCell_myTags");
        verify(waitForPolish(t.page.Window.window), "laid out");
        waitForRendering(t.page);
        verify(head.visible && cell.visible, when);
        compare(Math.round(cell.mapToItem(t.page, 0, 0).x), Math.round(head.mapToItem(t.page, 0, 0).x), when);
    }
    function test_theColumnIsUnderItsHeaderWhileCuesAreRead() {
        realAppSettings.showMyTags = true;
        const t = makePage("read", 6, true);
        t.page.playlistSidebarOpen = false;
        tryCompare(t.page, "browseTier", 2);
        tryCompare(findChild(t.page, "cuesPendingNote"), "visible", true);
        underItsHeader(t, "while the cues are read");
        browseFixture.releaseCues();
        tryCompare(t.controller, "cuesPending", false, 30000);
        underItsHeader(t, "with the cues in");
    }

    function test_theColumnIsAChoice() {
        const t = makePage("read");
        t.page.playlistSidebarOpen = false;
        const head = findChild(t.page, "headerCell_myTags");
        verify(waitForPolish(t.page.Window.window), "laid out");
        tryCompare(t.page, "browseTier", 2);
        const cell = findChild(t.list.itemAtIndex(0), "rowCell_myTags");
        compare(head.visible, false, "off by default");
        compare(cell.visible, false);
        const width = t.page.fullTierWidth;
        realAppSettings.showMyTags = true;
        waitForRendering(t.page);
        compare(head.visible, true);
        compare(cell.visible, true);
        compare(cell.text, "Zulu, Alpha");
        compare(findChild(t.list.itemAtIndex(5), "rowCell_myTags").text, "");
        compare(Math.round(cell.mapToItem(t.page, 0, 0).x), Math.round(head.mapToItem(t.page, 0, 0).x),
                "under its header");
        compare(t.page.fullTierWidth, width + t.page.myTagsColumnWidth + t.page.trackColumnSpacing);
    }
}
