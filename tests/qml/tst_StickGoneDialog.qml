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

    // Another stick in its place (#626): the notice says so, and that the
    // page is no use for that one.
    function test_anotherStickInItsPlace() {
        const d = createTemporaryObject(dialogComponent, testCase, {stickLabel: "MAIN", anotherStick: true});
        compare(d.title, "Another USB stick");
        compare(d.headline, "USB stick MAIN this page is reading has been removed, and another stick is in its place.");
        verify(d.detailText.indexOf("nothing can be changed from here") >= 0);
        compare(d.acceptText, "Back to the stick list");
        compare(d.showReject, false);
        d.anotherStick = false;
        compare(d.title, "USB stick removed");
    }

    function test_directWriteDoesNotPromiseUndo() {
        const d = createTemporaryObject(dialogComponent, testCase, {stickLabel: "MAIN", pulledWrite: "direct"});
        verify(d.detailText.indexOf("nothing is damaged") < 0);
        verify(d.detailText.indexOf("Undo Last Save") < 0);
        verify(d.detailText.indexOf("Manage Backups") < 0);
        verify(d.detailText.indexOf("open the page that was writing") >= 0);
    }
}
