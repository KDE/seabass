// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// What Restore original analysis came to, opened by the controller's
// restoreReady(): how many tracks wait for Save to get their original
// analysis back, which were left as they are and why, and for each track
// whose cue points Analyse again moved, a switch that moves them back with
// the grid. A switch starts on only where every move is under the
// threshold set in Preferences, as for Analyse again. A track whose cue
// points cannot go back (rekordbox's libraries hold different ones) has
// its switch off and disabled, with the reason under it. Nothing is
// written until the save. A restore that could not start, or that was
// refused once prepared (nothing kept any more, a library that cannot be
// read, a save writing), opens it too, saying why
// (OriginalAnalysisController::restoreRefused).
SeabassDialog {
    id: dialog
    objectName: "restoreOriginalAnalysisDialog"

    required property var controller

    // The reason of the last refusal; empty for an outcome.
    property string refusal: ""
    readonly property bool refused: refusal.length > 0
    readonly property var outcome: refused ? ({}) : controller.lastRestore ?? ({})
    readonly property int staged: outcome.staged ?? 0
    // Tracks whose restore waited already: left as they were staged, and
    // not this dialog's to take back.
    readonly property int alreadyStaged: outcome.alreadyStaged ?? 0
    readonly property var leftAlone: outcome.leftAlone ?? []
    readonly property string playlist: outcome.playlist ?? ""
    // One track's restore, from its row's menu: its file's name.
    readonly property string track: outcome.track ?? ""
    readonly property int autoCueTracks: outcome.autoCueTracks ?? 0
    readonly property int askedCueTracks: outcome.askedCueTracks ?? 0
    readonly property int thresholdMs: outcome.cueFollowThresholdMs ?? 0
    readonly property int blockedCueTracks: outcome.blockedCueTracks ?? 0
    readonly property int unknownOriginTracks: outcome.unknownOriginTracks ?? 0
    readonly property int cuesCannotMoveTracks: outcome.cuesCannotMoveTracks ?? 0
    readonly property var tracks: refused ? [] : controller.cueReview ?? []
    readonly property int gridOverCuesTracks: outcome.gridOverCuesTracks ?? 0
    // Tracks whose original grid would move the beat from under cue points
    // set since (#453), each with its own "Restore the beat grid anyway".
    readonly property var overCuesTracks: refused ? [] : controller.gridOverCuesReview ?? []

    Connections {
        target: dialog.controller
        function onRestoreReady() {
            dialog.refusal = "";
            dialog.open();
        }
        function onRestoreRefused(message) {
            dialog.refusal = message;
            dialog.open();
        }
    }

    onAboutToShow: cueTrackList.positionViewAtBeginning()
    severity: staged > 0 || alreadyStaged > 0 ? SeabassDialog.Info : SeabassDialog.Warning
    title: qsTr("Restore original analysis")
    headline: refused ? refusal
        : staged === 1 && track.length > 0 ? qsTr("\"%1\" will get back the analysis rekordbox or the player made.").arg(track)
        : staged > 0 ? (staged === 1 ? qsTr("1 track will get back the analysis rekordbox or the player made.")
                                     : qsTr("%n tracks will get back the analysis rekordbox or the player made.", "", staged))
        : alreadyStaged > 0 && track.length > 0 ? qsTr("The original analysis of \"%1\" already waits to be saved.").arg(track)
        : alreadyStaged === 1 ? qsTr("The original analysis of 1 track of \"%1\" already waits to be saved.").arg(playlist)
        : alreadyStaged > 1 ? qsTr("The original analysis of %1 tracks of \"%2\" already waits to be saved.")
                                  .arg(alreadyStaged).arg(playlist)
        : track.length > 0 ? qsTr("\"%1\" cannot get its original analysis back.").arg(track)
        : qsTr("No track of \"%1\" can get its original analysis back.").arg(playlist)
    detailText: (staged === 1 ? qsTr("Its beat grid, waveforms and tempo go back to what they were before Seabass "
                                     + "analysed it again. Cue points you set since stay. Nothing is written until "
                                     + "you save.")
        : staged > 0 ? qsTr("Their beat grid, waveforms and tempo go back to what they were before Seabass "
                            + "analysed them again. Cue points you set since stay. Nothing is written until "
                            + "you save.") : "")
        + (staged > 0 && alreadyStaged > 0
            ? "\n\n" + (alreadyStaged === 1 ? qsTr("1 track already waits to be saved and stays as it is.")
                          : qsTr("%1 tracks already wait to be saved and stay as they are.").arg(alreadyStaged))
            : "")
        // How to restore a waiting one another way (with other cue points,
        // say): this dialog leaves it as it was staged.
        + (alreadyStaged > 0
            ? (staged > 0 ? " " : "")
                + (alreadyStaged === 1
                    ? qsTr("To restore it another way, discard the staged changes with Cancel beside Save, then "
                           + "restore again. Cancel takes back every staged change.")
                    : qsTr("To restore them another way, discard the staged changes with Cancel beside Save, then "
                           + "restore again. Cancel takes back every staged change."))
            : "")
        + (autoCueTracks > 0
            ? "\n\n" + (autoCueTracks === 1
                ? qsTr("On 1 track the cue points Analyse again moved go back with the grid on their own, "
                       + "as they move by less than %1 ms.").arg(thresholdMs)
                : qsTr("On %n tracks the cue points Analyse again moved go back with the grid on their own, "
                       + "as they move by less than %1 ms.", "", autoCueTracks).arg(thresholdMs))
            : "")
        + (askedCueTracks > 0
            ? "\n\n" + (askedCueTracks === 1
                ? qsTr("On 1 track cue points sit on a beat of Seabass's grid that the original grid has "
                       + "elsewhere. They stay where they are unless you switch them on below.")
                : qsTr("On %n tracks cue points sit on a beat of Seabass's grid that the original grid has "
                       + "elsewhere. They stay where they are unless you switch them on below.", "",
                       askedCueTracks))
            : "")
        + (unknownOriginTracks > 0
            ? "\n\n" + (unknownOriginTracks === 1
                ? qsTr("On 1 track what goes back is the analysis that was on the stick before Seabass "
                       + "analysed it again: Seabass had lost its record of its own analyses, so it may not be "
                       + "rekordbox's.")
                : qsTr("On %n tracks what goes back is the analysis that was on the stick before Seabass "
                       + "analysed them again: Seabass had lost its record of its own analyses, so it may not be "
                       + "rekordbox's.", "", unknownOriginTracks))
            : "")
        + (cuesCannotMoveTracks > 0
            ? "\n\n" + (cuesCannotMoveTracks === 1
                ? qsTr("On 1 track the cue points Analyse again moved cannot go back with the grid, for the "
                       + "reason given below. Saved, the grid goes back and those cue points stay where they "
                       + "are, so they no longer sit on it.")
                : qsTr("On %n tracks the cue points Analyse again moved cannot go back with the grid, for the "
                       + "reason given below. Saved, the grid goes back and those cue points stay where they "
                       + "are, so they no longer sit on it.", "", cuesCannotMoveTracks))
            : "")
        + (gridOverCuesTracks > 0
            ? "\n\n" + (gridOverCuesTracks === 1
                ? qsTr("On 1 track the original grid would move the beat from under cue points set on today's "
                       + "grid, or could not be compared with them. It keeps the analysis it has unless you tick it below; ticked, its cue points stay "
                       + "where they are now.")
                : qsTr("On %n tracks the original grid would move the beat from under cue points set on today's "
                       + "grid, or could not be compared with them. They keep the analysis they have unless you tick them below; ticked, their cue "
                       + "points stay where they are now.", "", gridOverCuesTracks))
            : "")
        + (blockedCueTracks > 0
            ? "\n\n" + (blockedCueTracks === 1
                ? qsTr("On 1 track a cue point stays where it is: another cue point is already at the "
                       + "place it would go back to.")
                : qsTr("On %n tracks a cue point stays where it is: another cue point is already at the "
                       + "place it would go back to.", "", blockedCueTracks))
            : "")
    width: Math.min(parent ? parent.width - 2 * Theme.pageMargin : Theme.scaled(700), Theme.scaled(700))

    SelectableText {
        objectName: "restoreLeftAloneLabel"
        visible: dialog.leftAlone.length > 0
        Layout.fillWidth: true
        wrapMode: TextEdit.WordWrap
        color: Theme.textMuted
        text: qsTr("Left as they are:") + "\n" + dialog.leftAlone.map(left => left.name + ": " + left.why).join("\n")
    }

    RowLayout {
        visible: dialog.tracks.length > 0
        Layout.fillWidth: true
        spacing: Theme.rowSpacing
        SelectableText {
            Layout.fillWidth: true
            wrapMode: TextEdit.WordWrap
            font.bold: true
            text: qsTr("Move cue points back onto the original grid?")
        }
        Button {
            objectName: "restoreCuesAllOn"
            text: qsTr("Move all")
            onClicked: dialog.controller.setMoveCuesBackForAll(true)
        }
        Button {
            objectName: "restoreCuesAllOff"
            text: qsTr("Move none")
            onClicked: dialog.controller.setMoveCuesBackForAll(false)
            Keys.onTabPressed: (event) => event.accepted = cueTrackList.focusNextBox(-1, 1)
        }
    }

    // Tab and Shift+Tab go from box to box through the whole list, made
    // row by row and scrolled into view as they come (TabListView); a
    // track whose cue points cannot go back has its switch disabled, so
    // it is passed over.
    TabListView {
        id: cueTrackList
        objectName: "restoreCueTracks"
        // The bar's room, where there is one to show.
        readonly property real scrollBarGutter: 10
        visible: dialog.tracks.length > 0
        Layout.fillWidth: true
        Layout.preferredHeight: Math.min(contentHeight, Theme.scaled(240))
        clip: true
        // A list inside a dialog, not a page: no room kept under it.
        bottomMargin: 0
        interactive: contentHeight > height
        spacing: Theme.rowSpacing
        ScrollBar.vertical: BigScrollBar {}
        boxOfRow: (index) => cueTrackList.itemAtIndex(index)?.tickBox ?? null
        // Which rows can take the keyboard, from the model, so a long
        // list is walked over without making rows to look at them: a
        // track whose cue points cannot go back has its switch disabled.
        rowUsable: (index) => (dialog.tracks[index]?.cannotMove ?? "").length === 0
        // The number of tracks, not the list: every choice makes a new
        // list, which would rebuild the rows, send the view back to the
        // top and take the keyboard off the box just ticked.
        model: dialog.tracks.length
        delegate: ColumnLayout {
            id: track
            required property int index
            readonly property var modelData: dialog.tracks[index]
                ?? ({changeId: "", subject: "", moves: 0, largestMoveMs: 0, moveCues: false})
            readonly property string cannotMove: modelData.cannotMove ?? ""
            readonly property Item tickBox: moveBox
            width: ListView.view.width
            spacing: 0
            RowLayout {
                Layout.fillWidth: true
                Layout.rightMargin: cueTrackList.interactive ? cueTrackList.scrollBarGutter : 0
                spacing: Theme.rowSpacing
                SeabassCheckBox {
                    id: moveBox
                    objectName: "restoreCueSwitch"
                    enabled: track.cannotMove.length === 0
                    checked: track.modelData.moveCues
                    onToggled: dialog.controller.setMoveCuesBack(track.modelData.changeId, checked)
                    Keys.onTabPressed: (event) => event.accepted = cueTrackList.focusNextBox(track.index, 1)
                    Keys.onBacktabPressed: (event) => event.accepted = cueTrackList.focusNextBox(track.index, -1)
                    onActiveFocusChanged: {
                        // Not while opening, which hands the focus back to the
                        // box that had it last.
                        if (activeFocus && dialog.opened && focusReason !== Qt.MouseFocusReason) {
                            cueTrackList.positionViewAtIndex(track.index, ListView.Contain);
                        }
                    }
                }
                Label {
                    textFormat: Text.PlainText
                    Layout.fillWidth: true
                    elide: Text.ElideRight
                    text: track.modelData.subject
                }
                Label {
                    textFormat: Text.PlainText
                    objectName: "restoreCueFigure"
                    color: Theme.textMuted
                    text: track.modelData.moves === 1 ? qsTr("1 cue point, up to %1 ms").arg(track.modelData.largestMoveMs)
                        : qsTr("%n cue points, up to %1 ms", "", track.modelData.moves).arg(track.modelData.largestMoveMs)
                }
            }
            Label {
                textFormat: Text.PlainText
                objectName: "restoreCueCannotMove"
                visible: track.cannotMove.length > 0
                Layout.fillWidth: true
                // Always: this one wraps, so a margin that came and went
                // with the bar would change the height that decides it.
                Layout.rightMargin: cueTrackList.scrollBarGutter
                wrapMode: Text.WordWrap
                color: Theme.textMuted
                text: qsTr("Its cue points cannot go back: %1.").arg(track.cannotMove)
            }
            // What the switch off means (#453): the grid goes back all the
            // same, unchecked against the cue points.
            Label {
                textFormat: Text.PlainText
                objectName: "restoreCuesStayNote"
                visible: track.cannotMove.length === 0 && !track.modelData.moveCues
                Layout.fillWidth: true
                Layout.rightMargin: cueTrackList.scrollBarGutter
                wrapMode: Text.WordWrap
                color: Theme.textMuted
                font.pointSize: Theme.fontSmall
                text: qsTr("With the switch off, the cue points stay where they are now and may end up off "
                           + "the beat.")
            }
        }
    }

    // One tick per track the original grid would leave cue points off the
    // beat on (#453), off until the person ticks it.
    ColumnLayout {
        objectName: "restoreGridOverCuesTracks"
        visible: dialog.overCuesTracks.length > 0
        Layout.fillWidth: true
        spacing: Theme.rowSpacing
        Repeater {
            model: dialog.overCuesTracks.length
            delegate: ColumnLayout {
                id: overTrack
                required property int index
                readonly property var modelData: dialog.overCuesTracks[index]
                    ?? ({changeId: "", subject: "", offBeat: 0, anyway: false})
                Layout.fillWidth: true
                spacing: 0
                RowLayout {
                    Layout.fillWidth: true
                    spacing: Theme.rowSpacing
                    Label {
                        textFormat: Text.PlainText
                        Layout.fillWidth: true
                        elide: Text.ElideRight
                        text: overTrack.modelData.subject
                    }
                    SeabassCheckBox {
                        objectName: "restoreGridAnywayBox"
                        text: qsTr("Restore the beat grid anyway")
                        checked: overTrack.modelData.anyway
                        onToggled: dialog.controller.setRestoreGridAnyway(overTrack.modelData.changeId, checked)
                    }
                }
                Label {
                    textFormat: Text.PlainText
                    objectName: "restoreGridOverCuesNote"
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: Theme.textMuted
                    font.pointSize: Theme.fontSmall
                    text: overTrack.modelData.offBeat === 0
                        ? qsTr("Its original grid could not be compared with the cue points on the track.")
                        : overTrack.modelData.offBeat === 1
                            ? qsTr("Its original grid would move the beat under 1 cue point set on today's grid.")
                            : qsTr("Its original grid would move the beat under %1 cue points set on today's grid.")
                                  .arg(overTrack.modelData.offBeat)
                }
            }
        }
    }

    footer: DialogButtonBox {
        Button {
            objectName: "restoreTakeBackButton"
            visible: dialog.staged > 0
            Keys.onBacktabPressed: (event) => event.accepted = cueTrackList.focusNextBox(cueTrackList.count, -1)
            text: qsTr("Discard restore")
            DialogButtonBox.buttonRole: DialogButtonBox.DestructiveRole
            onClicked: {
                dialog.controller.dropStaged();
                dialog.close();
            }
        }
        Button {
            objectName: "restoreOkButton"
            // The first button shown when there is nothing to take back.
            Keys.onBacktabPressed: (event) => event.accepted = dialog.staged === 0
                && cueTrackList.focusNextBox(cueTrackList.count, -1)
            text: qsTr("OK")
            highlighted: true
            DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
        }
    }
}
