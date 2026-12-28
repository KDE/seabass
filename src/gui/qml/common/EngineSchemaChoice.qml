// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Which Engine version a new library is made for, for the pages that make
// one: Create Engine Library and Create Libraries.
PageSection {
    id: root

    // 0=1.x, 1=2.x, 2=3.x, see infrastructure::engine::EngineSchemaGeneration.
    required property int schemaGeneration
    signal chosen(int generation)

    title: "Engine schema generation"
    ColumnLayout {
        anchors.fill: parent
        spacing: 4
        ButtonGroup { id: schemaGroup }
        RadioButton {
            // A screen reader ticks it as a click does (see SeabassCheckBox).
            Accessible.onToggleAction: click()
            Accessible.onPressAction: click()
            text: qsTr("%1 1.x (MCX8000, units never updated)").arg(FormatLabels.engineDjOs)
            ButtonGroup.group: schemaGroup
            checked: root.schemaGeneration === 0
            onToggled: if (checked) root.chosen(0)
        }
        RadioButton {
            // A screen reader ticks it as a click does (see SeabassCheckBox).
            Accessible.onToggleAction: click()
            Accessible.onPressAction: click()
            text: qsTr("%1 2.x (hardware not updated since 2023)").arg(FormatLabels.engineDjOs)
            ButtonGroup.group: schemaGroup
            checked: root.schemaGeneration === 1
            onToggled: if (checked) root.chosen(1)
        }
        RadioButton {
            // A screen reader ticks it as a click does (see SeabassCheckBox).
            Accessible.onToggleAction: click()
            Accessible.onPressAction: click()
            text: qsTr("%1 3.x and newer (all current hardware, %2 3.0 and later)").arg(FormatLabels.engineDjOs).arg(FormatLabels.engineDj)
            ButtonGroup.group: schemaGroup
            checked: root.schemaGeneration === 2
            onToggled: if (checked) root.chosen(2)
        }
        Label {
            textFormat: Text.PlainText
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            font.pointSize: Theme.fontSmall
            text: "Not sure which your unit needs? Any Denon unit updated since 2023 takes 3.x. "
                + "If the unit doesn't recognize the result, delete the \"Engine Library\" folder "
                + "and try a different generation."
        }
    }
}
