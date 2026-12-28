// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// The analysis, artwork and leftover files no library on the stick uses
// (#385): how many first, then how big, since on a FAT32 stick it is the
// count that makes a backup slow. It only says so; nothing is removed here.
//
// `info` is CleanupController.unusedFiles verbatim: {state, fileCount,
// bytesHuman, analysisCount, artworkCount, tempCount, notes, consulted,
// walkIncomplete, refusal}. A refused look shows its reason and no number:
// a count would be a claim about the stick that the look declined to make.
Label {
    textFormat: Text.PlainText
    id: root

    // A count with its noun in English, singular or plural.
    function plural(n, one, many) {
        return n === 1 ? "1 " + one : n + " " + many;
    }

    property var info: ({})
    readonly property string state: info.state || "idle"

    wrapMode: Text.WordWrap
    color: state === "refused" ? Theme.warnText : Theme.textMuted
    visible: text.length > 0
    text: {
        if (state === "scanning") {
            return "Looking for files no library on this stick uses...";
        }
        if (state === "refused") {
            return info.refusal || "";
        }
        if (state !== "list") {
            return "";
        }
        const parts = [];
        if (info.analysisCount > 0) {
            parts.push(plural(info.analysisCount, "analysis file", "analysis files"));
        }
        if (info.artworkCount > 0) {
            parts.push(plural(info.artworkCount, "artwork image", "artwork images"));
        }
        if (info.tempCount > 0) {
            parts.push(plural(info.tempCount, "leftover of a save that did not finish",
                              "leftovers of saves that did not finish"));
        }
        let s = "This stick holds " + plural(info.fileCount, "file", "files") + ", " + info.bytesHuman
            + ", that no library on it uses: " + parts.join(", ") + ". Many small files make a backup of a "
            + "FAT32 stick slow.";
        for (let i = 0; i < (info.notes || []).length; ++i) {
            s += " " + info.notes[i];
        }
        if (info.walkIncomplete) {
            s += " Part of the stick could not be read, so there may be more than this.";
        }
        return s;
    }
}
