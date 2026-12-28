// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import SeabassGui

// Preferences: Seabass on this computer. Its folders, its updates, the
// experimental toggle and the export for testing.
PreferencesCategory {
    id: root
    key: "system"
    title: PreferencesCategories.system
    settings: ["seabassHomeDirectory", "stickBackupDirectory", "experimentalFeaturesEnabled"]
    updateSettings: ["automatic", "includeTesting"]

    // Null in the tests that do not care about it: every use below is
    // guarded, so the page renders without one.
    property var updateChecker: null
    signal anonymizeLibraryRequested()
    // The ten taps on the version line were made.
    signal testingRevealed()

    // Where full stick backups go. One `<stick label>.zip` per
    // stick, in a place the user can find and open with 7-Zip/unzip.
    ColumnLayout {
        spacing: Theme.scaled(6)
        Subtitle { text: "Seabass data directory" }
        Label {
            textFormat: Text.PlainText
            Layout.leftMargin: root.settingIndent
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            text: "One folder for everything Seabass owns here: stick images under backups/full, "
                + "anonymized exports under testdata, and its own bookkeeping under metadata. "
                + "Moving it does not move what is already there."
        }
        RowLayout {
            Layout.leftMargin: root.settingIndent
            Layout.fillWidth: true
            spacing: 8
            Label {
                textFormat: Text.PlainText
                objectName: "seabassHomeValue"
                Layout.fillWidth: true
                elide: Text.ElideMiddle
                font.family: Theme.dataFamily
                text: root.appSettingsController.seabassHomeDirectory
            }
            Button {
                text: "Change…"
                onClicked: seabassHomeDialog.open()
            }
            Button {
                text: "Reset"
                onClicked: root.appSettingsController.seabassHomeDirectory = ""
            }
        }
        FolderDialog {
            id: seabassHomeDialog
            title: "Choose where Seabass keeps its data on this computer"
            currentFolder: root.appSettingsController.toLocalFileUrl(root.appSettingsController.seabassHomeDirectory)
            onAccepted: root.appSettingsController.seabassHomeDirectory = selectedFolder.toString()
        }
    }

    ColumnLayout {
        spacing: Theme.scaled(6)
        Subtitle { text: "Full backups" }
        Label {
            textFormat: Text.PlainText
            Layout.leftMargin: root.settingIndent
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            text: "Folder where each stick's backup archive is kept. Moving it does not move existing backups."
        }
        RowLayout {
            Layout.leftMargin: root.settingIndent
            Layout.fillWidth: true
            spacing: 8
            Label {
                textFormat: Text.PlainText
                objectName: "backupPathLabel"
                Layout.fillWidth: true
                elide: Text.ElideMiddle
                font.family: Theme.dataFamily
                text: root.appSettingsController.stickBackupDirectory
            }
            Button {
                text: "Change…"
                onClicked: backupFolderDialog.open()
            }
            Button {
                text: "Reset"
                onClicked: root.appSettingsController.stickBackupDirectory = ""
            }
        }
        FolderDialog {
            id: backupFolderDialog
            title: "Choose where to keep full stick backups"
            currentFolder: root.appSettingsController.toLocalFileUrl(root.appSettingsController.stickBackupDirectory)
            onAccepted: root.appSettingsController.stickBackupDirectory = selectedFolder.toString()
        }
    }

    // Off by default and it stays off: this is the only thing in Seabass
    // that makes a network request, and the promise on the website is
    // nothing phoning home unless you tell it to. With the box unticked
    // nothing is sent, ever. "Check now" is a different matter: pressing a
    // button is the clearest consent there is.
    ColumnLayout {
        Layout.fillWidth: true
        spacing: Theme.scaled(6)

        Subtitle { text: "Updates" }
        Label {
            textFormat: Text.PlainText
            objectName: "currentVersionLabel"
            Layout.leftMargin: root.settingIndent
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            text: root.updateChecker === null ? ""
                : "Seabass " + root.updateChecker.currentVersion
                  + " (" + root.updateChecker.currentChannel + ")"
                  + (root.updateChecker.currentCommit.length > 0
                     ? ", built from " + root.updateChecker.currentCommit : "")
            // The hidden way in for people who know: ten taps here
            // within five seconds and Seabass starts telling them
            // about alphas and betas too. Nothing on the screen
            // says so, on purpose (UpdateChecker::versionTapped).
            TapHandler {
                enabled: root.updateChecker !== null
                onTapped: {
                    if (root.updateChecker.versionTapped()) {
                        root.testingRevealed();
                    }
                }
            }
        }

        SeabassCheckBox {
            Layout.leftMargin: root.settingIndent
            objectName: "automaticUpdateCheck"
            text: "Check for new versions of Seabass"
            enabled: root.updateChecker !== null
            checked: root.updateChecker !== null && root.updateChecker.automatic
            onToggled: root.updateChecker.automatic = checked
            ToolTip.visible: hovered
            ToolTip.text: "Once a day, Seabass asks the website which version is the newest. "
                + "Nothing about you, your sticks or your library is sent, and with this off "
                + "Seabass makes no network request at all."
        }
        Label {
            textFormat: Text.PlainText
            Layout.leftMargin: root.settingIndent
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            font.pointSize: Theme.fontSmall
            text: "It downloads one small file from vizzzion.org and compares version "
                + "numbers here. No account, no identifier, nothing about your library."
        }

        // Which releases count. A stable Seabass hears about stable
        // releases only, unless this is on. Not shown until it has
        // been switched on once, by running an alpha, a beta or a
        // published dev package, or by the tap sequence above; from
        // then on it stays, so it can be switched off again (see
        // UpdateChecker::includeTesting).
        SeabassCheckBox {
            Layout.leftMargin: root.settingIndent
            objectName: "includeTestingUpdates"
            Layout.fillWidth: true
            Layout.maximumWidth: Math.ceil(implicitWidth)
            visible: root.updateChecker !== null && root.updateChecker.testingOptionRevealed
            text: "Also tell me about alpha and beta versions"
            enabled: root.updateChecker !== null && !root.updateChecker.runningPreRelease
            checked: root.updateChecker !== null && root.updateChecker.includeTesting
            onToggled: root.updateChecker.includeTesting = checked
            ToolTip.visible: hovered
            ToolTip.text: root.updateChecker !== null && root.updateChecker.runningPreRelease
                ? "This is a " + root.updateChecker.currentChannel + " version, so it hears about every release."
                : "Off, a stable Seabass hears about stable releases only."
        }

        // The check and its answer on one line: the spinner sits on
        // the button, and what came back is said beside it. The
        // spinner stays for a moment even when the answer is
        // instant, or a check that took 80 ms looks like a button
        // that did nothing.
        RowLayout {
            Layout.leftMargin: root.settingIndent
            Layout.fillWidth: true
            spacing: Theme.rowSpacing
            Button {
                id: checkNowButton
                objectName: "checkForUpdatesNow"
                readonly property bool checking: (root.updateChecker !== null
                    && root.updateChecker.state === "checking") || minimumSpin.running
                text: "Check Now"
                enabled: root.updateChecker !== null && !checkNowButton.checking
                leftPadding: checkNowButton.checking
                    ? checkSpinner.width + 2 * Theme.tightSpacing : rightPadding
                onClicked: {
                    minimumSpin.restart();
                    root.updateChecker.checkNow();
                }
                SeabassBusyIndicator {
                    id: checkSpinner
                    objectName: "checkForUpdatesSpinner"
                    anchors.left: parent.left
                    anchors.leftMargin: Theme.tightSpacing
                    anchors.verticalCenter: parent.verticalCenter
                    width: Theme.scaled(18)
                    height: Theme.scaled(18)
                    running: checkNowButton.checking
                    visible: running
                }
                Timer {
                    id: minimumSpin
                    interval: 700
                }
            }
            Label {
                textFormat: Text.PlainText
                objectName: "updateCheckResult"
                Layout.fillWidth: true
                Layout.alignment: Qt.AlignVCenter
                wrapMode: Text.WordWrap
                visible: text.length > 0
                text: root.updateChecker === null ? ""
                    : checkNowButton.checking ? "Checking…" : root.updateChecker.message
                color: root.updateChecker === null || checkNowButton.checking ? Theme.textMuted
                    : root.updateChecker.runningWithdrawn ? Theme.danger
                    : root.updateChecker.updateAvailable ? Theme.good
                    : Theme.textMuted
            }
        }
        Button {
            Layout.leftMargin: root.settingIndent
            visible: root.updateChecker !== null
                && (root.updateChecker.updateAvailable || root.updateChecker.runningWithdrawn)
            text: "Open the download page"
            onClicked: Qt.openUrlExternally(root.updateChecker.downloadPage)
        }
    }

    // The things most people never need.
    ColumnLayout {
        spacing: Theme.scaled(6)
        Subtitle { text: "Experimental and testing" }
        // Absent in a build with SEABASS_EXPERIMENTAL off
        // (AppSettingsController::experimentalBuildSupported()).
        SeabassCheckBox {
            objectName: "experimentalFeaturesCheck"
            Layout.leftMargin: root.settingIndent
            visible: root.appSettingsController.experimentalBuildSupported
            text: "Enable experimental features"
            checked: root.appSettingsController.experimentalFeaturesEnabled
            onToggled: root.appSettingsController.experimentalFeaturesEnabled = checked
            ToolTip.visible: hovered
            ToolTip.text: "Experimental features are newer, less-tested parts of Seabass; they may be "
                + "unstable, incomplete, or change without notice."
        }
        // Here and not an ActionCard on the main screen: a maintainer's tool,
        // not a per-stick everyday action (docs/testing.md). In every build.
        Button {
            objectName: "anonymizeLibraryButton"
            Layout.leftMargin: root.settingIndent
            text: "Export Anonymized Library for Testing…"
            onClicked: root.anonymizeLibraryRequested()
        }
    }
}
