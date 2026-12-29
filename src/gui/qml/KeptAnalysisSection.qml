// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Free Up Space's kept original analyses: what rekordbox and the player
// made of tracks before Seabass analysed them again (or copied rekordbox's
// analysis over the player's), kept so it can be put back. Listed in
// groups with their size: of tracks on the stick, and of tracks not on it
// under the name they were kept for, every group unticked: deleting is
// the person's choice, and a track not there under its name may have been
// moved or renamed outside Seabass. A tick stages the group's removal,
// which the page's Save writes (#388); the page's confirmation says what
// is lost, in consequences()'s words. Hidden, taking no room, while
// nothing is kept.
ColumnLayout {
    id: section
    objectName: "keptAnalysisSection"

    required property string rekordboxPath
    required property string enginePath
    // The room the page has for it. The section's own width comes while it
    // is laid out, and columns that change then are not laid out again (#616).
    required property real columnWidth
    // The page's word: nothing is ticked while a save writes or another
    // page holds the library's staged edits.
    property bool canTick: true

    readonly property alias controller: keptController

    // No room taken and nothing shown unless something is kept, while it
    // is first listed too: most sticks have nothing kept, and the page's
    // other lists keep their height.
    visible: keptController.totalCount > 0 || keptController.uncheckedNote.length > 0
    // The tracks of the ticked groups that are on the stick: what the
    // page's confirmation warns about.
    readonly property int includedOnStick: includedWhere(group => !group.gone && !group.damaged)
    // The ticked tracks not on the stick under their name, and the ticked
    // player's analyses (Restore Engine's Analysis goes with them).
    readonly property int includedGone: includedWhere(group => group.gone)
    readonly property int includedEngine: includedWhere(group => group.kind === "engine" && !group.damaged)
    readonly property int includedDamaged: includedWhere(group => group.damaged)

    function includedWhere(test) {
        let n = 0;
        for (const group of keptController.groups) {
            // Not the ones a staged change needs: they stay (#471).
            if (group.included && test(group)) {
                n += group.count - (group.needed || 0);
            }
        }
        return n;
    }

    spacing: 8

    KeptAnalysisSpaceController {
        id: keptController
    }
    Component.onCompleted: keptController.refresh(section.rekordboxPath, section.enginePath)

    // "earlier": kept where Seabass's record of its own analyses had been
    // lost, so who made it is not known.
    function trackCountText(count) {
        return count === 1 ? qsTr("1 track") : qsTr("%n tracks", "", count);
    }
    function groupText(group) {
        const tracks = trackCountText(group.count);
        if (group.damaged) {
            return group.kind === "engine"
                ? qsTr("Damaged: the player's analysis kept for %1, which cannot be restored").arg(tracks)
                : qsTr("Damaged: the original analysis kept for %1, which cannot be restored").arg(tracks);
        }
        if (group.gone) {
            if (group.kind === "engine") {
                return qsTr("The player's analysis kept for %1 not on the stick under that name any more").arg(tracks);
            }
            return group.kind === "earlier"
                ? qsTr("The analysis that was on the stick before, kept for %1 not on the stick under that "
                       + "name any more").arg(tracks)
                : qsTr("rekordbox's analysis kept for %1 not on the stick under that name any more").arg(tracks);
        }
        if (group.kind === "engine") {
            return qsTr("The player's analysis of %1 on the stick").arg(tracks);
        }
        return group.kind === "earlier"
            ? qsTr("The analysis that was on the stick before, of %1 on the stick (who made it is not known)")
                .arg(tracks)
            : qsTr("rekordbox's analysis of %1 on the stick").arg(tracks);
    }

    // What removing the ticked groups means beyond the space, for the
    // page's confirmation before Save: empty while none is ticked.
    function consequences() {
        const parts = [];
        if (section.includedOnStick > 0) {
            parts.push(qsTr("Seabass's analysis stays on the stick and the tracks play as they do now. "
                            + "\"Restore original analysis\" will no longer be possible for %1.")
                .arg(trackCountText(section.includedOnStick)));
        }
        if (section.includedEngine > 0) {
            parts.push(qsTr("\"Restore Engine's Analysis\" on the Beat Grids & Waveforms page will no longer be "
                            + "possible for the %1 whose player's analysis is removed.")
                .arg(trackCountText(section.includedEngine)));
        }
        if (section.includedGone > 0) {
            parts.push(qsTr("%n of the kept original analyses are of tracks not on the stick under the name they "
                            + "were kept for any more. If a track was moved or renamed outside Seabass, its original "
                            + "analysis is lost too.", "", section.includedGone));
        }
        if (section.includedDamaged > 0) {
            parts.push(qsTr("%n of the ticked kept original analyses are damaged and cannot be restored.", "",
                            section.includedDamaged));
        }
        return parts.join("\n\n");
    }

    // As the count of orphaned files on Free Up Space: the total and what is
    // selected go below where the three don't fit (#616).
    GridLayout {
        id: keptRow
        objectName: "keptAnalysisRow"
        readonly property bool fits: section.columnWidth >= keptCount.implicitWidth + keptTotal.implicitWidth
            + keptSelected.implicitWidth + 3 * columnSpacing
        visible: keptController.totalCount > 0
        Layout.fillWidth: true
        Layout.topMargin: 8
        columns: fits ? 4 : 2
        columnSpacing: Theme.rowSpacing
        rowSpacing: 0
        Label {
            id: keptCount
            textFormat: Text.PlainText
            objectName: "keptAnalysisCountLabel"
            Layout.columnSpan: keptRow.fits ? 1 : 2
            Layout.fillWidth: !keptRow.fits
            wrapMode: Text.WordWrap
            text: keptController.totalCount === 1 ? qsTr("Original analyses kept for 1 track")
                : qsTr("Original analyses kept for %n tracks", "", keptController.totalCount)
            font.bold: true
        }
        Label {
            id: keptTotal
            textFormat: Text.PlainText
            Layout.alignment: Qt.AlignTop
            visible: keptController.totalCount > 0
            text: "(" + qsTr("%1 total").arg(keptController.totalBytesHuman) + ")"
            color: Theme.textMuted
        }
        Item {
            visible: keptRow.fits
            Layout.fillWidth: true
        }
        Label {
            id: keptSelected
            textFormat: Text.PlainText
            objectName: "keptAnalysisSelectedLabel"
            Layout.fillWidth: !keptRow.fits
            Layout.alignment: Qt.AlignTop
            wrapMode: Text.WordWrap
            visible: keptController.includedCount > 0
            text: qsTr("%1 selected (%2)").arg(keptController.includedCount).arg(keptController.includedBytesHuman)
            color: Theme.textMuted
        }
    }
    Label {
        textFormat: Text.PlainText
        visible: keptController.totalCount > 0
        text: qsTr("Before Seabass analyses a track again, it keeps the beat grid, waveforms and tempo rekordbox or "
                   + "the player made, so that \"Restore original analysis\" can put them back. Removing them deletes "
                   + "them for good: Seabass's analysis stays on the stick and the tracks play as they do now, but "
                   + "their original analysis can no longer be restored. Some may be kept for tracks that are not "
                   + "on the stick under that name any more: the track was removed, or moved or renamed outside "
                   + "Seabass. Nothing is removed unless you tick it and press Free Up Space.")
        color: Theme.textMuted
        wrapMode: Text.WordWrap
        Layout.fillWidth: true
    }
    Label {
        textFormat: Text.PlainText
        visible: keptController.errorMessage.length > 0
        text: keptController.errorMessage
        color: Theme.danger
        wrapMode: Text.WordWrap
        Layout.fillWidth: true
    }
    Label {
        textFormat: Text.PlainText
        objectName: "keptAnalysisUncheckedLabel"
        visible: keptController.uncheckedNote.length > 0
        text: keptController.uncheckedNote
        color: Theme.danger
        wrapMode: Text.WordWrap
        Layout.fillWidth: true
    }
    Repeater {
        objectName: "keptAnalysisGroups"
        model: keptController.groups
        delegate: RowLayout {
            id: groupRow
            required property var modelData
            required property int index
            Layout.fillWidth: true
            spacing: 8
            // How many of the group a change staged on another page needs
            // (#471): those stay, and a group of nothing else is no tick.
            readonly property int needed: groupRow.modelData.needed || 0
            readonly property bool allNeeded: groupRow.needed > 0 && groupRow.needed >= groupRow.modelData.count
            SeabassCheckBox {
                objectName: "keptAnalysisGroupCheck"
                Layout.alignment: Qt.AlignTop
                checked: groupRow.modelData.included && !groupRow.allNeeded
                enabled: !keptController.busy && section.canTick && !groupRow.allNeeded
                onToggled: {
                    keptController.setIncluded(groupRow.index, checked);
                    // The session may have refused: the tick shows what is staged.
                    checked = Qt.binding(() => groupRow.modelData.included && !groupRow.allNeeded);
                }
            }
            ColumnLayout {
                Layout.fillWidth: true
                spacing: 2
                Label {
                    textFormat: Text.PlainText
                    text: section.groupText(groupRow.modelData)
                    elide: Text.ElideRight
                    Layout.fillWidth: true
                }
                Label {
                    textFormat: Text.PlainText
                    objectName: "keptAnalysisNeededLabel"
                    visible: groupRow.needed > 0
                    text: groupRow.allNeeded
                        ? (groupRow.needed === 1
                           ? "A change you haven't saved yet needs this file. Save or discard that first."
                           : "A change you haven't saved yet needs these files. Save or discard that first.")
                        : (groupRow.needed === 1
                           ? "A change you haven't saved yet needs 1 of these, which stays."
                           : "A change you haven't saved yet needs " + groupRow.needed + " of these, which stay.")
                    color: Theme.warnText
                    font.pointSize: Theme.fontSmall
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                }
            }
            Label {
                textFormat: Text.PlainText
                Layout.alignment: Qt.AlignTop
                text: groupRow.modelData.sizeHuman
                color: Theme.textMuted
                Layout.preferredWidth: 70
                horizontalAlignment: Text.AlignRight
            }
        }
    }
}
