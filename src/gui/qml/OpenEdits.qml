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
        const reasons = [];
        for (const e of root.editors) {
            if (!e.commitOpenEdit()) {
                ok = false;
                if (e.refusalReason.length > 0 && !reasons.includes(e.refusalReason)) {
                    reasons.push(e.refusalReason);
                }
            }
        }
        root.reason = reasons.join(" ");
        if (!OpenWaveform.finishTyping()) {
            ok = false;
        }
        return ok;
    }
    // Why the last commitAll() was refused, as the controller said it; empty
    // when it was not refused or the refuser gave none (a hot cue name).
    property string reason: ""
    // The same as a sentence to show, a guess and said as one where nobody
    // gave a reason.
    readonly property string why: root.reason.length > 0 ? root.reason
        : "The field would not take it, for example because it is longer than the field allows."
    // The title of the track whose text was refused; "" when it was a hot
    // cue's name, which knows none.
    function refusedTitle() {
        const refused = root.editors.find(e => e.differs && e.editTarget);
        return refused ? refused.editTarget.title : "";
    }
    // What a refusal says: what happened, why, and what to do. Where the
    // reason is not known it is a guess, said as one.
    function refusalText(outcome) {
        return "The text you typed was not kept, and nothing was " + outcome + ". " + root.why
            + " It is still in its field: correct it, or press Escape to drop it, then try again.";
    }
    // For a refused close or leave.
    readonly property string refusal: root.refusalText("closed")
    // For a refused Save.
    readonly property string saveRefusal: root.refusalText("saved")
}
