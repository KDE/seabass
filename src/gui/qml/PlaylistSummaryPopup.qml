// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// What a playlist holds, at a glance: shown beside its row in Browse's
// sidebar after a moment's hover. The list owns one of these and moves
// it from row to row (PlaylistListView's summary), so a long list of
// playlists carries one popup, not one per row.
// Its cover made from its tracks' covers, how many tracks and how long
// they play, the BPM range, how many carry cue points, and the keys as
// a pie in the Camelot wheel's colours (Theme.colorForKey, as KeyBadge
// paints them) with the commonest few named beside it, so nothing rests
// on colour alone.
//
// A tooltip in all but size: it never takes focus and never closes
// itself. The list closes it: the pointer gone from every row and from
// this popup, a press or the wheel in a row. It rises a little as it
// fades in and sinks as it fades out; moved to another playlist, its
// content cross-fades rather than blinking.
//
// The pointer may come into it, and when it does the popup shows the
// rest of what it knows below its first look: every key, not the
// commonest four, and the longest and shortest track. Shown on arrival
// rather than behind a "more" to click: the pointer coming in is the
// question, and a click target in a popup that closes when the pointer
// strays is one more thing to aim at. It grows downward from where it
// stands, so nothing under the pointer moves.
PanelPopup {
    id: popup
    objectName: "playlistSummaryPopup"

    property string title: ""
    // ScanController.playlistSummary()'s map.
    property var summary: ({})
    // The middle of the row it stands beside, in its parent's (the
    // list's) coordinates. A move to another row slides it there.
    property real rowCenter: 0
    Behavior on rowCenter {
        enabled: popup.opened
        NumberAnimation { duration: Theme.shortTransitionDuration; easing.type: Easing.OutCubic }
    }

    // Shows another playlist. While open, the two blend: a picture of
    // the content shown is laid over it and fades out while the new
    // content fades in beneath, and the card's height follows. Closed, it
    // simply takes the new one. The picture is taken before anything
    // changes, so the new content is set only once it is there.
    function showPlaylist(title, summary, rowCenter) {
        popup.nextTitle = title;
        popup.nextSummary = summary;
        popup.rowCenter = rowCenter;
        const shown = popup.visible && summaryContent.width > 0 && summaryContent.height > 0;
        const grabbing = shown && summaryContent.grabToImage(result => {
            contentSwitch.stop();
            contentSnapshot.source = result.url;
            contentSnapshot.width = summaryContent.width;
            contentSnapshot.height = summaryContent.height;
            contentSnapshot.opacity = 1;
            summaryContent.opacity = 0;
            popup.applyNext();
            contentSwitch.restart();
        });
        if (!grabbing) {
            contentSwitch.stop();
            contentSnapshot.opacity = 0;
            summaryContent.opacity = 1;
            popup.applyNext();
        }
    }
    property string nextTitle: ""
    property var nextSummary: ({})
    function applyNext() {
        popup.title = popup.nextTitle;
        popup.summary = popup.nextSummary;
    }
    ParallelAnimation {
        id: contentSwitch
        NumberAnimation {
            target: contentSnapshot; property: "opacity"; to: 0
            duration: Theme.shortTransitionDuration; easing.type: Easing.InOutCubic
        }
        NumberAnimation {
            target: summaryContent; property: "opacity"; to: 1
            duration: Theme.shortTransitionDuration; easing.type: Easing.InOutCubic
        }
    }
    // "camelot" or "traditional", as the track list names keys.
    property string notation: "camelot"
    // Whether what it shows has a summary page of its own (a playlist or
    // a folder has, "All tracks" has not), and the wish to see it.
    property bool pageOffered: false
    signal pageRequested()

    readonly property int count: popup.summary.count || 0
    // A folder's summary (ScanController.folderSummary()) carries the
    // mosaic of each playlist under it, not one of its own.
    readonly property bool folder: popup.summary.playlistCovers !== undefined
    readonly property var folderCovers: popup.summary.playlistCovers || []
    readonly property int folderPlaylistCount: popup.summary.playlistCount || 0
    readonly property string folderSublabel: popup.folderPlaylistCount === 0 ? "No playlists"
        : (popup.count === 1 ? "1 track" : popup.count + " tracks") + " in "
          + (popup.folderPlaylistCount === 1 ? "1 playlist" : popup.folderPlaylistCount + " playlists")
    readonly property var keys: popup.summary.keys || []

    // The pointer in the popup, padding included (the list keeps it open
    // while this is true). Two handlers: the card's own
    // hears the padding, but not the pointer over the content, whose
    // labels (each with a HoverHandler under org.kde.desktop) keep it
    // from anything beneath them; the content's own, an ancestor of
    // those labels, hears it there.
    // The button to the summary page counts by itself: a button takes
    // the hover from the handlers under it.
    readonly property bool hovered: popupHover.hovered || contentHover.hovered || openPageButton.hovered
    // Set once the pointer has been in, and kept while the popup is
    // open, from playlist to playlist, so the details do not fold away
    // as the pointer crosses back to the rows.
    property bool expanded: false
    onHoveredChanged: {
        if (popup.hovered) {
            popup.expanded = true;
        }
    }
    onClosed: popup.expanded = false
    // The height of its first look: centred on the row by that, so the
    // details, once shown, grow below it and nothing under the pointer
    // moves.
    property real collapsedHeight: 0
    onHeightChanged: {
        if (!popup.expanded) {
            popup.collapsedHeight = popup.height;
        }
    }
    // How far below its place it stands while it rises in or sinks out.
    property real lift: 0

    // The faint tone of an empty bin of the BPM strip (SummaryBpmStrip).
    readonly property color emptyBinColor: bpmHeat.emptyBinColor
    function trackLine(track) {
        if (!track || !(track.durationSeconds > 0)) {
            return "";
        }
        const who = [track.title, track.artist].filter(part => part && part.length > 0).join(", ");
        return who + " (" + popup.duration(track.durationSeconds) + ")";
    }

    // Mirrors RecordingsPage.qml's own duration(): "1:07:13" or "7:13".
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
            return "no key";
        }
        // The spelling the tracks use, not one made up from the wheel
        // position: "D♭" stays "D♭".
        return popup.notation === "traditional" ? Theme.traditionalLabel(entry.key) : entry.camelot;
    }
    // The commonest keys first, the wheel order breaking ties; the
    // legend has room for this many.
    readonly property int legendRows: 4
    readonly property var topKeys: popup.keys.slice().sort((a, b) => b.count - a.count).slice(0, popup.legendRows)

    // Beside the list, level with the row.
    x: parent ? Theme.snap(parent.width + Theme.tightSpacing) : 0
    y: Theme.snap(popup.rowCenter - popup.collapsedHeight / 2 + popup.lift)
    // Kept inside the window: the sidebar's last rows would otherwise
    // push it off the bottom.
    margins: Theme.pageMargin
    // Room for the BPM strip at its full width beside its labels.
    width: Theme.scaled(360)
    // The card's height, following its content's: animated while open,
    // so a switch to a playlist with more or less to say, or the details
    // coming in, resizes it rather than jumping.
    property real shownHeight: implicitHeight
    Behavior on shownHeight {
        enabled: popup.opened
        NumberAnimation { duration: Theme.shortTransitionDuration; easing.type: Easing.OutCubic }
    }
    height: popup.shownHeight
    modal: false
    dim: false
    focus: false
    closePolicy: Popup.NoAutoClose

    // In: a fade and a small rise. Out: a fade and a sink, slower, so
    // the eye sees it go rather than blink off.
    enter: Transition {
        ParallelAnimation {
            NumberAnimation {
                property: "opacity"; from: 0; to: 1
                duration: Theme.shortTransitionDuration; easing.type: Easing.OutCubic
            }
            NumberAnimation {
                property: "lift"; from: Theme.scaled(8); to: 0
                duration: Theme.shortTransitionDuration; easing.type: Easing.OutCubic
            }
        }
    }
    exit: Transition {
        ParallelAnimation {
            NumberAnimation {
                property: "opacity"; from: 1; to: 0
                duration: 2 * Theme.shortTransitionDuration; easing.type: Easing.InCubic
            }
            NumberAnimation {
                property: "lift"; from: 0; to: Theme.scaled(8)
                duration: 2 * Theme.shortTransitionDuration; easing.type: Easing.InCubic
            }
        }
    }

    // PanelPopup's card, with the pointer followed across all of it. The
    // wheel needs nothing here: a popup keeps it from what lies under it.
    background: Rectangle {
        radius: Theme.popupRadius
        color: Theme.surface
        border.color: Theme.border
        border.width: 1
        HoverHandler { id: popupHover }
    }

    // The content, and over it while a switch blends, a picture of the
    // content it replaces fading out as the new fades in. Clipped: the
    // card's height follows the content's, animated, and the content is
    // already its new size while the card catches up.
    contentItem: Item {
        id: contentFrame
        implicitWidth: summaryContent.implicitWidth
        implicitHeight: summaryContent.implicitHeight
        clip: true
        HoverHandler { id: contentHover }

        ColumnLayout {
            id: summaryContent
            objectName: "summaryContent"
            width: parent.width
            spacing: Theme.sectionSpacing

            RowLayout {
                Layout.fillWidth: true
                spacing: Theme.rowSpacing

                // Its covers as a sliding row: the first in the middle,
                // the next ones turned away at its sides; the pointer on
                // it slides through them. A folder shows its playlists'
                // mosaics, a playlist its tracks' covers.
                Item {
                    id: cardCovers
                    objectName: "cardCoverRow"
                    Layout.alignment: Qt.AlignTop
                    Layout.preferredWidth: implicitWidth
                    Layout.preferredHeight: implicitHeight
                    // One entry per cover in the row. A playlist with no
                    // cover keeps one neutral tile; a folder with no
                    // playlist shows the folder alone.
                    readonly property var covers: popup.folder
                        ? popup.folderCovers.map(entry => entry.artwork || [])
                        : (popup.summary.artwork || []).length > 0
                            ? popup.summary.artwork.map(cover => [cover]) : [[]]
                    readonly property int layers: Math.min(3, covers.length)
                    readonly property real mosaicSize: Theme.scaled(72)
                    // What a side cover shows beyond the middle one's edge.
                    readonly property real side: layers > 1 ? Theme.scaled(16) : 0
                    // How far a side cover's centre stands from the middle.
                    readonly property real shift: side + mosaicSize * 0.25
                    implicitWidth: mosaicSize + 2 * side
                    implicitHeight: mosaicSize
                    // The cover in the middle.
                    property int flipIndex: 0
                    // The way to the next one, 0 at rest and 1 on arrival.
                    property real slide: 0
                    property bool hovering: stackHover.hovered
                    function flip() {
                        if (cardCovers.covers.length < 2) {
                            return;
                        }
                        flipSlide.restart();
                    }
                    function advance() {
                        cardCovers.slide = 0;
                        cardCovers.flipIndex = (cardCovers.flipIndex + 1) % cardCovers.covers.length;
                    }
                    function reset() {
                        flipSlide.stop();
                        cardCovers.slide = 0;
                        cardCovers.flipIndex = 0;
                    }
                    // The pointer coming onto it moves it at once, so the
                    // row of covers is found without waiting for the first
                    // tick.
                    onHoveringChanged: {
                        if (hovering) {
                            cardCovers.flip();
                        } else {
                            cardCovers.reset();
                        }
                    }
                    // Another playlist or folder starts at its first cover.
                    Connections {
                        target: popup
                        function onSummaryChanged() { cardCovers.reset(); }
                    }
                    HoverHandler { id: stackHover }
                    Timer {
                        objectName: "coverRowTimer"
                        interval: 1300
                        repeat: true
                        running: popup.visible && cardCovers.hovering && cardCovers.covers.length > 1
                        onTriggered: cardCovers.flip()
                    }
                    // Every cover moves one place to the left: the right
                    // one turns to face front, the middle one turns away.
                    SequentialAnimation {
                        id: flipSlide
                        NumberAnimation {
                            target: cardCovers; property: "slide"; from: 0; to: 1
                            duration: 420; easing.type: Easing.InOutCubic
                        }
                        ScriptAction { script: cardCovers.advance() }
                    }
                    CoverRow {
                        objectName: "cardCovers"
                        anchors.fill: parent
                        slotName: "cardCover"
                        covers: cardCovers.covers
                        position: cardCovers.flipIndex + cardCovers.slide
                        coverSize: cardCovers.mosaicSize
                        firstStep: cardCovers.shift
                        nextStep: 0.4 * cardCovers.shift
                    }
                    // No playlist: the folder alone.
                    SeabassIcon {
                        objectName: "folderEmptyIcon"
                        visible: popup.folder && cardCovers.layers === 0
                        anchors.centerIn: parent
                        iconName: "folder"
                        size: cardCovers.mosaicSize * 0.75
                        color: Theme.textMuted
                    }
                    Rectangle {
                        objectName: "folderBadge"
                        visible: popup.folder && cardCovers.layers > 0
                        width: Theme.scaled(22)
                        height: width
                        radius: width / 2
                        z: 200
                        anchors.right: parent.right
                        anchors.bottom: parent.bottom
                        color: Theme.primary
                        border.color: Theme.accent
                        border.width: 1
                        SeabassIcon {
                            anchors.centerIn: parent
                            iconName: "folder"
                            size: parent.width * 0.6
                            color: Theme.text
                        }
                    }
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    Layout.alignment: Qt.AlignTop
                    spacing: Theme.tightSpacing

                    Label {
                        textFormat: Text.PlainText
                        objectName: "summaryKicker"
                        visible: popup.folder
                        text: "FOLDER"
                        color: Theme.accent
                        font.bold: true
                        font.pointSize: Theme.fontSmall
                    }
                    Label {
                        textFormat: Text.PlainText
                        objectName: "summaryTitle"
                        Layout.fillWidth: true
                        text: popup.title
                        font.bold: true
                        font.pointSize: Theme.cardTitleSize
                        wrapMode: Text.Wrap
                        maximumLineCount: 2
                        elide: Text.ElideRight
                    }
                    Label {
                        textFormat: Text.PlainText
                        objectName: "summaryCount"
                        text: popup.folder ? popup.folderSublabel
                            : popup.count === 1 ? "1 track" : popup.count + " tracks"
                        color: Theme.textMuted
                    }
                    Label {
                        textFormat: Text.PlainText
                        objectName: "summaryDuration"
                        visible: (popup.summary.totalDurationSeconds || 0) > 0
                        text: popup.duration(popup.summary.totalDurationSeconds || 0)
                        font.family: Theme.dataFamily
                    }
                }

                // The way to its summary page: the same, with room. In the
                // card's corner, where the pointer coming over from the
                // row has the whole card to cross and so keeps it open.
                IconToolButton {
                    id: openPageButton
                    objectName: "summaryOpenPage"
                    Layout.alignment: Qt.AlignTop
                    visible: popup.pageOffered
                    iconName: "view-fullscreen"
                    text: qsTr("Open Summary Page")
                    ToolTip.visible: hovered
                    ToolTip.delay: 600
                    ToolTip.text: text
                    onClicked: popup.pageRequested()
                }
            }

            // One caption column, one value column: BPM, cue points, keys.
            GridLayout {
                Layout.fillWidth: true
                visible: popup.count > 0
                columns: 2
                columnSpacing: Theme.rowSpacing
                rowSpacing: Theme.tightSpacing

                Label {
                    textFormat: Text.PlainText
                    Layout.alignment: Qt.AlignTop
                    visible: bpmHeat.visible
                    text: "BPM"
                    color: Theme.textMuted
                }
                // The range as a strip, lowest at the left: where the
                // playlist's tempos sit, and where most of them do. The
                // strip lies inside the popup's content, so resting on it
                // is resting in the popup, and it reads the pointer from
                // the content's own HoverHandler.
                SummaryBpmStrip {
                    id: bpmHeat
                    summary: popup.summary
                    hoverActive: contentHover.hovered
                    hoverItem: popup.contentItem
                    hoverPosition: contentHover.point.position
                }

                Label {
                    textFormat: Text.PlainText
                    text: "Cue points"
                    color: Theme.textMuted
                }
                Label {
                    textFormat: Text.PlainText
                    objectName: "summaryCues"
                    text: (popup.summary.withCues || 0) + " with, " + (popup.summary.withoutCues || 0) + " without"
                    font.family: Theme.dataFamily
                }

                Label {
                    textFormat: Text.PlainText
                    Layout.alignment: Qt.AlignTop
                    text: "Keys"
                    color: Theme.textMuted
                }
                RowLayout {
                    spacing: Theme.rowSpacing

                    SummaryKeyPie {
                        Layout.alignment: Qt.AlignTop
                        Layout.preferredWidth: Theme.scaled(64)
                        Layout.preferredHeight: Theme.scaled(64)
                        keys: popup.keys
                    }

                    // Swatch, key, count: the commonest keys, then how many
                    // more the pie holds.
                    ColumnLayout {
                        objectName: "keyLegend"
                        Layout.alignment: Qt.AlignTop
                        spacing: Theme.tightSpacing / 2

                        // The widest key name, so the counts line up.
                        TextMetrics {
                            id: keyWidth
                            font.family: Theme.dataFamily
                            text: popup.notation === "traditional" ? "F♯m" : "12A"
                        }
                        Repeater {
                            model: popup.topKeys
                            delegate: RowLayout {
                                required property var modelData
                                objectName: "keyLegendEntry"
                                spacing: Theme.tightSpacing
                                Rectangle {
                                    implicitWidth: Theme.chartSwatchSize
                                    implicitHeight: Theme.chartSwatchSize
                                    radius: 2
                                    color: Theme.colorForKey(modelData.camelot)
                                }
                                Label {
                                    textFormat: Text.PlainText
                                    objectName: "keyLegendKey"
                                    Layout.minimumWidth: Math.ceil(keyWidth.advanceWidth)
                                    text: popup.keyLabel(modelData)
                                    font.family: Theme.dataFamily
                                }
                                Label {
                                    textFormat: Text.PlainText
                                    objectName: "keyLegendCount"
                                    text: modelData.count
                                    font.family: Theme.dataFamily
                                    color: Theme.textMuted
                                }
                            }
                        }
                        Label {
                            textFormat: Text.PlainText
                            objectName: "keyLegendMore"
                            readonly property int more: popup.keys.length - popup.topKeys.length
                            // Answered below once the popup has expanded.
                            visible: more > 0 && !popup.expanded
                            text: more === 1 ? "and 1 more" : "and " + more + " more"
                            color: Theme.textMuted
                            font.pointSize: Theme.fontSmall
                        }
                    }
                }

                // ---- What the pointer coming in reveals ----
                Label {
                    textFormat: Text.PlainText
                    Layout.alignment: Qt.AlignTop
                    visible: allKeys.visible
                    text: "All keys"
                    color: Theme.textMuted
                }
                Flow {
                    id: allKeys
                    objectName: "allKeys"
                    Layout.fillWidth: true
                    visible: popup.expanded && popup.keys.length > 0
                    spacing: Theme.rowSpacing
                    Repeater {
                        model: popup.expanded ? popup.keys : []
                        delegate: Row {
                            required property var modelData
                            objectName: "allKeysEntry"
                            spacing: Theme.tightSpacing / 2
                            readonly property string label: popup.keyLabel(modelData) + " " + modelData.count
                            Rectangle {
                                anchors.verticalCenter: parent.verticalCenter
                                width: Theme.chartSwatchSize
                                height: Theme.chartSwatchSize
                                radius: 2
                                color: Theme.colorForKey(modelData.camelot)
                            }
                            Label {
                                textFormat: Text.PlainText
                                text: popup.keyLabel(modelData)
                                font.family: Theme.dataFamily
                            }
                            Label {
                                textFormat: Text.PlainText
                                text: modelData.count
                                font.family: Theme.dataFamily
                                color: Theme.textMuted
                            }
                        }
                    }
                }

                Label {
                    textFormat: Text.PlainText
                    visible: longestLabel.visible
                    text: "Longest"
                    color: Theme.textMuted
                }
                Label {
                    textFormat: Text.PlainText
                    id: longestLabel
                    objectName: "longestTrack"
                    Layout.fillWidth: true
                    visible: popup.expanded && text.length > 0
                    text: popup.trackLine(popup.summary.longest)
                    elide: Text.ElideRight
                }
                Label {
                    textFormat: Text.PlainText
                    visible: shortestLabel.visible
                    text: "Shortest"
                    color: Theme.textMuted
                }
                Label {
                    textFormat: Text.PlainText
                    id: shortestLabel
                    objectName: "shortestTrack"
                    Layout.fillWidth: true
                    // One track is its own longest and shortest: said once.
                    visible: popup.expanded && text.length > 0 && popup.count > 1
                    text: popup.trackLine(popup.summary.shortest)
                    elide: Text.ElideRight
                }
            }
        }

        Image {
            id: contentSnapshot
            objectName: "contentSnapshot"
            visible: opacity > 0
            opacity: 0
            smooth: true
        }
    }
}
