// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Return or Enter on a button inside the open progress panel (an action,
// Don't import, Minimise, Cancel) does what the button says, and only
// that: the key does not also reach the panel, which would open or close
// it under the person's hands.
TestCase {
    id: testCase
    name: "PassiveProgressKeys"
    width: 800
    height: 600
    visible: true
    when: windowShown

    Component {
        id: panelComponent
        PassiveProgress {
            width: 600
            running: true
            summary: "Importing"
            total: 10
            done: 3
            expanded: true
            actions: [{key: "start", text: "Start"}]
            waiting: [{key: "7", text: "Second folder"}]
        }
    }
    Component {
        id: spyComponent
        SignalSpy {}
    }

    function findByObjectName(item, name) {
        if (!item) return null;
        if (item.objectName === name) return item;
        const kids = item.children || [];
        for (let i = 0; i < kids.length; ++i) {
            const found = findByObjectName(kids[i], name);
            if (found) return found;
        }
        if (item.contentItem && item.contentItem !== item) {
            return findByObjectName(item.contentItem, name);
        }
        return null;
    }

    function init_data() {
        return [{tag: "return", key: Qt.Key_Return}, {tag: "enter", key: Qt.Key_Enter}];
    }

    function pressOn(objectName, signalName, key) {
        const panel = createTemporaryObject(panelComponent, testCase);
        verify(panel);
        waitForRendering(panel);
        const spy = createTemporaryObject(spyComponent, testCase, {target: panel, signalName: signalName});
        const button = findByObjectName(panel, objectName);
        verify(button, objectName);
        button.forceActiveFocus();
        verify(button.activeFocus, objectName + " has the keyboard");
        keyClick(key);
        return {panel: panel, spy: spy};
    }

    function test_actionKeepsThePanelOpen(data) {
        const r = pressOn("passiveProgressAction_start", "actionTriggered", data.key);
        compare(r.spy.count, 1, "the action ran");
        compare(r.spy.signalArguments[0][0], "start");
        verify(r.panel.expanded, "the panel stays open");
    }

    function test_dontImportKeepsThePanelOpen(data) {
        const r = pressOn("passiveProgressWaitingDrop_7", "waitingDropped", data.key);
        compare(r.spy.count, 1, "the waiting offer is taken out");
        compare(r.spy.signalArguments[0][0], "7");
        verify(r.panel.expanded, "the panel stays open");
    }

    function test_cancelKeepsThePanelOpen(data) {
        const r = pressOn("passiveProgressCancel", "cancelRequested", data.key);
        compare(r.spy.count, 1, "cancel was asked");
        verify(r.panel.expanded, "the panel stays open");
    }

    function test_minimiseStaysMinimised(data) {
        const r = pressOn("passiveProgressMinimise", "cancelRequested", data.key);
        verify(!r.panel.expanded, "minimised, not opened again by the same key");
        compare(r.spy.count, 0);
    }
}
