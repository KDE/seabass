// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Library Health's page for tracks whose file is there under a name that only
// stores an accent another way than the library does (#501). OneLibrary's and
// Engine's entries can be pointed at the name as it is stored; the file is
// never touched, and export.pdb cannot take such a path.
HealthCheckPage {
    id: root

    checkTitle: "Names with an accented letter written another way"

    readonly property string error: consistencyController?.accentNamesError ?? ""
    readonly property var names: consistencyController?.accentNames ?? []
    readonly property int unstagedOneClickCount: consistencyController?.unstagedAccentNameOneClickCount ?? 0
    readonly property int stagedCount: consistencyController?.accentNameStagedCount ?? 0
    readonly property bool canStage: !consistencyController?.busy && !consistencyController?.writing
        && !consistencyController?.stickReadOnly
    readonly property bool unstagesAll: root.stagedCount > 0 && root.unstagedOneClickCount === 0

    // The last folder and the file, as on the Moved files page.
    function shortPath(path) {
        const parts = path.split(/[\\/]/).filter(p => p.length > 0);
        return parts.length > 1 ? parts[parts.length - 2] + "/" + parts[parts.length - 1] : path;
    }

    Label {
        textFormat: Text.PlainText
        objectName: "accentNamesSummary"
        Layout.fillWidth: true
        wrapMode: Text.WordWrap
        text: root.error.length > 0 ? "The check could not run: " + root.error
            : root.names.length === 0 ? "Every name is stored the way its library has it."
            : "The library spells an accented letter in " + (root.names.length === 1 ? "this name" : "these names")
              + " differently than the stick does."
              + (root.names.some(name => name.whyNot.length === 0)
                 ? " Seabass can put the library right. The " + (root.names.length === 1 ? "file isn't" : "files aren't") + " changed."
                 : "")
    }

    Button {
        objectName: "putAllRightButton"
        visible: root.unstagedOneClickCount > 0 || root.stagedCount > 0
        text: root.unstagesAll ? "Unstage All" : "Fix All"
        enabled: root.canStage
        onClicked: {
            if (root.unstagesAll) {
                consistencyController?.unstageAccentNames();
            } else {
                consistencyController?.putAllAccentsRight();
            }
        }
    }

    // Nothing shows for sure that the file is the track's: asked first.
    MessageDialog {
        id: confirmAccentDialog
        objectName: "confirmAccentDialog"
        property string expectedPath: ""
        severity: SeabassDialog.Question
        title: "Is this the track's file?"
        acceptText: "Stage Fix"
        onAccepted: consistencyController?.putAccentRight(expectedPath)
    }

    function song(title, artist) {
        return title.length === 0 ? "no title" : "\"" + title + "\"" + (artist.length > 0 ? " by " + artist : "");
    }

    function stage(name) {
        if (!name.oneToConfirm) {
            consistencyController?.putAccentRight(name.expectedPath);
            return;
        }
        confirmAccentDialog.expectedPath = name.expectedPath;
        confirmAccentDialog.headline = (name.title.length > 0 ? "\"" + name.title + "\"" : "This track")
            + " only probably is " + root.shortPath(name.file) + ": " + name.reason + ".";
        confirmAccentDialog.detailText = "In the library: " + root.song(name.title, name.artist) + ", " + name.expectedPath
            + "\nThe file's own: " + root.song(name.fileTitle, name.fileArtist) + ", " + name.file
            + "\n\n" + name.difference + (name.difference.length > 0 ? " " : "") + name.sizes
            + "\n\nIf you aren't sure, listen to the file on a computer first. The fix points the library's entry at this "
            + "file, with a backup first.";
        confirmAccentDialog.open();
    }

    Flickable {
        id: rowsView
        objectName: "accentNamesView"
        Layout.fillWidth: true
        Layout.fillHeight: true
        clip: true
        contentWidth: width
        contentHeight: rowsColumn.implicitHeight
        bottomMargin: root.saveClearance
        interactive: contentHeight + bottomMargin > height
        ScrollBar.vertical: BigScrollBar {}
        ColumnLayout {
            id: rowsColumn
            width: rowsView.width
            spacing: Theme.sectionSpacing
            Repeater {
                model: root.names
                delegate: ColumnLayout {
                    id: nameRow
                    required property var modelData
                    Layout.fillWidth: true
                    spacing: Theme.tightSpacing
                    Label {
                        textFormat: Text.PlainText
                        Layout.fillWidth: true
                        elide: Text.ElideRight
                        font.bold: true
                        text: nameRow.modelData.title.length > 0 ? nameRow.modelData.title
                            : root.shortPath(nameRow.modelData.expectedPath)
                    }
                    Label {
                        textFormat: Text.PlainText
                        Layout.fillWidth: true
                        elide: Text.ElideMiddle
                        color: Theme.textMuted
                        text: (nameRow.modelData.artist.length > 0 ? nameRow.modelData.artist + " · " : "")
                            + nameRow.modelData.libraries + " · " + nameRow.modelData.expectedPath
                    }
                    Label {
                        textFormat: Text.PlainText
                        objectName: "state_" + nameRow.modelData.expectedPath
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        text: {
                            if (nameRow.modelData.whyNot.length > 0) {
                                return (nameRow.modelData.onlyDeviceLibrary ? "Stays as it is: " : "Nothing is offered: ")
                                    + nameRow.modelData.whyNot + ". " + nameRow.modelData.whatNext;
                            }
                            return (nameRow.modelData.staged ? "Staged: the library gets the name as the stick stores it."
                                    : nameRow.modelData.oneClick ? "The file is there, with " + nameRow.modelData.reason + "."
                                                                 : "Probably the file: " + nameRow.modelData.reason + ".")
                                + (nameRow.modelData.staysInDeviceLibrary
                                   ? " DeviceLibrary can't store the new name and stays as it is: a player that only reads DeviceLibrary "
                                     + "may still not find the file." : "");
                        }
                    }
                    Button {
                        objectName: "fix_" + nameRow.modelData.expectedPath
                        visible: nameRow.modelData.whyNot.length === 0
                        text: nameRow.modelData.staged ? "Unstage" : "Fix"
                        enabled: root.canStage
                        onClicked: {
                            if (nameRow.modelData.staged) {
                                consistencyController?.unstageAccentName(nameRow.modelData.expectedPath);
                            } else {
                                root.stage(nameRow.modelData);
                            }
                        }
                    }
                }
            }
        }
    }
}
