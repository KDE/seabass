// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// "Playlists found" (#461): the playlist files of a folder offered to the
// import, as the look found them (TrackImportController::playlistImport).
// One row a playlist, ticked unless it cannot be; where the stick has a
// playlist or folder of its name, the row asks what happens to it, and
// Import with Playlists waits for the answer. The tracks of the ticked
// playlists outside the folder are copied only when their box is ticked.
// Tracks Only imports the folder as before, without its playlists.
SeabassDialog {
    id: dialog
    objectName: "playlistImportDialog"

    // PlaylistImportModel, or anything with its roles, properties and
    // setters (the QML tests' stand-in).
    property var importModel: null
    signal importWithPlaylists()
    signal tracksOnly()

    readonly property int count: dialog.importModel ? dialog.importModel.count : 0
    readonly property bool ready: dialog.importModel ? dialog.importModel.ready === true : false
    readonly property int outsideCount: dialog.importModel ? dialog.importModel.outsideCount : 0
    // At least 1 MB for any outside track at all: "0 MB" reads as nothing.
    readonly property int outsideMegabytes: dialog.outsideCount === 0 ? 0
        : Math.max(1, Math.ceil((dialog.importModel.outsideBytes ?? 0) / (1024 * 1024)))
    // A row asks while its clash is not answered; rows that can be
    // ticked, and those that are.
    property int asking: 0
    property int tickable: 0
    property int ticked: 0
    function countAsking() {
        let open = 0;
        let canTick = 0;
        let on = 0;
        for (let i = 0; i < rows.count; ++i) {
            const row = rows.itemAt(i);
            if (!row) {
                continue;
            }
            open += row.asks ? 1 : 0;
            canTick += row.tickable ? 1 : 0;
            on += row.ticked ? 1 : 0;
        }
        dialog.asking = open;
        dialog.tickable = canTick;
        dialog.ticked = on;
    }

    // Rows made while it was closed are counted when it shows.
    onAboutToShow: dialog.countAsking()

    severity: SeabassDialog.Question
    title: qsTr("Playlists found")
    // Those with nothing to import are not offered: said, not counted as
    // ones to import.
    headline: dialog.tickable === dialog.count
        ? (dialog.count === 1 ? qsTr("The folder holds a playlist. Import it as well?")
                              : qsTr("The folder holds %n playlists. Import them as well?", "", dialog.count))
        : dialog.tickable === 0
        ? (dialog.count === 1 ? qsTr("The folder holds a playlist, but it cannot be imported.")
                              : qsTr("The folder holds %n playlists, but none of them can be imported.", "", dialog.count))
        : dialog.tickable === 1
        ? qsTr("The folder holds %n playlists, 1 of them can be imported. Import it as well?", "", dialog.count)
        : qsTr("The folder holds %n playlists, %1 of them can be imported. Import them as well?", "", dialog.count)
            .arg(dialog.tickable)
    // None can be imported: nothing becomes a playlist, so nothing said.
    detailText: dialog.tickable === 0 ? ""
        : dialog.tickable === 1
        ? qsTr("It becomes a playlist on the stick, in every library it has. Nothing is copied until you Save.")
        : qsTr("Each one becomes a playlist on the stick, in every library it has. Nothing is copied until you Save.")

    ColumnLayout {
        Layout.fillWidth: true
        spacing: Theme.sectionSpacing

        // The rows scroll past a third of the window's height: a folder
        // of many playlists keeps the buttons in reach.
        ScrollView {
            id: rowsScroll
            objectName: "playlistImportRows"
            Layout.fillWidth: true
            Layout.preferredHeight: Math.min(rowsColumn.implicitHeight,
                                             Math.max(160, (dialog.parent ? dialog.parent.height : 600) / 3))
            contentWidth: availableWidth
            clip: true
            ColumnLayout {
                id: rowsColumn
                width: rowsScroll.availableWidth
                spacing: Theme.sectionSpacing
                Repeater {
                    id: rows
                    model: dialog.importModel
                    onCountChanged: Qt.callLater(dialog.countAsking)
                    delegate: ColumnLayout {
                        id: row
                        objectName: "playlistImportRow"
                        required property int index
                        required property string name
                        required property string wantedName
                        required property bool ticked
                        required property bool tickable
                        required property string refusal
                        required property int tracks
                        required property int problems
                        required property int notFound
                        required property bool clash
                        required property bool clashIsFolder
                        required property bool clashSpelledTwoWays
                        required property int answer
                        required property string secondName
                        required property bool alreadyOnStick
                        required property bool nothingToAdd
                        required property string file
                        required property int guessed
                        required property string guessedFiles
                        // Its clash still waits for an answer, ticked, with
                        // something to add (as the model's ready() has it).
                        readonly property bool asks: row.ticked && row.clash && !row.alreadyOnStick && !row.nothingToAdd
                            && row.answer === 0
                        onAsksChanged: Qt.callLater(dialog.countAsking)
                        onTickedChanged: Qt.callLater(dialog.countAsking)
                        onTickableChanged: Qt.callLater(dialog.countAsking)
                        // A file that could not be read has no name of its
                        // own yet: its file's.
                        readonly property string fileName: row.file.substring(row.file.lastIndexOf("/") + 1) // path-ok: a file path
                        property bool showGuessed: false
                        Layout.fillWidth: true
                        spacing: Theme.tightSpacing

                        SeabassCheckBox {
                            objectName: "playlistImportTick"
                            Layout.fillWidth: true
                            enabled: row.tickable
                            checked: row.ticked
                            text: row.wantedName.length === 0
                                ? qsTr("%1: can't be read").arg(row.fileName)
                                : row.tracks === 1 ? qsTr("%1, 1 track").arg(row.wantedName)
                                : qsTr("%1, %n tracks", "", row.tracks).arg(row.wantedName)
                            onToggled: dialog.importModel.setTicked(row.index, checked)
                        }
                        // Why it cannot be ticked, or what of it is left out: one
                        // line under its name, on the box's text.
                        Label {
                            textFormat: Text.PlainText
                            objectName: "playlistImportRowNote"
                            Layout.fillWidth: true
                            Layout.leftMargin: Theme.rowSpacing * 3
                            visible: text.length > 0
                            wrapMode: Text.WordWrap
                            color: Theme.textMuted
                            text: {
                                if (row.refusal.length > 0) {
                                    return row.refusal;
                                }
                                if (row.alreadyOnStick) {
                                    return qsTr("\"%1\" is on the stick already, with all of these tracks.").arg(row.wantedName);
                                }
                                if (row.tracks === 0) {
                                    return row.notFound > 0
                                        ? qsTr("None of its tracks were found, so there is nothing to import.")
                                        : qsTr("None of its entries is a file Seabass can import, so there is nothing "
                                               + "to import.");
                                }
                                const parts = [];
                                if (row.notFound > 0) {
                                    parts.push(row.notFound === 1 ? qsTr("1 track not found") : qsTr("%n tracks not found", "", row.notFound));
                                }
                                if (row.problems > 0) {
                                    parts.push(row.problems === 1 ? qsTr("1 entry that is not one file on this computer")
                                                                  : qsTr("%n entries that are not one file on this computer", "", row.problems));
                                }
                                const left = parts.length > 0 ? qsTr("%1: left out.").arg(parts.join(", ")) : "";
                                const nothing = row.ticked && row.nothingToAdd
                                    ? qsTr("None of its tracks is imported, so it gets nothing.") : "";
                                return [left, nothing].filter(text => text.length > 0).join(" ");
                            }
                        }
                        // Files found by their folders' names or through a link,
                        // not where the playlist says: marked, named on request.
                        RowLayout {
                            Layout.fillWidth: true
                            Layout.leftMargin: Theme.rowSpacing * 3
                            visible: row.ticked && row.guessed > 0
                            spacing: Theme.rowSpacing
                            Label {
                                textFormat: Text.PlainText
                                objectName: "playlistImportGuessed"
                                Layout.fillWidth: true
                                wrapMode: Text.WordWrap
                                color: Theme.warnText
                                text: row.guessed === 1
                                    ? qsTr("1 track was found in another place than the playlist says.")
                                    : qsTr("%n tracks were found in another place than the playlist says.", "", row.guessed)
                            }
                            Button {
                                objectName: "playlistImportGuessedToggle"
                                flat: true
                                text: row.showGuessed ? qsTr("Hide them") : qsTr("Show them")
                                onClicked: row.showGuessed = !row.showGuessed
                            }
                        }
                        Label {
                            textFormat: Text.PlainText
                            objectName: "playlistImportGuessedFiles"
                            Layout.fillWidth: true
                            Layout.leftMargin: Theme.rowSpacing * 3
                            visible: row.ticked && row.guessed > 0 && row.showGuessed
                            wrapMode: Text.WrapAnywhere
                            color: Theme.textMuted
                            text: row.guessedFiles
                        }
                        // The stick has a playlist or a folder of that name: what
                        // happens to it, asked with no answer given.
                        ColumnLayout {
                            objectName: "playlistImportClash"
                            Layout.fillWidth: true
                            Layout.leftMargin: Theme.rowSpacing * 3
                            visible: row.ticked && row.clash && !row.alreadyOnStick
                            spacing: Theme.tightSpacing
                            Label {
                                textFormat: Text.PlainText
                                objectName: "playlistImportClashText"
                                Layout.fillWidth: true
                                wrapMode: Text.WordWrap
                                text: row.clashSpelledTwoWays
                                    ? qsTr("The stick has \"%1\" with its accents stored more than one way, as two playlists or folders, so it is not known which one the tracks are for. It can only become a second playlist. To add to one of them, discard this import, rename the others in Browse, and drop the folder again.").arg(row.wantedName)
                                    : row.clashIsFolder
                                    ? qsTr("The stick has a folder called \"%1\", so it can only become a second playlist.").arg(row.wantedName)
                                    : qsTr("\"%1\" is on the stick already. What happens to it?").arg(row.wantedName)
                            }
                            RadioButton {
                                objectName: "playlistImportAddMissing"
                                Accessible.onToggleAction: click()
                                Accessible.onPressAction: click()
                                visible: !row.clashIsFolder && !row.clashSpelledTwoWays
                                checked: row.answer === 1
                                text: qsTr("Add the missing tracks to it")
                                onClicked: dialog.importModel.setAnswer(row.index, 1)
                            }
                            RadioButton {
                                objectName: "playlistImportSecondOne"
                                Accessible.onToggleAction: click()
                                Accessible.onPressAction: click()
                                checked: row.answer === 2
                                text: qsTr("Make a second one: %1").arg(row.secondName)
                                onClicked: dialog.importModel.setAnswer(row.index, 2)
                            }
                        }
                    }
                }
            }
        }

        // Unticked to start with: copying files from elsewhere takes room,
        // so it is chosen.
        SeabassCheckBox {
            objectName: "playlistImportOutside"
            Layout.fillWidth: true
            visible: dialog.outsideCount > 0
            checked: dialog.importModel ? dialog.importModel.outsideTicked === true : false
            text: dialog.outsideCount === 1
                ? qsTr("Also copy the 1 track of these playlists that is outside the folder (%1 MB)").arg(dialog.outsideMegabytes)
                : qsTr("Also copy the %n tracks of these playlists that are outside the folder (%1 MB)", "",
                       dialog.outsideCount).arg(dialog.outsideMegabytes)
            onToggled: dialog.importModel.setOutsideTicked(checked)
        }

        // Why Import with Playlists waits.
        Label {
            textFormat: Text.PlainText
            objectName: "playlistImportWaits"
            Layout.fillWidth: true
            visible: dialog.asking > 0
            wrapMode: Text.WordWrap
            color: Theme.warnText
            text: dialog.asking === 1
                ? qsTr("Choose what happens to the playlist that is on the stick already, then import.")
                : qsTr("Choose what happens to the %n playlists that are on the stick already, then import.", "",
                       dialog.asking)
        }
    }

    footer: DialogButtonBox {
        Button {
            objectName: "playlistImportTracksOnly"
            text: qsTr("Tracks Only")
            DialogButtonBox.buttonRole: DialogButtonBox.ActionRole
            onClicked: {
                dialog.close();
                dialog.tracksOnly();
            }
        }
        Button {
            objectName: "playlistImportCancel"
            text: qsTr("Cancel")
            DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
        }
        Button {
            objectName: "playlistImportWithPlaylists"
            text: qsTr("Import with Playlists")
            highlighted: true
            // Something ticked: with none it would import tracks only.
            enabled: dialog.ready && dialog.ticked > 0
            DialogButtonBox.buttonRole: DialogButtonBox.ActionRole
            // Closed by the page once the import took it: refused, the
            // answers stay.
            onClicked: dialog.importWithPlaylists()
        }
    }
}
