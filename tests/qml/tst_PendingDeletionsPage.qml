// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "TabWalk.js" as TabWalk

// Free Up Space' old backups, on a real stick copy with real
// records: the page lists the automatic backups nothing in Seabass can
// restore from, never one Undo still needs or one the user made, and its
// prune deletes exactly those.
TestCase {
    id: testCase
    name: "PendingDeletionsPage"
    width: 1000
    height: 800
    visible: true
    when: windowShown

    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    Component {
        id: pageComponent
        PendingDeletionsPage {
            width: 980
            height: 760
            stickLabel: "TESTSTICK"
        }
    }

    // Three automatic records and one of the user's, with an interrupted
    // save's note naming the newest automatic one: two are stale.
    function plantedStick() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const planted = backupFixture.plantRecords(stick, 3, 1);
        compare(planted.automatic.length, 3);
        compare(planted.user.length, 1);
        verify(backupFixture.noteInProgress(stick, [planted.automatic[0]]), "the note is written");
        return {stick: stick, planted: planted};
    }

    function makePage(stick) {
        const page = createTemporaryObject(pageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        verify(page !== null, "the page must instantiate");
        return page;
    }

    function listedIds(list) {
        const ids = [];
        for (const entry of list.model) {
            ids.push(entry.id);
        }
        return ids;
    }

    function test_a_listsOnlyWhatUndoCannotUse() {
        const s = plantedStick();
        const page = makePage(s.stick);
        const list = findChild(page, "staleBackupsList");
        tryCompare(list, "count", 2, 10000);
        compare(findChild(page, "staleBackupCountLabel").text,
                "2 backups from earlier saves are no longer needed");
        const ids = listedIds(list);
        verify(ids.indexOf(s.planted.automatic[1]) >= 0, "the middle automatic one is listed");
        verify(ids.indexOf(s.planted.automatic[2]) >= 0, "the oldest automatic one is listed");
        verify(ids.indexOf(s.planted.automatic[0]) < 0, "the one the interrupted save names is not");
        verify(ids.indexOf(s.planted.user[0]) < 0, "the user's own backup is not");
        verify(!findChild(page, "staleBackupsEmptyState").visible);
        tryVerify(() => findChild(page, "pruneBackupsButton").enabled, 10000);
    }

    function test_b_pruneDeletesExactlyTheStaleOnes() {
        const s = plantedStick();
        const page = makePage(s.stick);
        const list = findChild(page, "staleBackupsList");
        tryCompare(list, "count", 2, 10000);
        const button = findChild(page, "pruneBackupsButton");
        tryVerify(() => button.enabled, 10000);

        mouseClick(button);
        const confirm = findChild(page, "confirmPruneBackupsDialog");
        tryVerify(() => confirm.opened, 5000, "the prune asks first");
        confirm.accept();

        const toast = findChild(page, "prunedToast");
        tryVerify(() => toast.showing, 30000, "a whole prune is said in the toast");
        compare(findChild(toast, "confirmationToastLabel").text, "2 backups deleted");
        verify(!findChild(page, "summaryDialog").opened, "and no summary dialog opens");

        verify(!backupFixture.recordExists(s.stick, s.planted.automatic[1]), "the middle one is gone");
        verify(!backupFixture.recordExists(s.stick, s.planted.automatic[2]), "the oldest one is gone");
        verify(backupFixture.recordExists(s.stick, s.planted.automatic[0]), "the noted one is still there");
        verify(backupFixture.recordExists(s.stick, s.planted.user[0]), "the user's is still there");

        tryCompare(list, "count", 0, 10000);
        tryVerify(() => findChild(page, "staleBackupsEmptyState").visible, 10000);
        verify(!button.enabled);
    }

    // The list is the stick's: a file orphaned by a rekordbox cleanup and
    // one by an Engine cleanup are both listed, each saying which, with
    // no format to choose on the page.
    function test_d_listsFilesOrphanedByEitherCleanup() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        verify(backupFixture.orphanFile(stick, "rekordbox", "Contents/orphan-rb.mp3", "Left Behind", "RB"));
        verify(backupFixture.orphanFile(stick, "engine", "Music/orphan-engine.mp3", "Left Behind Too", "EN"));
        const page = makePage(stick);
        const list = findChild(page, "pendingListView");
        tryCompare(list, "count", 2, 10000);
        const seen = [];
        for (let r = 0; r < list.count; ++r) {
            const row = list.itemAtIndex(r);
            verify(row !== null, "row " + r + " is built");
            seen.push(findChild(row, "orphanedByLabel").text);
        }
        seen.sort();
        compare(seen, ["Engine cleanup", "rekordbox cleanup"]);
    }

    function test_c_nothingStaleNothingToPrune() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const page = makePage(stick);
        const list = findChild(page, "staleBackupsList");
        tryVerify(() => findChild(page, "staleBackupsEmptyState").visible, 10000);
        compare(list.count, 0);
        verify(!findChild(page, "pruneBackupsButton").enabled);
        compare(findChild(page, "staleBackupCountLabel").text,
                "0 backups from earlier saves are no longer needed");
    }

    // Only what the page reads, for a long list of rows to tab through.
    Component {
        id: fakeControllerComponent
        QtObject {
            property bool busy: false
            property bool writing: false
            property bool writeCancellable: false
            property bool listingStaleBackups: false
            property bool pruningBackups: false
            property int scanCurrent: 0
            property int scanTotal: 0
            property int pendingDeletionsIncludedCount: 0
            property int staleBackupCount: 0
            property string includedPendingBytesHuman: "0 B"
            property string totalPendingBytesHuman: "0 B"
            property string staleBackupBytesHuman: "0 B"
            property string errorMessage: ""
            property string statusMessage: ""
            property var pendingDeletions: ListModel {}
            property var staleBackups: ListModel {}
            signal lockRefused(var holder)
            signal pendingDeletionsWriteFinished(var summary)
            signal staleBackupsPruneFinished(var summary)
            function loadPendingDeletionsOnly(format, path) {}
            function setPendingDeletionIncluded(i, s) {}
            function setAllPendingDeletionIncluded(s) {}
            function deleteSelectedPendingFiles() {}
            function pruneStaleBackups() {}
            function cancelWrite() {}
        }
    }

    // Tab and Shift+Tab reach every row of a list longer than the page,
    // in order, with the focused control checked after every key press
    // and fully in view, and at either end the focus leaves the list
    // (#268).
    function test_tabWalksEveryRowOfALongList() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 60; ++i) {
            fake.pendingDeletions.append({title: "Track " + i, artist: "An artist",
                                          filePath: "/nowhere/" + i + ".mp3", sizeHuman: "1 MB",
                                          included: false, format: "engine"});
        }
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controllerForTesting: fake,
                                            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER",
                                            enginePath: "/nonexistent/TESTSTICK/Engine Library"});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "pendingListView");
        verify(list !== null);
        tryVerify(() => list.count === 60 && list.contentHeight > list.height + 1, 5000, "a long list");
        tryVerify(() => list.itemAtIndex(0) !== null, 2000, "the first row is made");
        const expected = [];
        for (let i = 0; i < 60; ++i) {
            expected.push({row: i, name: "includeTick"});
        }
        TabWalk.walkSequence(testCase, list, expected, 1);
        TabWalk.tabOut(testCase, list, 1, "Tab after the last row leaves the list");
        TabWalk.walkSequence(testCase, list, expected.slice().reverse(), -1);
        TabWalk.tabOut(testCase, list, -1, "Shift+Tab before the first row leaves the list");
        page.destroy();
        wait(0);
    }

    // Coming in from outside: Tab from the control above the list lands
    // on the first row and Shift+Tab from the control below the list on
    // the last, wherever the list is scrolled to (#268).
    function test_tabEntersTheListFromOutsideAtEitherEnd() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 60; ++i) {
            fake.pendingDeletions.append({title: "Track " + i, artist: "An artist",
                                          filePath: "/nowhere/" + i + ".mp3", sizeHuman: "1 MB",
                                          included: false, format: "engine"});
        }
        fake.staleBackupCount = 1;
        fake.pendingDeletionsIncludedCount = 1;
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controllerForTesting: fake,
                                            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER",
                                            enginePath: "/nonexistent/TESTSTICK/Engine Library"});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "pendingListView");
        verify(list !== null);
        tryVerify(() => list.count === 60 && list.contentHeight > list.height + 1, 5000, "a long list");
        tryVerify(() => list.itemAtIndex(0) !== null, 2000, "the first row is made");
        const above = TabWalk.findButton(page, "Delete Selected Files");
        verify(above !== null && above.visible && above.enabled, "the control above the list");
        const below = findChild(page, "pruneBackupsButton");
        verify(below !== null && below.visible && below.enabled, "the control below the list");
        const firstBox = () => findChild(list.itemAtIndex(0), "includeTick");
        const lastBox = () => findChild(list.itemAtIndex(59), "includeTick");

        list.positionViewAtBeginning();
        tryVerify(() => list.atYBeginning, 2000, "the list at the top");
        TabWalk.enterFromAbove(testCase, list, above, () => firstBox());
        TabWalk.enterFromBelow(testCase, list, below, () => lastBox());

        list.positionViewAtIndex(list.count - 1, ListView.End);
        tryVerify(() => list.contentY > 0, 2000, "the list scrolled to the end");
        TabWalk.enterFromAbove(testCase, list, above, () => firstBox());
        TabWalk.enterFromBelow(testCase, list, below, () => lastBox());

        page.destroy();
        wait(0);
    }

    // #387: while a clean-up saves in the background the page's Back and Home
    // stay usable (they were greyed until the save ended), and a real click
    // on Back goes back.
    Component {
        id: stackComponent
        StackView { width: 1000; height: 800 }
    }
    function test_z_backStaysUsableDuringABackgroundCleanUp() {
        const s = plantedStick();
        const view = createTemporaryObject(stackComponent, testCase);
        view.push(pageComponent, {rekordboxPath: s.stick + "/PIONEER", enginePath: s.stick + "/Engine Library"},
                  StackView.Immediate);
        const page = view.push(pageComponent, {rekordboxPath: s.stick + "/PIONEER", enginePath: s.stick + "/Engine Library"},
                               StackView.Immediate);
        waitForRendering(page);
        const back = findChild(page, "backButton");
        verify(back !== null);
        tryCompare(back, "enabled", true, 5000, "nothing running: usable");
        verify(stickFixture.holdBackgroundSave(s.stick), "the clean-up is saving in the background");
        // Let go whatever happens: a held save left running would hold the rest of the file.
        try {
            wait(100);
            verify(back.enabled, "Back is usable while it saves");
            compare(view.depth, 2);
            mouseClick(back);
            tryCompare(view, "depth", 1, 5000, "a real click on Back went back");
        } finally {
            stickFixture.releaseBackgroundSave(s.stick);
        }
    }

    // Back is freed only by a clean-up saving on the page's OWN stick: another
    // stick's does not free it, and a page that is itself writing keeps it
    // shut. Stick B's page is writing (a held save of its own); stick A is the
    // one cleaning up. Space and Enter on Back do nothing.
    function test_z_anotherSticksCleanUpDoesNotFreeBack() {
        const a = plantedStick();
        const b = plantedStick();
        const view = createTemporaryObject(stackComponent, testCase);
        view.push(pageComponent, {rekordboxPath: b.stick + "/PIONEER", enginePath: b.stick + "/Engine Library"},
                  StackView.Immediate);
        const page = view.push(pageComponent, {rekordboxPath: b.stick + "/PIONEER", enginePath: b.stick + "/Engine Library"},
                               StackView.Immediate);
        waitForRendering(page);
        const back = findChild(page, "backButton");
        verify(back !== null);
        try {
            verify(stickFixture.holdBackgroundSave(b.stick, false), "stick B is writing on its own");
            verify(stickFixture.holdBackgroundSave(a.stick), "stick A is cleaning up");
            wait(100);
            verify(!back.enabled, "A's clean-up does not free B's page");
            back.forceActiveFocus();
            keyClick(Qt.Key_Space);
            keyClick(Qt.Key_Return);
            wait(100);
            compare(view.depth, 2, "Space and Enter did nothing");
        } finally {
            stickFixture.releaseAllBackgroundSaves();
        }
    }
}
