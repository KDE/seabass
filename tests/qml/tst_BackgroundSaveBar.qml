// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// The bar a background Clean Up Duplicates save shows on every page (#387):
// what it is doing, how far, and the Cancel that the refusals point to.
TestCase {
    id: testCase
    name: "BackgroundSaveBar"
    width: 900
    height: 300
    visible: true
    when: windowShown

    Component {
        id: sessionComponent
        QtObject {
            property string stickLabel: "BLUE"
            property int writeCurrent: 1
            property int writeTotal: 4
            property bool cancelRequested: false
            property bool waitingToPutBack: false
            property var calls: []
            function cancelWrite() { calls.push("cancelWrite"); cancelRequested = true; }
        }
    }
    Component {
        id: barComponent
        BackgroundSaveBar { width: 800 }
    }

    function test_nothingSavingShowsNothing() {
        const bar = createTemporaryObject(barComponent, testCase, {saves: []});
        verify(!bar.visible);
    }

    function test_aSaveShowsItsStickAndProgressAndCancels() {
        const session = createTemporaryObject(sessionComponent, testCase);
        const bar = createTemporaryObject(barComponent, testCase, {saves: [session]});
        waitForRendering(bar);
        verify(bar.visible);
        const label = findChild(bar, "passiveProgressSummary");
        verify(label.text.indexOf("Cleaning up duplicates on USB Stick BLUE") === 0, label.text);
        const progress = findChild(bar, "passiveProgressBar");
        compare(progress.indeterminate, false);
        compare(progress.value / progress.to, 0.25);
        const cancel = findChild(bar, "passiveProgressAction_cancel");
        verify(cancel !== null, "the control the refusals name exists");
        compare(cancel.text, "Cancel");
        mouseClick(cancel);
        compare(session.calls.length, 1);
        compare(session.calls[0], "cancelWrite");
        tryCompare(cancel, "enabled", false, 2000, "asked once");
        verify(cancel.text.indexOf("Stopping") === 0, cancel.text);
    }

    function test_oneRowPerStick() {
        const a = createTemporaryObject(sessionComponent, testCase);
        const b = createTemporaryObject(sessionComponent, testCase, {stickLabel: "RED"});
        const bar = createTemporaryObject(barComponent, testCase, {saves: [a, b]});
        waitForRendering(bar);
        compare(bar.children.length > 0, true);
        const labels = [];
        for (const row of bar.children) {
            const l = findChild(row, "passiveProgressSummary");
            if (l) { labels.push(l.text.split(".")[0]); }
        }
        compare(JSON.stringify(labels), JSON.stringify(["Cleaning up duplicates on USB Stick BLUE",
                                                          "Cleaning up duplicates on USB Stick RED"]));
    }
}
