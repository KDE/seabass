// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Something asked in a page rather than in a dialog: it waits for an answer
// without being in the way. A title, a line about it, one or two buttons, and
// a Close button when closing it is an answer too.
Rectangle {
    id: root
    property string title: ""
    property string text: ""
    property string acceptText: ""
    property string declineText: ""
    property bool closable: false
    signal accepted()
    signal declined()
    signal closed()

    implicitHeight: column.implicitHeight + 2 * Theme.cardPadding
    radius: Theme.cornerRadius
    color: Theme.surface
    border.width: 1
    border.color: Theme.accent

    ColumnLayout {
        id: column
        anchors.fill: parent
        anchors.margins: Theme.cardPadding
        spacing: Theme.tightSpacing

        RowLayout {
            Layout.fillWidth: true
            spacing: Theme.tightSpacing
            Label {
                textFormat: Text.PlainText
                objectName: "askStripTitle"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                font.weight: Theme.cardTitleWeight
                font.pointSize: Theme.cardTitleSize
                color: Theme.text
                text: root.title
            }
            IconToolButton {
                objectName: "askStripClose"
                visible: root.closable
                text: "Close"
                iconName: "window-close"
                onClicked: root.closed()
            }
        }
        Label {
            textFormat: Text.PlainText
            objectName: "askStripText"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: Theme.text
            text: root.text
        }
        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: Theme.tightSpacing
            spacing: Theme.rowSpacing
            Button {
                objectName: "askStripAccept"
                text: root.acceptText
                highlighted: true
                onClicked: root.accepted()
            }
            Button {
                objectName: "askStripDecline"
                visible: root.declineText.length > 0
                text: root.declineText
                onClicked: root.declined()
            }
            Item { Layout.fillWidth: true }
        }
    }
}
