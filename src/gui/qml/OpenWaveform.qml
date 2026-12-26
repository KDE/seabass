// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

pragma Singleton
import QtQuick

// The zoomed waveform that is open, if one is (#498). It is modal, so the page
// under it gets no clicks and no keys: EditSessionHost puts its Save button
// into it, onto `popup.savePlace`, for as long.
//
// Over it a hot cue's name can be typed, in a popup of its own: `editor`, with
// a `savePlace` too, so that one click on Save keeps the name and saves.
QtObject {
    id: root
    property var popup: null
    property var editor: null
    readonly property Item savePlace: root.editor ? root.editor.savePlace : root.popup ? root.popup.savePlace : null

    // Before a save, and before the window closes: the name typed is staged
    // and its popup goes. False where the name was refused; the popup stays
    // then, with the name.
    function finishTyping() {
        const editor = root.editor;
        if (!editor) {
            return true;
        }
        if (!editor.keepName()) {
            return false;
        }
        editor.close();
        return true;
    }
    function leave(editor) {
        if (root.editor === editor) {
            root.editor = null;
        }
    }
}
