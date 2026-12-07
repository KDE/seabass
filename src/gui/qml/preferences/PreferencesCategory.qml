// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Layouts
import SeabassGui

// One category of Preferences (AppSettingsPage): its settings down the right
// side, and what the page needs to know to list it on the left.
//
// A long control or label in one has Layout.fillWidth with its own width as
// the maximum: it wraps in a narrow window and is no wider than its text in
// any other.
ColumnLayout {
    required property var appSettingsController
    property string key
    // Its name in the list, from PreferencesCategories.
    property string title
    // The settings it holds: AppSettingsController's properties, and
    // UpdateChecker's. The page compares these with what they were when it
    // opened, so a setting missing here is never asked about.
    property var settings: []
    property var updateSettings: []
    property bool offered: true
    // Scaled, so the indent follows the system font size.
    readonly property real settingIndent: Theme.scaled(20)

    Layout.fillWidth: true
    spacing: Theme.sectionSpacing
}
