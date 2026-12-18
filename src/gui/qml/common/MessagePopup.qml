// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// The outcome of an action taken somewhere else on a long page, whose
// result would otherwise show only as a quiet line of text down in a
// different section, easy to miss entirely. (It was written for the
// "Restore From Here" buttons of the since-removed Local Cue Backup page.)
//
// Deliberately does NOT auto-dismiss. An earlier version did, on a timer,
// and that was explicitly rejected: the message needs to be seen and
// acknowledged, not flash past.
//
//   messagePopup.show("Backup restored.", false);
//   messagePopup.show("Could not read the archive.", true);
//   messagePopup.show(message, true, "The drive was removed");
//
// The title is the caller's when it knows the situation (a pulled stick
// is something that happened, not something that went wrong); otherwise
// the generic one for the severity.
//
// A plain success -- no error and no title of its own -- has nothing for
// the person to read beyond "it worked", so it is said as a toast over
// the window (#316) and no dialog waits for an OK. Errors, and messages
// with a title of their own (something happened that is not the action's
// outcome), keep the dialog.
MessageDialog {
    id: popup

    severity: SeabassDialog.Info
    showReject: false
    acceptText: "OK"

    // Where a clean result is said as a toast: the window's toast, or an
    // explicit sink a host or test sets.
    property var toastSink: null

    // `warns`: it worked, but left something to look after (a drive that
    // may be failing). Never a toast.
    function show(message, isError, title, warns) {
        if (!isError && !warns && (title === undefined || title.length === 0)) {
            const sink = popup.toastSink !== null ? popup.toastSink : (popup.parent ? popup.parent.Window.window : null);
            if (sink !== null && typeof sink.sayDone === "function") {
                sink.sayDone(message);
                return;
            }
        }
        popup.headline = message;
        popup.severity = isError ? SeabassDialog.Error : warns ? SeabassDialog.Warning : SeabassDialog.Info;
        popup.title = (title !== undefined && title.length > 0) ? title : (isError ? "That did not work" : "Done");
        popup.open();
    }
}
