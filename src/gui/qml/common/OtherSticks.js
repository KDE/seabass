// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

.pragma library

// The sticks (or folder libraries) of `sticks`, MediaController's list, other
// than the one with these library paths, a browsed backup left out:
// [{stick, other}], the row and {key, label, name, place, rekordboxPath,
// enginePath, libraryId}. key is the stick's own (where it is mounted): a
// label is not, two sticks may share one. Of those that do, name adds that
// place; `ownLabel` is the label of the one left out.
function list(sticks, rekordboxPath, enginePath, ownLabel) {
    if (!sticks) {
        return [];
    }
    const others = [];
    const count = sticks.rowCount();
    for (let i = 0; i < count; ++i) {
        const stick = sticks.get(i);
        const rekordbox = stick.hasRekordbox ? (stick.rekordboxPath ?? "") : "";
        const engine = stick.hasEngine ? (stick.enginePath ?? "") : "";
        const same = (rekordbox.length > 0 && rekordbox === rekordboxPath)
            || (engine.length > 0 && engine === enginePath);
        if (same || stick.isBrowsedBackup) {
            continue;
        }
        const place = stick.mountPoint ?? "";
        const other = {
            key: [place, stick.devicePath ?? "", rekordbox, engine].find(id => id.length > 0) ?? "",
            label: stick.label, name: stick.label, place: place,
            rekordboxPath: rekordbox, enginePath: engine, libraryId: stick.libraryId ?? ""};
        others.push({stick: stick, other: other});
    }
    const labels = others.map(entry => entry.other.label).concat([ownLabel]);
    for (const {other} of others) {
        if (other.label.length === 0) {
            other.name = other.place.length > 0 ? other.place : qsTr("The other stick");
        } else if (labels.filter(label => label === other.label).length > 1 && other.key.length > 0) {
            other.name = qsTr("%1 (%2)").arg(other.label).arg(other.key);
        }
    }
    return others;
}
