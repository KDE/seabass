// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Preferences: Seabass's own analysis of a track. Experimental with the
// analysis itself, so the whole category is only offered with that on.
PreferencesCategory {
    id: root
    key: "analysis"
    title: PreferencesCategories.analysis
    settings: ["analysisTempoRange", "analysisPreferWholeBpm", "analysisStaticGridsOnly"]
    offered: root.appSettingsController.experimentalFeaturesEnabled === true

    // One radio button a range the controller offers, so the
    // page cannot offer one it would refuse.
    ColumnLayout {
        id: tempoRange
        objectName: "analysisTempoRangeSetting"
        spacing: 6 * Theme.iconScale
        readonly property var notes: ({
            "58-115": "slow music stays slow",
            "70-180": "suits most music",
            "88-175": "drum and bass at its faster tempo"
        })
        Subtitle {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: "Tempo range when Seabass analyses a track"
        }
        ButtonGroup { id: analysisTempoRangeGroup }
        Repeater {
            model: root.appSettingsController.analysisTempoRanges
            RadioButton {
                // A screen reader ticks it as a click does (see SeabassCheckBox).
                Accessible.onToggleAction: click()
                Accessible.onPressAction: click()
                required property string modelData
                readonly property string note: tempoRange.notes[modelData] || ""
                objectName: "analysisTempoRange_" + modelData
                Layout.fillWidth: true
                Layout.maximumWidth: Math.ceil(implicitWidth)
                Layout.leftMargin: root.settingIndent
                text: modelData.replace("-", " to ") + " BPM" + (note !== "" ? ": " + note : "")
                ButtonGroup.group: analysisTempoRangeGroup
                checked: root.appSettingsController.analysisTempoRange === modelData
                onCheckedChanged: if (checked) root.appSettingsController.analysisTempoRange = modelData
            }
        }
        Label {
            textFormat: Text.PlainText
            objectName: "analysisTempoRangeExplanation"
            Layout.leftMargin: root.settingIndent
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            text: "Many tracks can be counted at one tempo or at half or double of it. Seabass takes the "
                + "tempo that lies in this range. It applies to tracks analysed from now on, not to "
                + "grids already on a stick."
        }
    }

    // Both off by default.
    ColumnLayout {
        objectName: "analysisGridSetting"
        spacing: 6 * Theme.iconScale
        Subtitle {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: "Beat grid when Seabass analyses a track"
        }
        RowLayout {
            Layout.leftMargin: root.settingIndent
            spacing: 8 * Theme.iconScale
            SeabassCheckBox {
                objectName: "analysisPreferWholeBpmCheck"
                text: "Prefer a whole BPM"
                checked: root.appSettingsController.analysisPreferWholeBpm
                onToggled: root.appSettingsController.analysisPreferWholeBpm = checked
            }
            InfoButton {
                objectName: "analysisPreferWholeBpmInfo"
                explanationTitle: "Prefer a whole BPM"
                explanationText: "If the tempo seems to move a little but a steady whole BPM, such as 122, fits well, "
                    + "the track gets a static grid at that BPM. Can help with electronic music. Applies to "
                    + "tracks analysed from now on. Use Analyse again for tracks already on a stick."
            }
        }
        RowLayout {
            Layout.leftMargin: root.settingIndent
            spacing: 8 * Theme.iconScale
            SeabassCheckBox {
                objectName: "analysisStaticGridsOnlyCheck"
                text: "Only static grids"
                checked: root.appSettingsController.analysisStaticGridsOnly
                onToggled: root.appSettingsController.analysisStaticGridsOnly = checked
            }
            InfoButton {
                objectName: "analysisStaticGridsOnlyInfo"
                explanationTitle: "Only static grids"
                explanationText: "Every track gets one tempo from start to end. Without this, the grid follows a tempo "
                    + "that moves. On live drums or a tempo change, a static grid drifts off the beat. "
                    + "Applies to tracks analysed from now on. Use Analyse again for tracks already on a "
                    + "stick."
            }
        }
    }
}
