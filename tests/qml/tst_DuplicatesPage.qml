// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "TabWalk.js" as TabWalk
import "NarrowWindow.js" as NarrowWindow

// Match Duplicate Cues' header, at the widths a real window actually gets.
//
// The row under the breadcrumb carries the group count, what could be
// freed, the audio-comparison note, the staged count and the two buttons.
// It was a RowLayout of labels at their natural width, so once the text
// grew past the window the row simply ran off the right edge, and the
// first thing to go was the button the page is for: "Stage All Fixable"
// was clipped in a window of ordinary size. tst_CleanupPage measures the
// same failure on Clean Up's filter row; this is the same measurement here.
TestCase {
    id: testCase
    name: "DuplicatesPage"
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
        toastHost.anchors.fill = testCase;
    }

    // Bound as Main.qml binds the app's one player: nothing is read
    // from a library while it is being written (see tst_CleanupPage).
    PlaybackController {
        id: realPlayback
        writePlaces: EditSessionRegistry.writePlaces
    }
    AppSettingsController { id: realAppSettings }

    // A copy of the small synthetic Engine library with one track filed
    // twice, so the scan finds a group and the row shows the labels that
    // only appear then. A copy, because opening the page opens an edit
    // session that writes beside the library (see ArtworkFixture).
    readonly property string fixtureEngineRoot: {
        const url = Qt.resolvedUrl("../fixtures/duplicate_engine_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }
    property string engineCopy: ""

    Component {
        id: pageComponent
        DuplicatesPage {
            stickLabel: "TESTSTICK"
            rekordboxPath: ""
            enginePath: testCase.engineCopy
            playbackController: realPlayback
            appSettingsController: realAppSettings
        }
    }

    // The two audio files the fixture's rows name, written beside the
    // library copy: "../folderA/Duplicate Song.mp3" and folderB's. The
    // copies' audio is lined up before any cue crosses between them, and
    // two files with the same bytes line up with no decoding at all; a
    // copy with no file, or with other bytes that do not decode, cannot be
    // lined up, and the group is then not fixable.
    function writeAudio(library, contentA, contentB) {
        const stick = library.substring(0, library.lastIndexOf("/"));
        verify(stickFixture.makeDirectory(stick + "/folderA") && stickFixture.makeDirectory(stick + "/folderB"));
        verify(stickFixture.writeText(stick + "/folderA/Duplicate Song.mp3", contentA));
        verify(stickFixture.writeText(stick + "/folderB/Duplicate Song.mp3", contentB));
        return library;
    }

    function initTestCase() {
        testCase.engineCopy = artworkFixture.libraryCopy(testCase.fixtureEngineRoot);
        verify(testCase.engineCopy.length > 0, "the fixture copy must be made");
        writeAudio(testCase.engineCopy, "the same bytes", "the same bytes");
    }

    function findWhere(item, predicate) {
        if (predicate(item)) {
            return item;
        }
        const kids = item.children ? item.children : [];
        for (let i = 0; i < kids.length; ++i) {
            const found = findWhere(kids[i], predicate);
            if (found) {
                return found;
            }
        }
        return null;
    }

    function stageButton(page) {
        return findWhere(page.header, (item) => item.text === "Stage All Fixable" && item.clicked !== undefined);
    }

    Component { id: spyComponent; SignalSpy {} }

    function makePage(pageWidth) {
        const page = createTemporaryObject(pageComponent, testCase, {width: pageWidth, height: 660});
        verify(page, "page did not instantiate");
        // The scan runs on a worker; the row is only complete once the
        // group count says it found the duplicate.
        tryVerify(() => findWhere(page.header, (item) => item.visible && item.text !== undefined
                                  && /^1 duplicate group/.test(String(item.text))) !== null,
                  5000, "the scan never reported the fixture's duplicate group");
        waitForRendering(page);
        return page;
    }

    function saveSession(session) {
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 300000, "the save finishes");
        session.saveFinished.disconnect(done);
        return summary;
    }

    // A save that landed whole is said over the list with the countdown
    // toast, in the summary's own words, and opens no summary dialog; the
    // groups are scanned again afterwards. A real save, on a copy of its
    // own: the shared one is what the other tests scan, and a save would
    // leave it with nothing to fix.
    function test_aFinishedSaveIsSaidOverTheList() {
        const own = artworkFixture.libraryCopy(testCase.fixtureEngineRoot);
        verify(own.length > 0, "the test's own copy must be made");
        writeAudio(own, "the same bytes", "the same bytes");
        const page = createTemporaryObject(pageComponent, testCase, {width: 960, height: 660, enginePath: own});
        verify(page, "page did not instantiate");
        tryVerify(() => findWhere(page.header, (item) => item.visible && item.text !== undefined
                                  && /^1 duplicate group/.test(String(item.text))) !== null,
                  5000, "the scan never reported the fixture's duplicate group");
        waitForRendering(page);
        mouseClick(stageButton(page));
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(own));
        tryVerify(() => session.pendingCount > 0, 5000, "Stage All Fixable staged the group");
        const summary = saveSession(session);
        compare(summary.error, "", JSON.stringify(summary));
        verify(summary.written > 0, JSON.stringify(summary));

        const toast = toastHost;
        tryCompare(toast, "showing", true, 5000);
        compare(toast.title,
                summary.written + (summary.written === 1 ? " group" : " groups") + " copied");
        const dialog = findChild(page, "summaryDialog");
        verify(dialog === null || !dialog.visible, "no summary dialog over a save that landed whole");
        const controller = findChild(page, "duplicatesController");
        tryCompare(controller, "busy", false, 30000);
    }

    // The header gives the library switcher no width: it has its own.
    function test_theLibrarySwitcherHasAWidth() {
        const page = makePage(960);
        const toggle = findChild(page, "librarySourceToggle");
        verify(toggle.visible && toggle.width >= Theme.compactComboWidth, toggle.width + " wide");
        verify(toggle.mapToItem(page, toggle.width, 0).x <= page.width, "inside the page");
    }

    // The page says what it is second to: a copy is a copy, and Clean Up
    // Duplicates is the page that removes it. The button goes there.
    function test_thePageSuggestsCleanUpInstead() {
        const page = makePage(960);
        const suggestion = findChild(page, "cleanupSuggestion");
        verify(suggestion !== null && suggestion.visible, "said once there are groups");
        const spy = createTemporaryObject(spyComponent, testCase, {target: page, signalName: "cleanupRequested"});
        findChild(page, "cleanUpInsteadButton").clicked();
        tryCompare(spy, "count", 1, 2000);
        compare(spy.signalArguments[0][1], page.rekordboxPath);
    }

    function test_theActionRowStaysInsideThePage_data() {
        return [
            {tag: "960", pageWidth: 960},
            {tag: "700", pageWidth: 700},
            {tag: "520", pageWidth: 520},
            {tag: "380", pageWidth: 380},
        ];
    }

    function test_theActionRowStaysInsideThePage(row) {
        const page = makePage(row.pageWidth);
        const inner = page.width - Theme.pageMargin + 0.5;

        // The button the page is for, whole and inside the header's inset.
        const stage = stageButton(page);
        verify(stage, "the Stage All Fixable button was not found");
        verify(stage.visible);
        const left = stage.mapToItem(page, 0, 0).x;
        const right = stage.mapToItem(page, stage.width, 0).x;
        verify(right <= inner, "Stage All Fixable reaches " + right + " in a " + page.width + " page");
        verify(stage.width >= stage.implicitWidth - 0.5,
               "Stage All Fixable is squeezed to " + stage.width + " of " + stage.implicitWidth);

        // And every piece of text in the row with it, which is what a
        // reader sees run off the edge or slide under the buttons.
        const summaryRow = findWhere(page.header, (item) => item.objectName === "summaryRow");
        verify(summaryRow, "the summary row was not found");
        function check(item) {
            for (let i = 0; i < item.children.length; ++i) {
                const child = item.children[i];
                // Buttons are checked above, by their own edges; the
                // label a style draws inside one is not row text.
                if (!child.visible || child.clicked !== undefined) {
                    continue;
                }
                if (child.text !== undefined && child.width > 0) {
                    const p = child.mapToItem(page, 0, 0);
                    verify(p.x + child.width <= inner,
                           "\"" + child.text + "\" reaches " + (p.x + child.width) + " in a " + page.width + " page");
                    const clearOfButton = p.x + child.width <= left + 0.5
                        || p.y >= stage.mapToItem(page, 0, stage.height).y - 0.5;
                    verify(clearOfButton, "\"" + child.text + "\" runs under the Stage All Fixable button");
                }
                check(child);
            }
        }
        check(summaryRow);
    }

    // Copies whose audio cannot be lined up are listed, not fixable, and
    // say why: nobody knows where one copy's cues belong on the other.
    function test_copiesThatCannotBeLinedUpAreNotCopied() {
        const own = writeAudio(artworkFixture.libraryCopy(testCase.fixtureEngineRoot), "one file", "another file");
        const page = createTemporaryObject(pageComponent, testCase, {width: 960, height: 660, enginePath: own});
        verify(page, "page did not instantiate");
        tryVerify(() => findWhere(page.header, (item) => item.visible && item.text !== undefined
                                  && /^1 duplicate group/.test(String(item.text))) !== null,
                  5000, "the group is still listed");
        const badge = findWhere(page, (item) => item.objectName === "kindBadge");
        verify(badge, "the group's badge was not found");
        compare(badge.label, "Not lined up");
        // And the way out, with its cost.
        verify(badge.tooltipText.includes("Clean Up Duplicates can remove the extra copies and free their space."),
               badge.tooltipText);
        verify(badge.tooltipText.includes("the cues of a copy it removes are not carried over"), badge.tooltipText);
        const note = findWhere(page, (item) => item.objectName === "alignmentNote");
        verify(note && note.visible, "the group says which copy");
        compare(note.text, "Copy 2 could not be lined up with copy 1, so no cues are copied between them.");
        // The numbers the note uses are on the copies' cards, once the
        // group is opened.
        const group = findWhere(page, (item) => item.expanded !== undefined && item.alignmentNote !== undefined);
        verify(group, "the group was not found");
        group.expanded = true;
        waitForPolish(page);
        verify(findWhere(page, (item) => item.visible && item.statusBadgeText === "COPY 1") !== null,
               "copy 1 is not numbered on the page");
        verify(findWhere(page, (item) => item.visible && item.statusBadgeText === "COPY 2") !== null,
               "copy 2 is not numbered on the page");
        const copyButton = findWhere(page, (item) => item.text === "Copy Cues" && item.clicked !== undefined);
        verify(copyButton === null || !copyButton.visible, "nothing to copy");
    }

    // Copies that are not sample-aligned are lined up, and the page says
    // by how much: copy 2's music starts 463 samples (21 ms) later. WAV
    // files, so no MP3 lead-in comes between the decoder and the cues.
    function test_aShiftedCopyIsSaid() {
        const own = artworkFixture.libraryCopy(testCase.fixtureEngineRoot);
        verify(artworkFixture.setTrackPath(own, 1, "../folderA/Duplicate Song.wav"));
        verify(artworkFixture.setTrackPath(own, 2, "../folderB/Duplicate Song.wav"));
        const stick = own.substring(0, own.lastIndexOf("/"));
        verify(artworkFixture.writeNoiseWav(stick + "/folderA/Duplicate Song.wav", 10, 0, 5));
        verify(artworkFixture.writeNoiseWav(stick + "/folderB/Duplicate Song.wav", 10, 463, 5));
        const page = createTemporaryObject(pageComponent, testCase, {width: 960, height: 660, enginePath: own});
        verify(page, "page did not instantiate");
        tryVerify(() => findWhere(page, (item) => item.objectName === "alignmentNote" && item.visible) !== null,
                  20000, "the shift is said");
        compare(findWhere(page, (item) => item.objectName === "alignmentNote").text,
                "Copy 2 starts 21 ms later than copy 1, so cues are moved to match.");
        compare(findWhere(page, (item) => item.objectName === "kindBadge").label, "Fixable");
    }

    // Copies that line up as they are say nothing about it.
    function test_copiesThatLineUpSayNothing() {
        const page = makePage(960);
        const note = findWhere(page, (item) => item.objectName === "alignmentNote");
        verify(note !== null, "the note's label is there");
        verify(!note.visible, "and empty: " + note.text);
        compare(findWhere(page, (item) => item.objectName === "kindBadge").label, "Fixable");
    }

    // A copy whose only cue is in its first second has none to give: used
    // as the source, it would clear the other copies' cues.
    function test_aCopyWithOnlyAnEarlyCueIsNoSource() {
        const own = artworkFixture.libraryCopy(testCase.fixtureEngineRoot);
        writeAudio(own, "the same bytes", "the same bytes");
        verify(artworkFixture.setOnlyHotCue(own, 2, 173));
        const page = createTemporaryObject(pageComponent, testCase, {width: 960, height: 660, enginePath: own});
        verify(page, "page did not instantiate");
        tryVerify(() => findWhere(page.header, (item) => item.visible && item.text !== undefined
                                  && /^1 duplicate group/.test(String(item.text))) !== null,
                  5000, "the scan never reported the fixture's duplicate group");
        const group = findWhere(page, (item) => item.expanded !== undefined && item.tracks !== undefined);
        verify(group, "the group was not found");
        group.expanded = true;
        waitForPolish(page);
        const card = (id) => findWhere(page, (item) => item.actionButtonEnabled !== undefined
                                       && item.track && item.track.sourceId === id);
        verify(card("1") && card("2"), "both copies have a card");
        compare(card("2").track.cues.length, 1, "copy 2 has its early cue");
        verify(card("1").actionButtonEnabled, "copy 1 can be used");
        verify(!card("2").actionButtonEnabled, "copy 2 cannot");

        const controller = findChild(page, "duplicatesController");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(own));
        controller.copyFromTrack(0, "2");
        compare(controller.errorMessage, "This copy only has cues in the first second, so there is nothing to copy.");
        compare(session.pendingCount, 0, "nothing is staged");
        controller.copyFromTrack(0, "1");
        compare(controller.errorMessage, "");
        compare(session.pendingCount, 1, "copy 1's cues are staged");
        session.discard();
    }

    // One frame round the whole group: the header and, opened, the copies
    // below it. The frame used to be round the copies only, so an opened
    // group was a bare header floating over a box.
    function test_oneFrameRoundTheWholeGroup() {
        const page = makePage(960);
        const frame = findWhere(page, (item) => item.objectName === "groupFrame");
        verify(frame, "no group frame");
        const header = findWhere(frame, (item) => item.objectName === "groupHeader");
        const copies = findWhere(frame, (item) => item.objectName === "groupCopies");
        verify(header && copies, "the header and the copies must both sit inside the frame");
        verify(!copies.visible, "a group starts closed");
        compare(frame.height, header.height, "a closed frame is just its header");

        mouseClick(header);
        tryCompare(copies, "visible", true);
        tryVerify(() => copies.height > 0 && frame.height >= header.height + copies.height,
                  2000, "the opened frame must hold header and copies both");
        if (screenshotDir) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/DuplicatesPage-group-open.png");
        }
    }

    // #202: with the toast shown, its rectangle and the rectangle of the
    // page's message about the duplicate tracks must not intersect.
    function rectIn(item, ancestor) {
        const r = item.mapToItem(ancestor, 0, 0, item.width, item.height);
        return {x: r.x, y: r.y, width: r.width, height: r.height};
    }

    function rectsIntersect(a, b) {
        return a.x < b.x + b.width && b.x < a.x + a.width
            && a.y < b.y + b.height && b.y < a.y + a.height;
    }

    function verifyClearOf(page, toast, message, what) {
        const toastRect = rectIn(toast, page);
        const messageRect = rectIn(message, page);
        verify(!rectsIntersect(toastRect, messageRect),
               what + " is covered by the toast: toast " + JSON.stringify(toastRect)
               + " vs message " + JSON.stringify(messageRect));
    }

    function waitForGroup(page) {
        tryVerify(() => findWhere(page.header, (item) => item.visible && item.text !== undefined
                                  && /^1 duplicate group/.test(String(item.text))) !== null,
                  5000, "the scan never reported the fixture's duplicate group");
        waitForRendering(page);
    }

    function test_theToastStaysClearOfTheMessage_data() {
        return [
            {tag: "960x660", pageWidth: 960, pageHeight: 660},
            {tag: "960x420", pageWidth: 960, pageHeight: 420},
            {tag: "520x660", pageWidth: 520, pageHeight: 660},
        ];
    }

    function test_theToastStaysClearOfTheMessage(row) {
        const page = createTemporaryObject(pageComponent, testCase,
            {width: row.pageWidth, height: row.pageHeight});
        verify(page, "page did not instantiate");
        waitForGroup(page);
        // The page stands for the window the card is in (#546).
        toastHost.anchors.fill = page;
        const toast = toastHost;
        verify(toast, "the save toast was not found");
        const message = findChild(page, "duplicatesMessage");
        verify(message !== null && message.visible, "the message about the duplicate tracks is shown");
        toast.say("1 group copied");
        tryCompare(toast, "showing", true);
        waitForRendering(page);
        waitForPolish(page);
        verifyClearOf(page, toast.cardItem, message,
            "the message about the duplicate tracks at " + row.pageWidth + "x" + row.pageHeight);
    }

    // The moment the toast is up for: a save that landed whole, the list
    // scanned empty, "No duplicate tracks needing attention." showing while
    // the toast says what was copied. The toast must stay clear of that
    // message too (#202).
    function test_theToastStaysClearOfTheEmptyListMessageAfterASave() {
        const own = artworkFixture.libraryCopy(testCase.fixtureEngineRoot);
        verify(own.length > 0, "the test's own copy must be made");
        writeAudio(own, "the same bytes", "the same bytes");
        const page = createTemporaryObject(pageComponent, testCase, {width: 960, height: 660, enginePath: own});
        verify(page, "page did not instantiate");
        waitForGroup(page);
        // The page stands for the window the card is in (#546).
        toastHost.anchors.fill = page;
        mouseClick(stageButton(page));
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(own));
        tryVerify(() => session.pendingCount > 0, 5000, "Stage All Fixable staged the group");
        const summary = saveSession(session);
        verify(summary.written > 0, JSON.stringify(summary));
        const toast = toastHost;
        tryCompare(toast, "showing", true, 5000);
        const controller = findChild(page, "duplicatesController");
        tryCompare(controller, "busy", false, 30000);
        const emptyMessage = findWhere(page, (item) => item.visible
            && item.text === "No duplicate tracks needing attention.");
        verify(emptyMessage, "the empty-list message is shown after the save");
        waitForRendering(page);
        waitForPolish(page);
        verifyClearOf(page, toast.cardItem, emptyMessage, "the empty-list message after a save");
        verifyClearOf(page, toast.cardItem, findChild(page, "duplicatesMessage"), "the page message after a save");
    }

    // A save that runs in the background (Clean Up's, reached through this
    // page's link, #546) is said by the window: this page, still in the
    // stack under Clean Up, says nothing of its own. One that is the
    // page's own is said, naming the stick.
    function test_aBackgroundSaveIsTheWindowsToSay() {
        const page = makePage(960);
        toastHost.stickNameFor = (path) => path === testCase.engineCopy ? "TESTSTICK" : "";
        const summary = {written: 2, total: 2, unit: "groups", verb: "cleaned up", error: "", warning: "",
                         skipped: 0, cancelled: false, backgroundTag: "dedup"};
        page.afterSave(summary);
        wait(100);
        compare(toastHost.showing, false, "the window says a background save, not the page");
        summary.backgroundTag = "";
        page.afterSave(summary);
        tryCompare(toastHost, "showing", true, 2000);
        compare(toastHost.title, "Saved to TESTSTICK");
        compare(toastHost.line, "2 groups cleaned up");
        toastHost.stickNameFor = null;
        const controller = findChild(page, "duplicatesController");
        tryCompare(controller, "busy", false, 30000);
    }

    function test_screenshot_data() {
        return test_theActionRowStaysInsideThePage_data();
    }

    function test_screenshot(row) {
        if (!screenshotDir) {
            skip("SEABASS_SCREENSHOT_DIR not set");
        }
        const page = makePage(row.pageWidth);
        wait(100);
        grabImage(page).save(screenshotDir + "/DuplicatesPage-" + row.pageWidth + ".png");
    }

    // Only what the page reads, for a long list of groups to tab through.
    Component {
        id: fakeControllerComponent
        QtObject {
            property bool busy: false
            property bool writing: false
            property bool canUndo: false
            property bool scanCancellable: false
            property int scanCurrent: 0
            property int scanTotal: 0
            property string scanLabel: ""
            property int stagedCount: 0
            property string totalWastedBytesHuman: "0 B"
            property string audioComparisonNote: ""
            property string errorMessage: ""
            property string statusMessage: ""
            property var plans: ListModel {}
            signal scanCancelled()
            function rowTabbablePlan(i) {
                const p = plans.get(i);
                return !!p && (p.actionable || p.staged);
            }
            function hasOneLibrary(path) { return false; }
            function scan(format, path) {}
            function cancelScan() {}
            function applyOne(i) {}
            function applyAllUnambiguous() {}
            function unstage(i) {}
            function copyFromTrack(g, s) {}
            function undoLastOperation() {}
        }
    }

    // A stand-in button created after the page, so it sits after the
    // list in the window's focus chain: Shift+Tab from it is the keyboard
    // coming into the list from below.
    Component {
        id: belowButtonComponent
        Button { objectName: "belowListButton"; text: "Below the list" }
    }

    function fakeTrack(i) {
        return {title: "Track " + i, artist: "An artist", side: "engine",
                sourceId: String(i), filePath: "/nowhere/" + i + ".mp3",
                artworkPath: "", cues: [], canGiveCues: true, playlists: []};
    }

    function fakePlan(i, kind, actionable, tracks) {
        return {kind: kind, filename: "Track " + i + ".mp3",
                description: "Two copies of Track " + i, actionable: actionable,
                tracks: tracks, wastedBytesDescription: "1 MB", staged: false, stagedDescription: "",
                alignmentNote: "", changedSinceChosen: false};
    }

    function tabPage(fake, planCount) {
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controllerForTesting: fake, width: 960, height: 660,
                                            enginePath: "/nonexistent/TESTSTICK/Engine Library"});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "plansList");
        verify(list !== null);
        tryVerify(() => list.count === planCount && list.contentHeight > list.height + 1, 5000,
                  "a long list of " + planCount);
        tryVerify(() => list.itemAtIndex(0) !== null, 2000, "the first row is made");
        return {page: page, list: list};
    }

    // #425: a group a save left alone says why it is back.
    function test_aGroupChangedSinceItWasChosenIsMarked() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 2; ++i) {
            const plan = fakePlan(i, "unambiguous", true, [fakeTrack(i)]);
            plan.changedSinceChosen = i === 1;
            fake.plans.append(plan);
        }
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controllerForTesting: fake, width: 960, height: 660,
                                            enginePath: "/nonexistent/TESTSTICK/Engine Library"});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "plansList");
        tryVerify(() => list.count === 2 && list.itemAtIndex(1) !== null, 5000, "the rows are made");
        compare(findChild(list.itemAtIndex(0), "changedSinceChosenNote").visible, false);
        const note = findChild(list.itemAtIndex(1), "changedSinceChosenNote");
        compare(note.visible, true);
        compare(note.text, "Changed on the stick since you chose it");
        page.destroy();
        wait(0);
    }

    // Tab and Shift+Tab reach every row of a list longer than the page,
    // in order, with the focused control checked after every key press
    // and fully in view, and at either end the focus leaves the list
    // (#268).
    function test_tabWalksEveryRowOfALongList() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 60; ++i) {
            fake.plans.append(fakePlan(i, "unambiguous", true, [fakeTrack(i)]));
        }
        const made = tabPage(fake, 60);
        const list = made.list;
        const expected = [];
        for (let i = 0; i < 60; ++i) {
            expected.push({row: i, name: "copyCuesButton"});
        }
        TabWalk.walkSequence(testCase, list, expected, 1);
        TabWalk.tabOut(testCase, list, 1, "Tab after the last row leaves the list");
        TabWalk.walkSequence(testCase, list, expected.slice().reverse(), -1);
        TabWalk.tabOut(testCase, list, -1, "Shift+Tab before the first row leaves the list");
        made.page.destroy();
        wait(0);
    }

    // A group that is neither actionable nor staged has no usable
    // control and is passed over, without being made only to be looked
    // at: 2000 groups with only the first usable, one Tab from it leaves
    // the list without scrolling it or making a single row (#268).
    function test_tabPassesOver2000GroupsWithOnlyTheFirstUsable() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 2000; ++i) {
            fake.plans.append(fakePlan(i, "conflict", i === 0, [fakeTrack(i), fakeTrack(1000 + i)]));
        }
        const made = tabPage(fake, 2000);
        const list = made.list;
        const button = findChild(list.itemAtIndex(0), "copyCuesButton");
        verify(button !== null && button.visible && button.enabled, "the first group's button is usable");
        button.forceActiveFocus(Qt.OtherFocusReason);
        waitForRendering(made.page);
        tryVerify(() => !isPolishScheduled(made.page.Window.window), 2000, "the page is laid out");
        wait(0);
        // The list makes delegates on its own, without any key press, so
        // the baseline is the delegate count only once it has settled.
        const made0 = settledDelegateCount(made.page);
        const y0 = list.contentY;
        TabWalk.press(testCase, 1);
        const f = TabWalk.focused(list);
        verify(!TabWalk.inside(list, f), "Tab from the only usable row leaves the list, not "
               + TabWalk.name(f));
        compare(list.contentY, y0, "the list did not scroll");
        compare(settledDelegateCount(made.page), made0, "no delegate was made only to be looked at");
        made.page.destroy();
        wait(0);
    }

    // How many delegates the page's list has made, read only once the
    // count has stopped changing over several frames: the ListView makes
    // delegates on its own while it lays out, without any key press.
    function settledDelegateCount(page) {
        let prev = -1;
        let stable = 0;
        tryVerify(() => {
            const c = page.delegatesMade;
            stable = (c === prev) ? stable + 1 : 0;
            prev = c;
            return stable >= 3;
        }, 8000, "the delegate count settled at " + page.delegatesMade);
        return page.delegatesMade;
    }

    // Groups with and without a usable control mixed: Tab goes through
    // the usable ones in order, forwards and back (#268).
    function test_tabSkipsGroupsWithNoUsableControl() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 60; ++i) {
            fake.plans.append(fakePlan(i, i % 3 === 0 ? "unambiguous" : "conflict", i % 3 === 0,
                                       [fakeTrack(i)]));
        }
        const made = tabPage(fake, 60);
        const list = made.list;
        const expected = [];
        for (let i = 0; i < 60; i += 3) {
            expected.push({row: i, name: "copyCuesButton"});
        }
        TabWalk.walkSequence(testCase, list, expected, 1);
        TabWalk.tabOut(testCase, list, 1, "Tab after the last usable row leaves the list");
        TabWalk.walkSequence(testCase, list, expected.slice().reverse(), -1);
        TabWalk.tabOut(testCase, list, -1, "Shift+Tab before the first usable row leaves the list");
        made.page.destroy();
        wait(0);
    }

    // An opened group's cards belong to that row: their Play buttons and,
    // in a conflict, "Use These", are walked in visual order, forwards
    // and back; closed, the conflict group is passed over entirely
    // (#268).
    function test_tabOpenedConflictGroupWalksTheCardsControls() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 12; ++i) {
            fake.plans.append(fakePlan(i, i === 1 ? "conflict" : "unambiguous", i !== 1,
                                       [fakeTrack(i), fakeTrack(100 + i)]));
        }
        const made = tabPage(fake, 12);
        const list = made.list;
        // Closed, the conflict group (row 1) has no usable control.
        let expected = [{row: 0, name: "copyCuesButton"}];
        for (let i = 2; i < 12; ++i) {
            expected.push({row: i, name: "copyCuesButton"});
        }
        TabWalk.walkSequence(testCase, list, expected, 1);
        // Open the conflict group: its header's Copy Cues button is
        // hidden (nothing is copied automatically), its cards' "Use These"
        // and Play buttons are the row's controls now.
        list.positionViewAtBeginning();
        tryVerify(() => list.itemAtIndex(1) !== null, 2000, "row 1 is made again");
        const row1 = list.itemAtIndex(1);
        verify(row1 !== null);
        mouseClick(findChild(row1, "groupHeader"));
        tryVerify(() => row1.expanded === true, 2000, "the group opened");
        waitForRendering(made.page);
        tryVerify(() => !isPolishScheduled(made.page.Window.window), 2000, "the opened group is laid out");
        wait(0);
        expected = [{row: 0, name: "copyCuesButton"},
                    {row: 1, name: "cardActionButton", n: 0},
                    {row: 1, name: "cardPlayButton", n: 0},
                    {row: 1, name: "cardActionButton", n: 1},
                    {row: 1, name: "cardPlayButton", n: 1}];
        for (let i = 2; i < 12; ++i) {
            expected.push({row: i, name: "copyCuesButton"});
        }
        TabWalk.walkSequence(testCase, list, expected, 1);
        TabWalk.tabOut(testCase, list, 1, "Tab after the last row leaves the list");
        // Back through the opened group: walking far down and back
        // recycles the row's delegate, which closes it again, so the
        // group is re-opened before the way back.
        list.positionViewAtBeginning();
        tryVerify(() => list.itemAtIndex(1) !== null, 2000, "row 1 is made again");
        const row1b = list.itemAtIndex(1);
        mouseClick(findChild(row1b, "groupHeader"));
        tryVerify(() => row1b.expanded === true, 2000, "the group re-opened");
        waitForRendering(made.page);
        tryVerify(() => !isPolishScheduled(made.page.Window.window), 2000, "the re-opened group is laid out");
        wait(0);
        const back = [{row: 2, name: "copyCuesButton"},
                      {row: 1, name: "cardPlayButton", n: 1},
                      {row: 1, name: "cardActionButton", n: 1},
                      {row: 1, name: "cardPlayButton", n: 0},
                      {row: 1, name: "cardActionButton", n: 0},
                      {row: 0, name: "copyCuesButton"}];
        TabWalk.walkSequence(testCase, list, back, -1);
        TabWalk.tabOut(testCase, list, -1, "Shift+Tab before the first row leaves the list");
        made.page.destroy();
        wait(0);
    }

    // Coming in from outside: Tab from the control above the list lands
    // on the first usable row and Shift+Tab from a control below it on
    // the last, wherever the list is scrolled to (#268).
    function test_tabEntersTheListFromOutsideAtEitherEnd() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 60; ++i) {
            fake.plans.append(fakePlan(i, "unambiguous", true, [fakeTrack(i)]));
        }
        const made = tabPage(fake, 60);
        const list = made.list;
        const page = made.page;
        const above = TabWalk.findButton(page, "Stage All Fixable");
        verify(above !== null && above.visible && above.enabled, "the control above the list");
        const below = createTemporaryObject(belowButtonComponent, testCase, {});
        verify(below !== null);
        const firstBox = () => findChild(list.itemAtIndex(0), "copyCuesButton");
        const lastBox = () => findChild(list.itemAtIndex(59), "copyCuesButton");

        list.positionViewAtBeginning();
        tryVerify(() => list.atYBeginning, 2000, "the list at the top");
        TabWalk.enterFromAbove(testCase, list, above, () => firstBox());
        TabWalk.enterFromBelow(testCase, list, below, () => lastBox());

        list.positionViewAtIndex(list.count - 1, ListView.End);
        tryVerify(() => list.contentY > 0, 2000, "the list scrolled to the end");
        TabWalk.enterFromAbove(testCase, list, above, () => firstBox());
        TabWalk.enterFromBelow(testCase, list, below, () => lastBox());

        made.page.destroy();
        wait(0);
    }

    // Qt's own Tab only lands on a row that already exists: when none of
    // the rows in sight is usable (a screenful of conflict groups), Tab
    // from above and Shift+Tab from below must still reach the one usable
    // row, wherever the list is scrolled to (#268).
    function test_tabSkipsTheWholeListWhenNoRowInSightIsUsable() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 200; ++i) {
            fake.plans.append(fakePlan(i, "conflict", i === 100,
                                       [fakeTrack(i), fakeTrack(1000 + i)]));
        }
        const made = tabPage(fake, 200);
        const list = made.list;
        const page = made.page;
        const above = TabWalk.findButton(page, "Stage All Fixable");
        verify(above !== null && above.visible && above.enabled, "the control above the list");
        const below = createTemporaryObject(belowButtonComponent, testCase, {});
        verify(below !== null);
        const wanted = () => findChild(list.itemAtIndex(100), "copyCuesButton");

        list.positionViewAtBeginning();
        tryVerify(() => list.atYBeginning, 2000, "the list at the top");
        TabWalk.enterFromAbove(testCase, list, above, () => wanted());

        list.positionViewAtIndex(list.count - 1, ListView.End);
        tryVerify(() => list.contentY > 0, 2000, "the list scrolled to the end");
        TabWalk.enterFromBelow(testCase, list, below, () => wanted());

        made.page.destroy();
        wait(0);
    }

    // With no usable row at all, the keyboard goes past the list: Tab from
    // above to the control after it, Shift+Tab from below to the control
    // before it (#268).
    function test_tabGoesPastTheListWhenNoRowIsUsableAtAll() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 200; ++i) {
            fake.plans.append(fakePlan(i, "conflict", false,
                                       [fakeTrack(i), fakeTrack(1000 + i)]));
        }
        const made = tabPage(fake, 200);
        const list = made.list;
        const page = made.page;
        const above = TabWalk.findButton(page, "Stage All Fixable");
        verify(above !== null && above.visible && above.enabled, "the control above the list");
        const below = createTemporaryObject(belowButtonComponent, testCase, {});
        verify(below !== null);

        list.positionViewAtBeginning();
        tryVerify(() => list.atYBeginning, 2000, "the list at the top");
        above.forceActiveFocus(Qt.OtherFocusReason);
        TabWalk.press(testCase, 1);
        let f = TabWalk.focused(list);
        verify(f !== null && !TabWalk.inside(list, f), "Tab from above goes past the list, not "
               + TabWalk.name(f));

        list.positionViewAtIndex(list.count - 1, ListView.End);
        tryVerify(() => list.contentY > 0, 2000, "the list scrolled to the end");
        below.forceActiveFocus(Qt.OtherFocusReason);
        TabWalk.press(testCase, -1);
        f = TabWalk.focused(list);
        verify(f !== null && !TabWalk.inside(list, f), "Shift+Tab from below goes past the list, not "
               + TabWalk.name(f));

        made.page.destroy();
        wait(0);
    }

    // Rows of mixed height (groups opened at the end, so taller than the
    // closed ones): Shift+Tab from the end walks back through every row,
    // the focused control in view after every press, also when the
    // content's origin sits below 0 (#268).
    function test_tabShiftTabFromTheEndKeepsTheFocusedControlInView() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 60; ++i) {
            fake.plans.append(fakePlan(i, i >= 58 ? "conflict" : "unambiguous", i < 58,
                                       i >= 58 ? [fakeTrack(i), fakeTrack(100 + i)]
                                              : [fakeTrack(i)]));
        }
        const made = tabPage(fake, 60);
        const list = made.list;
        // Open the last two groups: their rows are taller than the
        // closed ones above them.
        for (let i = 58; i < 60; ++i) {
            list.positionViewAtIndex(i, ListView.Contain);
            tryVerify(() => list.itemAtIndex(i) !== null, 2000, "row " + i + " is made");
            const row = list.itemAtIndex(i);
            mouseClick(findChild(row, "groupHeader"));
            tryVerify(() => row.expanded === true, 2000, "group " + i + " opened");
        }
        waitForRendering(made.page);
        tryVerify(() => !isPolishScheduled(made.page.Window.window), 2000, "the opened groups are laid out");
        wait(0);
        list.positionViewAtIndex(59, ListView.End);
        tryVerify(() => list.itemAtIndex(59) !== null && list.itemAtIndex(59).expanded === true,
                  2000, "the last group is still open at the end");
        // Shift+Tab in from below, then back through every usable row:
        // the opened groups' cards first, then the closed rows' buttons.
        const below = createTemporaryObject(belowButtonComponent, testCase, {});
        const back = [{row: 59, name: "cardPlayButton", n: 1},
                      {row: 59, name: "cardActionButton", n: 1},
                      {row: 59, name: "cardPlayButton", n: 0},
                      {row: 59, name: "cardActionButton", n: 0},
                      {row: 58, name: "cardPlayButton", n: 1},
                      {row: 58, name: "cardActionButton", n: 1},
                      {row: 58, name: "cardPlayButton", n: 0},
                      {row: 58, name: "cardActionButton", n: 0}];
        for (let i = 57; i >= 0; --i) {
            back.push({row: i, name: "copyCuesButton"});
        }
        TabWalk.enterFromBelow(testCase, list, below, () => back.length > 0
                               ? TabWalk.findAll(list.itemAtIndex(59), "cardPlayButton")[1] : null);
        TabWalk.walkSequence(testCase, list, back, -1);
        TabWalk.tabOut(testCase, list, -1, "Shift+Tab before the first row leaves the list");
        made.page.destroy();
        wait(0);
    }

    // The list's origin below 0, which rows of mixed height give it (a
    // group opened while the view sits below it): Shift+Tab within a row
    // taller than the view, whose top is above the view, scrolls to the
    // focused box's own y however far below 0 that is, and the box lands
    // in view (#268).
    function test_tabShiftTabWithinATallRowAboveTheViewScrollsBelowZero() {
        const longDesc = "A very long description ".repeat(40);
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 60; ++i) {
            const tracks = (i === 1 || i === 2) ? Array.from({length: 30}, (_, k) => fakeTrack(k))
                                                : [fakeTrack(i)];
            const plan = fakePlan(i, (i === 1 || i === 2) ? "conflict" : "unambiguous",
                                  i !== 1 && i !== 2, tracks);
            if (i < 30) { plan.description = longDesc; }
            fake.plans.append(plan);
        }
        const made = tabPage(fake, 60);
        const list = made.list;
        // Rows 0-29 tall, rows 30-59 short. Open row 2 while the view sits
        // below it: that puts the list's origin below 0.
        list.positionViewAtIndex(30, ListView.Contain);
        waitForRendering(made.page);
        tryVerify(() => !isPolishScheduled(made.page.Window.window), 2000, "the page is laid out");
        list.positionViewAtIndex(2, ListView.Contain);
        tryVerify(() => list.itemAtIndex(2) !== null, 2000, "row 2 is made");
        mouseClick(findChild(list.itemAtIndex(2), "groupHeader"));
        tryVerify(() => list.itemAtIndex(2).expanded === true, 2000, "row 2 opened");
        waitForRendering(made.page);
        tryVerify(() => !isPolishScheduled(made.page.Window.window), 2000, "the opened row is laid out");
        verify(list.originY < 0, "the list's origin is below 0, originY=" + list.originY);
        // Realize row 1 there, at a negative y, and open it: a row taller
        // than the view, above the content's origin.
        list.positionViewAtIndex(1, ListView.Contain);
        waitForRendering(made.page);
        list.forceLayout();
        waitForRendering(made.page);
        const row1 = list.itemAtIndex(1);
        verify(row1 !== null && row1.y < 0, "row 1 is made at a negative y, y="
               + (row1 ? row1.y : "gone") + ", originY=" + list.originY);
        row1.expanded = true;
        waitForRendering(made.page);
        tryVerify(() => !isPolishScheduled(made.page.Window.window), 2000, "row 1 is laid out");
        wait(0);
        verify(row1.height > list.height, "the opened row is taller than the view: "
               + row1.height + " against " + list.height);
        // Shift+Tab through the whole opened row, from its last card's
        // Play button back to its first card's button: every focused box
        // fully in view after every press, the scroll following the boxes
        // to negative y instead of clamping to 0.
        const back = [];
        for (let k = 29; k >= 0; --k) {
            back.push({row: 1, name: "cardPlayButton", n: k});
            back.push({row: 1, name: "cardActionButton", n: k});
        }
        TabWalk.walkSequence(testCase, list, back, -1);
        verify(list.contentY < 0, "the scroll followed the box below 0, contentY=" + list.contentY);
        tryVerify(() => list.contentY < 0, 1000, "the scroll stays below 0, contentY=" + list.contentY);
        made.page.destroy();
        wait(0);
    }

    function cleanup() {
        SystemFontMetrics.generalPointSizeOverride = 0;
    }

    // #616: a group's title gives way to its badges and its button.
    function test_aGroupsButtonFitsTheLeastWidth() {
        const page = makePage(880);
        tryVerify(() => stageButton(page).enabled, 5000);
        stageButton(page).clicked();
        const list = findChild(page, "plansList");
        verify(list !== null);
        tryVerify(() => {
            const button = findChild(list.itemAtIndex(0), "copyCuesButton");
            return button !== null && button.visible && button.text === "Unstage";
        }, 5000, "the group is staged");
        for (const data of NarrowWindow.mainWindows()) {
            NarrowWindow.show(testCase, page, SystemFontMetrics, data);
            compare(NarrowWindow.settledProblems(testCase, list.itemAtIndex(0), ["kindBadge", "copyCuesButton"], 0), "", data.tag);
        }
        EditSessionRegistry.discardAll();
    }
}
