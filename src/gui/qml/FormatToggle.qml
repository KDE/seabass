// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Rekordbox/Engine mode switch shared by ScanPage and DuplicatesPage --
// bound to AppSettingsController.preferredFormat, so the last-chosen
// format is remembered across both (and across app restarts). Whichever side isn't present on this stick is disabled
// rather than hidden, so the control's shape stays stable.
RowLayout {
    id: root
    required property var appSettingsController
    property bool hasRekordbox: true
    property bool hasEngine: true
    spacing: 4

    ButtonGroup { id: group }

    // "◎"/"⬡" are original, generic glyphs -- not reproductions of either
    // company's actual logo -- used purely so the two modes are visually
    // distinct at a glance. See AboutPage.qml for the trademark note. Kept
    // in their own Label (not appended into the button's text) since the
    // symbol font that has these glyphs has no Latin letters of its own.
    component FormatButton: Button {
        id: btn
        // A screen reader ticks it as a click does (see SeabassCheckBox).
        Accessible.onToggleAction: click()
        Accessible.onPressAction: click()
        property string glyph
        property string label
        checkable: true
        flat: !checked
        contentItem: RowLayout {
            spacing: 4
            Label {
                textFormat: Text.PlainText
                text: btn.glyph
                font.family: Theme.symbolFamily
                color: btn.checked ? Theme.text : btn.palette.buttonText
            }
            Label {
                textFormat: Text.PlainText
                text: btn.label
                color: btn.checked ? Theme.text : btn.palette.buttonText
            }
        }
        // Explicit background rather than the active style's default --
        // see LibrarySourceToggle.qml's SourceButton for why (KDE's
        // Breeze style draws square corners here regardless of this
        // app's own Material palette).
        background: Rectangle {
            radius: Theme.cornerRadius
            color: btn.checked ? Theme.primary : (btn.hovered ? Theme.rowHover : "transparent")
            border.color: Theme.border
            border.width: btn.checked ? 0 : 1
        }
    }

    FormatButton {
        glyph: "◎"
        label: FormatLabels.label("rekordbox")
        checked: root.appSettingsController.preferredFormat === "rekordbox"
        enabled: root.hasRekordbox
        ButtonGroup.group: group
        onClicked: root.appSettingsController.preferredFormat = "rekordbox"
    }
    FormatButton {
        glyph: "⬡"
        label: FormatLabels.label("engine")
        checked: root.appSettingsController.preferredFormat === "engine"
        enabled: root.hasEngine
        ButtonGroup.group: group
        onClicked: root.appSettingsController.preferredFormat = "engine"
    }
}
