// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import SeabassGui
import "HomeModel.js" as HomeModel

// While Seabass is just a music player (#553): which plugged-in stick to say
// something about. A save or restore that did not finish comes first, on any
// stick; then a stick that holds a DJ library. One for the window, so an
// answer counts on every page.
Item {
    id: root
    required property var sticks
    required property var appSettingsController
    required property var editRegistry
    // The tools are back.
    signal toolsShown()

    // Overridable so a test can hand in a fake; the real app never sets it.
    property var saveCheck: realCheck
    UnfinishedSaveCheck {
        id: realCheck
    }

    readonly property bool active: root.appSettingsController.justPlayer === true
    // A save or a restore that is running has its note on the stick too.
    readonly property bool looks: root.active && root.editRegistry.anyWriting !== true

    // Sticks another Seabass has open: what is on its way there has its note
    // on the stick as well, and is that one's to tell.
    readonly property var lockedByOther: root.editRegistry.lockedByOther ?? []
    readonly property string lockedKey: root.lockedByOther.join("\n")
    function heldElsewhere(stick) {
        return stick.libraryId.length > 0 && root.lockedByOther.indexOf(stick.libraryId) >= 0;
    }
    onLockedKeyChanged: {
        if (root.ready) {
            root.lookAgain();
        }
    }
    Timer {
        interval: 2000
        repeat: true
        running: root.looks && root.mounted.some((stick) => root.heldElsewhere(stick))
        onTriggered: root.editRegistry.refreshLocks()
    }

    // {key, mountPoint, label, libraryId, dj} of every mounted stick.
    property var mounted: []
    // By stick, until it is unplugged: "Not Now".
    property var putOff: ({})
    // By mount point: what UnfinishedSaveCheck answered.
    property var saves: ({})

    // The device, which stays the same while a stick is mounted and unmounted.
    function plugOf(row) {
        const device = String(row.devicePath || "");
        return device.length > 0 ? device : String(row.mountPoint || "");
    }
    function keptOf(map, keep) {
        const kept = {};
        for (const key of Object.keys(map).filter(keep)) {
            kept[key] = map[key];
        }
        return kept;
    }
    function refresh() {
        const plugged = {};
        const now = [];
        const count = HomeModel.rowCount(root.sticks);
        for (let i = 0; i < count; ++i) {
            const row = HomeModel.rowAt(root.sticks, i);
            if (row.isFolder === true || row.isBrowsedBackup === true) {
                continue;
            }
            const key = root.plugOf(row);
            plugged[key] = true;
            const mountPoint = String(row.mountPoint || "");
            if (row.mounted === true && mountPoint.length > 0) {
                now.push({key: key, mountPoint: mountPoint, label: String(row.label || ""),
                          libraryId: String(row.libraryId || ""),
                          dj: row.hasRekordbox === true || row.hasEngine === true || row.hasOneLibrary === true});
            }
        }
        root.putOff = root.keptOf(root.putOff, (key) => plugged[key] === true);
        const before = root.mounted.map((stick) => stick.key + "\n" + stick.mountPoint);
        const fresh = now.filter((stick) => before.indexOf(stick.key + "\n" + stick.mountPoint) < 0);
        root.saves = root.keptOf(root.saves,
            (mountPoint) => now.some((stick) => stick.mountPoint === mountPoint)
                && !fresh.some((stick) => stick.mountPoint === mountPoint));
        root.mounted = now;
        if (root.looks && fresh.length > 0) {
            root.editRegistry.refreshLocks();
            fresh.forEach((stick) => root.saveCheck.look(stick.mountPoint));
        }
    }
    function lookAgain() {
        root.saveCheck.stop();
        root.saves = {};
        if (root.looks) {
            root.mounted.forEach((stick) => root.saveCheck.look(stick.mountPoint));
        }
    }
    // The bindings settle in any order while this is made: one look then, at
    // the end.
    property bool ready: false
    onLooksChanged: {
        if (root.ready) {
            root.lookAgain();
        }
    }
    onSticksChanged: {
        if (root.ready) {
            root.refresh();
        }
    }
    Component.onCompleted: {
        root.ready = true;
        root.refresh();
    }
    Connections {
        target: root.sticks !== null && root.sticks !== undefined && typeof root.sticks.get === "function" ? root.sticks : null
        ignoreUnknownSignals: true
        function onDataChanged() { root.refresh(); }
        function onRowsInserted() { root.refresh(); }
        function onRowsRemoved() { root.refresh(); }
        function onModelReset() { root.refresh(); }
    }
    Connections {
        target: root.saveCheck
        function onLooked(mountPoint, state) {
            // Before it is believed: a lock taken or let go since it was asked
            // has it looked at again.
            const locked = root.lockedKey;
            if (state.length > 0) {
                root.editRegistry.refreshLocks();
            }
            if (root.lockedKey === locked) {
                root.saves = Object.assign({}, root.saves, {[mountPoint]: state});
            }
        }
    }

    // {kind, key, title, text}, or null for nothing to say. kind: "restore",
    // "save" or "stick".
    readonly property var offer: {
        if (!root.looks) {
            return null;
        }
        const name = (stick) => stick.label.length > 0 ? stick.label : "this stick";
        const revision = root.editRegistry.unfinishedRestoresRevision;  // read again when a restore's record changes
        for (const stick of root.mounted.filter((mounted) => !root.heldElsewhere(mounted))) {
            const restore = revision === undefined ? ({}) : root.editRegistry.unfinishedRestoreAt(stick.mountPoint) || ({});
            if (restore.found === true) {
                return {kind: "restore", key: stick.key, title: "The restore onto " + name(stick) + " did not finish",
                    text: "Show the tools, then choose Backup and Restore Backup. Restoring " + restore.backupName
                        + " once more finishes it."};
            }
            const save = root.saves[stick.mountPoint] ?? "";
            if (save === "unfinished") {
                return {kind: "save", key: stick.key, title: "The last save to " + name(stick) + " did not finish",
                    text: "Show the tools, then open Browse Library. Undo Last Save is there and puts the stick back as it was."};
            }
            if (save === "unknown") {
                return {kind: "save", key: stick.key,
                    title: "Seabass could not read whether the last save to " + name(stick) + " finished",
                    text: "Show the tools, then open Browse Library to see whether everything is there."};
            }
        }
        const dj = root.mounted.find((stick) => stick.dj && root.putOff[stick.key] !== true);
        return dj === undefined ? null
            : {kind: "stick", key: dj.key, title: (dj.label.length > 0 ? dj.label : "This") + " is a DJ stick",
               text: "Show the tools for it?"};
    }
    function notNow() {
        if (root.offer !== null) {
            root.putOff = Object.assign({}, root.putOff, {[root.offer.key]: true});
        }
    }
    function showTools() {
        root.appSettingsController.justPlayer = false;
        root.toolsShown();
    }
}
