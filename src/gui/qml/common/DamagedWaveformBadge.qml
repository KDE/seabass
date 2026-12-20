// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// The badge on a waveform whose analysis file is damaged (#366): the same
// broken-wave drawing as the damaged-audio patch (DamagedAudioBadge, which
// takes no press), here with one. Shown wherever a track's waveform is
// drawn and the file it would come from is broken (DamagedAnalysisMarks'
// "damaged" or "unreadable"). A click offers to repair it, Analyse again
// from the audio as Library Health's repair does; the tooltip says the
// file is damaged and that a click repairs it.
//
// Deliberately not a StatusBadge: that is a text pill for a row's state,
// and this is the broken-wave drawing with no words in it, as
// DamagedAudioBadge is -- a StatusBadge here would say "Damaged" where the
// drawing already says it, in every row.
Item {
    id: badge

    // "damaged" or "unreadable": the waveform file is there but broken.
    // Anything else (also "", not checked yet): no badge. Not `state`: that
    // is Item's own, and shadowing it breaks the item's state machine.
    property string damageState: ""
    // The track the waveform is of, for the repair.
    property string filePath: ""
    property string rekordboxPath: ""
    property string enginePath: ""
    // A TrackImportController (or a stand-in in a test): its
    // analyseTrackAgain() stages the repair, the page's Save writes it.
    property var repairer: null
    // Analyse again is experimental; the page binds the app's setting.
    property bool experimental: false
    readonly property bool broken: damageState === "damaged" || damageState === "unreadable"
    readonly property string tooltipText: qsTr("The waveform file of this track is damaged. Click to repair it.")

    // The height of the badge's body (the drawing's 21-unit rectangle); it
    // is half as wide again. The item is the drawing's whole box (41 x 29
    // units), with room for the turned halves' corners.
    property real side: Theme.scaled(16)
    readonly property real unit: badge.side / 21

    visible: badge.broken
    width: 41 * badge.unit
    height: 29 * badge.unit

    // Anything clickable is also reachable by keyboard: on the Tab order
    // while it shows, Enter, Return and Space open the offer, and a screen
    // reader's press action does the same. The badge is an Item, so the
    // style draws no focus ring of its own: the ring below is ours.
    activeFocusOnTab: badge.broken
    Accessible.role: Accessible.Button
    Accessible.name: badge.tooltipText
    Accessible.description: badge.tooltipText
    Accessible.onPressAction: repairOffer.open()

    Keys.onReturnPressed: (event) => { repairOffer.open(); event.accepted = true; }
    Keys.onEnterPressed: (event) => { repairOffer.open(); event.accepted = true; }
    Keys.onSpacePressed: (event) => { repairOffer.open(); event.accepted = true; }

    Image {
        anchors.fill: parent
        source: "qrc:/qt/qml/SeabassGui/qml/icons/damaged_audio.svg"
        // The height alone: the width follows the drawing's own aspect, so
        // the rendered image is not stretched a fraction to fit.
        sourceSize.height: Math.ceil(badge.height)
        fillMode: Image.PreserveAspectFit
        smooth: true
    }

    // The keyboard focus ring, in the accent colour as the rail's cursor.
    Rectangle {
        objectName: "focusRing"
        anchors.fill: parent
        anchors.margins: -Theme.scaled(2)
        radius: Theme.scaled(4)
        color: "transparent"
        border.width: Theme.scaled(2)
        border.color: Theme.accent
        visible: badge.activeFocus
    }

    HoverHandler {
        id: hover
        cursorShape: Qt.PointingHandCursor
    }
    ToolTip.visible: hover.hovered
    ToolTip.delay: 400
    ToolTip.text: badge.tooltipText

    // The press is taken here, not by the waveform under the badge: the
    // badge sits on top of it, so its seek or open click does not fire.
    TapHandler {
        acceptedButtons: Qt.LeftButton
        onTapped: repairOffer.open()
    }

    SeabassDialog {
        id: repairOffer
        objectName: "damagedWaveformRepairOffer"
        severity: SeabassDialog.Warning
        title: qsTr("Repair the waveform file")
        headline: qsTr("Analyse this track again?")
        detailText: qsTr("Its waveform file is damaged, so no waveform is drawn for the track. Analyse again makes new "
                         + "analysis files from its audio, with a new beat grid and waveform. Nothing is written until "
                         + "you save.")
            + (badge.experimental ? ""
                : "\n\n" + qsTr("Analyse again is an experimental feature. Switch on experimental features in "
                                + "Preferences to use it."))
        footer: DialogButtonBox {
            Button {
                objectName: "damagedWaveformRepairCancelButton"
                text: qsTr("Cancel")
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
            Button {
                objectName: "damagedWaveformRepairConfirmButton"
                text: qsTr("Analyse again")
                highlighted: true
                enabled: badge.experimental && badge.repairer !== null && badge.filePath.length > 0
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
        }
        onAccepted: {
            if (badge.repairer !== null && badge.filePath.length > 0) {
                badge.repairer.analyseTrackAgain(badge.rekordboxPath, badge.enginePath, badge.filePath);
            }
        }
    }
}
