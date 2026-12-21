// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// What the window says when Clean Up Duplicates' background save has ended
// (#387): a modal that points to Clean Up after a whole save, the usual
// summary after anything else, and a button that finds the stick again by
// its library id.
TestCase {
    id: testCase
    name: "DedupSaveReport"
    width: 800
    height: 600
    visible: true
    when: windowShown

    // A registry that knows one stick by one id, and records what it was asked.
    Component {
        id: registryComponent
        QtObject {
            // id -> {stick, strong}: the stick found only for the strong id it was saved with
            property var known: ({})
            property var asked: []
            function mountedStickFor(id, strong) {
                asked.push([id, strong]);
                const entry = known[id];
                if (entry === undefined || (strong !== "" && entry.strong !== strong)) {
                    return ({});
                }
                return entry.stick;
            }
        }
    }
    Component {
        id: reportComponent
        DedupSaveReport {
            property var requested: []
            onOpenCleanUpRequested: (label, rekordboxPath, enginePath) => requested.push([label, rekordboxPath, enginePath])
        }
    }

    readonly property var whole: ({written: 3, total: 3, error: "", warning: "", cancelled: false, skipped: 0,
                                   unit: "groups", verb: "cleaned up", backgroundTag: "dedup",
                                   backgroundStrongId: "serial:A"})

    function make(known) {
        const registry = createTemporaryObject(registryComponent, testCase, {known: known});
        const report = createTemporaryObject(reportComponent, testCase, {registry: registry});
        verify(registry !== null && report !== null);
        return {registry: registry, report: report};
    }

    function test_aWholeSaveAsksToGoToCleanUp() {
        const t = make({"id-1": {strong: "serial:A", stick: {stickLabel: "BLUE", rekordboxPath: "/mnt/b/PIONEER", enginePath: ""}}});
        t.report.saveEnded("id-1", testCase.whole);
        const dialog = findChild(t.report, "dedupDoneDialog");
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "Deduplication done. Head over to Clean Up to actually delete the now-unneeded files.");
        compare(dialog.acceptText, "Go to Clean Up");
    }

    // The button opens the Clean Up page of the stick the save was for, by
    // the id, with where that stick is mounted now.
    function test_theButtonFindsTheStickByItsId() {
        const t = make({"id-1": {strong: "serial:A", stick: {stickLabel: "BLUE", rekordboxPath: "/mnt/now/PIONEER", enginePath: "/mnt/now/Engine Library"}}});
        t.report.saveEnded("id-1", testCase.whole);
        const dialog = findChild(t.report, "dedupDoneDialog");
        tryCompare(dialog, "opened", true);
        dialog.accept();
        compare(JSON.stringify(t.registry.asked), JSON.stringify([["id-1", "serial:A"]]));
        compare(JSON.stringify(t.report.requested),
                JSON.stringify([["BLUE", "/mnt/now/PIONEER", "/mnt/now/Engine Library"]]));
    }

    // The stick was pulled meanwhile: the button says so and opens nothing.
    function test_aStickThatIsGoneIsSaidNotOpened() {
        const t = make({});
        t.report.saveEnded("id-1", testCase.whole);
        const dialog = findChild(t.report, "dedupDoneDialog");
        tryCompare(dialog, "opened", true);
        dialog.accept();
        const gone = findChild(t.report, "dedupGoneDialog");
        tryCompare(gone, "opened", true);
        verify(gone.headline.indexOf("not connected any more") > 0, gone.headline);
        compare(t.report.requested.length, 0, "no empty page");
    }

    // Anything short of whole is the ordinary summary, not the pointer on.
    function test_aSaveThatWasNotWholeShowsTheSummary_data() {
        const base = testCase.whole;
        return [{tag: "error", summary: Object.assign({}, base, {error: "disk full", written: 1})},
                {tag: "skipped", summary: Object.assign({}, base, {skipped: 1})},
                {tag: "cancelled", summary: Object.assign({}, base, {cancelled: true, written: 1})},
                {tag: "nothing written", summary: Object.assign({}, base, {written: 0, total: 0})}];
    }
    function test_aSaveThatWasNotWholeShowsTheSummary(data) {
        const t = make({"id-1": {strong: "serial:A", stick: {stickLabel: "BLUE", rekordboxPath: "/mnt/b/PIONEER", enginePath: ""}}});
        t.report.saveEnded("id-1", data.summary);
        wait(50);
        verify(!findChild(t.report, "dedupDoneDialog").opened, "no pointer on: " + data.tag);
        if (data.tag !== "nothing written") {
            tryCompare(findChild(t.report, "dedupSummaryDialog"), "opened", true, 5000, data.tag);
        }
    }

    // A look-alike took the stick's place (same label and size, so the same
    // library id, but another stick): its Clean Up is not opened.
    function test_aLookAlikeStickIsNotOpened() {
        const t = make({"id-1": {strong: "serial:OTHER", stick: {stickLabel: "BLUE", rekordboxPath: "/mnt/x/PIONEER", enginePath: ""}}});
        t.report.saveEnded("id-1", testCase.whole);
        const dialog = findChild(t.report, "dedupDoneDialog");
        tryCompare(dialog, "opened", true);
        dialog.accept();
        tryCompare(findChild(t.report, "dedupGoneDialog"), "opened", true);
        compare(t.report.requested.length, 0, "the look-alike's page stays shut");
    }

    // Two sticks ending in a row: each is told, the second after the first.
    function test_twoSticksAreEachToldInTurn() {
        const t = make({"id-1": {strong: "serial:A", stick: {stickLabel: "BLUE", rekordboxPath: "/a", enginePath: ""}},
                        "id-2": {strong: "serial:B", stick: {stickLabel: "RED", rekordboxPath: "/b", enginePath: ""}}});
        t.report.saveEnded("id-1", testCase.whole);
        t.report.saveEnded("id-2", Object.assign({}, testCase.whole, {backgroundStrongId: "serial:B"}));
        const dialog = findChild(t.report, "dedupDoneDialog");
        tryCompare(dialog, "opened", true);
        dialog.accept();
        tryCompare(dialog, "opened", true, 5000, "the second is on after the first");
        dialog.accept();
        compare(JSON.stringify(t.report.requested), JSON.stringify([["BLUE", "/a", ""], ["RED", "/b", ""]]));
    }

    // Part of it landed: the summary says what Clean Up can still do.
    function test_aPartialSaveSaysWhatCleanUpCanDo() {
        const t = make({});
        t.report.saveEnded("id-1", Object.assign({}, testCase.whole, {skipped: 1, written: 2}));
        const summary = findChild(t.report, "dedupSummaryDialog");
        tryCompare(summary, "opened", true);
        verify(summary.summary.notes.indexOf("Clean Up can delete") >= 0, summary.summary.notes);
    }
}
