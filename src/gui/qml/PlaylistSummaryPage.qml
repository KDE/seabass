// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// The summary page of a folder or a playlist in Browse: what the hover
// card says (PlaylistSummaryPopup), with room. Its name and how much is in
// it, a row of covers the user moves with the middle track named under
// it, and three cards: where the tempos sit, the commonest keys, and how
// many tracks have cue points.
//
// The page shows what it is given: `summary` is
// ScanController.playlistSummary() or folderSummary(), `tracks` is
// playlistTracks() or folderTracks(). What its two buttons do is the
// owner's (ScanPage).
Item {
    id: page
    objectName: "summaryPage"

    // A folder's page, or a playlist's.
    property bool folder: true
    property string title: ""
    property var summary: ({})
    // [{sourceId, title, artist, artworkPath, fallbackArtworkPath}], in
    // the order they play.
    property var tracks: []
    // "camelot" or "traditional", as the app's setting has it.
    property string notation: "camelot"
    // An empty folder offers no button.
    property bool showButtons: true
    // Play All waits while the library is being read.
    property bool playAllEnabled: true
    // What Play All could not do, said under the header; "" for nothing.
    property string note: ""
    property string showTracksText: ""
    // The page's left line, and its right one.
    property real inset: Theme.pageMargin

    signal playAllRequested()
    signal showTracksRequested()
    // A cover in the row was clicked: that track, by its id, is to play.
    signal playTrackRequested(string sourceId)

    readonly property int count: page.summary.count || 0
    readonly property int playlistCount: page.summary.playlistCount || 0
    readonly property var keys: page.summary.keys || []
    readonly property int withCues: page.summary.withCues || 0
    readonly property int withoutCues: page.summary.withoutCues || 0
    // The commonest keys first, the wheel order breaking ties, as the
    // hover card lists them.
    readonly property var topKeys: page.keys.slice().sort((a, b) => b.count - a.count).slice(0, 4)

    function duration(seconds) {
        const total = Math.round(seconds);
        const h = Math.floor(total / 3600);
        const m = Math.floor((total % 3600) / 60);
        const s = total % 60;
        const two = v => (v < 10 ? "0" : "") + v;
        return h > 0 ? h + ":" + two(m) + ":" + two(s) : m + ":" + two(s);
    }
    function keyLabel(entry) {
        if (entry.camelot.length === 0) {
            return qsTr("no key");
        }
        return page.notation === "traditional" ? Theme.traditionalLabel(entry.key) : entry.camelot;
    }
    readonly property string countText: {
        if (page.folder) {
            if (page.playlistCount === 0) {
                return qsTr("No playlists");
            }
            if (page.count === 1) {
                return page.playlistCount === 1 ? qsTr("1 track in 1 playlist")
                                                : qsTr("1 track in %1 playlists").arg(page.playlistCount);
            }
            return page.playlistCount === 1 ? qsTr("%1 tracks in 1 playlist").arg(page.count)
                                            : qsTr("%1 tracks in %2 playlists").arg(page.count).arg(page.playlistCount);
        }
        return page.count === 1 ? qsTr("1 track") : qsTr("%1 tracks").arg(page.count);
    }
    readonly property string lineText: {
        const seconds = page.summary.totalDurationSeconds || 0;
        if (seconds <= 0 || (page.folder && page.playlistCount === 0)) {
            return page.countText;
        }
        return qsTr("%1, %2").arg(page.countText).arg(page.duration(seconds));
    }
    // How many of a hundred tracks have cue points: rounded, but one
    // among a thousand is not "none" and all but one is not "all".
    readonly property int preparedOfHundred: {
        const total = page.withCues + page.withoutCues;
        if (total === 0 || page.withCues === 0) {
            return 0;
        }
        if (page.withoutCues === 0) {
            return 100;
        }
        return Math.max(1, Math.min(99, Math.round(100 * page.withCues / total)));
    }

    // ---- The middle track's name ----

    // The track named under the row. It follows the row's middle cover
    // through a short fade, so the name never jumps.
    property int shownIndex: -1
    property real nameOpacity: 1
    property real nameShift: 0
    readonly property var shownTrack: page.shownIndex >= 0 && page.shownIndex < page.tracks.length
        ? page.tracks[page.shownIndex] : null
    // Which tracks these are: the row goes back to its start only when
    // they are others, not when the same ones are read again.
    readonly property string trackKey: page.tracks.map(track => track.sourceId).join(",")
    property bool settingOut: false
    // The tracks the row was last set out for; "?" before the first time.
    property string setOutKey: "?"
    onTrackKeyChanged: page.setOutIfOthers()
    // The row's covers are made again only when a cover is another, not
    // each time the same tracks are read again (no flicker). Made by the
    // binding at first, so the row has them when the page is made; the
    // assignment in Component.onCompleted ends the binding, and from then
    // on only another cover makes them again.
    property var coverList: page.coversOfTracks()
    readonly property string coverKey: page.tracks.map(track => (track.artworkPath || "") + "|"
        + (track.fallbackArtworkPath || "")).join("\n")
    function coversOfTracks() {
        return page.tracks.map(track => [{source: track.artworkPath || "",
                                          fallbackSource: track.fallbackArtworkPath || ""}]);
    }
    onCoverKeyChanged: page.coverList = page.coversOfTracks()
    Component.onCompleted: {
        page.coverList = page.coverList;
        page.setOutIfOthers();
    }

    // The row at its start: covers on both sides where there are enough,
    // the middle of a few. Called when the tracks change and when the
    // row's covers do, whichever comes last: the row can only be put
    // where it has covers.
    function setOutIfOthers() {
        const n = page.tracks.length;
        if (page.setOutKey === page.trackKey || coverRow.count !== n) {
            return;
        }
        page.setOutKey = page.trackKey;
        page.settingOut = true;
        nameChange.stop();
        coverRow.jumpTo(n === 0 ? 0 : Math.min(coverRow.sideCount, Math.floor((n - 1) / 2)));
        page.shownIndex = n === 0 ? -1 : coverRow.currentIndex;
        page.nameOpacity = 1;
        page.nameShift = 0;
        page.settingOut = false;
    }

    SequentialAnimation {
        id: nameChange
        ParallelAnimation {
            NumberAnimation { target: page; property: "nameOpacity"; to: 0; duration: 90; easing.type: Easing.InQuad }
            NumberAnimation { target: page; property: "nameShift"; to: -Theme.tightSpacing; duration: 90; easing.type: Easing.InQuad }
        }
        ScriptAction {
            script: {
                page.shownIndex = coverRow.currentIndex;
                page.nameShift = Theme.tightSpacing;
            }
        }
        ParallelAnimation {
            NumberAnimation { target: page; property: "nameOpacity"; to: 1; duration: 160; easing.type: Easing.OutQuad }
            NumberAnimation { target: page; property: "nameShift"; to: 0; duration: 160; easing.type: Easing.OutQuad }
        }
    }

    Flickable {
        id: scroller
        objectName: "summaryScroller"
        anchors.fill: parent
        contentWidth: width
        contentHeight: content.implicitHeight + 2 * page.inset
        clip: true
        bottomMargin: Theme.pageEndCushion
        boundsBehavior: Flickable.StopAtBounds
        interactive: contentHeight > height
        ScrollBar.vertical: ScrollBar {}

        ColumnLayout {
            id: content
            objectName: "summaryPageContent"
            x: page.inset
            y: page.inset
            width: scroller.width - 2 * page.inset
            spacing: Theme.sectionSpacing

            RowLayout {
                Layout.fillWidth: true
                spacing: Theme.rowSpacing

                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: Theme.tightSpacing / 2
                    Label {
                        textFormat: Text.PlainText
                        objectName: "summaryPageKicker"
                        text: page.folder ? qsTr("FOLDER") : qsTr("PLAYLIST")
                        color: Theme.accent
                        font.bold: true
                        font.pointSize: Theme.fontSmall
                    }
                    Label {
                        textFormat: Text.PlainText
                        objectName: "summaryPageTitle"
                        Layout.fillWidth: true
                        text: page.title
                        font.family: Theme.titleFamily
                        font.bold: true
                        font.pointSize: Theme.fontHuge
                        elide: Text.ElideRight
                    }
                    Label {
                        textFormat: Text.PlainText
                        objectName: "summaryPageLine"
                        Layout.fillWidth: true
                        text: page.lineText
                        color: Theme.textMuted
                        elide: Text.ElideRight
                    }
                }
                Button {
                    objectName: "summaryPlayAll"
                    Layout.alignment: Qt.AlignVCenter
                    visible: page.showButtons
                    highlighted: true
                    enabled: page.playAllEnabled
                    text: qsTr("Play All")
                    icon.source: Theme.iconUrl("media-playback-start")
                    icon.color: enabled ? Theme.text : Theme.textMuted
                    onClicked: page.playAllRequested()
                }
                Button {
                    objectName: "summaryShowTracks"
                    Layout.alignment: Qt.AlignVCenter
                    visible: page.showButtons
                    text: page.showTracksText
                    onClicked: page.showTracksRequested()
                }
            }

            Label {
                textFormat: Text.PlainText
                objectName: "summaryPlayNote"
                Layout.fillWidth: true
                Layout.topMargin: Theme.rowSpacing
                visible: page.note.length > 0
                text: page.note
                color: Theme.text
                wrapMode: Text.WordWrap
            }

            Label {
                textFormat: Text.PlainText
                objectName: "summaryPageEmpty"
                Layout.fillWidth: true
                Layout.topMargin: Theme.sectionSpacing
                visible: page.count === 0
                text: page.folder ? qsTr("No tracks under this folder.") : qsTr("No tracks in this playlist.")
                color: Theme.textMuted
            }

            CoverRow {
                id: coverRow
                objectName: "summaryCoverRow"
                Layout.fillWidth: true
                Layout.topMargin: Theme.sectionSpacing
                Layout.preferredHeight: coverSize + 2 * Theme.rowSpacing
                visible: page.count > 0 && page.tracks.length > 0
                clip: true
                interactive: true
                wrap: false
                sideCount: 6
                slotName: "summaryCover"
                coverSize: Theme.scaled(184)
                sideScale: 0.7
                sideAngle: 48
                firstStep: Math.round(1.01 * coverSize)
                nextStep: Math.round(0.446 * coverSize)
                sideDim: 0.075
                covers: page.coverList
                onCountChanged: page.setOutIfOthers()
                onCoverTapped: place => {
                    if (place >= 0 && place < page.tracks.length) {
                        page.playTrackRequested(page.tracks[place].sourceId);
                    }
                }
                onCurrentIndexChanged: {
                    if (!page.settingOut && coverRow.currentIndex !== page.shownIndex) {
                        nameChange.restart();
                    }
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                visible: coverRow.visible
                spacing: Theme.tightSpacing / 2
                Label {
                    textFormat: Text.PlainText
                    objectName: "middleTitle"
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignHCenter
                    text: page.shownTrack ? (page.shownTrack.title || "") : ""
                    opacity: page.nameOpacity
                    font.family: Theme.titleFamily
                    font.bold: true
                    font.pointSize: Theme.fontLarge
                    elide: Text.ElideRight
                    transform: Translate { y: page.nameShift }
                }
                Label {
                    textFormat: Text.PlainText
                    objectName: "middleArtist"
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignHCenter
                    // A track with no artist keeps its line, so the cards
                    // do not move as the row does.
                    text: page.shownTrack && page.shownTrack.artist ? page.shownTrack.artist : " "
                    opacity: page.nameOpacity
                    color: Theme.textMuted
                    elide: Text.ElideRight
                    transform: Translate { y: page.nameShift }
                }
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: Theme.sectionSpacing
                visible: page.count > 0
                spacing: Theme.sectionSpacing

                Card {
                    id: bpmCard
                    objectName: "summaryBpmCard"
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    Layout.preferredWidth: 1
                    HoverHandler { id: bpmHover }
                    ColumnLayout {
                        anchors.fill: parent
                        spacing: Theme.rowSpacing
                        Label {
                            textFormat: Text.PlainText
                            text: qsTr("BPM")
                            color: Theme.textMuted
                            font.bold: true
                            font.pointSize: Theme.fontSmall
                        }
                        SummaryBpmStrip {
                            id: bpmStrip
                            summary: page.summary
                            // The card's width less the two ends' numbers.
                            stripWidth: Math.max(Theme.scaled(80), bpmCard.availableWidth - Theme.scaled(96))
                            stripHeight: Theme.scaled(18)
                            hoverActive: bpmHover.hovered
                            hoverItem: bpmCard
                            hoverPosition: bpmHover.point.position
                        }
                        Label {
                            textFormat: Text.PlainText
                            objectName: "summaryBpmNone"
                            visible: !bpmStrip.visible
                            text: qsTr("No track has a tempo yet.")
                            color: Theme.textMuted
                        }
                        Item { Layout.fillHeight: true }
                    }
                }

                Card {
                    objectName: "summaryKeysCard"
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    Layout.preferredWidth: 1
                    ColumnLayout {
                        anchors.fill: parent
                        spacing: Theme.rowSpacing
                        Label {
                            textFormat: Text.PlainText
                            text: qsTr("KEYS")
                            color: Theme.textMuted
                            font.bold: true
                            font.pointSize: Theme.fontSmall
                        }
                        Label {
                            textFormat: Text.PlainText
                            objectName: "summaryKeysNone"
                            visible: page.keys.length === 0
                            text: qsTr("No track has a key yet.")
                            color: Theme.textMuted
                        }
                        RowLayout {
                            visible: page.keys.length > 0
                            spacing: Theme.sectionSpacing
                            SummaryKeyPie {
                                Layout.alignment: Qt.AlignTop
                                Layout.preferredWidth: Theme.scaled(96)
                                Layout.preferredHeight: Theme.scaled(96)
                                keys: page.keys
                            }
                            ColumnLayout {
                                Layout.alignment: Qt.AlignTop
                                spacing: Theme.tightSpacing
                                Repeater {
                                    model: page.topKeys
                                    delegate: RowLayout {
                                        id: keyEntry
                                        required property var modelData
                                        required property int index
                                        spacing: Theme.rowSpacing
                                        // The key in its wheel colour, as a
                                        // track row's badge paints it.
                                        Rectangle {
                                            objectName: "summaryKey" + keyEntry.index
                                            readonly property string text: page.keyLabel(keyEntry.modelData)
                                            implicitWidth: Math.max(Theme.scaled(40), keyText.implicitWidth + 2 * Theme.tightSpacing)
                                            implicitHeight: keyText.implicitHeight + Theme.tightSpacing
                                            radius: Theme.cornerRadius
                                            color: keyEntry.modelData.camelot.length > 0
                                                ? Theme.colorForKey(keyEntry.modelData.camelot) : Theme.groupBackground
                                            Label {
                                                textFormat: Text.PlainText
                                                id: keyText
                                                anchors.centerIn: parent
                                                text: parent.text
                                                color: Theme.contrastingTextColor(parent.color)
                                                font.bold: true
                                                font.pointSize: Theme.fontSmall
                                            }
                                        }
                                        Label {
                                            textFormat: Text.PlainText
                                            objectName: "summaryKeyCount" + keyEntry.index
                                            text: String(keyEntry.modelData.count)
                                            font.family: Theme.dataFamily
                                        }
                                    }
                                }
                                Label {
                                    textFormat: Text.PlainText
                                    objectName: "summaryKeysMore"
                                    readonly property int more: page.keys.length - page.topKeys.length
                                    visible: more > 0
                                    text: more === 1 ? qsTr("and 1 more") : qsTr("and %1 more").arg(more)
                                    color: Theme.textMuted
                                    font.pointSize: Theme.fontSmall
                                }
                            }
                        }
                        Item { Layout.fillHeight: true }
                    }
                }

                Card {
                    objectName: "summaryCuesCard"
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    Layout.preferredWidth: 1
                    ColumnLayout {
                        anchors.fill: parent
                        spacing: Theme.rowSpacing
                        Label {
                            textFormat: Text.PlainText
                            text: qsTr("CUE POINTS")
                            color: Theme.textMuted
                            font.bold: true
                            font.pointSize: Theme.fontSmall
                        }
                        Label {
                            textFormat: Text.PlainText
                            objectName: "summaryCuesLine"
                            text: qsTr("%1 with, %2 without").arg(page.withCues).arg(page.withoutCues)
                            font.family: Theme.dataFamily
                            font.pointSize: Theme.fontMedium
                        }
                        Rectangle {
                            id: cuesBar
                            objectName: "summaryCuesBar"
                            Layout.fillWidth: true
                            implicitHeight: Theme.scaled(8)
                            radius: height / 2
                            color: Theme.mix(Theme.surface, Theme.text, 0.14)
                            Rectangle {
                                objectName: "summaryCuesBarFill"
                                readonly property int total: page.withCues + page.withoutCues
                                width: total > 0 ? cuesBar.width * page.withCues / total : 0
                                height: parent.height
                                radius: parent.radius
                                color: Theme.accent
                            }
                        }
                        Label {
                            textFormat: Text.PlainText
                            objectName: "summaryCuesShare"
                            Layout.fillWidth: true
                            text: qsTr("%1% of the tracks have cue points").arg(page.preparedOfHundred)
                            color: Theme.textMuted
                            wrapMode: Text.Wrap
                        }
                        Item { Layout.fillHeight: true }
                    }
                }
            }
        }
    }
}
