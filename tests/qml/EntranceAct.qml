// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick

// A dialog's `enter`, in which the person does something (#237): run by
// its last step, so the entrance cannot have finished before, however
// slow the machine is.
Transition {
    id: entrance
    property var dialog: null
    property var act: () => {}
    property bool actedWhileEntering: false
    SequentialAnimation {
        PauseAnimation { duration: 50 }
        ScriptAction {
            script: {
                entrance.act();
                entrance.actedWhileEntering = !entrance.dialog.opened;
            }
        }
    }
}
