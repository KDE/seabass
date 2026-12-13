// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// Issue #287: a stick pulled while a save had started must not be told
// "nothing is damaged".
TestCase {
    id: testCase
    name: "StickGoneDialog"
    width: 800
    height: 500
    visible: true
    when: windowShown

    Component {
        id: dialogComponent
        StickGoneDialog {}
    }

    function test_noSaveSaysNothingDamaged() {
        const d = createTemporaryObject(dialogComponent, testCase, {stickLabel: "MAIN"});
        verify(d.headline.indexOf("MAIN") >= 0);
        verify(d.detailText.indexOf("Nothing was being written, so nothing is damaged") >= 0);
    }

    function test_saveUnderWayDoesNotSayIt() {
        const d = createTemporaryObject(dialogComponent, testCase, {stickLabel: "MAIN", pulledWrite: "session"});
        verify(d.detailText.indexOf("nothing is damaged") < 0);
        verify(d.detailText.indexOf("save was under way") >= 0);
        verify(d.detailText.indexOf("Undo Last Save") >= 0);
        verify(d.detailText.indexOf("editing pages") >= 0);
    }

    function test_directWriteDoesNotPromiseUndo() {
        const d = createTemporaryObject(dialogComponent, testCase, {stickLabel: "MAIN", pulledWrite: "direct"});
        verify(d.detailText.indexOf("nothing is damaged") < 0);
        verify(d.detailText.indexOf("Undo Last Save") < 0);
        verify(d.detailText.indexOf("Manage Backups") >= 0);
    }
}
