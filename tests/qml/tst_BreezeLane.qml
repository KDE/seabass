// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest

// The Breeze lane (seabass_qml_breeze_style_tests) runs the suite in the
// style Seabass has on a Plasma desktop. A lane that quietly got another
// style would be green and say nothing, so this asks for the style by name
// and for a control that has Breeze's own parts. No other lane makes that
// claim: there the first test checks that the question has an answer.
TestCase {
    id: testCase
    name: "BreezeLane"
    width: 120
    height: 120
    visible: true
    when: windowShown

    Component {
        id: buttonComponent
        Button { text: "probe" }
    }

    function test_theLaneRunsInTheStyleItIsNamedAfter() {
        verify(controlsStyleName.length > 0, "the style has a name");
        compare(controlsStyleName === "org.kde.breeze", breezeLaneRequested, "style: " + controlsStyleName);
        const button = createTemporaryObject(buttonComponent, testCase);
        verify(button !== null);
        const background = String(button.background);
        // Outside the Breeze lane, Windows runs its native style, which names its
        // button's background the same way; there the style's name says it.
        if (breezeLaneRequested || Qt.platform.os !== "windows") {
            compare(background.indexOf("ButtonBackground") === 0, breezeLaneRequested, "a button's background: " + background);
        }
    }
}
