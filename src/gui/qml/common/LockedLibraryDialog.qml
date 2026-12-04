// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Another Seabass instance is editing this library. The safe button is
// the default; the other one is deliberately blunt about what it does.
SeabassDialog {
    id: dialog
    property string libraryId: ""
    // {instanceId, hostname, pid, stickLabel, startedAtUtc}, possibly empty
    property var holder: ({})
    // The C++ singleton in the app; tests (whose QML module has no C++
    // types) pass a fake, hence the typeof guard.
    property var registry: typeof EditSessionRegistry !== "undefined" ? EditSessionRegistry : null

    signal removeLockRequested()

    function openFor(id, holderMap) {
        dialog.libraryId = id;
        dialog.holder = holderMap || {};
        dialog.open();
    }

    readonly property string holderLine: {
        if (!dialog.holder || dialog.holder.hostname === undefined || dialog.holder.hostname === "") return "";
        let line = "Held by Seabass on " + dialog.holder.hostname;
        if (dialog.holder.pid !== undefined && dialog.holder.pid > 0) line += " (process " + dialog.holder.pid + ")";
        if (dialog.holder.startedAtUtc !== undefined && dialog.holder.startedAtUtc !== "") line += " since " + dialog.holder.startedAtUtc;
        return line + ".";
    }

    severity: SeabassDialog.Error
    closePolicy: Popup.NoAutoClose
    title: "This library is locked"
    headline: "This library is currently locked by another instance of Seabass. Finish or discard the "
        + "work in the other instance first.\n\nIf you are absolutely sure that you want to continue "
        + "from here: Fine. Your call, remove the lock. (Don't come complaining.)"
    detailText: dialog.holderLine
    detailObjectName: "holderLabel"

    // While the dialog is open, watch the lock: a slow poll of the
    // registry's probe, which applies the lock store's own rules, so a
    // released cookie and a holder whose pid is gone both count as
    // released. Every page that opens this dialog gets the watch from
    // here. When the lock is no longer held by another instance, the
    // dialog closes by itself and the page underneath is usable again.
    Timer {
        id: lockWatch
        interval: 1000
        repeat: true
        running: dialog.opened && dialog.libraryId.length > 0 && dialog.registry !== null
        onTriggered: {
            if (!dialog.registry.isLockedByOther(dialog.libraryId)) {
                dialog.close();
            }
        }
    }

    footer: DialogButtonBox {
        Button {
            objectName: "removeLockButton"
            text: "Remove Lock"
            DialogButtonBox.buttonRole: DialogButtonBox.DestructiveRole
            onClicked: {
                dialog.close();
                dialog.removeLockRequested();
            }
        }
        Button {
            objectName: "staySafeButton"
            text: "Stay on the Safe Side"
            highlighted: true
            focus: true
            DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
        }
    }

}
