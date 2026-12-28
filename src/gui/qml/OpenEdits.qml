// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

pragma Singleton
import QtQuick

// The text fields that commit when they lose focus: the comment and the genre
// of a track. A click on a button does not always move focus (on macOS it
// never does) and the window's close button moves none on any system, so what
// was typed last may still be in a field when Save, Back or Close is used
// (#538). Whoever is about to save or leave calls commitAll() first.
QtObject {
    id: root
    // The editors that exist, each with commitOpenEdit() and `differs`.
    property var editors: []

    function add(editor) {
        root.editors = root.editors.concat([editor]);
    }
    function remove(editor) {
        root.editors = root.editors.filter(e => e !== editor);
    }
    // True when an open field holds text that differs from what it was
    // opened with: Save is offered for that text, though nothing is staged
    // yet. A field merely opened is not edited.
    readonly property bool edited: root.editors.some(e => e.differs)

    // Stages what is open: the comment and genre fields, and the hot cue name
    // being typed. Returns false when something could not be staged. That
    // text stays in its field, `refusal` says what to do, and whoever asked
    // must not go on.
    function commitAll() {
        let ok = true;
        for (const e of root.editors) {
            if (!e.commitOpenEdit()) {
                ok = false;
            }
        }
        if (!OpenWaveform.finishTyping()) {
            ok = false;
        }
        return ok;
    }
    // What a refused leave says: what happened, why, and what to do.
    readonly property string refusal: "The text you typed was not kept, and nothing was closed. "
        + "The field would not take it, for example because it is longer than the field allows. "
        + "It is still in its field: correct it, or press Escape to drop it, then try again."
}
