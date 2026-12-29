// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "WheelStep.js" as WheelStep

// The sync page's rows from the fifteenth case on: covers, folds, section
// counts, conflicts, the per-playlist asks and the screenshots. The first
// fourteen are in tst_RekordboxExportSyncPage.qml (split 2026-12-20: one file
// took 263 s to 335 s per style lane).
TestCase {
    id: testCase
    name: "RekordboxExportSyncRows"
    width: 1200
    height: 800
    visible: true
    when: windowShown

    AppSettingsController { id: realAppSettings }
    PlaybackController { id: realPlayback }

    SignalSpy {
        id: cuesAtZeroSpy
        signalName: "cuesAtZeroRequested"
    }

    // tests/qml/ -> tests/fixtures/anonymized_library (see tst_JunkCuePage).
    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    // RekordboxExportSyncListModel's roles (Qt::UserRole + 1 onwards), for
    // reading rows that are not in view.
    readonly property var role: ({
        section: 257, sectionIndex: 258, kind: 259, key: 260, title: 261, artist: 262, detail: 263,
        reason: 264, isConflict: 265, rekordboxChoiceLabel: 266, engineChoiceLabel: 267, resolvedSide: 268,
        included: 269, dependsOn: 270, staged: 271, stagedDescription: 272, direction: 273, fromConflict: 274,
        details: 275, hasTrack: 276, artworkPath: 277, fallbackArtworkPath: 278, cueSides: 279, playTrack: 280,
    })

    Component {
        id: pageComponent
        RekordboxExportSyncPage {
            width: 1180
            height: 780
            stickLabel: "TESTSTICK"
            rekordboxPath: ""
            enginePath: ""
            appSettingsController: realAppSettings
            playbackController: realPlayback
        }
    }

    // The numbers above are rekordbox_export_sync_controller_test's, which
    // runs with Experimental off and so copies no analysis. Copying is on
    // by default (#178), and with Experimental on here it would add the
    // fixture's analysis conflicts (#136); switched off for every case,
    // as someone may have it, and put back after.
    property var analysisCopyWas: []
    function initTestCase() {
        analysisCopyWas = [realAppSettings.copyBeatGridsOnSync, realAppSettings.copyWaveformsOnSync];
        realAppSettings.copyBeatGridsOnSync = false;
        realAppSettings.copyWaveformsOnSync = false;
    }
    function cleanupTestCase() {
        realAppSettings.copyBeatGridsOnSync = analysisCopyWas[0];
        realAppSettings.copyWaveformsOnSync = analysisCopyWas[1];
    }
    function init() {
        failOnWarning(/TypeError/);
        failOnWarning(/ReferenceError/);
        failOnWarning(/is not a function/);
        failOnWarning(/Unable to assign/);
        failOnWarning(/Cannot read property/);
    }

    // withCovers: every Engine track names one real cover on the copy
    // (StickFixture::stickCopyWithEngineCovers). fresh: a copy of its own,
    // for a test that saves to the stick, and every other test shares one
    // copy per variant, so the process-wide catalog cache serves each
    // analysis after the first from RAM instead of re-reading the stick
    // (a copy of the fixture costs several seconds here, and this file
    // opens a page nineteen times). The shared copy is never written
    // through: a test that saves passes fresh and gets a copy of its own.
    property string sharedStick: ""
    property string sharedStickWithCovers: ""
    function openOnAFreshCopy(withCovers, fresh) {
        let stick;
        if (fresh) {
            stick = withCovers ? stickFixture.stickCopyWithEngineCovers(testCase.fixtureRoot)
                               : stickFixture.stickCopy(testCase.fixtureRoot);
            verify(stick.length > 0, "the fixture must copy");
        } else if (withCovers) {
            if (sharedStickWithCovers === "") {
                sharedStickWithCovers = stickFixture.stickCopyWithEngineCovers(testCase.fixtureRoot);
                verify(sharedStickWithCovers.length > 0, "the fixture must copy");
            }
            stick = sharedStickWithCovers;
        } else {
            if (sharedStick === "") {
                sharedStick = stickFixture.stickCopy(testCase.fixtureRoot);
                verify(sharedStick.length > 0, "the fixture must copy");
            }
            stick = sharedStick;
        }
        // A tick stages (#570), and the session outlives the page: what the
        // test before this one left there is not this one's.
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(stick + "/PIONEER"));
        if (session !== null && session.pendingCount > 0) {
            session.discard();
        }
        const page = createTemporaryObject(pageComponent, testCase,
            {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        verify(page !== null, "the page must instantiate");
        tryVerify(() => page.controller.analyzed || page.controller.errorMessage.length > 0, 120000,
                  "the analysis lands");
        tryCompare(page.controller, "busy", false, 120000);
        compare(page.controller.errorMessage, "");
        waitForRendering(page);
        // The header's description takes its height a polish after the
        // analysis lands; on a slow build that is after the first frame.
        tryVerify(() => findChild(page.header, "headerDetails").visible, 5000, "the header lays out");
        return page;
    }

    function listOf(page) {
        return findChild(page, "rowsList");
    }
    function rowData(page, i, name) {
        const rows = page.controller.rows;
        return rows.data(rows.index(i, 0), testCase.role[name]);
    }
    function rowCount(page) {
        return page.controller.rows.rowCount();
    }
    function firstRowWhere(page, predicate) {
        for (let i = 0; i < rowCount(page); ++i) {
            if (predicate(i)) {
                return i;
            }
        }
        return -1;
    }
    function rowsDependingOn(page, key) {
        const out = [];
        for (let i = 0; i < rowCount(page); ++i) {
            if (rowData(page, i, "dependsOn").indexOf(key) >= 0) {
                out.push(i);
            }
        }
        return out;
    }
    // The delegate of model row i, scrolled into view: the view's index
    // differs past a folded section (page.viewIndexOf).
    function rowItem(page, i) {
        const list = listOf(page);
        const v = page.viewIndexOf(i);
        verify(v >= 0, "row " + i + " is in the view, not folded away");
        list.positionViewAtIndex(v, ListView.Beginning);
        waitForRendering(list);
        const item = list.itemAtIndex(v);
        verify(item !== null, "row " + i + " is in view");
        return item;
    }
    // A section header, scrolled into view with its first row.
    function sectionHeader(page, name) {
        const first = firstRowWhere(page, (i) => rowData(page, i, "section") === name);
        verify(first >= 0, name + " has rows");
        const list = listOf(page);
        list.positionViewAtIndex(page.viewIndexOf(first), ListView.Center);
        waitForRendering(list);
        const header = findChildWhere(list, (o) => o.objectName === "sectionHeader_" + name && o.visible);
        verify(header !== null, "the " + name + " header is up");
        return header;
    }
    function sectionCountText(page, name) {
        return findChild(sectionHeader(page, name), "sectionCount").text;
    }
    function leftOf(page, item) {
        return Math.round(item.mapToItem(page, 0, 0).x);
    }
    // The new playlist's create: the first row of the playlists section.
    function createRow(page) {
        const create = firstRowWhere(page, (i) => rowData(page, i, "kind") === "createPlaylist");
        verify(create >= 0, "the fixture proposes a playlist");
        return create;
    }

    function findChildrenWhere(item, predicate) {
        let out = [];
        if (predicate(item)) {
            out.push(item);
        }
        for (let i = 0; i < item.children.length; ++i) {
            out = out.concat(findChildrenWhere(item.children[i], predicate));
        }
        return out;
    }
    function findChildWhere(item, predicate) {
        const all = findChildrenWhere(item, predicate);
        return all.length > 0 ? all[0] : null;
    }

    Component {
        id: matchingControllerComponent
        QtObject {
            property var rows: null
            readonly property var sectionCounts: ({})
            readonly property var sectionCheckedCounts: ({})
            readonly property var categoryCounts: ({})
            property bool analyzed: true
            property bool busy: false
            property bool writing: false
            property bool canUndo: false
            property bool onlyCues: false
            property bool cuesDiffer: false
            property bool proposalEmpty: true
            property bool canRememberExport: false
            property bool hasBaseline: true
            property bool canStage: false
            property bool scanCancellable: false
            property int checkedCount: 0
            property int conflictCount: 0
            property int openAnswerCount: 0
            property int startCueOverEngineCount: 0
            property int stagedCount: 0
            property int scanCurrent: 0
            property int scanTotal: 0
            property string scanLabel: ""
            property string errorMessage: ""
            property string statusMessage: ""
            property string introText: ""
            property string tracksLeftOutNote: ""
            readonly property var legendTexts: ({})
            property int chooseCalls: 0
            property int rememberCalls: 0
            signal scanCancelled()
            signal recordSaved(string text)
            function analyze() {}
            function cancelScan() {}
            function setIncluded() {}
            function setSectionIncluded() {}
            function resolveConflict() {}
            function clearConflictResolution() {}
            function resolveAllConflicts() {}
            function keepEngineForTheRest() {}
            function clearAllConflictResolutions() {}
            readonly property var safeCounts: ({safe: 0, left: 0, removals: 0, orders: 0})
            function includeSafe() { chooseCalls++; }
            function selectNone() { chooseCalls++; }
            function undoLastOperation() {}
            function rememberExport() { rememberCalls++; }
        }
    }

    function shownBySection(page) {
        // Through the page's rowItems(), never rowsModel.items.get():
        // see there.
        const items = page.rowItems();
        const out = {};
        for (let i = 0; i < items.length; ++i) {
            const item = items[i];
            // The model's own role: an item's model object is stale for a
            // row without a delegate.
            const name = rowData(page, i, "section");
            if (!(name in out)) {
                out[name] = 0;
            }
            if (item.inShown) {
                ++out[name];
            }
        }
        return out;
    }
    function expectedShown(page, name, count) {
        return page.isCollapsed(name) ? Math.min(count, 1) : count;
    }
    function foldEverySectionAndBack(page) {
        const counts = page.controller.sectionCounts;
        for (const name of page.sectionOrder) {
            const count = counts[name] || 0;
            if (count === 0) {
                continue;
            }
            const before = shownBySection(page);
            const startFolded = page.isCollapsed(name);
            page.toggleSection(name);
            page.toggleSection(name);
            compare(page.isCollapsed(name), startFolded);
            if (startFolded) {
                // Open it to look, then fold it back.
                page.toggleSection(name);
            }
            const after = shownBySection(page);
            compare(after[name], count, name + " shows all its " + count + " rows unfolded");
            for (const other of page.sectionOrder) {
                if (other !== name) {
                    compare(after[other] || 0, before[other] || 0, other + " is untouched by " + name + "'s fold");
                }
            }
            // The first few rows that came back are drawn.
            const first = firstRowWhere(page, (i) => rowData(page, i, "section") === name);
            for (let i = first; i < first + Math.min(count, 5); ++i) {
                const item = rowItem(page, i);
                verify(item.visible && item.height > 0, name + " row " + i + " is drawn");
                // Drawn as itself: the delegate's section and title are
                // the model's for that row.
                compare(item.section, name, "row " + i + "'s delegate says its section");
                compare(item.title, rowData(page, i, "title"), "row " + i + "'s delegate shows its title");
            }
            if (startFolded) {
                page.toggleSection(name);
                compare(shownBySection(page)[name], 1, name + " folds back to its shell");
            }
        }
    }

    Component {
        id: fakeControllerComponent
        QtObject {
            property var rows: null
            // Bumped by a test after it resets rows: the counts follow.
            property int resets: 0
            readonly property var sectionCounts: {
                resets;
                const counts = {};
                for (let i = 0; i < rows.rowCount(); ++i) {
                    const name = rows.data(rows.index(i, 0), testCase.role.section);
                    counts[name] = (counts[name] || 0) + 1;
                }
                return counts;
            }
            readonly property var sectionCheckedCounts: ({})
            readonly property var categoryCounts: ({})
            property bool analyzed: true
            property bool busy: false
            property bool writing: false
            property bool canUndo: false
            property bool onlyCues: false
            property bool cuesDiffer: false
            property bool proposalEmpty: false
            property bool canRememberExport: false
            property bool hasBaseline: true
            property bool scanCancellable: false
            property int checkedCount: 0
            property int conflictCount: 1
            property int keptOutCount: 0
            property bool keptOutShown: false
            property var kept: []
            property int showCalls: 0
            function setKeptOut(row, out) { kept = kept.concat([[row, out]]); }
            function showKeptOut() { ++showCalls; }
            property int openAnswerCount: 1
            property int stagedCount: 0
            property int scanCurrent: 0
            property int scanTotal: 0
            property string scanLabel: ""
            property string errorMessage: ""
            property string statusMessage: ""
            property string introText: ""
            property string tracksLeftOutNote: ""
            readonly property var legendTexts: ({})
            signal scanCancelled()
            function analyze() {}
            function cancelScan() {}
            function setIncluded() {}
            function setSectionIncluded() {}
            function resolveConflict() {}
            function clearConflictResolution() {}
            function resolveAllConflicts() {}
            function keepEngineForTheRest() {}
            function clearAllConflictResolutions() {}
            function includeSafe() {}
            function selectNone() {}
            function undoLastOperation() {}
        }
    }
    function shownGroup(page) {
        const groups = page.rowsModel.groups;
        for (let i = 0; i < groups.length; ++i) {
            if (groups[i].name === "shown") {
                return groups[i];
            }
        }
        return null;
    }
    function expectedShownTotal(page) {
        const counts = {};
        for (const name of page.controller.rows.rowSections()) {
            counts[name] = (counts[name] || 0) + 1;
        }
        let total = 0;
        for (const name in counts) {
            total += expectedShown(page, name, counts[name]);
        }
        return total;
    }
    function openOnLargeRows() {
        const rows = stickFixture.emptyExportSyncRows();
        const fake = createTemporaryObject(fakeControllerComponent, testCase, {rows: rows});
        const page = createTemporaryObject(pageComponent, testCase, {controller: fake});
        verify(page !== null);
        waitForRendering(page);
        return {rows: rows, fake: fake, page: page};
    }
    function fillLargeRows(opened) {
        stickFixture.fillLargeExportSyncRows(opened.rows);
        ++opened.fake.resets;
        const shown = shownGroup(opened.page);
        tryVerify(() => shown.count === expectedShownTotal(opened.page), 2000, "the folds land");
        waitForRendering(opened.page);
        wait(50);
        waitForRendering(opened.page);
    }

    function expectAtTheTop(page, when) {
        const list = listOf(page);
        compare(list.contentY, list.originY, when + ": the list is at its top");
        const header = findChildWhere(list, (o) => o.objectName === "sectionHeader_conflicts" && o.visible);
        verify(header !== null, when + ": the first section's header is built");
        verify(Math.abs(header.y - list.contentY) < 1, when + ": the first header is at the top, " + header.y
               + " against " + list.contentY);
        compare(list.indexAt(list.width / 2, list.contentY + header.height + 1), 0,
                when + ": the first row under it");
        const first = list.itemAtIndex(0);
        verify(first !== null);
        compare(first.modelRow, 0);
        compare(first.section, "conflicts");
    }
    function test_oneLeftLine() {
        const page = openOnAFreshCopy();
        const crumb = findChild(page.header, "breadcrumb");
        compare(leftOf(page, crumb), Theme.pageMargin);
        compare(leftOf(page, findChild(page.header, "introLabel")), Theme.pageMargin);
        compare(leftOf(page, findChild(page.header, "legendChip")), Theme.pageMargin);
        compare(leftOf(page, listOf(page)), Theme.pageMargin);
        const header = sectionHeader(page, "membership");
        const sectionBox = findChild(header, "sectionCheck_membership");
        compare(leftOf(page, sectionBox.indicator), Theme.pageMargin);
        const create = createRow(page);
        compare(leftOf(page, findChild(rowItem(page, create), "rowCheck").indicator), Theme.pageMargin);
        // Their padding is every side's, under any style: FluentWinUI3 sets
        // leftPadding itself, which outweighs a plain `padding: 0`, and put
        // both boxes 4 px off the line on Windows.
        for (const control of [sectionBox, findChild(rowItem(page, create), "rowCheck"),
                               findChild(header, "sectionChevron")]) {
            verify(control !== null);
            compare([control.leftPadding, control.rightPadding, control.topPadding, control.bottomPadding].join(),
                    "0,0,0,0", control.objectName + "'s padding");
        }
        // A row gap between the box and the chip, and the section's title
        // over its rows' chips.
        const chip = findChild(rowItem(page, create), "directionChip");
        const box = findChild(rowItem(page, create), "rowCheck");
        verify(leftOf(page, chip) - (leftOf(page, box.indicator) + box.indicator.width) >= Theme.rowSpacing,
               "chip at " + leftOf(page, chip) + ", box ends at " + (leftOf(page, box.indicator) + box.indicator.width));
        compare(leftOf(page, findChild(sectionHeader(page, "membership"), "sectionTitle")),
                leftOf(page, findChild(rowItem(page, firstRowWhere(page, (i) => rowData(page, i, "section") === "membership")),
                                       "directionChip")));
        // A section without a box puts its title on the line.
        compare(leftOf(page, findChild(sectionHeader(page, "conflicts"), "sectionTitle")), Theme.pageMargin);
        // Every title in one column, whatever the row carries.
        const kept = firstRowWhere(page, (i) => rowData(page, i, "section") === "engineOwnKept");
        page.toggleSection("engineOwnKept");
        compare(leftOf(page, findChild(rowItem(page, kept), "rowTitle")),
                leftOf(page, findChild(rowItem(page, create), "rowTitle")));
        compare(leftOf(page, findChild(rowItem(page, 0), "rowTitle")), leftOf(page, findChild(rowItem(page, create), "rowTitle")));
    }

    function test_trackRowsShowTheirCovers() {
        const page = openOnAFreshCopy(true);
        // A conflict about an Engine row rekordbox no longer lists:
        // Engine's copy, so Engine's cover.
        const first = firstRowWhere(page, (i) => rowData(page, i, "kind") === "conflict" && rowData(page, i, "hasTrack"));
        verify(first >= 0);
        const url = rowData(page, first, "artworkPath");
        verify(url.indexOf("file:") === 0, url);
        verify(url.indexOf("seabass-test-cover.png") > 0, url);
        let item = rowItem(page, first);
        const slot = findChild(item, "rowCoverSlot");
        verify(slot.visible);
        const art = findChild(item, "rowArtwork");
        compare(art.source.toString(), url);
        tryCompare(art, "showing", "source", 5000, "the cover loads");
        verify(findChild(art, "artworkImage").sourceSize.width > 0, "decoded at the size it is drawn");
        compare(slot.width, page.coverSide);
        // A membership's track is rekordbox's, whose cover the fixture
        // names but does not have (the anonymizer strips the images): the
        // load fails and the placeholder square shows, never a broken frame.
        const member = firstRowWhere(page, (i) => rowData(page, i, "kind") === "addMember");
        const memberUrl = rowData(page, member, "artworkPath");
        verify(memberUrl.indexOf("/PIONEER/Artwork/") > 0, memberUrl);
        item = rowItem(page, member);
        verify(findChild(item, "rowCoverSlot").visible, "the placeholder square");
        const memberArt = findChild(item, "rowArtwork");
        compare(memberArt.source.toString(), memberUrl);
        tryCompare(memberArt, "sourceFailed", true, 5000, "the named file is not there");
        compare(memberArt.showing, "");
        // A playlist's row: no slot drawn, its title in the same column.
        const create = createRow(page);
        compare(rowData(page, create, "hasTrack"), false);
        compare(rowData(page, create, "artworkPath"), "");
        const createItem = rowItem(page, create);
        compare(findChild(createItem, "rowCoverSlot").visible, false);
        compare(leftOf(page, findChild(createItem, "rowTitle")), leftOf(page, findChild(rowItem(page, member), "rowTitle")));
        if (screenshotDir && screenshotDir.length > 0) {
            listOf(page).positionViewAtBeginning();
            const headerDetails = findChild(page.header, "headerDetails");
            tryVerify(() => headerDetails.visible && headerDetails.height === headerDetails.implicitHeight, 2000);
            tryCompare(findChild(rowItem(page, first), "rowArtwork"), "showing", "source", 5000);
            waitForRendering(page);
            wait(300);
            grabImage(page).save(screenshotDir + "/rekordbox-export-sync-page-covers.png");
        }
    }

    function test_everySectionFoldsAndUnfoldsToItsRows() {
        const page = openOnAFreshCopy();
        const counts = page.controller.sectionCounts;
        const shown = shownBySection(page);
        for (const name of page.sectionOrder) {
            compare(shown[name] || 0, expectedShown(page, name, counts[name] || 0), name + " at the start");
        }
        foldEverySectionAndBack(page);
        // And with an answer's rows after the conflicts: every conflict
        // answered toward rekordbox adds removal rows to their section.
        page.controller.resolveAllConflicts(true);
        tryVerify(() => (page.controller.sectionCounts["tracksToRemove"] || 0) > 0, 2000);
        wait(50);
        const answered = page.controller.sectionCounts;
        const shownAnswered = shownBySection(page);
        for (const name of page.sectionOrder) {
            compare(shownAnswered[name] || 0, expectedShown(page, name, answered[name] || 0),
                    name + " after the answers");
        }
        foldEverySectionAndBack(page);
    }

    // "Leave Out" on a row, and the one line that counts what was left out.
    function test_leaveOutIsARowsOwnButton() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase,
                                           {rows: stickFixture.handBuiltExportSyncRows()});
        const page = createTemporaryObject(pageComponent, testCase, {controller: fake});
        verify(page !== null);
        waitForRendering(page);
        const at = page.controller.rows.rowSections().indexOf("playlists");
        verify(at >= 0);
        const button = findChild(rowItem(page, at), "keepOutButton");
        verify(button !== null && button.visible);
        compare(button.text, "Leave Out");
        mouseClick(button);
        compare(fake.kept, [[at, true]]);
        const line = findChild(page, "keptOutRow");
        compare(line.visible, false, "nothing is left out");
        fake.keptOutCount = 1;
        verify(line.visible);
        compare(findChild(page, "keptOutText").text, "1 change is left out until rekordbox changes it.");
        fake.keptOutCount = 3;
        compare(findChild(page, "keptOutText").text, "3 changes are left out until rekordbox changes them.");
        // The line has only just appeared: a click aims at where it is laid out.
        verify(waitForPolish(testCase.Window.window));
        mouseClick(findChild(page, "showKeptOutButton"));
        compare(fake.showCalls, 1);
        fake.keptOutShown = true;
        compare(findChild(page, "showKeptOutButton").visible, false);
    }

    function test_everySectionFoldsAndUnfoldsOnHandBuiltRows() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase,
                                           {rows: stickFixture.handBuiltExportSyncRows()});
        const page = createTemporaryObject(pageComponent, testCase, {controller: fake});
        verify(page !== null);
        waitForRendering(page);
        compare(fake.sectionCounts["playlists"], 4);
        compare(fake.sectionCounts["cuesToEngine"], 3);
        const shown = shownBySection(page);
        for (const name of page.sectionOrder) {
            compare(shown[name] || 0, expectedShown(page, name, fake.sectionCounts[name] || 0), name + " at the start");
        }
        foldEverySectionAndBack(page);
        // Through the header, as a person does it: fold Playlists, then
        // open it again from its chevron.
        mouseClick(findChild(sectionHeader(page, "playlists"), "sectionChevron"));
        compare(shownBySection(page)["playlists"], 1);
        mouseClick(findChild(sectionHeader(page, "playlists"), "sectionChevron"));
        compare(shownBySection(page)["playlists"], 4, "Playlists opens to its four rows");
        mouseClick(findChild(sectionHeader(page, "cuesToEngine"), "sectionTitle"));
        mouseClick(findChild(sectionHeader(page, "cuesToEngine"), "sectionTitle"));
        compare(shownBySection(page)["cuesToEngine"], 3, "Cues to Engine DJ opens to its three rows");
        // Every section folded through its header, then each opened again.
        for (const name of page.sectionOrder) {
            if ((fake.sectionCounts[name] || 0) > 0 && !page.isCollapsed(name)) {
                mouseClick(findChild(sectionHeader(page, name), "sectionChevron"));
            }
        }
        for (const name of page.sectionOrder) {
            const count = fake.sectionCounts[name] || 0;
            if (count === 0) {
                continue;
            }
            compare(shownBySection(page)[name], 1, name + " folded");
            mouseClick(findChild(sectionHeader(page, name), "sectionChevron"));
            compare(page.isCollapsed(name), false, name + " opened");
            compare(shownBySection(page)[name], count, name + " opens to its rows");
            const first = firstRowWhere(page, (i) => rowData(page, i, "section") === name);
            for (let i = first; i < first + count; ++i) {
                const item = rowItem(page, i);
                verify(item.visible && item.height > 0, name + " row " + i + " is drawn");
                // Drawn as itself: the delegate's section and title are
                // the model's for that row.
                compare(item.section, name, "row " + i + "'s delegate says its section");
                compare(item.title, rowData(page, i, "title"), "row " + i + "'s delegate shows its title");
            }
        }
    }

    function test_theViewNeverLosesARowDuringTheOpen() {
        const opened = openOnLargeRows();
        const page = opened.page;
        const list = listOf(page);
        const shown = shownGroup(page);
        verify(shown !== null);
        compare(shown.count, 0);
        const counts = [];
        const positions = [];
        const onCount = () => counts.push(shown.count);
        const onMove = () => positions.push(Math.round(list.contentY) + "/" + Math.round(list.originY));
        shown.countChanged.connect(onCount);
        list.contentYChanged.connect(onMove);
        list.originYChanged.connect(onMove);
        fillLargeRows(opened);
        shown.countChanged.disconnect(onCount);
        list.contentYChanged.disconnect(onMove);
        list.originYChanged.disconnect(onMove);
        const total = expectedShownTotal(page);
        console.log("rows " + page.rowsModel.items.count + ", shown at the end " + total + ", shown over the open: "
                    + JSON.stringify(counts) + ", contentY/originY over the open: " + JSON.stringify(positions));
        compare(page.rowsModel.items.count, 3060);
        compare(total, 3060 - 1297, "1297 rows folded away at the start");
        verify(counts.length > 0, "the view took the rows");
        for (let i = 1; i < counts.length; ++i) {
            verify(counts[i] >= counts[i - 1], "the view lost rows during the open: " + JSON.stringify(counts));
        }
        verify(Math.max(...counts) <= total, "the view held rows a fold then took out: " + JSON.stringify(counts));
        compare(list.count, total);
    }

    function test_opensAtTheTopAndStaysThereThroughAReset() {
        const opened = openOnLargeRows();
        const page = opened.page;
        const list = listOf(page);
        fillLargeRows(opened);
        console.log("after the open: contentY " + list.contentY + ", originY " + list.originY);
        expectAtTheTop(page, "on open");
        // Engine's own opened by hand, the list scrolled down it, then the
        // rows analysed again.
        page.toggleSection("engineOwnKept");
        compare(shownBySection(page)["engineOwnKept"], 1000);
        const kept = firstRowWhere(page, (i) => rowData(page, i, "section") === "engineOwnKept");
        list.positionViewAtIndex(page.viewIndexOf(kept), ListView.Beginning);
        waitForRendering(list);
        verify(list.contentY > list.originY + 1000, "scrolled down: " + list.contentY);
        const group = shownGroup(page);
        const counts = [];
        const onCount = () => counts.push(group.count);
        group.countChanged.connect(onCount);
        fillLargeRows(opened);
        group.countChanged.disconnect(onCount);
        console.log("after the second reset: contentY " + list.contentY + ", originY " + list.originY
                    + ", shown over the reset: " + JSON.stringify(counts));
        verify(counts.every((count) => count <= expectedShownTotal(page)),
               "the view held rows a fold then took out: " + JSON.stringify(counts));
        expectAtTheTop(page, "analysed again");
        compare(page.isCollapsed("engineOwnKept"), false, "the hand's fold holds");
        const shown = shownBySection(page);
        compare(shown["engineOwnKept"], 1000);
        compare(shown["engineOnlyPlaylists"], 1, "still folded");
        compare(shown["notAdded"], 1, "still folded");
        compare(shown["membership"], 600);
    }

    function test_aCueRowShowsBothCopiesCuesWhenOpened() {
        const page = openOnAFreshCopy();
        const cueRow = firstRowWhere(page, (i) => rowData(page, i, "section") === "cuesToEngine");
        verify(cueRow >= 0, "the fixture has cues to Engine DJ");
        const sides = rowData(page, cueRow, "cueSides");
        compare(sides.length, 2);
        compare(sides[0].side, "rekordbox");
        compare(sides[1].side, "engine");
        compare(sides[1].written, true, "cues to Engine DJ write Engine DJ's copy");
        let item = rowItem(page, cueRow);
        compare(findChild(item, "cueStrips").visible, false, "closed: no strips");
        mouseClick(findChild(item, "rowTitle"));
        item = rowItem(page, cueRow);
        const strips = findChild(item, "cueStrips");
        verify(strips.visible);
        const built = findChildrenWhere(strips, (o) => o.objectName === "cueStrip");
        compare(built.length, 2, "one strip per copy");
        const waveforms = findChildrenWhere(strips, (o) => o.objectName === "cueStripWaveform");
        compare(waveforms.length, 2);
        let markers = 0;
        for (let i = 0; i < 2; ++i) {
            compare(waveforms[i].format, sides[i].side);
            // Every cue of that copy is a marker on its strip.
            compare(waveforms[i].cueData.length, sides[i].cues.length, sides[i].side + "'s cues on its strip");
            markers += waveforms[i].cueData.length;
            verify(waveforms[i].height >= 40);
        }
        verify(markers > 0, "the strips carry markers");
        const texts = findChildrenWhere(strips, (o) => o.objectName === "cueStripText").map((o) => o.text);
        compare(texts, [sides[0].cueText, sides[1].cueText]);
        verify(texts[1].indexOf("gains") >= 0 || texts[1].indexOf("loses") >= 0, texts[1]);
        if (screenshotDir && screenshotDir.length > 0) {
            listOf(page).positionViewAtIndex(page.viewIndexOf(cueRow), ListView.Beginning);
            waitForRendering(page);
            wait(300);
            grabImage(page).save(screenshotDir + "/rekordbox-export-sync-page-cue-row-open.png");
        }
        // A membership row: nothing to draw, open or not.
        const member = firstRowWhere(page, (i) => rowData(page, i, "section") === "membership");
        compare(rowData(page, member, "cueSides").length, 0);
        mouseClick(findChild(rowItem(page, member), "rowTitle"));
        const memberItem = rowItem(page, member);
        compare(findChild(memberItem, "cueStrips").visible, false);
        compare(findChildrenWhere(memberItem, (o) => o.objectName === "cueStrip").length, 0);
    }

    function test_sectionsFold() {
        const page = openOnAFreshCopy();
        compare(page.isCollapsed("engineOwnKept"), true);
        compare(page.isCollapsed("notAdded"), true);
        compare(page.isCollapsed("engineOnlyPlaylists"), true);
        compare(page.isCollapsed("conflicts"), false);
        compare(page.isCollapsed("membership"), false);
        compare(findChild(sectionHeader(page, "engineOwnKept"), "sectionChevron").iconName, "arrow-right");
        // What the two never-written sections are, beside their counts.
        const keptNote = findChild(sectionHeader(page, "engineOwnKept"), "sectionNote");
        compare(keptNote.text, "Engine DJ's own changes. Nothing here is written; Sync Cue Points syncs them back to "
                + "rekordbox.");
        verify(Qt.colorEqual(String(keptNote.color), String(Theme.textMuted)));
        const onlyHeader = sectionHeader(page, "engineOnlyPlaylists");
        compare(findChild(onlyHeader, "sectionTitle").text, "Playlists only Engine DJ has");
        compare(findChild(onlyHeader, "sectionNote").text,
                "rekordbox has no playlist of this name; nothing is written, and nothing is removed");
        const countLabel = findChild(onlyHeader, "sectionCount");
        verify(findChild(onlyHeader, "sectionNote").mapToItem(onlyHeader, 0, 0).x
               < countLabel.mapToItem(onlyHeader, 0, 0).x + countLabel.width + 3 * Theme.rowSpacing, "beside the count");
        compare(findChild(onlyHeader, "sectionChevron").iconName, "arrow-right", "folded at the start");
        const onlyRow = firstRowWhere(page, (i) => rowData(page, i, "section") === "engineOnlyPlaylists");
        verify(/^\d+ tracks?$|^folder$/.test(rowData(page, onlyRow, "detail")), rowData(page, onlyRow, "detail"));
        const kept = firstRowWhere(page, (i) => rowData(page, i, "section") === "engineOwnKept");
        let keptItem = rowItem(page, kept);
        compare(keptItem.visible, false, "a folded section's row is not shown");
        compare(keptItem.height, 0);

        const create = createRow(page);
        // From the playlists' header to the membership's: content
        // coordinates move as the list lays out, the distance does not.
        const gap = () => {
            const playlists = sectionHeader(page, "playlists");
            return findChildWhere(listOf(page), (o) => o.objectName === "sectionHeader_membership" && o.visible).y
                - playlists.y;
        };
        const membershipGap = gap();
        const playlistsHeader = sectionHeader(page, "playlists");
        const chevron = findChild(playlistsHeader, "sectionChevron");
        compare(chevron.iconName, "arrow-down");
        mouseClick(chevron);
        compare(page.isCollapsed("playlists"), true);
        let item = rowItem(page, create);
        compare(item.visible, false, "the create's row is gone");
        compare(item.height, 0);
        compare(findChild(item, "rowTitle"), null, "nothing is built inside a folded row");
        verify(gap() < membershipGap - 20, "the next header moved up: " + gap() + ", was " + membershipGap);
        compare(findChild(sectionHeader(page, "playlists"), "sectionCount").text, "1", "the count stays");
        verify(findChild(sectionHeader(page, "playlists"), "sectionCheck_playlists").visible, "the box stays");
        compare(page.controller.sectionCounts["playlists"], 1, "the model is not filtered");
        // A long section: only its first row stays in the view, as the
        // empty shell that carries the header.
        const members = firstRowWhere(page, (i) => rowData(page, i, "section") === "membership");
        const shownBefore = listOf(page).count;
        mouseClick(findChild(sectionHeader(page, "membership"), "sectionChevron"));
        compare(listOf(page).count, shownBefore - 924);
        compare(page.viewIndexOf(members + 1), -1);
        compare(rowItem(page, members).height, 0);
        compare(findChild(sectionHeader(page, "membership"), "sectionCount").text, "925");
        mouseClick(findChild(sectionHeader(page, "membership"), "sectionChevron"));
        compare(listOf(page).count, shownBefore);
        if (screenshotDir && screenshotDir.length > 0) {
            listOf(page).positionViewAtIndex(page.viewIndexOf(create), ListView.Center);
            waitForRendering(page);
            wait(300);
            grabImage(page).save(screenshotDir + "/rekordbox-export-sync-page-section-folded.png");
        }

        // Analysed again: the fold holds, by name.
        page.controller.analyze(page.stickLabel, page.rekordboxPath, page.enginePath);
        tryVerify(() => page.controller.busy, 5000, "the analysis starts");
        tryCompare(page.controller, "busy", false, 120000);
        compare(page.isCollapsed("playlists"), true);
        compare(rowItem(page, createRow(page)).visible, false, "still folded after the analysis");

        // The title opens it again.
        mouseClick(findChild(sectionHeader(page, "playlists"), "sectionTitle"));
        compare(page.isCollapsed("playlists"), false);
        item = rowItem(page, createRow(page));
        verify(item.visible && item.height > 0, "the row is back");
        verify(findChild(item, "rowTitle") !== null);
        compare(findChild(sectionHeader(page, "playlists"), "sectionChevron").iconName, "arrow-down");
        tryVerify(() => Math.abs(gap() - membershipGap) < 1, 2000, "the next header is back where it was");
    }

    function test_conflictsSayWhatASideMeans() {
        const page = openOnAFreshCopy();
        const header = sectionHeader(page, "conflicts");
        const line = findChild(header, "conflictExplanation");
        verify(line.visible);
        compare(line.text, "Each button says what it writes. Nothing is written for a conflict you leave open.");
        verify(Qt.colorEqual(String(line.color), String(Theme.textMuted)), "muted");
        const title = findChild(header, "sectionTitle");
        verify(line.mapToItem(header, 0, 0).y > title.mapToItem(header, 0, 0).y + title.height - 1,
               "under the header's title");
        compare(page.conflictExplanation,
                "rekordbox's side makes Engine DJ match what rekordbox has now, for example by removing a track "
                + "rekordbox no longer lists. Engine DJ's side keeps what Engine DJ has, and for some cues and ratings "
                + "puts Engine DJ's version back onto rekordbox, or for a playlist rekordbox may have renamed adds "
                + "rekordbox's beside Engine DJ's.");
        const info = findChild(header, "conflictInfoButton");
        verify(info.visible);
        compare(info.summaryText, page.conflictExplanation);
        verify(findChild(header, "rekordboxSideForAllButton").toolTipText.indexOf(page.conflictExplanation) > 0);
        verify(findChild(header, "keepEngineForTheRestButton").toolTipText.indexOf(page.conflictExplanation) > 0);
        compare(findChild(sectionHeader(page, "membership"), "conflictExplanation").visible, false);
        compare(findChild(sectionHeader(page, "membership"), "conflictInfoButton").visible, false);
        // A row's buttons are its own concrete answer: a track's, and a
        // playlist's worth of them in one row.
        const single = firstRowWhere(page, (i) => rowData(page, i, "kind") === "conflict"
            && rowData(page, i, "rekordboxChoiceLabel") === "Remove this track from Engine DJ");
        verify(single >= 0);
        compare(findChild(rowItem(page, single), "engineChoiceButton").text, "Keep it in Engine DJ");
        const group = firstRowWhere(page, (i) => rowData(page, i, "kind") === "conflictGroup");
        verify(group >= 0);
        const groupItem = rowItem(page, group);
        verify(/^Remove these \d+ tracks from Engine DJ$/.test(findChild(groupItem, "rekordboxChoiceButton").text));
        compare(findChild(groupItem, "engineChoiceButton").text, "Keep them in Engine DJ");
    }

    function test_tracksRekordboxNoLongerListsAreAskedPerPlaylist() {
        const page = openOnAFreshCopy();
        const group = firstRowWhere(page, (i) => rowData(page, i, "kind") === "conflictGroup");
        verify(group >= 0);
        compare(rowData(page, group, "isConflict"), true);
        compare(rowData(page, group, "hasTrack"), false);
        const detail = rowData(page, group, "detail");
        verify(/^\d+ tracks rekordbox no longer lists$/.test(detail), detail);
        const n = parseInt(detail);
        verify(n >= 2);
        verify(rowData(page, group, "reason").indexOf("no longer lists") > 0, rowData(page, group, "reason"));
        compare(findChild(rowItem(page, group), "rowReason").visible, true);
        compare(findChild(rowItem(page, group), "rowCoverSlot").visible, false);
        page.toggleExpanded(group);
        const lines = findChild(rowItem(page, group), "rowDetails").text.split("\n");
        compare(lines[0].indexOf("Why: "), 0);
        compare(lines.length, 6 + n, "what each button does once, then one line a track");
        verify(lines.every((line) => line.indexOf("Title: ") < 0 && line.indexOf("BPM: ") < 0), "no field lists");
        const removalsBefore = page.controller.sectionCounts["tracksToRemove"];
        const openBefore = page.controller.conflictCount;
        mouseClick(findChild(rowItem(page, group), "rekordboxChoiceButton"));
        compare(page.controller.sectionCounts["tracksToRemove"], removalsBefore + n, "one removal a track");
        compare(page.controller.conflictCount, openBefore - 1, "one question answered");
        mouseClick(findChild(rowItem(page, group), "undoChoiceButton"));
        compare(page.controller.sectionCounts["tracksToRemove"], removalsBefore);
    }

    function test_aTrackRowPlaysFromItsCover() {
        const page = openOnAFreshCopy(true);
        const row = firstRowWhere(page, (i) => rowData(page, i, "kind") === "conflict" && rowData(page, i, "hasTrack")
            && (rowData(page, i, "playTrack").filePath || "").length > 0);
        verify(row >= 0);
        const track = rowData(page, row, "playTrack");
        const item = rowItem(page, row);
        const play = findChild(item, "rowPlayButton");
        mouseMove(page, 1, 1);
        compare(play.visible, false, "hidden until the row is hovered");
        // Repeated until the hover lands, as for the stage button's tip.
        tryVerify(() => { mouseMove(item, item.width / 2, item.height / 2); return play.visible; }, 5000,
                  "the row's play key shows on hover");
        mouseClick(play);
        tryCompare(realPlayback, "currentSourceId", track.sourceId);
        compare(realPlayback.currentFormat, track.side);
        mouseMove(page, 1, 1);
        verify(play.visible, "shown while it is the track playing");
        // A playlist's row has no cover, so no key.
        const create = createRow(page);
        compare(findChild(rowItem(page, create), "rowPlayButton").visible, false);
        realPlayback.pause();
    }

    function test_aCoverWithoutAFileSaysWhy() {
        realPlayback.stop();
        const page = openOnAFreshCopy(true);
        const row = firstRowWhere(page, (i) => rowData(page, i, "kind") === "conflict" && rowData(page, i, "hasTrack")
            && (rowData(page, i, "playTrack").filePath || "").length > 0);
        verify(row >= 0);
        const item = rowItem(page, row);
        // Mid list, so the tooltip has room above the cover.
        listOf(page).positionViewAtIndex(page.viewIndexOf(row), ListView.Center);
        // Held still before the pointer goes there: the list settles a
        // moment after it is moved.
        tryVerify(() => !listOf(page).moving, 5000);
        wait(500);
        waitForRendering(listOf(page));
        item.playTrack = Object.assign({}, rowData(page, row, "playTrack"), {filePath: ""});
        const cover = findChild(item, "rowCoverSlot");
        const key = findChild(item, "rowPlayButton");
        // Repeated until the hover lands, as for the stage button's tip.
        tryVerify(() => { mouseMove(cover, cover.width / 2, cover.height / 2); return key.visible; }, 5000,
                  "the cover's key shows on hover");
        compare(key.enabled, false, "nothing to play");
        tryVerify(() => cover.ToolTip.visible, 2000, "the cover says why");
        compare(cover.ToolTip.text, "No audio file on the stick for this track");
        mouseClick(key);
        wait(100);
        compare(realPlayback.hasTrack, false, "and nothing is loaded");
    }

    function test_screenshot() {
        if (!screenshotDir || screenshotDir.length === 0) {
            skip("SEABASS_SCREENSHOT_DIR not set");
        }
        const page = openOnAFreshCopy(true);
        waitForRendering(page);
        wait(100);
        grabImage(page).save(screenshotDir + "/rekordbox-export-sync-page.png");
        // Past the conflicts: the header folded, the writable sections.
        listOf(page).positionViewAtIndex(page.viewIndexOf(createRow(page)), ListView.Beginning);
        waitForRendering(page);
        wait(400);
        grabImage(page).save(screenshotDir + "/rekordbox-export-sync-page-playlists.png");
    }
}
