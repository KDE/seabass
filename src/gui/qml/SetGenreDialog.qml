// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// One genre for many tracks at once (#370): a playlist's or All tracks'
// "Set Genre...". Before anything is staged it says how many tracks get
// the genre, how many already have it, and how many are left out and why
// (a genre Seabass cannot read, a track it does not edit here), with what
// to do about those. OK stages them as one batch, which the menu takes
// back as a whole.
//
// What is staged is exactly what was typed. The stick's genres are offered
// under the field, and its own spelling of a genre typed in other capitals
// is offered, both taken only when clicked. Past 255 characters the
// summary says so and OK stays off.
SeabassDialog {
    id: dialog
    objectName: "setGenreDialog"
    // The TrackEditController that stages the genres.
    property var controller: null
    property string rekordboxPath: ""
    property string enginePath: ""
    // [{filePath, title}]: the tracks the genre is for.
    property var tracks: []
    // The batch's name for the controller: the playlist, "" for All tracks.
    property string batch: ""
    // Where the tracks are, for the headline: "in the playlist “X”" or
    // "on this stick".
    property string scopeText: ""
    // The tracks are every track of the stick: the summary also says
    // which genres are then on no track.
    property bool wholeLibrary: false

    readonly property var filePaths: dialog.tracks.map(t => t.filePath)
    readonly property bool hasController: dialog.controller !== null && ("genreBatchPlan" in dialog.controller)
    // Asked again whenever the stick's read or what is staged changes.
    readonly property var plan: {
        if (!dialog.hasController || !dialog.visible) {
            return ({known: false, change: 0, summary: ""});
        }
        // Dependencies: asked again once the stick is read and when
        // what is staged changes.
        void dialog.controller.indexReading;
        void dialog.controller.pendingRevision;
        return dialog.controller.genreBatchPlan(dialog.filePaths, genreField.text, dialog.wholeLibrary);
    }
    readonly property bool canSet: dialog.plan.known === true && dialog.plan.change > 0 && dialog.plan.tooLong !== true
    property var suggestions: []
    property string spelling: ""

    severity: SeabassDialog.Question
    title: qsTr("Set genre")
    headline: dialog.tracks.length === 1 ? qsTr("Set the genre of the 1 track %1.").arg(dialog.scopeText)
        : qsTr("Set the genre of the %n tracks %1.", "", dialog.tracks.length).arg(dialog.scopeText)
    detailText: qsTr("It is written exactly as typed, into every library on the stick, when you Save.")
    standardButtons: Dialog.Ok | Dialog.Cancel

    function offer() {
        const typed = genreField.text;
        const found = dialog.hasController ? dialog.controller.genreSuggestions(typed, 6) : [];
        dialog.spelling = dialog.hasController && typed.trim().length > 0 ? dialog.controller.genreSpelling(typed) : "";
        // Neither the field's own text nor the spelling its Use button offers.
        dialog.suggestions = found.filter(name => name !== typed && name !== dialog.spelling);
    }
    function take(name) {
        genreField.text = name;
        dialog.offer();
        genreField.forceActiveFocus();
    }

    onAboutToShow: {
        genreField.text = "";
        dialog.suggestions = [];
        dialog.spelling = "";
        if (dialog.hasController) {
            dialog.controller.readIndex(dialog.rekordboxPath, dialog.enginePath);
        }
    }
    onOpened: Qt.callLater(() => {
        dialog.markFooterDefault(dialog.standardButton(Dialog.Ok));
        if (!dialog.bodyFocusPicked()) {
            genreField.forceActiveFocus();
        }
    })
    Component.onCompleted: standardButton(Dialog.Ok).enabled = Qt.binding(() => dialog.canSet)
    onAccepted: dialog.controller.setGenreForTracks(dialog.rekordboxPath, dialog.enginePath, dialog.tracks,
                                                    genreField.text, dialog.batch)

    TextField {
        id: genreField
        objectName: "setGenreField"
        Layout.fillWidth: true
        placeholderText: qsTr("No genre")
        Accessible.name: qsTr("Genre")
        onTextEdited: dialog.offer()
        onAccepted: {
            if (dialog.canSet) {
                dialog.accept();
            }
        }
    }
    Label {
        objectName: "setGenreSpelling"
        visible: dialog.spelling.length > 0 && dialog.spelling !== genreField.text
        Layout.fillWidth: true
        wrapMode: Text.WordWrap
        textFormat: Text.PlainText
        text: qsTr("The stick spells it \u201C%1\u201D").arg(dialog.spelling)
        color: Theme.textMuted
        font.pointSize: Theme.fontSmall
    }
    Button {
        objectName: "setGenreSpellingButton"
        visible: dialog.spelling.length > 0 && dialog.spelling !== genreField.text
        flat: true
        focusPolicy: Qt.NoFocus
        text: qsTr("Use \u201C%1\u201D").arg(dialog.spelling)
        onClicked: dialog.take(dialog.spelling)
    }
    Repeater {
        model: dialog.suggestions
        delegate: ItemDelegate {
            required property string modelData
            required property int index
            objectName: "setGenreSuggestion" + index
            Layout.fillWidth: true
            text: modelData
            focusPolicy: Qt.NoFocus
            font.pointSize: Theme.fontSmall
            onClicked: dialog.take(modelData)
        }
    }
    // How many get it, already have it, are left out and why.
    Label {
        objectName: "setGenreSummary"
        Layout.fillWidth: true
        Layout.topMargin: Theme.tightSpacing
        wrapMode: Text.WordWrap
        textFormat: Text.PlainText
        text: dialog.plan.summary !== undefined ? dialog.plan.summary : ""
        color: dialog.plan.tooLong === true ? Theme.danger : Theme.text
    }
}
