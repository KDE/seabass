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
            property var known: ({})
            property var asked: []
            function mountedStickFor(id) {
                asked.push(id);
                return known[id] !== undefined ? known[id] : ({});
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
                                   unit: "groups", verb: "cleaned up", backgroundTag: "dedup"})

    function make(known) {
        const registry = createTemporaryObject(registryComponent, testCase, {known: known});
        const report = createTemporaryObject(reportComponent, testCase, {registry: registry});
        verify(registry !== null && report !== null);
        return {registry: registry, report: report};
    }

    function test_aWholeSaveAsksToGoToCleanUp() {
        const t = make({"id-1": {stickLabel: "BLUE", rekordboxPath: "/mnt/b/PIONEER", enginePath: ""}});
        t.report.saveEnded("id-1", testCase.whole);
        const dialog = findChild(t.report, "dedupDoneDialog");
        tryCompare(dialog, "opened", true);
        compare(dialog.headline, "Deduplication done. Head over to Clean Up to actually delete the now-unneeded files.");
        compare(dialog.acceptText, "Go to Clean Up");
    }

    // The button opens the Clean Up page of the stick the save was for, by
    // the id, with where that stick is mounted now.
    function test_theButtonFindsTheStickByItsId() {
        const t = make({"id-1": {stickLabel: "BLUE", rekordboxPath: "/mnt/now/PIONEER", enginePath: "/mnt/now/Engine Library"}});
        t.report.saveEnded("id-1", testCase.whole);
        const dialog = findChild(t.report, "dedupDoneDialog");
        tryCompare(dialog, "opened", true);
        dialog.accept();
        compare(JSON.stringify(t.registry.asked), JSON.stringify(["id-1"]));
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
        const t = make({"id-1": {stickLabel: "BLUE", rekordboxPath: "/mnt/b/PIONEER", enginePath: ""}});
        t.report.saveEnded("id-1", data.summary);
        wait(50);
        verify(!findChild(t.report, "dedupDoneDialog").opened, "no pointer on: " + data.tag);
        if (data.tag !== "nothing written") {
            tryCompare(findChild(t.report, "dedupSummaryDialog"), "opened", true, 5000, data.tag);
        }
    }
}
