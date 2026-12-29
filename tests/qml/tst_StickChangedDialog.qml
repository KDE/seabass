// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// StickChangedDialog (#627) over a page stack, with a fake registry: the
// pages of a stick a player wrote to close by themselves only when nothing
// is staged, staged changes go by the button and by nothing else, and
// nothing closes while a job runs.
TestCase {
    id: testCase
    name: "StickChangedDialog"
    width: 900
    height: 700
    visible: true
    when: windowShown

    Component {
        id: registryComponent
        QtObject {
            property var changedStick: ({})
            property bool anyWriting: false
            property bool quitAfterSave: false
            property var stickRemovedSession: null
            property int drops: 0
            property int keeps: 0
            function libraryIdForPath(path) { return path.split("/")[1]; }
            function dropChangedStick() { drops += 1; changedStick = ({}); }
            function keepChangedStick() { keeps += 1; changedStick = ({}); }
        }
    }
    Component {
        id: stackComponent
        StackView {
            anchors.fill: parent
            initialItem: Item { objectName: "stickList" }
        }
    }
    Component {
        id: pageComponent
        Item {
            property string rekordboxPath: ""
            property string enginePath: ""
        }
    }
    Component {
        id: dialogComponent
        StickChangedDialog {}
    }
    Component {
        id: hostComponent
        EditSessionHost { width: 800; height: 600 }
    }
    Component {
        id: hostRegistryComponent
        QtObject {
            property var session: null
            property bool quitAfterSave: false
            function openSession(id, label, rb, engine) { return session; }
            function closeSession(id) {}
        }
    }
    Component {
        id: sessionComponent
        QtObject {
            property bool dirty: true
            property bool writing: false
            property string state: "editing"
            property int pendingCount: 1
            property var pendingDescriptions: []
            property string editorOwner: ""
            property string writeLabel: ""
            property int writeCurrent: 0
            property int writeTotal: 0
            property bool cancelRequested: false
            signal saveFinished(var summary)
            function save() {}
            function discard() {}
        }
    }

    function changed(pending) {
        return {libraryId: "gig", label: "GIG", what: "the Engine DJ library has changed on the stick since Seabass read it",
                pending: pending};
    }

    // The stick list, a page on `under`, and one on the changed stick.
    function make(under) {
        const registry = createTemporaryObject(registryComponent, testCase);
        const stack = createTemporaryObject(stackComponent, testCase);
        if (under !== undefined) {
            stack.push(pageComponent, {rekordboxPath: "/" + under + "/PIONEER"}, StackView.Immediate);
        }
        stack.push(pageComponent, {enginePath: "/gig/Engine Library"}, StackView.Immediate);
        const dialog = createTemporaryObject(dialogComponent, testCase, {registry: registry, pages: stack});
        verify(dialog);
        return {registry: registry, stack: stack, dialog: dialog};
    }

    function button(dialog, name) {
        for (let i = 0; i < dialog.footer.contentChildren.length; ++i) {
            if (dialog.footer.contentChildren[i].objectName === name) {
                return dialog.footer.contentChildren[i];
            }
        }
        fail("no " + name);
    }

    function test_nothingStagedClosesThePagesAndSaysWhy() {
        const t = make("gig");
        t.registry.changedStick = testCase.changed(0);
        tryCompare(t.dialog, "opened", true);
        compare(t.stack.depth, 1);
        compare(t.registry.drops, 1);
        verify(t.dialog.headline.indexOf("GIG") >= 0);
        verify(t.dialog.headline.indexOf("Engine DJ library") >= 0);
        verify(t.dialog.detailText.indexOf("what was played") >= 0);
        compare(button(t.dialog, "rejectButton").visible, false);
        button(t.dialog, "acceptButton").clicked();
        tryCompare(t.dialog, "opened", false);
        compare(t.registry.drops, 1);
    }

    function test_stagedChangesGoByTheButtonOnly() {
        const t = make("gig");
        t.registry.changedStick = testCase.changed(3);
        tryCompare(t.dialog, "opened", true);
        compare(t.stack.depth, 3);
        compare(t.registry.drops, 0);
        verify(t.dialog.detailText.indexOf("3 changes") >= 0);
        verify(t.dialog.detailText.indexOf("not written over") >= 0);
        verify(button(t.dialog, "acceptButton").text.indexOf("3 Changes") >= 0);
        // Return is "Not Now".
        verify(!button(t.dialog, "acceptButton").highlighted);
        button(t.dialog, "acceptButton").clicked();
        tryCompare(t.dialog, "opened", false);
        compare(t.registry.drops, 1);
        compare(t.registry.keeps, 0);
        compare(t.stack.depth, 1);
    }

    function test_notNowKeepsPagesAndChanges_data() {
        return [{tag: "button", escape: false}, {tag: "escape", escape: true}];
    }
    function test_notNowKeepsPagesAndChanges(data) {
        const t = make();
        t.registry.changedStick = testCase.changed(1);
        tryCompare(t.dialog, "opened", true);
        verify(button(t.dialog, "acceptButton").text.indexOf("1 Change ") >= 0);
        if (data.escape) {
            t.dialog.reject();  // what Escape does
        } else {
            button(t.dialog, "rejectButton").clicked();
        }
        tryCompare(t.dialog, "opened", false);
        compare(t.registry.drops, 0);
        compare(t.registry.keeps, 1);
        compare(t.stack.depth, 2);
        // Save asks again.
        t.registry.changedStick = testCase.changed(1);
        tryCompare(t.dialog, "opened", true);
    }

    function test_waitsForARunningJob_data() {
        return [
            {tag: "a write", target: "registry", property: "anyWriting", busy: true, idle: false},
            {tag: "Check and Repair", target: "dialog", property: "stickAwayExpected", busy: true, idle: false},
            {tag: "the pulled stick's dialog", target: "registry", property: "stickRemovedSession", busy: {}, idle: null},
        ];
    }
    function test_waitsForARunningJob(data) {
        const t = make();
        t[data.target][data.property] = data.busy;
        t.registry.changedStick = testCase.changed(0);
        wait(200);
        compare(t.stack.depth, 2);
        compare(t.dialog.opened, false);
        compare(t.registry.drops, 0);
        t[data.target][data.property] = data.idle;
        tryCompare(t.registry, "drops", 1);
        tryCompare(t.dialog, "opened", true);
        compare(t.stack.depth, 1);
    }

    // Check and Repair: the page keeps its result, and what it read is not
    // forgotten. A player afterwards is a change like any other.
    function test_aRepairThenAPlayer() {
        const t = make();
        t.dialog.stickAwayExpected = true;
        t.registry.changedStick = Object.assign({repaired: true}, testCase.changed(0));
        t.dialog.stickAwayExpected = false;
        tryCompare(t.registry, "keeps", 1);
        wait(200);
        compare(t.stack.depth, 2);
        compare(t.dialog.opened, false);
        compare(t.registry.drops, 0);
        t.registry.changedStick = Object.assign({repaired: false}, testCase.changed(0));
        tryCompare(t.dialog, "opened", true);
        compare(t.registry.drops, 1);
        compare(t.stack.depth, 1);
    }

    // A repair that changed nothing here says nothing, and leaves nothing
    // behind that would swallow the next change.
    function test_aRepairWithoutAChangeThenAPlayer() {
        const t = make();
        t.dialog.stickAwayExpected = true;
        t.dialog.stickAwayExpected = false;
        wait(200);
        t.registry.changedStick = testCase.changed(0);
        tryCompare(t.dialog, "opened", true);
        compare(t.stack.depth, 1);
    }

    function test_anotherSticksPagesStay() {
        const t = make("other");
        t.registry.changedStick = testCase.changed(0);
        tryCompare(t.dialog, "opened", true);
        compare(t.stack.depth, 2);
        compare(t.stack.currentItem.rekordboxPath, "/other/PIONEER");
    }

    function test_noPageOpenSaysNothing() {
        const t = make();
        t.stack.pop(null, StackView.Immediate);
        t.registry.changedStick = testCase.changed(0);
        tryCompare(t.registry, "drops", 1);
        wait(200);
        compare(t.dialog.opened, false);
    }

    // The page's own summary stays away; any other failed save has one.
    function test_thePageShowsNoSummaryForIt() {
        const session = createTemporaryObject(sessionComponent, testCase);
        const registry = createTemporaryObject(hostRegistryComponent, testCase, {session: session});
        const host = createTemporaryObject(hostComponent, testCase, {registry: registry, libraryId: "gig", stickLabel: "GIG"});
        waitForRendering(host);
        // A popup declared in an Item is among its resources.
        let summary = null;
        for (let i = 0; i < host.resources.length; ++i) {
            if (host.resources[i].objectName === "summaryDialog") {
                summary = host.resources[i];
            }
        }
        verify(summary);
        session.saveFinished({written: 0, total: 1, unit: "cues", verb: "synced", error: "Not saved: x", stickChanged: true});
        wait(200);
        compare(summary.opened, false);
        session.saveFinished({written: 0, total: 1, unit: "cues", verb: "synced", error: "Not saved: x", stickChanged: false});
        tryCompare(summary, "opened", true);
    }
}
