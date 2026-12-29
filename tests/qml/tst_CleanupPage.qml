// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "TabWalk.js" as TabWalk
import "Breadcrumb.js" as Breadcrumb
import "WheelStep.js" as WheelStep
import "NarrowWindow.js" as NarrowWindow

// Clean Up's filter row, at the widths a real window actually gets.
//
// Nothing covered this before, which is why the row could run off the
// right edge for as long as it did and why it took a screenshot to find:
// the suite renders at whatever width the test asks for, and every test
// asked for a wide one.
TestCase {
    id: testCase
    name: "CleanupPage"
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

    // Bound as Main.qml binds the app's one player: no analysis is read
    // from a library while it is being written. Unbound, the rows' waveform reads
    // during the save met its Engine writer, which failed "database is
    // locked" and rolled the save back.
    PlaybackController {
        id: realPlayback
        writePlaces: EditSessionRegistry.writePlaces
    }
    AppSettingsController { id: realAppSettings }

    Component {
        id: pageComponent
        CleanupPage {
            stickLabel: "TESTSTICK"
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER"
            enginePath: "/nonexistent/TESTSTICK/Engine Library"
            playbackController: realPlayback
            appSettingsController: realAppSettings
        }
    }

    function findByObjectName(item, name) {
        if (item.objectName === name) {
            return item;
        }
        for (var i = 0; i < item.children.length; ++i) {
            var found = findByObjectName(item.children[i], name);
            if (found) {
                return found;
            }
        }
        return null;
    }

    // Widths worth caring about: a half-screen window, a narrow one, and
    // one narrower than any single control's natural width.
    function test_filterRowStaysInsideThePage_data() {
        return [
            {tag: "960", pageWidth: 960},
            {tag: "700", pageWidth: 700},
            {tag: "520", pageWidth: 520},
            {tag: "380", pageWidth: 380},
        ];
    }

    function test_filterRowStaysInsideThePage(row) {
        var page = createTemporaryObject(pageComponent, testCase,
                                          {width: row.pageWidth, height: 660});
        verify(page, "page did not instantiate");
        waitForRendering(page);
        var filterRow = findByObjectName(page, "filterRow");
        verify(filterRow, "the filter row was not found");

        // The row itself must fit, and so must every child in it. A Flow
        // wraps, so the failure this catches is a single control wider
        // than the space rather than too many of them side by side.
        verify(filterRow.width <= page.width,
               "filter row is " + filterRow.width + " wide in a " + page.width + " page");
        for (var i = 0; i < filterRow.children.length; ++i) {
            var child = filterRow.children[i];
            if (!child.visible || child.width === 0) {
                continue;
            }
            var right = child.mapToItem(page, child.width, 0).x;
            verify(right <= page.width + 0.5,
                   "child " + i + " (" + child + ") reaches " + right + " in a " + page.width + " page");
        }
    }

    // The breadcrumb row is the other half of the same problem: it is
    // what pinned the column, and letting it shrink is what unpinned it.
    // So it has to stay inside the page too, at the same widths.
    // At this system's font size and at macOS's 13pt, where every scaled
    // length is 1.3 times as long (round 9: "Clean Up Duplicates" reached
    // 452 in a 380 page on the Mac).
    function test_breadcrumbStaysInsideThePage_data() {
        const rows = [];
        for (const pointSize of [0, 13]) {
            for (const row of test_filterRowStaysInsideThePage_data()) {
                rows.push({tag: row.tag + (pointSize ? " at " + pointSize + "pt" : ""),
                           pageWidth: row.pageWidth, pointSize: pointSize});
            }
        }
        return rows;
    }

    function cleanup() {
        SystemFontMetrics.generalPointSizeOverride = 0;
        // Whatever a test staged and did not save is not the next one's.
        EditSessionRegistry.discardAll();
    }

    function test_breadcrumbStaysInsideThePage(row) {
        SystemFontMetrics.generalPointSizeOverride = row.pointSize;
        var page = createTemporaryObject(pageComponent, testCase,
                                          {width: row.pageWidth, height: 660});
        verify(page, "page did not instantiate");
        waitForRendering(page);
        var filterRow = findByObjectName(page, "filterRow");
        verify(filterRow, "the filter row was not found");
        var crumbRow = filterRow.parent.children[0];
        verify(crumbRow, "the breadcrumb row was not found");

        var right = crumbRow.mapToItem(page, crumbRow.width, 0).x;
        verify(right <= page.width + 0.5,
               "breadcrumb row reaches " + right + " in a " + page.width + " page");

        // And the text inside it, which is what a reader actually sees
        // run off the edge.
        function check(item) {
            for (var i = 0; i < item.children.length; ++i) {
                var child = item.children[i];
                if (child.visible && child.text !== undefined && child.width > 0) {
                    var edge = child.mapToItem(page, child.width, 0).x;
                    verify(edge <= page.width + 0.5,
                           "\"" + child.text + "\" reaches " + edge + " in a " + page.width + " page");
                }
                check(child);
            }
        }
        check(crumbRow);
    }

    // #66: a group says which copy it keeps and which it removes, by
    // file, and why -- before anything is staged. The fixture's two rows
    // are "Duplicate Song.mp3" in folderA and in folderB: the same name,
    // so the folder is what tells them apart, and nothing else differs,
    // so the reason has to own up to a tie broken on the path.
    readonly property string fixtureEngineRoot: {
        const url = Qt.resolvedUrl("../fixtures/duplicate_engine_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    Component {
        id: enginePageComponent
        CleanupPage {
            stickLabel: "TESTSTICK"
            rekordboxPath: ""
            playbackController: realPlayback
            appSettingsController: realAppSettings
        }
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

    function shownText(page, text) {
        return findWhere(page, (item) => item.visible && item.text !== undefined && String(item.text) === text);
    }

    function test_aGroupNamesTheCopyItKeepsAndWhy() {
        const engineCopy = artworkFixture.libraryCopy(testCase.fixtureEngineRoot);
        verify(engineCopy.length > 0, "the fixture copy must be made");
        const page = createTemporaryObject(enginePageComponent, testCase,
                                           {width: 960, height: 660, enginePath: engineCopy});
        verify(page, "page did not instantiate");
        tryVerify(() => shownText(page, "Keep") !== null, 5000, "the scan never showed the fixture's group");
        waitForRendering(page);

        verify(shownText(page, "Remove") !== null, "the other copy is named as removed");
        verify(shownText(page, "folderA/Duplicate Song.mp3") !== null, "the kept copy, by folder: the names are the same");
        verify(shownText(page, "folderB/Duplicate Song.mp3") !== null, "the removed copy, by folder");
        verify(shownText(page, "Same length and size, in as many playlists; keeps the copy whose path sorts first.")
               !== null, "the tie is said to be one");

        // Keep and its path share a row: the survivor is folderA's copy.
        const keep = shownText(page, "Keep");
        const keptPath = shownText(page, "folderA/Duplicate Song.mp3");
        compare(keep.mapToItem(page, 0, 0).y, keptPath.mapToItem(page, 0, 0).y);

        if (screenshotDir) {
            grabImage(page).save(screenshotDir + "/CleanupPage-group.png");
        }
    }

    // What a group's cards hand the player when Play is pressed carries
    // the cover as a file URL: the player bar takes artworkPath as one,
    // and a bare path resolved against its qrc: base never loads (macOS:
    // "qrc:/Volumes/<stick>/PIONEER/Artwork/..."). A cover with a space
    // and a non-ASCII letter in its path, and no cover at all, which stays
    // empty rather than becoming "file://" of nothing.
    function test_aCopysCoverIsAFileUrl_data() {
        return [
            {tag: "cover", cover: "/Mörk Borg/a b.jpg"},
            {tag: "no cover", cover: ""},
        ];
    }

    function test_aCopysCoverIsAFileUrl(data) {
        const engineCopy = artworkFixture.libraryCopy(testCase.fixtureEngineRoot);
        verify(engineCopy.length > 0, "the fixture copy must be made");
        const cover = data.cover.length > 0 ? engineCopy + data.cover : "";
        catalogGate.artworkOnEveryRead("", cover);
        try {
            const page = createTemporaryObject(enginePageComponent, testCase,
                                               {width: 1000, height: 700, enginePath: engineCopy});
            verify(page, "page did not instantiate");
            const list = findByObjectName(page, "plansList");
            tryCompare(list, "count", 1, 5000, "the scan never showed the fixture's group");
            const group = findWhere(list, (item) => item.survivor !== undefined && item.toRemove !== undefined);
            verify(group, "the group's delegate was not found");
            const copies = [group.survivor].concat(group.toRemove);
            compare(copies.length, 2, "the survivor and the copy it removes");
            for (const copy of copies) {
                if (cover.length === 0) {
                    compare(copy.artworkPath, "", "no cover is no URL");
                    continue;
                }
                verify(copy.artworkPath.startsWith("file:///"), "a file URL: " + copy.artworkPath);
                compare(decodeURIComponent(copy.artworkPath.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1")),
                        cover, "naming the cover's file");
            }
        } finally {
            catalogGate.restore();
        }
    }

    // The fixture's group with its rows pointed at other files: the row
    // that carries the cue (id 1) at folderB, and folderA's file made the
    // larger by each case, so folderB is the copy removed and its cue has
    // to cross.
    function groupPage(pathA, pathB) {
        const library = artworkFixture.libraryCopy(testCase.fixtureEngineRoot);
        verify(library.length > 0, "the fixture copy must be made");
        verify(artworkFixture.setTrackPath(library, 2, "../" + pathA));
        verify(artworkFixture.setTrackPath(library, 1, "../" + pathB));
        return library;
    }

    function openGroupPage(library) {
        const page = createTemporaryObject(enginePageComponent, testCase,
                                           {width: 960, height: 660, enginePath: library});
        verify(page, "page did not instantiate");
        tryVerify(() => shownText(page, "Keep") !== null, 20000, "the scan never showed the group");
        waitForRendering(page);
        return page;
    }

    function groupCheckBox(page) {
        return findByObjectName(page, "groupIncluded");
    }

    // The kept copy carries 463 samples (21 ms) of silence the removed
    // one does not, which also makes it the larger file and so the one
    // kept: the removed copy's music starts 21 ms earlier, its cue is
    // moved to match, and the group says so.
    function test_aShiftedCopyIsSaid() {
        const library = groupPage("folderA/Duplicate Song.wav", "folderB/Duplicate Song.wav");
        const stick = library.substring(0, library.lastIndexOf("/"));
        verify(artworkFixture.writeNoiseWav(stick + "/folderA/Duplicate Song.wav", 10, 463, 5));
        verify(artworkFixture.writeNoiseWav(stick + "/folderB/Duplicate Song.wav", 10, 0, 5));
        const page = openGroupPage(library);
        const note = findByObjectName(page, "alignmentNote");
        verify(note && note.visible, "the shift is said");
        compare(note.text, "\"folderB/Duplicate Song.wav\" starts 21 ms earlier than the copy kept, so cues are moved to match.");
        verify(!findByObjectName(page, "cuesNotLinedUpBadge").visible);
        verify(!findByObjectName(page, "mixedFormatsBadge").visible);
    }

    // A removed copy that cannot be lined up keeps its cue to itself: the
    // group says the cue would be lost and starts unticked.
    function test_cuesOnACopyThatCannotBeLinedUpHoldTheGroupBack() {
        const library = groupPage("folderA/Duplicate Song.wav", "folderB/Duplicate Song.wav");
        const stick = library.substring(0, library.lastIndexOf("/"));
        verify(stickFixture.makeDirectory(stick + "/folderA") && stickFixture.makeDirectory(stick + "/folderB"));
        // The kept copy's file is the larger: the larger file is kept.
        verify(stickFixture.writeText(stick + "/folderA/Duplicate Song.wav", "another file"));
        verify(stickFixture.writeText(stick + "/folderB/Duplicate Song.wav", "one file"));
        const page = openGroupPage(library);
        verify(findByObjectName(page, "cuesNotLinedUpBadge").visible, "the loss is said");
        compare(findByObjectName(page, "alignmentNote").text,
                "\"folderB/Duplicate Song.wav\" could not be lined up with the copy kept, so its cues are not merged.");
        const box = groupCheckBox(page);
        verify(box, "the group's checkbox");
        verify(!box.checked, "and the group starts unticked");
        compare(findChild(page, "cleanupController").includedCount, 0);
    }

    // The removed copy's music starts 1.2 s later than the kept copy's, so
    // its hot cue at 1 s would land 0.2 s before the kept copy starts: the
    // kept copy has no cue of its own to stand in for it, so that is a real
    // loss, said, and the group starts unticked. The kept copy is the
    // larger file, by 2 s more of the same music at its end.
    function test_aCueThatWouldLandOffTheKeptCopyHoldsTheGroupBack() {
        const library = groupPage("folderA/Duplicate Song.wav", "folderB/Duplicate Song.wav");
        const stick = library.substring(0, library.lastIndexOf("/"));
        verify(artworkFixture.writeNoiseWav(stick + "/folderA/Duplicate Song.wav", 12, 0, 7));
        verify(artworkFixture.writeNoiseWav(stick + "/folderB/Duplicate Song.wav", 10, 26460, 7));
        const page = openGroupPage(library);
        verify(findByObjectName(page, "cuesLeftOutBadge").visible, "the loss is said");
        verify(!findByObjectName(page, "cuesNotLinedUpBadge").visible, "the copies did line up");
        const note = findByObjectName(page, "alignmentNote");
        verify(note && note.text.indexOf("1 cue(s) of a copy being removed would land outside the copy kept") >= 0,
               "the note says how many: " + (note ? note.text : ""));
        const box = groupCheckBox(page);
        verify(box && !box.checked, "the group starts unticked");
        compare(findChild(page, "cleanupController").includedCount, 0);
    }

    // Copies in two formats may be kept on purpose: listed, unticked, the
    // reason said, and ticking it works as for any group.
    function test_copiesInDifferentFormatsStartUnticked() {
        const library = groupPage("folderA/Duplicate Song.flac", "folderB/Duplicate Song.mp3");
        const page = openGroupPage(library);
        verify(findByObjectName(page, "mixedFormatsBadge").visible);
        const note = findByObjectName(page, "mixedFormatsNote");
        verify(note && note.visible);
        compare(note.text, "These copies are in different formats (FLAC and MP3). You may be keeping both on purpose, "
                + "for players that cannot read one of them.");
        const controller = findChild(page, "cleanupController");
        const box = groupCheckBox(page);
        verify(box && !box.checked, "starts unticked");
        compare(controller.includedCount, 0);
        mouseClick(box);
        tryCompare(controller, "includedCount", 1, 2000, "ticking it includes it");
    }

    // Scrolling the groups folds the header's description away and keeps
    // its controls. Twelve more groups than the fixture's one, at a
    // typical window, so the list has somewhere to scroll to.
    readonly property var headerControls: ["selectAllButton", "deselectAllButton", "stageButton",
                                           "playlistPicker", "searchField", "duplicateInfo"]

    function scrollablePage(pageWidth) {
        const library = artworkFixture.libraryWithDuplicateGroups(testCase.fixtureEngineRoot, 12);
        verify(library.length > 0, "the fixture copy must be made");
        const page = createTemporaryObject(enginePageComponent, testCase,
                                           {width: pageWidth || 1000, height: 700, enginePath: library});
        verify(page, "page did not instantiate");
        const list = findByObjectName(page, "plansList");
        verify(list, "the group list was not found");
        tryCompare(list, "count", 13, 10000, "the scan never listed the fixture's groups");
        waitForRendering(page);
        verify(list.contentHeight > list.height * 2, "the list must have room to scroll");
        return page;
    }

    // Shown, usable, and inside the header: a control the fold clipped
    // or pushed under the list would still read visible and enabled.
    function verifyInHeader(page, item, name) {
        verify(item, name + " was not found");
        verify(item.visible, name + " is hidden");
        const top = item.mapToItem(page, 0, 0).y;
        verify(top >= 0 && top + item.height <= page.header.height + 0.5,
               name + " spans " + top + " to " + (top + item.height) + " in a " + page.header.height + " header");
    }

    function scrollDown(list, notches) {
        for (let i = 0; i < notches; ++i) {
            WheelStep.wheelStep(testCase, list, -120);
        }
    }

    function test_scrollingFoldsTheHeaderAndKeepsItsControls() {
        const page = scrollablePage();
        const list = findByObjectName(page, "plansList");
        const details = findByObjectName(page, "headerDetails");
        verify(details && details.visible, "the description shows before any scroll");
        const fullHeader = page.header.height;
        const enabled = {};
        for (const name of headerControls) {
            const control = findByObjectName(page, name);
            verifyInHeader(page, control, name);
            enabled[name] = control.enabled;
        }

        if (screenshotDir) {
            grabImage(page).save(screenshotDir + "/CleanupPage-header-full.png");
        }

        scrollDown(list, 3);
        tryVerify(() => !details.visible, 2000, "scrolling never folded the description");
        // The wheel's own scroll eases out over a few frames; on a slow
        // runner it can still be moving the list when the fold is read.
        tryVerify(() => !list.moving, 2000, "the list never came to rest after the wheel");
        const topRow = list.indexAt(0, list.contentY + 1);
        const contentY = list.contentY;
        waitForRendering(page);
        verify(page.header.height < fullHeader - 50,
               "folded header is " + page.header.height + ", was " + fullHeader);
        fuzzyCompare(list.contentY, contentY, 1, "folding moved the list");
        compare(list.indexAt(0, list.contentY + 1), topRow, "folding changed the row at the top");
        for (const name of headerControls) {
            const control = findByObjectName(page, name);
            verifyInHeader(page, control, name);
            compare(control.enabled, enabled[name], name + " changed whether it is usable");
        }
        verifyInHeader(page, findByObjectName(page, "crumbRow"), "the breadcrumb");
        if (screenshotDir) {
            grabImage(page).save(screenshotDir + "/CleanupPage-header-folded.png");
        }

        // Up to the very top again: unfolded, as it was. Each step waited
        // for on the scrolled distance, not paced by a clock (#190).
        for (let i = 0; i < 60 && !list.atYBeginning; ++i) {
            WheelStep.wheelStep(testCase, list, 120);
        }
        verify(list.atYBeginning, "the wheel never got back to the top");
        tryVerify(() => !list.moving, 2000, "the list never came to rest");
        tryCompare(page.header, "height", fullHeader, 2000, "the header did not unfold at the top");
        verify(details.visible);
        verifyInHeader(page, findByObjectName(page, "duplicateInfo"), "duplicateInfo");
        if (screenshotDir) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/CleanupPage-header-unfolded.png");
        }
    }

    function foldedPage(pageWidth) {
        const page = scrollablePage(pageWidth);
        const list = findByObjectName(page, "plansList");
        const details = findByObjectName(page, "headerDetails");
        list.contentY = list.originY + 40;
        tryVerify(() => !details.visible, 2000, "the header did not fold");
        waitForRendering(page);
        return page;
    }

    // Folded, every control is on one line: the picker, the search, the
    // counts and the buttons. The counts give way before a control does.
    function test_foldedControlsAreOneRow_data() {
        return [{tag: "1000", pageWidth: 1000}, {tag: "1400", pageWidth: 1400}];
    }
    function test_foldedControlsAreOneRow(row) {
        const page = foldedPage(row.pageWidth);
        const filterRow = findByObjectName(page, "filterRow");
        const tops = [];
        for (const name of headerControls.concat(["countsLabel"])) {
            if (name === "duplicateInfo") {
                continue;
            }
            const item = findByObjectName(page, name);
            verifyInHeader(page, item, name);
            verify(item.width > 0, name + " has no width");
            verify(item.mapToItem(page, item.width, 0).x <= page.width - Theme.pageMargin + 0.5,
                   name + " runs past the page's margin");
            verify(item.parent === filterRow, name + " is not in the controls row");
            tops.push(name + "@" + item.y);
        }
        verify(tops.every((t) => t.endsWith("@0")), "not one row: " + tops);
        // A style may make the picker or the search field a little taller
        // than a button (seen with Breeze 6.8.3: 5 px).
        const extra = filterRow.height - findByObjectName(page, "stageButton").height;
        verify(extra >= 0 && extra <= 5, "the row is one control tall, not " + extra + " px more than a button");
    }

    // The counts give way down to their first clause, and that one stays
    // whole: the "…" stands for what follows it, not for its last letters.
    function test_countsKeepTheirFirstClause() {
        let shortened = 0;
        for (let pageWidth = 880; pageWidth <= 1100; pageWidth += 20) {
            const page = foldedPage(pageWidth);
            const counts = findByObjectName(page, "countsLabel");
            if (counts.truncated) {
                ++shortened;
                const metrics = createTemporaryQmlObject("import QtQuick; TextMetrics {}", testCase);
                metrics.font = counts.font;
                metrics.text = counts.text.split(",")[0] + "…";
                verify(counts.width >= metrics.advanceWidth, pageWidth + " wide: \"" + metrics.text + "\" needs "
                       + metrics.advanceWidth + ", has " + counts.width);
            }
            page.destroy();
            wait(0);
        }
        verify(shortened > 0, "at some of these widths the counts give way");
    }

    // Too narrow for one row: it wraps, and nothing is cut off.
    function test_foldedControlsWrapWhenNarrow() {
        const page = foldedPage(520);
        const filterRow = findByObjectName(page, "filterRow");
        verify(filterRow.height > findByObjectName(page, "stageButton").height, "520 is too narrow for one row");
        for (const name of headerControls) {
            const item = findByObjectName(page, name);
            verifyInHeader(page, item, name);
            verify(item.mapToItem(page, item.width, 0).x <= page.width + 0.5, name + " is cut off");
        }
    }

    // Folded, the space card is a slim bar that still follows the ticks.
    function test_foldedSpaceBarIsSlimAndFollowsTheSelection() {
        const page = scrollablePage();
        const card = findByObjectName(page, "spaceCard");
        verify(card && card.visible, "the space card shows unfolded");
        const fullHeight = card.height;
        const list = findByObjectName(page, "plansList");
        list.contentY = list.originY + 40;
        tryVerify(() => !findByObjectName(page, "headerDetails").visible, 2000, "the header did not fold");
        tryVerify(() => card.height < fullHeight / 2, 2000, "the card stayed " + card.height + " of " + fullHeight);
        verifyInHeader(page, card, "the space card");
        const bar = findByObjectName(card, "reclaimBar");
        // Once the fold has finished: half way it is still on its way down.
        tryCompare(bar, "height", Theme.tightSpacing, 2000, "the folded bar is a few pixels tall");
        const segment = findByObjectName(card, "reclaimSegment");
        const caption = findByObjectName(card, "reclaimCaption");
        verify(segment.width > 0, "the ticked groups show in the slim bar");
        verify(caption.text.startsWith("would be freed"), "the caption is about the ticks: " + caption.text);

        mouseClick(findByObjectName(page, "deselectAllButton"));
        tryCompare(segment, "width", 0, 2000, "the slim bar did not follow the selection");
        verify(caption.text.startsWith("available to free"), "the caption did not follow: " + caption.text);
        wait(Theme.arrivalTransitionDuration);
        verify(!findByObjectName(page, "headerDetails").visible, "changing the selection unfolded the header");
    }

    // A keypress moves contentY and nothing else; one notch past the
    // point where it folds, it folds and stays folded.
    function test_foldedHeaderIsStableJustPastTheThreshold() {
        const page = scrollablePage();
        const list = findByObjectName(page, "plansList");
        const details = findByObjectName(page, "headerDetails");
        list.contentY = list.originY + 40;
        tryVerify(() => !details.visible, 2000, "the header did not fold");
        const heights = [];
        for (let i = 0; i < 10; ++i) {
            wait(50);
            heights.push(page.header.height);
        }
        verify(heights.every((h) => h === heights[0]), "the header kept resizing: " + heights);
        verify(!details.visible, "the header unfolded by itself");
    }

    // An opened group is one frame round its header and its copies, not
    // a framed header over a second framed box; and hovering the header
    // lights it a little, in the rows' own hover shade, not the accent.
    function test_anOpenedGroupIsOneFrameAndHoverIsSubtle() {
        const engineCopy = artworkFixture.libraryCopy(testCase.fixtureEngineRoot);
        verify(engineCopy.length > 0, "the fixture copy must be made");
        const page = createTemporaryObject(enginePageComponent, testCase,
                                           {width: 1000, height: 700, enginePath: engineCopy});
        verify(page, "page did not instantiate");
        const list = findByObjectName(page, "plansList");
        tryCompare(list, "count", 1, 5000, "the scan never showed the fixture's group");
        waitForRendering(page);
        const frame = findByObjectName(list, "groupFrame");
        const header = findByObjectName(frame, "groupHeader");
        const copies = findByObjectName(frame, "groupCopies");
        verify(frame && header && copies, "the group's frame, header and copies were not found");
        const shade = header.background;
        verify(shade, "the header has no background");

        mouseMove(header, header.width / 2, header.height / 2);
        tryVerify(() => header.hovered, 2000, "the header never saw the pointer");
        verify(Qt.colorEqual(shade.color, Theme.rowHover),
               "hover shade is " + shade.color + ", not the rows' " + Theme.rowHover);
        if (screenshotDir) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/CleanupPage-group-hovered.png");
        }

        mouseClick(header, header.width / 2, header.height / 2);
        tryVerify(() => copies.visible && copies.height > 0, 2000, "the group did not open");
        waitForRendering(page);
        // The copies sit inside the one frame, which is as tall as both...
        const frameTop = frame.mapToItem(page, 0, 0).y;
        const copiesTop = copies.mapToItem(page, 0, 0).y;
        verify(copiesTop + copies.height <= frameTop + frame.height + 0.5,
               "the copies run out of the group's frame");
        compare(frame.height, header.height + copies.height, "the frame is not round header and copies");
        // ...and the copies have no frame of their own round them.
        verify(copies.border === undefined, "the copies are a framed box of their own");
        mouseMove(page, 1, 1);
        if (screenshotDir) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/CleanupPage-group-opened.png");
        }
    }

    // A look at the narrow case, since the failure this file exists for
    // was found in a screenshot and not in a number.
    function test_screenshot() {
        if (!screenshotDir) {
            skip("SEABASS_SCREENSHOT_DIR not set");
        }
        var page = createTemporaryObject(pageComponent, testCase, {width: 520, height: 660});
        waitForRendering(page);
        wait(100);
        grabImage(page).save(screenshotDir + "/CleanupPage-narrow.png");
    }

    // The page as the app shows it: inside a StackView, `levelsBelow`
    // pages up from the bottom (1 = pushed from Home, 2 = from a hub on
    // top of Home). The breadcrumb reads the stack's depth to decide
    // whether its middle segment is a link, so a page on its own cannot
    // show that.
    Component {
        id: crumbStackComponent
        StackView { width: testCase.width; height: testCase.height }
    }
    Component {
        id: crumbFillerComponent
        Item {}
    }
    function pushOnStack(levelsBelow, props) {
        const stack = createTemporaryObject(crumbStackComponent, testCase);
        for (let i = 0; i < levelsBelow; ++i) {
            stack.push(crumbFillerComponent, {}, StackView.Immediate);
        }
        return stack.push(pageComponent, props, StackView.Immediate);
    }

    function saveCrumbShot(page, name) {
        if (screenshotDir && screenshotDir.length > 0) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/crumb-" + name + ".png");
        }
    }

    // From Maintain's card on the home, and from Cues on Duplicate
    // Copies' suggestion, which the crumb leads back to.
    function test_breadcrumb_data() {
        return [
            {tag: "home", props: {}, below: 1, middle: "", link: false},
            {tag: "duplicates", props: {hubLabel: "Cues on Duplicate Copies"}, below: 2,
             middle: "Cues on Duplicate Copies", link: true},
        ];
    }
    function test_breadcrumb(data) {
        const page = pushOnStack(data.below, data.props);
        waitForRendering(page);
        const crumb = Breadcrumb.read(page);
        compare(crumb.stick, "TESTSTICK");
        compare(crumb.middle, data.middle);
        compare(crumb.middleIsLink, data.link);
        compare(crumb.title, "Clean Up Duplicates");
        saveCrumbShot(page, "cleanup-" + data.tag);
    }
    // #80: staging is the reversible step, so it asks nothing; a save that
    // landed whole is a toast, not a summary to close.
    function stagedPage() {
        const page = scrollablePage();
        const stage = findByObjectName(page, "stageButton");
        tryVerify(() => stage.enabled, 10000, "precondition: groups are selected and the scan is done");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(page.enginePath));
        verify(session !== null);
        compare(session.pendingCount, 0, "precondition: nothing staged");
        mouseClick(stage);
        return {page: page, session: session};
    }

    function test_stagingAsksNothing() {
        const t = stagedPage();
        tryVerify(() => t.session.pendingCount > 0, 5000, "the press staged the selected groups");
        const dialog = findChild(t.page, "confirmCleanupDialog");
        verify(dialog !== null, "precondition: the page's question is found");
        verify(!dialog.opened && !dialog.visible, "and asked nothing first");
    }

    // The one question left: a search hides some of the selected groups,
    // and staging takes only the shown ones unless asked for all.
    function test_aSearchHidingSelectedGroupsStillAsks() {
        const page = scrollablePage();
        const stage = findByObjectName(page, "stageButton");
        tryVerify(() => stage.enabled, 10000, "precondition: groups are selected and the scan is done");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(page.enginePath));
        findByObjectName(page, "searchField").text = "Song 12";
        const dialog = findChild(page, "confirmCleanupDialog");
        tryVerify(() => dialog.searchHidesSome, 5000, "precondition: the search hides selected groups");
        mouseClick(stage);
        tryCompare(dialog, "opened", true, 5000, "asked which groups");
        compare(session.pendingCount, 0, "nothing staged before the answer");
        verify(dialog.headline.indexOf("hides " + dialog.hiddenSelected + " of the ") > 0, dialog.headline);
        // The page selects groups, and the question counts what it selects.
        verify(dialog.headline.indexOf(" selected groups.") > 0, dialog.headline);
        const shown = dialog.shownSelected;
        verify(shown > 0);
        compare(dialog.acceptText, "Stage " + shown + (shown === 1 ? " Group" : " Groups") + " Matching the Search");
        dialog.accept();
        tryCompare(session, "pendingCount", shown, 5000, "only the groups the search shows");
    }

    function test_aCleanSaveIsSaidWithTheToast() {
        const t = stagedPage();
        tryVerify(() => t.session.pendingCount > 0, 5000, "precondition: staged");
        let summary = null;
        const done = (result) => { summary = result; };
        t.session.saveFinished.connect(done);
        t.session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        t.session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));
        verify(summary.written > 0 && summary.written === summary.total, JSON.stringify(summary));
        const toast = toastHost;
        verify(toast !== null, "the page has a toast");
        tryCompare(toast, "showing", true, 5000, "the save is said over the list");
        compare(toast.title,
                summary.written + (summary.written === 1 ? " group " : " groups ") + "cleaned up");
        wait(50);
        const dialog = findChild(t.page, "summaryDialog");
        verify(dialog === null || !dialog.visible, "no summary to close over a save that landed whole");
    }


    // #387: Save on a page with only duplicate groups staged runs in the
    // background, tagged for the window to report: the page stays free
    // (Back works while it writes), and says nothing itself when it lands.
    function test_aDuplicateSaveRunsInTheBackgroundAndTheWindowSaysIt() {
        const t = stagedPage();
        tryVerify(() => t.session.pendingCount > 0, 5000, "precondition: staged");
        let summary = null;
        let passiveWhileWriting = false;
        let backBlockedWhileWriting = false;
        const back = findChild(t.page, "backButton");
        verify(back !== null, "the page has its Back button");
        const seen = () => {
            if (t.session.writing && t.session.writingPassively) {
                passiveWhileWriting = true;
                if (!back.enabled) {
                    backBlockedWhileWriting = true;
                }
            }
        };
        t.session.stateChanged.connect(seen);
        const done = (result) => { summary = result; };
        t.session.saveFinished.connect(done);
        const overlay = findChild(t.page, "saveOverlay");
        verify(overlay !== null, "the page has its Save button");
        overlay.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        t.session.saveFinished.disconnect(done);
        t.session.stateChanged.disconnect(seen);
        compare(summary.error, "", JSON.stringify(summary));
        verify(passiveWhileWriting, "it ran in the background");
        compare(summary.backgroundTag, "dedup", "tagged for the window");
        verify(!backBlockedWhileWriting, "the page could be left meanwhile");
        wait(100);
        const toast = toastHost;
        verify(toast === null || !toast.showing, "the window says it, not the page");
        const dialog = findChild(t.page, "summaryDialog");
        verify(dialog === null || !dialog.visible, "and no summary of the page's own");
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
            property int includedCount: 0
            property int includedVisibleCount: 0
            property int changedSinceChosenCount: 0
            property int stagedCount: 0
            property int unreferencedFiles: 0
            property string includedWastedBytes: "0 B"
            property string totalWastedBytes: "0 B"
            property string totalWastedBytesHuman: "0 B"
            property string stickFreeBytes: "1 GB"
            property string stickTotalBytes: "58 GB"
            property string audioComparisonNote: ""
            property int groupsLeftOut: 0
            property string librariesUnread: ""
            property int groupsOffered: 0
            property string errorMessage: ""
            property string statusMessage: ""
            property var playlistNames: []
            property bool playlistRefused: false
            property var plans: ListModel {}
            signal scanCancelled()
            function rowTabbablePlan(i) {
                const p = plans.get(i);
                return !!p && !p.staged;
            }
            function hasOneLibrary(path) { return false; }
            function scan(format, path, playlist, text) {}
            function cancelScan() {}
            function search(text) {}
            function setIncluded(i, s) {}
            function setAllIncluded(s) {}
            function apply() {}
            function unstage(i) {}
            function unstageAll() {}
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

    function fakeCopy(i, suffix) {
        return {title: "Track " + i, artist: "An artist", side: "engine", bitrate: 320,
                durationMs: 300000, sizeHuman: "1 MB", artworkPath: "",
                filePath: "/nowhere/" + suffix + i + ".mp3", cues: [], sourceId: String(i),
                playlists: [], shownPath: "/nowhere/" + suffix + i + ".mp3", removedReason: ""};
    }

    function fakePlan(i, staged) {
        return {survivor: fakeCopy(i, "a"), toRemove: [fakeCopy(i, "b")],
                differs: false, hasUnpreservableDataAtRisk: false, unreferencedCount: 0,
                unreferencedHeldBackCount: 0, wastedBytesHuman: "1 MB", newCueCount: 0,
                included: false, staged: staged, stagedDescription: "", survivorReason: "",
                hasCuesOnUnalignedCopy: false, cuesLeftOut: 0, mixedFormats: false,
                mixedFormatsNote: "", alignmentNote: "", changedSinceChosen: false};
    }

    // #425: a group a save left alone says why it is back and not ticked, and
    // Select All says before it is pressed that it leaves the group out.
    function test_aGroupChangedSinceItWasChosenIsMarkedAndLeftOut() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase, {changedSinceChosenCount: 1});
        for (let i = 0; i < 3; ++i) {
            const plan = fakePlan(i, false);
            plan.changedSinceChosen = i === 1;
            fake.plans.append(plan);
        }
        const page = createTemporaryObject(pageComponent, testCase, {controllerForTesting: fake,
                                                                      width: 960, height: 660});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "plansList");
        tryVerify(() => list.count === 3 && list.itemAtIndex(2) !== null, 5000, "the rows are made");
        for (let i = 0; i < 3; ++i) {
            const note = findChild(list.itemAtIndex(i), "changedSinceChosenNote");
            verify(note !== null, "row " + i + " has the line");
            compare(note.visible, i === 1, "row " + i);
        }
        const all = findByObjectName(page, "selectAllButton");
        const dialog = findChild(page, "confirmSelectAllDialog");
        verify(dialog !== null);
        compare(all.enabled, true);
        compare(dialog.title, "Select All 2 Duplicate Groups?");
        verify(dialog.headline.startsWith("This marks 2 currently listed duplicate groups - "), dialog.headline);
        verify(dialog.detailText.startsWith("1 group changed on the stick since you chose it and is left out. "
                                            + "Look at it, then tick it on its own."), dialog.detailText);
        fake.changedSinceChosenCount = 3;
        compare(all.enabled, false, "nothing for it to select");
        verify(dialog.detailText.startsWith("3 groups changed on the stick since you chose them and are left out. "
                                            + "Look at them, then tick each on its own."), dialog.detailText);
        fake.changedSinceChosenCount = 0;
        compare(dialog.title, "Select All 3 Duplicate Groups?");
        verify(dialog.headline.startsWith("This marks all 3 currently listed duplicate groups - "), dialog.headline);
        verify(dialog.detailText.indexOf("changed on the stick") < 0, dialog.detailText);
        page.destroy();
        wait(0);
    }

    // #434: groups the scan left out are not "none found", and no tick.
    function test_groupsLeftOutAreNotCalledNone() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        const page = createTemporaryObject(pageComponent, testCase, {controllerForTesting: fake,
                                                                      width: 960, height: 660});
        verify(page !== null, "the page must instantiate");
        const empty = findChild(page, "nothingToCleanUp");
        verify(empty !== null);
        compare(empty.tone, "good");
        compare(empty.iconName, "checkmark");
        fake.audioComparisonNote = "The group of copies of \"A Song\" by An Artist is not offered: the library "
            + "entries on this stick spell a file name in different ways, and Seabass cannot tell that every spelling "
            + "leads to the same file. The group can be left as it is, Seabass changes nothing in it.";
        fake.groupsLeftOut = 1;
        compare(empty.tone, "info");
        compare(empty.iconName, "help-about");
        verify(empty.text.indexOf("none of them can be offered") >= 0, empty.text);
        if (screenshotDir) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/CleanupPage-left-out.png");
        }
        // A search that matches nothing hides the groups that are offered.
        fake.groupsOffered = 20;
        compare(empty.tone, "info");
        verify(empty.text.indexOf("matches your search") >= 0, empty.text);
        verify(empty.text.indexOf("none of them") < 0, empty.text);
    }

    // A library the scan could not read: an empty list is no all clear. No
    // tick; the library is named, and copies may be missing.
    function test_anUnreadLibraryIsNoAllClear_data() {
        return [{tag: "DeviceLibrary"}, {tag: "OneLibrary"}, {tag: "Engine DJ"}];
    }
    function test_anUnreadLibraryIsNoAllClear(data) {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        const page = createTemporaryObject(pageComponent, testCase, {controllerForTesting: fake,
                                                                      width: 960, height: 660});
        verify(page !== null, "the page must instantiate");
        const empty = findChild(page, "nothingToCleanUp");
        verify(empty !== null);
        compare(empty.iconName, "checkmark");
        fake.librariesUnread = "The " + data.tag + " library on this stick could not be read";
        fake.audioComparisonNote = fake.librariesUnread + ", so some duplicate copies may be missing from this "
            + "list, and files no library lists were not looked for. Check the stick, then scan again.";
        verify(empty.visible);
        compare(empty.tone, "info");
        compare(empty.iconName, "help-about");
        verify(empty.text.indexOf("The " + data.tag + " library on this stick could not be read") === 0, empty.text);
        verify(empty.text.indexOf("may be missing from this list") >= 0, empty.text);
        verify(empty.text.indexOf("No duplicate tracks") < 0, empty.text);
        verify(empty.text.indexOf("\u2014") < 0 && empty.text.indexOf("--") < 0, empty.text);
        const note = findChild(page, "audioComparisonNote");
        verify(note !== null && note.visible, "the note names it too");
    }

    // A playlist that is not on the stick falls back to all tracks. One
    // that reads like another is refused, and stays (#324): the page must
    // not run over the whole library in its place, taking the reason away.
    function test_aRefusedPlaylistStays() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        const page = createTemporaryObject(pageComponent, testCase, {controllerForTesting: fake,
                                                                      width: 960, height: 660});
        verify(page !== null, "the page must instantiate");
        page.selectedPlaylistName = "Odd/Kid";
        fake.playlistNames = ["Odd/Kid (Kid in Odd)", "Odd/Kid (top level)"];
        fake.errorMessage = "Two playlists on this stick read \"Odd/Kid\"";
        fake.playlistRefused = true;
        page.dropMissingPlaylist();
        compare(page.selectedPlaylistName, "Odd/Kid");
        fake.errorMessage = "The library could not be read";
        fake.playlistRefused = false;
        page.dropMissingPlaylist();
        compare(page.selectedPlaylistName, "");
    }

    // Tab and Shift+Tab reach every row of a list longer than the page,
    // in order, with the focused control checked after every key press
    // and fully in view, and at either end the focus leaves the list
    // (#268).
    function test_tabWalksEveryRowOfALongList() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 60; ++i) {
            fake.plans.append(fakePlan(i, false));
        }
        const page = createTemporaryObject(pageComponent, testCase, {controllerForTesting: fake,
                                                                      width: 960, height: 660});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "plansList");
        verify(list !== null);
        tryVerify(() => list.count === 60 && list.contentHeight > list.height + 1, 5000, "a long list");
        tryVerify(() => list.itemAtIndex(0) !== null, 2000, "the first row is made");
        const expected = [];
        for (let i = 0; i < 60; ++i) {
            expected.push({row: i, name: "groupIncluded"});
        }
        TabWalk.walkSequence(testCase, list, expected, 1);
        TabWalk.tabOut(testCase, list, 1, "Tab after the last row leaves the list");
        TabWalk.walkSequence(testCase, list, expected.slice().reverse(), -1);
        TabWalk.tabOut(testCase, list, -1, "Shift+Tab before the first row leaves the list");
        page.destroy();
        wait(0);
    }

    // The list gets shorter after the walk has scrolled to a box (the
    // page header unfolding eases over a few hundred milliseconds): the
    // box that has the keyboard stays in view above the bottom margin.
    function test_theFocusedBoxStaysInViewWhenTheListGetsShorter() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 60; ++i) {
            fake.plans.append(fakePlan(i, false));
        }
        const page = createTemporaryObject(pageComponent, testCase, {controllerForTesting: fake,
                                                                      width: 960, height: 660});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "plansList");
        verify(list !== null);
        tryVerify(() => list.count === 60 && list.contentHeight > list.height + 1, 5000, "a long list");
        const below = createTemporaryObject(belowButtonComponent, testCase, {});
        verify(below !== null);
        below.forceActiveFocus(Qt.OtherFocusReason);
        TabWalk.press(testCase, -1);
        const box = findChild(list.itemAtIndex(59), "groupIncluded");
        verify(box !== null && box.activeFocus, "the last box has the keyboard");
        verify(TabWalk.inView(list, box), "the last box is in view");
        for (const h of [620, 580, 540, 500]) {
            const before = list.height;
            page.height = h;
            tryVerify(() => list.height < before, 2000, "the list got shorter at " + h);
            verify(TabWalk.inView(list, box), "the box is still in view at " + h);
        }
        tryVerify(() => list.height < 500, 2000, "the list got shorter");
        tryVerify(() => TabWalk.inView(list, box), 2000, "the box is still in view above the bottom margin");
        page.destroy();
        wait(0);
    }

    // Staged and unstaged groups mixed: the staged row's Unstage button
    // is part of the walk, in its place (#268).
    function test_tabWalksStagedAndUnstagedRowsMixed() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 30; ++i) {
            fake.plans.append(fakePlan(i, i % 2 === 0));
        }
        const page = createTemporaryObject(pageComponent, testCase, {controllerForTesting: fake,
                                                                      width: 960, height: 660});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "plansList");
        verify(list !== null);
        tryVerify(() => list.count === 30 && list.contentHeight > list.height + 1, 5000, "a long list");
        tryVerify(() => list.itemAtIndex(0) !== null, 2000, "the first row is made");
        // A staged row's tick is disabled, its Unstage button is the
        // usable one; an unstaged row's tick is.
        const expected = [];
        for (let i = 0; i < 30; ++i) {
            expected.push({row: i, name: i % 2 === 0 ? "unstageButton" : "groupIncluded"});
        }
        TabWalk.walkSequence(testCase, list, expected, 1);
        TabWalk.walkSequence(testCase, list, expected.slice().reverse(), -1);
        page.destroy();
        wait(0);
    }

    // An opened group's copies belong to that row: their cards' Play
    // buttons are walked in visual order, forwards and back (#268).
    function test_tabOpenedGroupWalksTheCardsPlayButtons() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 12; ++i) {
            fake.plans.append(fakePlan(i, false));
        }
        const page = createTemporaryObject(pageComponent, testCase, {controllerForTesting: fake,
                                                                      width: 960, height: 660});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "plansList");
        verify(list !== null);
        tryVerify(() => list.count === 12 && list.contentHeight > list.height + 1, 5000, "a long list");
        tryVerify(() => list.itemAtIndex(0) !== null, 2000, "the first row is made");
        const row0 = list.itemAtIndex(0);
        verify(row0 !== null);
        mouseClick(findChild(row0, "groupHeader"));
        tryVerify(() => row0.expanded === true, 2000, "the group opened");
        waitForRendering(page);
        tryVerify(() => !isPolishScheduled(page.Window.window), 2000, "the opened group is laid out");
        wait(0);
        const expected = [{row: 0, name: "groupIncluded"},
                          {row: 0, name: "cardPlayButton", n: 0},
                          {row: 0, name: "cardPlayButton", n: 1}];
        for (let i = 1; i < 12; ++i) {
            expected.push({row: i, name: "groupIncluded"});
        }
        TabWalk.walkSequence(testCase, list, expected, 1);
        TabWalk.tabOut(testCase, list, 1, "Tab after the last row leaves the list");
        TabWalk.walkSequence(testCase, list, expected.slice().reverse(), -1);
        TabWalk.tabOut(testCase, list, -1, "Shift+Tab before the first row leaves the list");
        page.destroy();
        wait(0);
    }

    // Coming in from outside: Tab from the control above the list lands
    // on the first row and Shift+Tab from a control below it on the last,
    // wherever the list is scrolled to (#268).
    function test_tabEntersTheListFromOutsideAtEitherEnd() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 60; ++i) {
            fake.plans.append(fakePlan(i, false));
        }
        fake.includedCount = 1;
        const page = createTemporaryObject(pageComponent, testCase, {controllerForTesting: fake,
                                                                      width: 960, height: 660});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "plansList");
        verify(list !== null);
        tryVerify(() => list.count === 60 && list.contentHeight > list.height + 1, 5000, "a long list");
        tryVerify(() => list.itemAtIndex(0) !== null, 2000, "the first row is made");
        const above = TabWalk.findButton(page, "Stage to Deduplicate");
        verify(above !== null && above.visible && above.enabled, "the control above the list");
        const below = createTemporaryObject(belowButtonComponent, testCase, {});
        verify(below !== null);
        const firstBox = () => findChild(list.itemAtIndex(0), "groupIncluded");
        const lastBox = () => findChild(list.itemAtIndex(59), "groupIncluded");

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

    // #616: a group's title gives way to its badges, and they go onto more lines.
    function test_aGroupsBadgesFitTheLeastWidth() {
        const page = openGroupPage(groupPage("folderA/Duplicate Song.flac", "folderB/Duplicate Song.mp3"));
        for (const data of NarrowWindow.mainWindows()) {
            NarrowWindow.show(testCase, page, SystemFontMetrics, data);
            const header = findByObjectName(findByObjectName(page, "plansList"), "groupHeader");
            verify(header !== null, "the group shows");
            compare(NarrowWindow.settledProblems(testCase, header, ["groupIncluded", "groupBadges", "mixedFormatsBadge"], 0),
                    "", data.tag);
        }
    }
}
