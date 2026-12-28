// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// A track's genre as text that turns into a field when clicked (#370), as
// the comment does (TrackCommentEditor): hovering shows an edit button,
// Enter or leaving the field accepts, Escape puts the text back.
//
// The genres the stick's libraries already hold are offered while typing,
// under the field; a click on one puts it in the field. What is staged is
// exactly what the field holds: a genre that differs from one on the stick
// only in its capitals or its blanks at the ends is offered as that
// spelling, never swapped in. A plain field and a list, not an editable
// ComboBox: that one completes inline, which would change what was typed.
//
// Nothing caps the field itself: a genre past the longest Seabass writes
// is refused when accepted, saying so where every refusal of the pane
// is said, and the field stays open to shorten it. Near and past the
// cap a counter says how near.
//
// A genre Seabass cannot read is shown as such and not offered for
// editing: it is not "no genre", and writing over it would replace a
// value nobody saw. `info.genreUnreadable` says why and what to do.
Item {
    id: root
    property string text: ""
    property bool pending: false
    property bool editable: true
    // The track shown: {filePath, title, original, rekordboxPath,
    // enginePath}. Copied when editing starts.
    property var target: ({})
    // The controller's trackInfo for the track: known, editable, refusal,
    // genreReadable, genreUnreadable, maxGenreLength.
    property var info: ({known: false, editable: false})
    // Stages `text` for `target`; returns whether it did.
    property var commitFn: null
    // Why commitFn last refused, as the controller put it ("" when it did not
    // or nobody knows); OpenEdits tells it to the person (#538).
    property var reasonFn: null
    property string refusalReason: ""
    // The stick's genres that go with `typed`, at most a few (a list of
    // strings); null offers none.
    property var suggestFn: null
    // The stick's own spelling of `typed` when it holds one that differs
    // only in capitals or blanks at the ends, else "".
    property var spellingFn: null

    readonly property bool infoKnown: root.info !== null && root.info.known === true
    readonly property bool unreadable: root.infoKnown && root.info.genreReadable === false
    readonly property int maxLength: root.infoKnown && root.info.maxGenreLength > 0 ? root.info.maxGenreLength : 255
    readonly property bool canEdit: root.editable && root.infoKnown && root.info.editable === true && !root.unreadable
    // The field is open. Its own, not the field's visible: the field is
    // inside a column shown only while editing, so its visible could
    // never turn true first.
    property bool open: false
    readonly property bool editing: root.open
    // For the pane, to put its label level with the field.
    readonly property real fieldHeight: field.implicitHeight

    property var editTarget: null
    property bool userEdited: false
    // What the field held when it was opened: text put back to this is no
    // change, and stages nothing.
    property string startText: ""
    // True when the open field holds text that differs from what it was
    // opened with. Only this offers Save; an open field alone never does.
    readonly property bool differs: root.editing && root.userEdited && field.text !== root.startText
    // What the stick offers for what the field holds now.
    property var suggestions: []
    property string spelling: ""

    implicitHeight: editing ? editColumn.implicitHeight : shown.implicitHeight
    implicitWidth: shown.implicitWidth

    function startEditing() {
        if (!root.canEdit || root.editing) {
            return;
        }
        root.editTarget = Object.assign({}, root.target);
        root.userEdited = false;
        field.text = root.text;
        root.startText = field.text;
        root.offer();
        root.open = true;
        field.forceActiveFocus();
        field.selectAll();
    }
    function finish(accept) {
        if (!root.editing) {
            return true;
        }
        root.refusalReason = "";
        if (accept && root.differs && root.commitFn !== null) {
            if (!root.commitFn(field.text, root.editTarget)) {
                root.refusalReason = root.reasonFn !== null ? root.reasonFn() : "";
                return false;
            }
        }
        root.open = false;
        root.editTarget = null;
        root.suggestions = [];
        root.spelling = "";
        return true;
    }
    // As TrackCommentEditor's: "" when nothing was lost, else the title of
    // the track whose typed genre could not be staged.
    function endEdit() {
        const title = root.editTarget !== null ? root.editTarget.title : "";
        if (!root.finish(true)) {
            root.finish(false);
            return title;
        }
        return "";
    }
    // Known to OpenEdits while it exists, so a save or a leave can stage it.
    Component.onCompleted: OpenEdits.add(root)
    Component.onDestruction: OpenEdits.remove(root)
    // Before a save: staged if it can be; left open, with its text, if not.
    function commitOpenEdit() {
        return root.finish(true);
    }
    function offer() {
        const typed = field.text;
        const found = root.suggestFn !== null ? root.suggestFn(typed) : [];
        root.spelling = root.spellingFn !== null && typed.trim().length > 0 ? root.spellingFn(typed) : "";
        // The field's own text is no suggestion, nor the stick's spelling
        // while its Use button offers it.
        root.suggestions = found.filter(name => name !== typed && name !== root.spelling);
    }
    // A suggestion clicked: it is what the field holds now, as if typed.
    function take(name) {
        field.text = name;
        root.userEdited = true;
        root.offer();
        field.forceActiveFocus();
    }

    RowLayout {
        id: shown
        visible: !root.editing
        anchors.left: parent.left
        anchors.right: parent.right
        spacing: Theme.tightSpacing
        Label {
            textFormat: Text.PlainText
            id: shownText
            objectName: "genreText"
            Layout.fillWidth: true
            elide: Text.ElideRight
            font.pointSize: Theme.fontSmall
            text: root.unreadable ? "Cannot be read"
                : root.text.length > 0 ? root.text
                : root.info !== null && root.info.reading === true ? "Reading the stick"
                : root.editable ? "Add a genre" : ""
            color: root.text.length > 0 && !root.unreadable ? (root.pending ? Theme.textMuted : Theme.text)
                                                             : Theme.textMuted
            font.italic: root.pending || root.unreadable || root.text.length === 0
            TapHandler {
                enabled: root.canEdit
                cursorShape: Qt.IBeamCursor
                onTapped: root.startEditing()
            }
        }
        IconToolButton {
            id: editButton
            objectName: "genreEditButton"
            text: "Edit genre"
            iconName: "document-edit"
            iconSize: Theme.scaled(16)
            iconColor: Theme.textMuted
            enabled: root.canEdit
            visible: root.editable && !root.unreadable
            opacity: hover.hovered || activeFocus ? 1 : 0
            focusPolicy: Qt.TabFocus
            Accessible.name: "Edit genre"
            onClicked: root.startEditing()
        }
    }
    HoverHandler {
        id: hover
    }

    ColumnLayout {
        id: editColumn
        visible: root.editing
        anchors.left: parent.left
        anchors.right: parent.right
        spacing: 2
        TextField {
            id: field
            objectName: "genreField"
            Layout.fillWidth: true
            placeholderText: "No genre"
            Accessible.name: "Genre"
            onTextEdited: {
                root.userEdited = true;
                root.offer();
            }
            Keys.onEscapePressed: root.finish(false)
            onAccepted: root.finish(true)
            // A suggestion takes no focus when clicked, so losing it always
            // ends the edit, also with the pointer resting on the list.
            onActiveFocusChanged: {
                if (!activeFocus) {
                    root.finish(true);
                }
            }
        }
        // "250 of 255", near the cap and past it, where it turns red.
        Label {
            textFormat: Text.PlainText
            objectName: "genreCounter"
            // The text as the cap counts it: cleaned of blanks at the ends.
            visible: root.maxLength - field.text.trim().length <= 10
            Layout.alignment: Qt.AlignRight
            text: field.text.trim().length + " of " + root.maxLength
            color: field.text.trim().length > root.maxLength ? Theme.danger : Theme.textMuted
            font.pointSize: Theme.fontSmall
            font.family: Theme.dataFamily
        }
        ColumnLayout {
            id: offered
            Layout.fillWidth: true
            spacing: 0
            // A spelling the stick holds: offered, never put in its place.
            Label {
                objectName: "genreSpelling"
                visible: root.spelling.length > 0 && root.spelling !== field.text
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                text: "The stick spells it \u201C" + root.spelling + "\u201D"
                color: Theme.textMuted
                font.pointSize: Theme.fontSmall
            }
            Button {
                objectName: "genreSpellingButton"
                visible: root.spelling.length > 0 && root.spelling !== field.text
                flat: true
                text: "Use \u201C" + root.spelling + "\u201D"
                focusPolicy: Qt.NoFocus
                onClicked: root.take(root.spelling)
            }
            Repeater {
                model: root.suggestions
                delegate: ItemDelegate {
                    required property string modelData
                    required property int index
                    objectName: "genreSuggestion" + index
                    Layout.fillWidth: true
                    text: modelData
                    focusPolicy: Qt.NoFocus
                    font.pointSize: Theme.fontSmall
                    onClicked: root.take(modelData)
                }
            }
        }
    }
}
