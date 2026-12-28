// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Browse with the real controllers on a copy of the anonymized fixture:
// the track list and the playlist sidebar still scroll with the wheel and
// with a touchpad swipe after the playlist edits done with the pointer
// (#398).
TestCase {
    id: testCase
    name: "BrowseScrollAfterEdits"
    width: 1000
    height: 560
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
        id: stackComponent
        StackView {
            width: 1000
            height: 560
            initialItem: Item {}
        }
    }
    Component {
        id: browseComponent
        ScanPage { stickLabel: "TESTSTICK" }
    }

    // tests/qml/ -> tests/fixtures/anonymized_library (see tst_JunkCuePage).
    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    function cleanup() {
        EditSessionRegistry.discardAll();
    }

    // Browse on a fresh copy of the fixture, read, showing the playlist with
    // the most tracks. `twinsApart`: the fixture's rekordbox has two
    // top-level playlists called "Playlist", so an order of the top level
    // is refused when it is dropped (#384); the second is given a title of
    // its own first, and a top-level drag is staged and saved.
    function browse(twinsApart) {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        if (twinsApart) {
            verify(stickFixture.tellRekordboxTwinsApart(stick) > 0, "the rekordbox twins get titles of their own");
        }
        const pioneer = stick + "/PIONEER";
        const stack = createTemporaryObject(stackComponent, testCase);
        const page = stack.push(browseComponent, {rekordboxPath: pioneer, enginePath: stick + "/Engine Library",
                                                  playbackController: realPlayback,
                                                  appSettingsController: realAppSettings});
        tryCompare(stack, "busy", false);
        const scan = findChild(page, "scanController");
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 120000, "the stick is read");
        // Playlists whose name no other playlist has in any library: an
        // edit of a name two playlists share is refused.
        const counts = {};
        for (const library of ["rekordbox", "engine"]) {
            const seen = {};
            for (const n of stickFixture.playlistsIn(stick, library)) {
                seen[n] = (seen[n] ?? 0) + 1;
            }
            for (const n in seen) {
                counts[n] = Math.max(counts[n] ?? 0, seen[n]);
            }
        }
        const names = scan.playlistNames.filter(n => (counts[n] ?? 0) <= 1
                                                && scan.playlistNames.indexOf(n) === scan.playlistNames.lastIndexOf(n));
        names.sort((a, b) => (scan.playlistTrackCounts[b] ?? 0) - (scan.playlistTrackCounts[a] ?? 0));
        const playlist = names[0];
        page.selectPlaylist(scan.playlistNames.indexOf(playlist) + 1, playlist, false);
        const list = findChild(page, "trackListView");
        const sidebar = findChild(page, "playlistList");
        tryVerify(() => list.count > 20, 30000, "the playlist's tracks are listed");
        waitForRendering(page);
        return {stick: stick, pioneer: pioneer, stack: stack, page: page, scan: scan, list: list,
                sidebar: sidebar, playlist: playlist, names: names, card: findChild(page, "trackDragItem"),
                session: EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer))};
    }

    // A wheel turn (mouse: angleDelta) or a touchpad swipe (pixelDelta, with
    // its phases) over the middle of `view` moves it, down when it can,
    // else up.
    function scrollsWith(view, kind, what, attempts) {
        verify(view.contentHeight > view.height, what + " has more rows than fit");
        waitForRendering(view);
        for (let left = (attempts ?? 1) - 1; left > 0; --left) {
            if (turnMoves(view, kind)) {
                return;
            }
        }
        if (turnMoves(view, kind, true)) {
            return;
        }
        // Red. Say what the view and the drag card were doing, then turn
        // once more only to tell one lost event from a view that stays
        // stuck: the test stays red either way.
        const card = findChild(view.Window.contentItem, "trackDragItem");
        const state = "contentY " + view.contentY + " of " + (view.contentHeight - view.height) + ", interactive "
                + view.interactive + ", moving " + view.moving + ", rowHeld " + view.rowHeld + ", drag card "
                + (card ? "visible " + card.visible + ", Drag.active " + card.Drag.active : "not found");
        const again = turnMoves(view, kind, true);
        fail(what + " scrolls with the " + kind + " (" + state + "; a second turn moved it: " + (again ? "yes" : "no")
             + ")");
    }
    // One turn or swipe: whether it moved the view (given 3 s with
    // `waitLonger`, else 1 s).
    function turnMoves(view, kind, waitLonger) {
        const before = view.contentY;
        const down = !view.atYEnd;
        const x = view.width / 2;
        const y = view.height / 2;
        if (kind === "wheel") {
            mouseMove(view, x, y);
            mouseWheel(view, x, y, 0, down ? -240 : 240);
        } else {
            stickFixture.touchpadWheel(view, x, y, 0, 0, 1);
            for (let i = 0; i < 6; ++i) {
                stickFixture.touchpadWheel(view, x, y, 0, down ? -30 : 30, 2);
                // The list flicks by the speed of the swipe, timed by the clock. Windows' clock ticks
                // every 15 ms, so 10 ms steps read as no speed there; elsewhere 40 ms steps are too
                // slow to flick at all.
                wait(Qt.platform.os === "windows" ? 40 : 10);
            }
            stickFixture.touchpadWheel(view, x, y, 0, 0, 3);
        }
        const moved = () => Math.abs(view.contentY - before) > 10;
        for (let waited = 0; !moved() && waited < (waitLonger ? 3000 : 1000); waited += 50) {
            wait(50);
        }
        // Let any flick run out.
        tryVerify(() => !view.moving, 5000);
        return moved();
    }
    // The playlist summary that opens beside the row the pointer rested on (a drop, a click) can lie over
    // the middle of the track list, and a wheel turn over it is the popup's, not the list's: where hover
    // timing lets it open before the turn (macOS under Fluent), it is closed first, as a pointer leaving
    // the sidebar does.
    function settleSummary(t) {
        if (typeof t.sidebar.closeSummary === "function") {
            t.sidebar.closeSummary();
        }
        const popup = t.sidebar.summaryPopup;
        if (popup) {
            tryVerify(() => !popup.visible, 3000, "the playlist summary is closed");
        }
    }
    function bothScroll(t, after, attempts) {
        for (const kind of ["wheel", "touchpad"]) {
            settleSummary(t);
            scrollsWith(t.list, kind, "the track list, " + after + ",", attempts);
            settleSummary(t);
            scrollsWith(t.sidebar, kind, "the sidebar, " + after + ",", attempts);
        }
    }

    function trackRow(t, index) {
        t.list.positionViewAtIndex(index, ListView.Contain);
        tryVerify(() => {
            const item = t.list.itemAtIndex(index);
            return item !== null && item !== undefined && item.width > 0 && item.height > 0;
        }, 5000, "the track list has a laid out row " + index);
        waitForRendering(t.list);
        return t.list.itemAtIndex(index);
    }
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
    // The sidebar's row for `name`, scrolled into sight.
    function playlistRow(t, name) {
        tryVerify(() => {
            const item = findPlaylistRow(t, name);
            return item !== null && item.width > 0 && item.height > 0;
        }, 5000, "a laid out sidebar row for " + name);
        const row = findPlaylistRow(t, name);
        const top = row.mapToItem(t.sidebar, 0, 0).y;
        if (top < 0 || top + row.height > t.sidebar.height) {
            t.sidebar.contentY = Math.max(t.sidebar.originY, Math.min(t.sidebar.contentY + top - t.sidebar.height / 2,
                t.sidebar.originY + t.sidebar.contentHeight - t.sidebar.height));
            waitForRendering(t.sidebar);
        }
        return findPlaylistRow(t, name);
    }
    function grabPoint(row) {
        return Qt.point(Theme.iconSizeNormal + 3 * Theme.rowSpacing, row.height / 2);
    }
    function edited(t) {
        tryCompare(t.page.playlistEditController, "busy", false, 60000);
        const message = findChild(t.page, "playlistEditMessage");
        verify(!message.opened, "no edit refused: " + message.headline);
    }

    // A real drag of track row `from` to the line above row `to`, held there
    // until the gap opens, let go, and the card's Move chosen.
    function moveTrackByDrag(t, from, to) {
        const row = trackRow(t, from);
        const start = grabPoint(row);
        mousePress(row, start.x, start.y, Qt.LeftButton);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(row, start.x - 6 * i, start.y + 2 * i, 0, Qt.LeftButton);
        }
        const line = t.list.itemAtIndex(to);
        verify(line !== null);
        const at = line.mapToItem(row, grabPoint(line).x, 0);
        for (let i = 1; i <= 3; ++i) {
            mouseMove(row, at.x - 40 * (3 - i), at.y + 1, 0, Qt.LeftButton);
        }
        mouseMove(row, at.x, at.y + 1, 0, Qt.LeftButton);
        const gap = findChild(t.page, "playlistDropGap");
        tryVerify(() => gap.gapIndex >= 0, 3000, "the gap opens");
        mouseRelease(row, at.x, at.y + 1, Qt.LeftButton);
        tryCompare(t.card, "visible", false, 3000);
        edited(t);
    }

    // The card's button, clicked once the card is laid out where it stays.
    function clickDropChoice(t, name) {
        const button = findChild(t.card, name);
        verify(waitForPolish(findChild(t.card, "dropChoices")), "the card's buttons are laid out");
        tryVerify(() => button.visible && button.width > 0, 3000, name + " is offered");
        waitForRendering(t.card);
        let clicked = false;
        const onClicked = () => { clicked = true; };
        button.clicked.connect(onClicked);
        mouseClick(button);
        button.clicked.disconnect(onClicked);
        verify(clicked, name + " took the click");
    }

    // A real drag of track row `from` onto the middle of the sidebar row
    // of `playlist`, let go there: the card asks what to do.
    function dropTrackOnPlaylist(t, from, playlist) {
        const row = trackRow(t, from);
        verify(row.playlistNames.indexOf(playlist) < 0, "the track is not in " + playlist + " yet");
        const target = playlistRow(t, playlist);
        verify(target.acceptsTrackDrop, playlist + " takes the track");
        const start = grabPoint(row);
        mousePress(row, start.x, start.y, Qt.LeftButton);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(row, start.x - 6 * i, start.y + 2 * i, 0, Qt.LeftButton);
        }
        const p = target.mapToItem(row, target.width / 2, target.height / 2);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(row, p.x + (4 - i) * 12, p.y + (4 - i) * 6, 0, Qt.LeftButton);
        }
        mouseMove(row, p.x + 1, p.y, 0, Qt.LeftButton);
        mouseRelease(row, p.x + 1, p.y, Qt.LeftButton);
        tryCompare(t.card, "confirming", true, 3000);
    }

    // ...and the card's Add, and "add anyway" when the page asks (the
    // fixture's track is in OneLibrary alone).
    function addTrackByDrag(t, from, playlist) {
        const before = t.session.pendingCount;
        dropTrackOnPlaylist(t, from, playlist);
        clickDropChoice(t, "dropAddButton");
        tryCompare(t.card, "visible", false, 3000);
        // Staged, or asked about once the lookup is done (a style's
        // dialog opens with a transition: by `visible`, not `opened`).
        const ask = findChild(t.page, "missingLibrariesDialog");
        tryVerify(() => ask.visible || t.session.pendingCount > before, 60000, "the add is staged or asked about");
        if (ask.visible) {
            tryCompare(ask, "opened", true);
            const button = findChild(ask, "addAnywayButton");
            waitForRendering(button);
            mouseClick(button);
            tryCompare(ask, "visible", false);
        }
        edited(t);
    }

    // Right click on track row `index`, and "Remove from" in its menu.
    function removeTrackByMenu(t, index) {
        const row = trackRow(t, index);
        const start = grabPoint(row);
        mouseClick(row, start.x, start.y, Qt.RightButton);
        const menu = findChild(t.page, "trackMenu");
        tryCompare(menu, "opened", true);
        const item = findChild(menu, "removeFromPlaylistItem");
        verify(item.visible && item.enabled);
        waitForRendering(item);
        mouseClick(item);
        tryCompare(menu, "visible", false);
        edited(t);
    }

    // A real drag of sidebar row `name` to the line above row `before`;
    // `refused`: the drop is refused, and that is not checked here.
    function movePlaylistByDrag(t, name, before, refused) {
        const row = playlistRow(t, name);
        const target = playlistRow(t, before);
        mousePress(row, row.width / 2, row.height / 2, Qt.LeftButton);
        mouseMove(row, row.width / 2 + 2, row.height / 2 + 14, 20, Qt.LeftButton);
        mouseMove(row, row.width / 2 + 4, row.height / 2 + 20, 20, Qt.LeftButton);
        const p = target.mapToItem(row, target.width / 2, 3);
        mouseMove(row, p.x, p.y - 4, 20, Qt.LeftButton);
        mouseMove(row, p.x, p.y, 20, Qt.LeftButton);
        mouseRelease(row, p.x, p.y, Qt.LeftButton);
        if (refused) {
            tryCompare(t.page.playlistEditController, "busy", false, 60000);
        } else {
            edited(t);
        }
    }

    function saveAndWait(t) {
        let summary = null;
        const done = (result) => { summary = result; };
        t.session.saveFinished.connect(done);
        t.session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        t.session.saveFinished.disconnect(done);
        return summary;
    }

    // Each edit is staged (one more change waits for Save), and both
    // lists scroll after it.
    function test_theListsScrollAfterEachEdit() {
        const t = browse(true);
        bothScroll(t, "at first");
        let pending = t.session.pendingCount;
        const staged = (what) => {
            tryVerify(() => t.session.pendingCount > pending, 10000, what + " is staged");
            pending = t.session.pendingCount;
        };
        moveTrackByDrag(t, 1, 4);
        staged("the move");
        bothScroll(t, "after a track moved by a drag");
        const other = t.names.find(n => n !== t.playlist && trackRow(t, 2).playlistNames.indexOf(n) < 0);
        addTrackByDrag(t, 2, other);
        staged("the add");
        bothScroll(t, "after a track added by a drag onto a playlist");
        removeTrackByMenu(t, 5);
        staged("the removal");
        bothScroll(t, "after a track removed");
        movePlaylistByDrag(t, t.scan.playlistNames[4], t.scan.playlistNames[1]);
        staged("the playlist move");
        bothScroll(t, "after a playlist moved");
        const summary = saveAndWait(t);
        compare(summary.error, "", JSON.stringify(summary));
        // The playlist drag stays within the top level, so it is that
        // level's new order (#384), saved with the other three edits:
        // nothing skipped, so no summary waits for OK over the list.
        compare(summary.skipped, 0, JSON.stringify(summary));
        // The stick is read again after the save: scrolled while the rows
        // are put back, the list starts at the top again.
        tryVerify(() => !t.scan.busy, 120000, "the stick is read again");
        let count = -1;
        tryVerify(() => {
            const same = t.list.count === count;
            count = t.list.count;
            return same;
        }, 10000, "the rows are back");
        // The save's card is let go first (the pointer resting on it holds
        // it): this is about the list.
        const toast = toastHost;
        mouseMove(t.page, 2, 2);
        tryCompare(toast.cardItem, "visible", false, 15000);
        waitForRendering(t.page);
        // Right after a save that read the stick again, the first wheel turn
        // over the track list was now and then not taken under the desktop
        // and Breeze styles on a loaded machine (the next one was); not what
        // this is about, which is a list that stays stuck: a second turn may
        // do it.
        bothScroll(t, "after Save", 2);
    }

    // A playlist drag within the top level of the fixture as it is: its
    // rekordbox has two playlists called "Playlist" there, so the new
    // order could never be saved, and the drop is refused at once (#384).
    // The refusal says which library and what next, nothing is staged, and
    // once it is let go with OK both lists still scroll.
    function test_theListsScrollAfterARefusedPlaylistDrop() {
        const t = browse(false);
        bothScroll(t, "at first");
        const pending = t.session.pendingCount;
        movePlaylistByDrag(t, t.scan.playlistNames[4], t.scan.playlistNames[1], true);
        const message = findChild(t.page, "playlistEditMessage");
        tryCompare(message, "opened", true, 10000, "the refusal is said");
        compare(message.headline, "Not moved: two playlists at the top level are both called \"Playlist\" in "
                + "rekordbox, so Seabass cannot tell them apart to write the new order. Rename one of them in "
                + "rekordbox, then drag again.");
        compare(t.session.pendingCount, pending, "nothing is staged");
        const ok = findChild(message, "acceptButton");
        waitForRendering(ok);
        mouseClick(ok);
        tryCompare(message, "visible", false, 5000);
        bothScroll(t, "after a refused playlist drop");
    }

    // A track let go on a playlist, and the card that asks put away with a
    // press on another playlist's row (trackDropDismissArea takes the
    // press, the row's DragHandler only sees it go by): the sidebar still
    // scrolls, and so does the track list (#398).
    function test_theSidebarScrollsAfterTheDropCardIsPressedAway() {
        const t = browse();
        bothScroll(t, "at first");
        const free = t.names.filter(n => n !== t.playlist && trackRow(t, 2).playlistNames.indexOf(n) < 0);
        verify(free.length >= 1);
        dropTrackOnPlaylist(t, 2, free[0]);
        // Beside the card, which lies over the rows next to the one dropped
        // on: a press on the card is no press elsewhere.
        verify(waitForPolish(t.page.Window.window), "the card is laid out");
        const middleIn = (row, item) => row.mapToItem(item, row.width / 2, row.height / 2);
        const elsewhere = t.scan.playlistNames.filter(n => n !== free[0]).map(n => findPlaylistRow(t, n))
            .find(row => row !== null && t.sidebar.contains(middleIn(row, t.sidebar))
                  && !t.card.contains(middleIn(row, t.card)));
        verify(elsewhere !== undefined, "a playlist's row in sight beside the card");
        mouseClick(elsewhere, elsewhere.width / 2, elsewhere.height / 2, Qt.LeftButton);
        tryCompare(t.card, "visible", false, 3000);
        compare(t.session.pendingCount, 0, "pressed away: nothing staged");
        bothScroll(t, "after the drop card was pressed away");
    }

    // The pointer brought to rest on a sidebar row, as a hand does it: more
    // than one move.
    function pointAt(row) {
        mouseMove(row, 30, row.height / 2);
        mouseMove(row, row.width / 2, row.height / 2);
    }
    // Longer than a summary takes to open.
    function waitOutSummaryDelay(t) {
        wait(t.sidebar.summaryDelay + 600);
    }
    function summaryOpen(t) {
        return t.sidebar.summaryPopup !== null && t.sidebar.summaryPopup.visible;
    }

    // Shift at the drop adds with no card, and the pointer stays on the row
    // it let go on: nobody asked for that row's summary.
    function test_aDropOpensNoSummaryUnderAStillPointer() {
        const t = browse(false);
        const free = t.names.filter(n => n !== t.playlist && trackRow(t, 2).playlistNames.indexOf(n) < 0);
        const row = trackRow(t, 2);
        const target = playlistRow(t, free[0]);
        const start = grabPoint(row);
        mousePress(row, start.x, start.y, Qt.LeftButton);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(row, start.x - 6 * i, start.y + 2 * i, 0, Qt.LeftButton);
        }
        const p = target.mapToItem(row, target.width / 2, target.height / 2);
        // The same spot in the sidebar: its rows are made anew after the drop.
        const rest = target.mapToItem(t.sidebar, target.width / 2, target.height / 2);
        for (let i = 1; i <= 4; ++i) {
            mouseMove(row, p.x + (4 - i) * 12, p.y + (4 - i) * 6, 0, Qt.LeftButton);
        }
        // Offscreen knows no held keys: the release the app makes with Shift.
        verify(t.card.release(Qt.ShiftModifier), "the playlist took the drop");
        mouseRelease(row, p.x, p.y, Qt.LeftButton);
        compare(t.card.confirming, false, "Shift adds without asking");
        // The fixture's track is in OneLibrary alone, so the page asks.
        // Answered without the pointer, as Enter would.
        const ask = findChild(t.page, "missingLibrariesDialog");
        tryCompare(ask, "opened", true, 60000);
        findChild(ask, "addAnywayButton").clicked();
        tryCompare(ask, "visible", false);
        edited(t);
        waitOutSummaryDelay(t);
        verify(!summaryOpen(t), "no summary opens under the pointer the drop left there");
        mouseMove(t.sidebar, rest.x - 40, rest.y);
        mouseMove(t.sidebar, rest.x - 60, rest.y);
        waitOutSummaryDelay(t);
        verify(summaryOpen(t), "the summary opens once the pointer has moved");
    }

    // A wheel turn in the sidebar moves another row under a still pointer:
    // its summary waits for the pointer to move.
    function test_aSidebarScrollOpensNoSummaryUntilThePointerMoves() {
        const t = browse(false);
        verify(t.sidebar.contentHeight > t.sidebar.height + 200, "the sidebar scrolls");
        const x = t.sidebar.width / 2;
        const y = t.sidebar.height / 2;
        mouseMove(t.sidebar, 30, y);
        mouseMove(t.sidebar, x, y);
        const before = t.sidebar.contentY;
        mouseWheel(t.sidebar, x, y, 0, t.sidebar.atYEnd ? 240 : -240);
        tryVerify(() => Math.abs(t.sidebar.contentY - before) > 10 && !t.sidebar.moving, 5000, "the sidebar scrolls");
        waitOutSummaryDelay(t);
        verify(!summaryOpen(t), "no summary for a row that came under the pointer by itself");
        mouseMove(t.sidebar, x - 40, y);
        mouseMove(t.sidebar, x - 60, y);
        tryVerify(() => summaryOpen(t), 5000, "the summary opens once the pointer has moved");
    }
}
