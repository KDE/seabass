// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Library Health's page for playlists that do not hold the same tracks in
// every library on the stick (#61), and Engine playlist entries naming no
// track. Each playlist is matched to the library the DJ picks, which
// creates it where it is missing, or deleted from every library.
HealthCheckPage {
    id: root

    checkTitle: "Playlists"

    readonly property bool checked: consistencyController?.playlistsChecked ?? false
    readonly property string error: consistencyController?.playlistsError ?? ""
    readonly property var differences: consistencyController?.playlistDifferences ?? []
    readonly property int dangling: consistencyController?.danglingPlaylistEntryCount ?? 0
    readonly property int unresolved: consistencyController?.unresolvedPlaylistEntryCount ?? 0

    function sideLine(side) {
        if (!side.hasPlaylist) {
            return side.library + ": no such playlist";
        }
        const parts = [side.library + ": " + side.members + (side.members === 1 ? " track" : " tracks")];
        if (side.lacking.length > 0) {
            parts.push("lacks " + side.lacking.length);
        }
        if (side.extra.length > 0) {
            parts.push(side.extra.length + " the others leave out");
        }
        return parts.join(", ");
    }

    // "rekordbox", "rekordbox and Engine", "rekordbox, OneLibrary and Engine".
    function spokenList(items) {
        if (items.length < 2) {
            return items.join("");
        }
        return items.slice(0, items.length - 1).join(", ") + " and " + items[items.length - 1];
    }

    // Nothing to follow: all that differs is tracks that stay as they are.
    function onlyUnsure(difference) {
        return (difference.unsureTracks ?? 0) > 0
            && !difference.references.some((r) => r.adds + r.removes + r.swaps > 0 || (r.creates ?? []).length > 0);
    }

    // #421. "rekordbox and OneLibrary: in the folder "A"".
    function placeLine(place) {
        return root.spokenList(place.libraries) + ": " + (place.folder.length > 0 ? "in the folder \"" + place.folder + "\""
                                                                                  : "at the top level");
    }

    function librariesHaving(difference) {
        return difference.sides.filter((side) => side.hasPlaylist).map((side) => side.library);
    }

    function referenceTip(reference) {
        const parts = [];
        if (reference.swaps > 0) {
            parts.push(reference.swaps + " copies replaced by the copy " + reference.library + " plays");
        }
        if (reference.adds > 0) {
            parts.push(reference.adds + " added");
        }
        if (reference.removes > 0) {
            parts.push(reference.removes + " taken out");
        }
        const creates = reference.creates ?? [];
        let text = "";
        if (creates.length > 0) {
            const tracks = reference.createdTracks ?? 0;
            text = "Creates it in " + root.spokenList(creates) + " with " + tracks
                + (tracks === 1 ? " track. " : " tracks. ");
        }
        const asChild = reference.tracksChildIn ?? [];
        if (asChild.length > 0) {
            text += "In " + root.spokenList(asChild) + " a playlist holds tracks or other playlists, not both, so "
                + "the tracks go into the playlist \"" + reference.tracksChildName + "\", first in the folder, made "
                + "with the folder where missing. ";
        }
        text += "Make every other library's copy of this playlist hold what " + reference.library + "'s holds: "
            + (parts.length > 0 ? parts.join(", ") : "nothing to change") + ".";
        if (reference.leftOut > 0) {
            text += " " + reference.leftOut + (reference.leftOut === 1 ? " track stays" : " tracks stay")
                + " out of OneLibrary, which only takes what the rekordbox library holds.";
        }
        const others = reference.leavesAlone ?? [];
        if (others.length > 0) {
            text += " " + root.spokenList(others) + (others.length === 1 ? " stays as it is: " : " stay as they are: ")
                + "another playlist there.";
        }
        return text;
    }

    Label {
        textFormat: Text.PlainText
        objectName: "playlistsNotChecked"
        Layout.fillWidth: true
        wrapMode: Text.WordWrap
        visible: !root.checked && root.error.length === 0 && !consistencyController?.busy
        color: Theme.textMuted
        text: "This stick has only one library, so there is nothing to compare its playlists with."
    }

    Label {
        textFormat: Text.PlainText
        objectName: "playlistsError"
        visible: root.error.length > 0
        Layout.fillWidth: true
        wrapMode: Text.WordWrap
        color: Theme.danger
        text: root.error
    }

    Label {
        textFormat: Text.PlainText
        objectName: "playlistsSummary"
        visible: root.checked
        Layout.fillWidth: true
        wrapMode: Text.WordWrap
        text: root.differences.length === 0
            ? "Every playlist holds the same tracks in every library on this stick."
            : (root.differences.length === 1 ? "One playlist does" : root.differences.length + " playlists do")
              + (root.differences.some((d) => (d.places ?? []).length > 0)
                 ? " not match" : " not hold the same tracks") + " in every library on this stick. A Pioneer player reads the "
              + "rekordbox side and a Denon player the Engine side, so the set changes with the player. "
              + (root.differences.every((d) => (d.conflict ?? "").length + (d.heldBy ?? "").length > 0 || root.onlyUnsure(d))
                 ? "Seabass cannot make them match by itself: each says why, and what you can do."
                 : "Pick which library each playlist should follow; Seabass makes the others match. Only tracks "
                   + "every library lists are compared, and order is not. A track added to a playlist goes at its "
                   + "end. A playlist only some libraries have can be created in the others from the one that has "
                   + "it, or deleted everywhere.")
    }

    RowLayout {
        visible: root.checked && root.dangling > 0
        Layout.fillWidth: true
        spacing: Theme.rowSpacing
        Label {
            textFormat: Text.PlainText
            objectName: "danglingSummary"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: root.dangling + " Engine playlist " + (root.dangling === 1 ? "entry points" : "entries point")
                + " at a track the library no longer has ("
                + (consistencyController?.danglingPlaylists ?? []).map((d) => d.playlist + ": " + d.entries).join(", ")
                + "). A player skips them."
        }
        Button {
            objectName: "removeDanglingButton"
            text: consistencyController?.danglingFixStaged ? "Unstage" : "Remove Them"
            enabled: !consistencyController?.busy && !consistencyController?.writing
                && !consistencyController?.stickReadOnly
            onClicked: consistencyController?.danglingFixStaged
                ? consistencyController?.unstageDanglingPlaylistEntries()
                : consistencyController?.removeDanglingPlaylistEntries()
        }
    }

    // Entries a Denon player cannot see: written with the stick's own
    // library uuid where the tracks name another as their origin.
    RowLayout {
        visible: root.checked && root.unresolved > 0
        Layout.fillWidth: true
        spacing: Theme.rowSpacing
        Label {
            textFormat: Text.PlainText
            objectName: "unresolvedSummary"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: root.unresolved + " Engine playlist " + (root.unresolved === 1 ? "entry" : "entries")
                + " the player cannot see ("
                + (consistencyController?.unresolvedPlaylists ?? []).map((d) => d.playlist + ": " + d.entries).join(", ")
                + "): they name their track by another library than the one the track says it came from, so a "
                + "Denon player leaves them out of the playlist. Seabass can point them at the track's own library."
        }
        Button {
            objectName: "repairUnresolvedButton"
            text: consistencyController?.unresolvedFixStaged ? "Unstage" : "Repair Them"
            enabled: !consistencyController?.busy && !consistencyController?.writing
                && !consistencyController?.stickReadOnly
            onClicked: consistencyController?.unresolvedFixStaged
                ? consistencyController?.unstageUnresolvedPlaylistEntries()
                : consistencyController?.repairUnresolvedPlaylistEntries()
        }
    }

    // The playlists, as many as the stick has: a list that scrolls, with
    // room under the last row for the floating Save button (a long list
    // ran off the page and could not be scrolled, Sebastian 2026-10-16).
    Flickable {
        id: differencesView
        objectName: "playlistDifferencesView"
        Layout.fillWidth: true
        Layout.fillHeight: true
        clip: true
        contentWidth: width
        contentHeight: differencesColumn.implicitHeight
        bottomMargin: root.saveClearance
        interactive: contentHeight + bottomMargin > height
        ScrollBar.vertical: BigScrollBar {}
        ColumnLayout {
            id: differencesColumn
            width: differencesView.width
            spacing: Theme.tightSpacing
            Repeater {
                objectName: "playlistDifferences"
                model: root.differences
                delegate: ColumnLayout {
                    id: playlistRow
                    required property var modelData
                    readonly property string conflict: modelData.conflict ?? ""
                    readonly property string heldBy: modelData.heldBy ?? ""
                    readonly property var places: modelData.places ?? []
                    Layout.fillWidth: true
                    Layout.topMargin: Theme.tightSpacing
                    spacing: Theme.tightSpacing

                    Label {
                        textFormat: Text.PlainText
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        font.bold: true
                        text: playlistRow.modelData.name
                    }
                    Repeater {
                        model: playlistRow.modelData.sides
                        delegate: Label {
                            textFormat: Text.PlainText
                            required property var modelData
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            color: Theme.textMuted
                            text: root.sideLine(modelData)
                        }
                    }
                    // One playlist in different folders (#421): where each
                    // library has it. Nothing is chosen beforehand.
                    Label {
                        textFormat: Text.PlainText
                        objectName: "playlistMoved"
                        visible: playlistRow.places.length > 0
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        text: "Moved: it is not in the same folder in every library. Choose where it belongs."
                            + (playlistRow.modelData.tracksDiffer ? " Its tracks differ too: check the library again "
                               + "after this is saved." : "")
                    }
                    Repeater {
                        model: playlistRow.places
                        delegate: Label {
                            textFormat: Text.PlainText
                            required property var modelData
                            objectName: "playlistPlace"
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            color: Theme.textMuted
                            text: root.placeLine(modelData)
                        }
                    }
                    // Seabass cannot tell which playlist this is (#411):
                    // why, and what to do in Browse. Nothing to press.
                    Label {
                        textFormat: Text.PlainText
                        objectName: "playlistConflict"
                        visible: playlistRow.conflict.length > 0
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.warnText
                        text: "Conflict: " + playlistRow.conflict
                    }
                    // A conflict over its folder comes first: it can be
                    // deleted, not followed.
                    Label {
                        textFormat: Text.PlainText
                        objectName: "playlistHeldBy"
                        visible: playlistRow.heldBy.length > 0
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.warnText
                        text: playlistRow.heldBy
                    }
                    // Two playlists of one spelling are one row (#324):
                    // why following leaves one of them alone.
                    Label {
                        textFormat: Text.PlainText
                        objectName: "anotherPlaylistNote"
                        visible: playlistRow.modelData.references.some((r) => (r.leavesAlone ?? []).length > 0)
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        text: "These are different playlists: their folders and names only read the same. Following a "
                            + "library changes the others that have its playlist, and leaves the different one alone."
                    }
                    // Two files whose names differ only in how an accent is
                    // stored, and a library that could mean either (#475).
                    Label {
                        textFormat: Text.PlainText
                        objectName: "unsureTracksNote"
                        readonly property int twoFiles: playlistRow.modelData.twoFiles ?? 0
                        // The rest, whose way out is in Library Health.
                        readonly property int tracks: (playlistRow.modelData.unsureTracks ?? 0) - twoFiles
                        visible: tracks + twoFiles > 0
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.warnText
                        text: {
                            const lines = [];
                            if (tracks > 0) {
                                lines.push((tracks === 1 ? "1 track stays as it is" : tracks + " tracks stay as they are")
                                    + ": the stick may have more than one file of " + (tracks === 1 ? "this name" : "their names")
                                    + ", with other accents or capitals, and Seabass cannot tell which one each library means. "
                                    + "Settle the missing files in Library Health and Save, then check the library again.");
                            }
                            // As ScanPage says it before a delete.
                            if (twoFiles > 0) {
                                // A Mac cannot tell the two apart itself (paths::RenameTwinWhere).
                                const where = Qt.platform.os === "osx" ? "on a Windows or Linux computer" : "on your computer";
                                lines.push((twoFiles === 1
                                        ? "1 track stays as it is: two files on the stick have almost the same name, and Seabass "
                                            + "cannot tell which one it means.\n1. Rename or remove one of them " + where + "."
                                        : twoFiles + " tracks stay as they are: for each, two files on the stick have almost the same "
                                            + "name, and Seabass cannot tell which one it means.\n"
                                            + "1. Rename or remove one of the two " + where + ".")
                                    + "\n2. Check the stick again, settle what Library Health lists as missing, and Save."
                                    + "\n3. Then follow the library again.");
                            }
                            return lines.join("\n");
                        }
                    }
                    // A playlist missing somewhere used to say Seabass
                    // could not create it (#61, before Browse could, #62)
                    // and came back after every save; following a library
                    // now creates it, and Delete Playlist removes it.
                    // Onto more lines where one has no room for them (#616).
                    WrappingRow {
                        id: answers
                        visible: playlistRow.conflict.length === 0
                        Layout.fillWidth: true
                        Repeater {
                            model: playlistRow.modelData.references
                            delegate: Button {
                                required property var modelData
                                objectName: "match_" + modelData.format
                                readonly property bool hasWork: modelData.adds + modelData.removes + modelData.swaps > 0
                                    || (modelData.creates ?? []).length > 0
                                visible: hasWork && playlistRow.modelData.staged.length === 0
                                    && playlistRow.heldBy.length === 0
                                text: "Follow " + modelData.library
                                enabled: !consistencyController?.busy && !consistencyController?.writing
                                    && !consistencyController?.stickReadOnly
                                readonly property string tip: root.referenceTip(modelData)
                                ToolTip.visible: hovered
                                ToolTip.text: tip
                                onClicked: consistencyController?.alignPlaylist(playlistRow.modelData.name, modelData.format)
                            }
                        }
                        Repeater {
                            model: playlistRow.places
                            delegate: Button {
                                required property var modelData
                                objectName: "place_" + modelData.format
                                visible: playlistRow.modelData.staged.length === 0
                                width: Math.min(implicitWidth, answers.width)
                                text: modelData.folder.length > 0 ? "Move to \"" + modelData.folder + "\"" : "Move to the Top Level"
                                enabled: !consistencyController?.busy && !consistencyController?.writing
                                    && !consistencyController?.stickReadOnly
                                readonly property string tip: "Moves it in " + root.spokenList(modelData.moves)
                                    + ", with everything inside it, where " + root.spokenList(modelData.libraries)
                                    + (modelData.libraries.length === 1 ? " has it." : " have it.")
                                HoverHandler { id: placeHover }
                                ToolTip.visible: placeHover.hovered
                                ToolTip.text: width < implicitWidth ? text + "\n" + tip : tip
                                onClicked: consistencyController?.alignPlaylist(playlistRow.modelData.name, modelData.format)
                            }
                        }
                        // The other resolution, on every row but a moved
                        // one: gone from every library that has it
                        // (Sebastian 2026-10-17).
                        Button {
                            objectName: "deletePlaylistButton"
                            visible: playlistRow.modelData.staged.length === 0 && playlistRow.places.length === 0
                            // Its folders are read from the stick first:
                            // this row says so, and no delete starts meanwhile.
                            readonly property string deleting: consistencyController?.deletingPlaylist ?? ""
                            text: deleting === playlistRow.modelData.name ? "Reading the stick" : "Delete Playlist"
                            enabled: !consistencyController?.busy && !consistencyController?.writing
                                && !consistencyController?.stickReadOnly && deleting === ""
                            readonly property string tip: "Deletes \"" + playlistRow.modelData.name + "\" from "
                                + root.spokenList(root.librariesHaving(playlistRow.modelData)) + ". Tracks stay."
                            ToolTip.visible: hovered
                            ToolTip.text: tip
                            onClicked: consistencyController?.deletePlaylistEverywhere(playlistRow.modelData.name)
                        }
                        Label {
                            textFormat: Text.PlainText
                            objectName: "stagedPlaylistNote"
                            visible: playlistRow.modelData.staged.length > 0
                            width: Math.min(implicitWidth, answers.width)
                            height: Math.max(implicitHeight, unstageButton.implicitHeight)
                            verticalAlignment: Text.AlignVCenter
                            wrapMode: Text.WordWrap
                            color: Theme.warnText
                            text: playlistRow.modelData.staged === "delete"
                                ? "staged: deleting from " + root.spokenList(root.librariesHaving(playlistRow.modelData))
                                  + ", not saved yet"
                                : playlistRow.places.length > 0
                                ? "staged: moving it where " + playlistRow.places
                                    .filter((p) => p.format === playlistRow.modelData.staged)
                                    .map((p) => root.spokenList(p.libraries) + (p.libraries.length === 1 ? " has" : " have")).join("")
                                  + " it, not saved yet"
                                : "staged: following " + playlistRow.modelData.references
                                    .filter((r) => r.format === playlistRow.modelData.staged)
                                    .map((r) => r.library).join("") + ", not saved yet"
                        }
                        Button {
                            id: unstageButton
                            objectName: "unstagePlaylistButton"
                            visible: playlistRow.modelData.staged.length > 0
                            text: "Unstage"
                            onClicked: consistencyController?.unstagePlaylist(playlistRow.modelData.name)
                        }
                    }
                }
            }
        }
    }
}