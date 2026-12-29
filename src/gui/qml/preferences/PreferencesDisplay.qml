// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Preferences: what Seabass shows, and how, and what the Delete key does.
PreferencesCategory {
    id: root
    key: "display"
    title: PreferencesCategories.display
    settings: ["justPlayer", "useSystemTheme", "keyNotation", "hideStreamingTracks", "showPlayCount", "showMyTags", "deleteKeyAction"]

    ColumnLayout {
        spacing: Theme.scaled(6)
        Subtitle { text: "Start screen" }
        SeabassCheckBox {
            objectName: "justPlayerCheck"
            Layout.leftMargin: root.settingIndent
            text: "Just a music player"
            checked: root.appSettingsController.justPlayer
            onToggled: root.appSettingsController.justPlayer = checked
        }
        Label {
            textFormat: Text.PlainText
            objectName: "justPlayerNote"
            Layout.leftMargin: root.settingIndent
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            text: "Hides Sync, Backup and the other tools for DJ sticks. Seabass offers them again when you plug one in. "
                + "It starts with the music folder you had open last."
        }
    }

    // Not offered for now: "Match System Theme" is broken (the
    // Material palette it switches to does not carry the app's own
    // colours through), so the choice is hidden rather than handed
    // to someone who cannot make it work. The code stays for when
    // it does; AppSettingsController stops applying the stored
    // value meanwhile.
    ColumnLayout {
        objectName: "themeSetting"
        visible: false
        spacing: Theme.scaled(6)
        Subtitle { text: "Theme" }
        ButtonGroup { id: themeGroup }
        RadioButton {
            // A screen reader ticks it as a click does (see SeabassCheckBox).
            Accessible.onToggleAction: click()
            Accessible.onPressAction: click()
            Layout.leftMargin: root.settingIndent
            text: "Dark"
            ButtonGroup.group: themeGroup
            checked: !root.appSettingsController.useSystemTheme
            onCheckedChanged: if (checked) root.appSettingsController.useSystemTheme = false
        }
        RadioButton {
            // A screen reader ticks it as a click does (see SeabassCheckBox).
            Accessible.onToggleAction: click()
            Accessible.onPressAction: click()
            Layout.leftMargin: root.settingIndent
            text: "Match System Theme"
            ButtonGroup.group: themeGroup
            checked: root.appSettingsController.useSystemTheme
            onCheckedChanged: if (checked) root.appSettingsController.useSystemTheme = true
        }
    }

    ColumnLayout {
        spacing: Theme.scaled(6)
        // Explanation lives in a tooltip (hover either radio button)
        // rather than as a permanent line of text below -- it's
        // background detail worth having on hand, not something that
        // needs to compete for space with the setting itself.
        readonly property string keyNotationExplanation:
            "Applies to every key badge in Browse Library and Library Statistics. Either way, the "
            + "badge's color always comes from the same underlying Camelot wheel position; only the "
            + "printed label changes."
        Subtitle { text: "Musical key notation" }
        ButtonGroup { id: keyNotationGroup }
        RadioButton {
            // A screen reader ticks it as a click does (see SeabassCheckBox).
            Accessible.onToggleAction: click()
            Accessible.onPressAction: click()
            Layout.leftMargin: root.settingIndent
            objectName: "keyNotationCamelot"
            text: "Camelot (e.g. 6A)"
            ButtonGroup.group: keyNotationGroup
            checked: root.appSettingsController.keyNotation !== "traditional"
            onCheckedChanged: if (checked) root.appSettingsController.keyNotation = "camelot"
            ToolTip.visible: hovered
            ToolTip.text: parent.keyNotationExplanation
        }
        RadioButton {
            // A screen reader ticks it as a click does (see SeabassCheckBox).
            Accessible.onToggleAction: click()
            Accessible.onPressAction: click()
            Layout.leftMargin: root.settingIndent
            text: "Traditional (e.g. F♯m)"
            ButtonGroup.group: keyNotationGroup
            checked: root.appSettingsController.keyNotation === "traditional"
            onCheckedChanged: if (checked) root.appSettingsController.keyNotation = "traditional"
            ToolTip.visible: hovered
            ToolTip.text: parent.keyNotationExplanation
        }
        // Live preview, not just a description -- the two notations
        // read differently enough (a color-coded wheel position vs.
        // an actual note name) that seeing one example update as you
        // switch is clearer than describing the difference in text.
        RowLayout {
            Layout.leftMargin: root.settingIndent
            spacing: Theme.scaled(8)
            Label { textFormat: Text.PlainText; text: "Preview:"; color: Theme.textMuted }
            KeyBadge {
                keyName: "F#m"
                notation: root.appSettingsController.keyNotation
            }
        }
    }

    ColumnLayout {
        spacing: Theme.scaled(6)
        Subtitle { text: "Streaming tracks" }
        SeabassCheckBox {
            Layout.leftMargin: root.settingIndent
            objectName: "hideStreamingTracksCheck"
            text: "Hide tracks from streaming services"
            checked: root.appSettingsController.hideStreamingTracks
            onToggled: root.appSettingsController.hideStreamingTracks = checked
            ToolTip.visible: hovered
            // What the setting does, first. That Seabass never
            // touches these tracks either way is reassurance, not
            // instruction, so it is one clause at the end.
            ToolTip.text: "Whether streaming tracks (TIDAL and similar) appear in Browse Library. "
                + "They have no file on the stick, so nothing else is affected."
        }
    }

    // Off by default (Sebastian, 2026-10-16): the column was
    // seldom what anyone looked for, and its numbers seldom right.
    ColumnLayout {
        spacing: Theme.scaled(6)
        Subtitle { text: "Play count" }
        SeabassCheckBox {
            objectName: "showPlayCountCheckBox"
            Layout.leftMargin: root.settingIndent
            text: "Show play count (may be inaccurate)"
            checked: root.appSettingsController.showPlayCount
            onToggled: root.appSettingsController.showPlayCount = checked
        }
        Label {
            textFormat: Text.PlainText
            Layout.leftMargin: root.settingIndent
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            text: "A Plays column in Browse Library. Each player counts plays its own way, and the "
                + "counters on a stick are not kept in step, so the number is a rough guide at best."
        }
    }

    ColumnLayout {
        spacing: Theme.scaled(6)
        Subtitle { text: "My Tags" }
        SeabassCheckBox {
            objectName: "showMyTagsCheckBox"
            Layout.leftMargin: root.settingIndent
            text: "Show My Tags in the track list"
            checked: root.appSettingsController.showMyTags
            onToggled: root.appSettingsController.showMyTags = checked
        }
        Label {
            textFormat: Text.PlainText
            Layout.leftMargin: root.settingIndent
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            text: "A My Tags column in Browse Library, for libraries exported from rekordbox with them. "
                + "The track details always show a track's tags."
        }
    }

    ColumnLayout {
        spacing: Theme.scaled(6)
        Subtitle { text: "Delete key in a playlist" }
        ButtonGroup { id: deleteKeyGroup }
        Repeater {
            model: [
                {action: "ask", name: "deleteKeyAsk", text: "Ask what to do"},
                {action: "remove", name: "deleteKeyRemove", text: "Remove from the playlist"},
                {action: "delete", name: "deleteKeyDelete", text: "Delete from the stick (after a question)"}
            ]
            RadioButton {
                required property var modelData
                // A screen reader ticks it as a click does (see SeabassCheckBox).
                Accessible.onToggleAction: click()
                Accessible.onPressAction: click()
                Layout.leftMargin: root.settingIndent
                objectName: modelData.name
                text: modelData.text
                ButtonGroup.group: deleteKeyGroup
                checked: root.appSettingsController.deleteKeyAction === modelData.action
                onClicked: root.appSettingsController.deleteKeyAction = modelData.action
            }
        }
        Label {
            textFormat: Text.PlainText
            Layout.leftMargin: root.settingIndent
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            text: "For the tracks selected in Browse Library. Where no playlist is shown, the key offers to "
                + "delete from the stick and asks first. Nothing changes until you Save."
        }
    }
}
