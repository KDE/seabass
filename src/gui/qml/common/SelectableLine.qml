// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// One line of selectable text, elided to the width it is given, for the
// places a Label with `elide` stood: a line that must keep its height
// whatever its text, and must not widen what holds it.
//
// SelectableText cannot elide: it is a TextEdit, and a TextEdit shows
// all of its text. This shows the elided form in one, and keeps the
// whole line in `text`, so whatever reads the line reads all of it. A
// mouse selection copies what is selected of the part shown; Ctrl+C
// with nothing selected and a right click copy the whole line.
Item {
    id: line

    property string text: ""
    property int elide: Text.ElideRight
    property alias color: shown.color
    property alias font: shown.font
    property alias horizontalAlignment: shown.horizontalAlignment
    readonly property alias selectByMouse: shown.selectByMouse
    readonly property alias selectedText: shown.selectedText
    readonly property alias shownText: shown.text
    readonly property alias lineCount: shown.lineCount
    readonly property bool truncated: shown.text !== line.text

    implicitWidth: Math.ceil(wholeMetrics.advanceWidth)
    implicitHeight: shown.implicitHeight
    Layout.fillWidth: true

    TextMetrics {
        id: wholeMetrics
        font: shown.font
        text: line.text
    }
    TextMetrics {
        id: elidedMetrics
        font: shown.font
        text: line.text
        elide: line.elide
        elideWidth: line.width
    }

    SelectableText {
        id: shown
        width: line.width
        wrapMode: TextEdit.NoWrap
        // Until it has a width there is nothing to elide to: the whole
        // line, which the first layout then elides.
        text: line.width > 0 ? elidedMetrics.elidedText : line.text
        // The whole line, not the elided part shown.
        Accessible.name: line.text
        copyWhole: function() {
            clipboardSource.text = line.text;
            clipboardSource.selectAll();
            clipboardSource.copy();
            clipboardSource.text = "";
        }
    }

    // Copies the whole line, which the TextEdit above does not hold.
    TextEdit {
        id: clipboardSource
        visible: false
        textFormat: TextEdit.PlainText
    }
}
