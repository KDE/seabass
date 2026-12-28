// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Controls.impl as Impl

// The icon-and-text content of a Button, ToolButton, ItemDelegate and
// MenuItem. It replaces QtQuick.Controls.impl.IconLabel because that one
// draws its text with the default format, so a control whose text is a track
// title, a playlist name or a folder name read markup out of it (#533). Here
// the text is always plain: what a name says is what the screen shows.
Item {
    id: root

    property real spacing: 6
    property bool mirrored: false
    property int display: AbstractButton.TextBesideIcon
    property int alignment: Qt.AlignCenter
    property var icon
    property string text
    property font font
    property color color

    property real leftPadding: 0
    property real rightPadding: 0

    readonly property bool hasIcon: display !== AbstractButton.TextOnly
        && icon !== undefined && icon !== null
        && String(icon.source) !== ""
    readonly property bool hasText: display !== AbstractButton.IconOnly && text.length > 0
    readonly property bool stacked: display === AbstractButton.TextUnderIcon
    readonly property real gap: hasIcon && hasText ? spacing : 0

    implicitWidth: leftPadding + rightPadding + (stacked
        ? Math.max(hasIcon ? image.width : 0, hasText ? label.implicitWidth : 0)
        : (hasIcon ? image.width : 0) + gap + (hasText ? label.implicitWidth : 0))
    implicitHeight: stacked
        ? (hasIcon ? image.height : 0) + gap + (hasText ? label.implicitHeight : 0)
        : Math.max(hasIcon ? image.height : 0, hasText ? label.implicitHeight : 0)

    readonly property real availableWidth: width - leftPadding - rightPadding

    Impl.ColorImage {
        id: image
        visible: root.hasIcon
        width: root.icon ? root.icon.width : 0
        height: root.icon ? root.icon.height : 0
        sourceSize: Qt.size(width, height)
        source: root.icon ? root.icon.source : ""
        color: root.icon && root.icon.color.a > 0 ? root.icon.color : root.color
    }

    Text {
        id: label
        textFormat: Text.PlainText
        visible: root.hasText
        text: root.text
        font: root.font
        color: root.color
        elide: Text.ElideRight
        verticalAlignment: Text.AlignVCenter
        width: Math.min(implicitWidth, root.stacked
            ? root.availableWidth
            : Math.max(0, root.availableWidth - (root.hasIcon ? image.width + root.gap : 0)))
    }

    // Place the pair inside the padded area according to the alignment.
    readonly property real contentWidth: stacked
        ? Math.max(hasIcon ? image.width : 0, hasText ? label.width : 0)
        : (hasIcon ? image.width : 0) + gap + (hasText ? label.width : 0)
    readonly property real contentHeight: stacked
        ? (hasIcon ? image.height : 0) + gap + (hasText ? label.height : 0)
        : Math.max(hasIcon ? image.height : 0, hasText ? label.height : 0)
    readonly property bool flushLeft: ((alignment & Qt.AlignLeft) !== 0 && !mirrored)
        || ((alignment & Qt.AlignRight) !== 0 && mirrored)
    readonly property bool flushRight: ((alignment & Qt.AlignRight) !== 0 && !mirrored)
        || ((alignment & Qt.AlignLeft) !== 0 && mirrored)
    readonly property real originX: {
        const free = Math.max(0, availableWidth - contentWidth)
        return leftPadding + (flushLeft ? 0 : (flushRight ? free : free / 2))
    }
    readonly property real originY: (height - contentHeight) / 2

    onOriginXChanged: place()
    onOriginYChanged: place()
    onContentWidthChanged: place()
    onGapChanged: place()
    onHasIconChanged: place()
    onHasTextChanged: place()
    onStackedChanged: place()
    onMirroredChanged: place()
    Component.onCompleted: place()

    function place() {
        if (stacked) {
            image.x = originX + (contentWidth - image.width) / 2
            image.y = originY
            label.x = originX + (contentWidth - label.width) / 2
            label.y = originY + (hasIcon ? image.height : 0) + gap
            return
        }
        const first = mirrored && hasText ? label : image
        const second = first === image ? label : image
        const firstW = first === image ? (hasIcon ? image.width : 0) : label.width
        first.x = originX
        second.x = originX + firstW + gap
        image.y = originY + (contentHeight - image.height) / 2
        label.y = originY + (contentHeight - label.height) / 2
    }
}
