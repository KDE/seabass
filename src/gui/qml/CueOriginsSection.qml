// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// A track's details: where Seabass first found the cue points it moved
// (#192), each with where it is now, and "Put back..." to the page that
// puts them back (CueOriginsPage, this track alone). Hidden, taking no
// room, for a track Seabass has not moved a cue point of: most have none,
// and the stick is read for it only when its record is there.
ColumnLayout {
    id: section
    objectName: "cueOriginsSection"

    // The row shown: its library's catalog folder and its audio file.
    required property string libraryPath
    required property string filePath

    // The catalogs beside the row's, read for the track's other rows.
    readonly property var catalogs: originsController.catalogPathsBeside(section.libraryPath)
    readonly property alias controller: originsController
    readonly property var track: originsController.tracks.count > 0 ? originsController.tracks.get(0) : null

    signal putBackRequested(string rekordboxPath, string enginePath, string filePath)

    visible: section.track !== null
    spacing: Theme.tightSpacing

    CueOriginsController {
        id: originsController
        onlyFilePath: section.filePath
    }
    // A Put Back from these details (or any other save of this stick)
    // moves what is shown here: read again, unless a read is running.
    Connections {
        target: EditSessionRegistry
        function onSaveFinished(libraryId, summary) {
            if (libraryId === EditSessionRegistry.libraryIdForPath(section.libraryPath) && !originsController.busy) {
                section.read();
            }
        }
    }
    function read() {
        if (section.filePath.length > 0 && section.libraryPath.length > 0) {
            originsController.scan(section.catalogs.rekordboxPath, section.catalogs.enginePath);
        }
    }
    onFilePathChanged: section.read()
    Component.onCompleted: section.read()

    function formatMs(ms) {
        const whole = Math.max(0, Math.round(ms));
        const minutes = Math.floor(whole / 60000);
        const seconds = Math.floor((whole % 60000) / 1000);
        const millis = whole % 1000;
        return minutes + ":" + (seconds < 10 ? "0" : "") + seconds + "." + ("00" + millis).slice(-3);
    }

    RowLayout {
        Layout.fillWidth: true
        spacing: Theme.rowSpacing
        Subtitle {
            objectName: "cueOriginsHeading"
            text: "Where the cue points were first"
            Layout.fillWidth: true
        }
        Button {
            objectName: "putBackButton"
            text: "Put back..."
            icon.source: Theme.iconUrl("edit-undo")
            icon.color: enabled ? Theme.text : Theme.textMuted
            enabled: section.track !== null && section.track.awayCount > 0
            ToolTip.visible: hovered
            ToolTip.text: enabled ? "Choose which of these cue points go back where you put them"
                                  : "You moved every one of them on a player since. Those places are yours."
            onClicked: section.putBackRequested(section.catalogs.rekordboxPath, section.catalogs.enginePath,
                                                section.filePath)
        }
    }
    Repeater {
        model: section.track !== null ? section.track.lines : []
        delegate: Label {
            textFormat: Text.PlainText
            id: line
            required property var modelData
            objectName: "cueOriginsLine"
            Layout.fillWidth: true
            elide: Text.ElideRight
            opacity: line.modelData.standing === "away" ? 1 : 0.5
            text: line.modelData.library + ", " + line.modelData.cue + ": first at "
                + section.formatMs(line.modelData.firstMs)
                + (line.modelData.standing === "away" ? ", now at " + section.formatMs(line.modelData.nowMs)
                                                      : ", moved on a player since")
            ToolTip.visible: lineHover.hovered
            ToolTip.text: line.modelData.history
            HoverHandler { id: lineHover }
        }
    }
}
