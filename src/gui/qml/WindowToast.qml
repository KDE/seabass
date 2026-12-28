// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

pragma Singleton
import QtQuick

// The way to the window's one message card (#546, ToastHost in Main.qml).
// A page says what it did with say(page, text, options): the nearest item
// above it with a sayDone(text, options) says it, else the window's own
// sayDone. Main.qml's window has one; so has a test that hosts a page, as
// the page's parent, since the test's window cannot.
//
// options: {kind: "done" | "warning" | "info", title, line, savedTo}, all
// optional (ToastHost.say).
QtObject {
    // The modal dialogs that are open: the card's time stands still under
    // them (ToastHost.held). SeabassDialog adds and removes itself.
    property var modals: []
    function modalOpened(popup) {
        if (!modals.includes(popup)) {
            modals = modals.concat([popup]);
        }
    }
    function modalClosed(popup) {
        if (modals.includes(popup)) {
            modals = modals.filter((p) => p !== popup);
        }
    }

    function sinkFor(item) {
        for (let it = item ? item.parent : null; it; it = it.parent) {
            if (typeof it.sayDone === "function") {
                return it;
            }
        }
        const win = item ? item.Window.window : null;
        return win && typeof win.sayDone === "function" ? win : null;
    }

    // False when there is nothing to say it: a page outside any window.
    function say(item, text, options) {
        const sink = sinkFor(item);
        if (sink === null) {
            return false;
        }
        sink.sayDone(text, options || {});
        return true;
    }
}
