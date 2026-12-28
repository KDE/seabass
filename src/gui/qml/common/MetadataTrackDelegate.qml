// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// One track row, shared by Metadata Backup's stored list and Restore
// Metadata's proposal list.
//
// The two pages ask different questions of the same object -- "what have
// I got backed up" and "what would go back on the stick" -- and a row
// answering either has the same anatomy: a tick box, a cover, a name, a
// length, a rating, a cue count, and a page-specific action or two on
// the end. They had drifted into two delegates that agreed on none of
// it: one showed a rating and the other did not, one put the stick label
// in the collapsed row where it competed with the title, and only one
// could be expanded at all.
//
// Page-specific controls are passed as a list and land at the right-hand
// end of the row:
//
//     MetadataTrackDelegate {
//         title: model.title
//         actionItems: [
//             Button { text: "Restore"; onClicked: ... }
//         ]
//     }
//
// A list property rather than the default one: a component whose own
// body is a layout cannot also have a default property alias, because
// the layout would be reparented into the alias along with the caller's
// children.
//
// Everything the expanded half shows is a property here rather than a
// lookup: a delegate is built for every row the list scrolls past, so a
// component that queried a database to build itself would turn a paged
// list back into a full one. The one exception is cueTooltip, which a
// page is free to bind against `hovered` so it costs only the row the
// pointer is over.
Rectangle {
    id: delegate

    // ---- identity ----------------------------------------------------
    required property int index
    property string title: ""
    property string artist: ""
    property string filename: ""
    property string relativePath: ""
    property string durationText: ""
    property string artworkUrl: ""

    // ---- what the DJ put on it ---------------------------------------
    // -1 means unrated, which is a different fact from zero stars.
    property int rating: -1
    property string comment: ""
    property int cueCount: 0
    // Every cue on its own line.
    property string cueTooltip: ""
    property string cueBadgeLabel: delegate.cueCount + (delegate.cueCount === 1 ? " cue" : " cues")
    property color cueBadgeColor: Theme.good
    // Off for a track without cues, unless a page's badge says more.
    property bool cueBadgeShown: delegate.cueCount > 0
    // What hovering the cue badge says; the cue list unless a page has more to say.
    property string cueBadgeTooltip: delegate.cueTooltip
    // What hovering the title says, when a page has something to say about
    // the whole row (the restore page: what a restore writes). Empty shows
    // nothing.
    property string titleTooltip: ""
    // A line or two under the artist, for what a page needs said about
    // this row before it is opened (Sync Cue Points: why a decision is
    // needed). Hidden when empty.
    property string note: ""
    // The note's colour, for a page whose note says how a row stands (Beat
    // Grids & Waveforms: why a track is left for the player to analyse).
    property color noteColor: Theme.textMuted
    // The note on exactly one line: kept on a row without one, and a long
    // one elided, the whole of it on hover. For a list whose rows mostly
    // have one (Beat Grids & Waveforms), so every row has one shape.
    property bool noteOnOneLine: false
    // A save left the row alone, changed on the stick since it was chosen.
    property bool changedSinceChosen: false
    property string playlistNames: ""

    // ---- where it came from ------------------------------------------
    // Shown in the expanded half only. It used to sit in the collapsed
    // row, where a long stick label elided the thing next to it and
    // nobody was reading it anyway: "which stick was this last seen on"
    // is a question you ask about one track, having already found it.
    property string storedFrom: ""
    property string storedAt: ""

    // ---- state -------------------------------------------------------
    property bool selectable: true
    // Keeps the tick box's column when a row has no tick of its own, so a
    // list mixing both kinds -- Sync Cue Points' decisions above its
    // tickable tracks -- lines every cover and title up in one column.
    property bool reserveSelectionSpace: false
    property bool selected: false
    // What ticking this row does, which is not the same on both pages:
    // on one it stages a restore and on the other it marks an entry to
    // be forgotten. A tick box that does something destructive has to
    // say so before it is clicked, not after.
    property string selectTooltip: "Select this track"
    // The row cannot be ticked for now: a greyed box, whose tooltip says why
    // and whose click the page refuses. Not disabled, or no tooltip would show.
    property bool selectionHeld: false
    property bool expanded: false
    // Struck through and dimmed: this row is marked for something
    // destructive that has not happened yet.
    property bool markedForRemoval: false
    // An extra line at the top of the detail, for whatever the page
    // needs to say about this particular row.
    property string detailNote: ""
    // A line under the row that shows without opening it: what its buttons
    // choose between.
    property string rowNote: ""
    // What backing this row up would put in the store, in words. Empty
    // on a row that is not an offer (the store's own browse list).
    property string storesSummary: ""

    // ---- the waveform, with the cues on it -----------------------------
    // Shown at the top of the expanded half, because the question a row
    // is opened to answer is usually "where are these cues", and a list
    // of timestamps answers it worse than the track does.
    //
    // A metadata backup holds no waveforms, so the picture can only come
    // from a stick's own analysis, and a page binds waveformData to a
    // read of it ONLY while the row is expanded: the WaveformView itself
    // is not even built for a collapsed row. Where there is none, the
    // cues are still drawn on a flat line, and hovering it says why.
    //
    // Why is the page's to say, so there is no default: on the store's own
    // list the backup holds no waveform, while on a stick's list the stick
    // has none (never analysed, listed only by OneLibrary). Empty says
    // nothing rather than something untrue.
    property bool showWaveform: false
    property var waveformData: []
    // How waveformData is drawn (WaveformView.look): stickWaveformLook().
    property string waveformLook: ""
    property var waveformCues: []
    property real waveformDurationMs: 0
    property string waveformMissingText: ""

    // The waveform a page's controller says this row's stick track has:
    // `source` is a waveformSourceAt() answer ({format, libraryPath,
    // sourceId}, or empty), `player` the PlaybackController that reads and
    // caches it, null in a test without one. Both metadata pages bind
    // waveformData to this for the open row only.
    function stickWaveform(player, source) {
        // analysisRevision: asked again when a write ends.
        if (!player || !source || !source.format || player.analysisRevision === -1) {
            return [];
        }
        return player.waveformFor(source.format, source.libraryPath, source.sourceId);
    }
    // How that waveform is drawn, from the same read.
    function stickWaveformLook(player, source) {
        if (!player || !source || !source.format || player.analysisRevision === -1
                || typeof player.waveformLookFor !== "function") {
            return "";
        }
        return player.waveformLookFor(source.format, source.libraryPath, source.sourceId);
    }

    // ---- playing it ----------------------------------------------------
    // A play key on the cover, so the cues the row is about can be heard
    // where they are: the player's waveform and ring mark them while it
    // plays. Shown while the row is hovered, and while it is the track
    // loaded, as a pause key then. No player or no playSource, no key.
    property var playbackController: null
    // Who the track is to the player, {format, libraryPath, sourceId}: what
    // the page hands load(), and how this row knows it is the one loaded.
    property var playSource: ({})
    // The audio file, or empty where it cannot be played from here. The
    // key is then shown disabled, and hovering it says playUnavailableText.
    property string playFilePath: ""
    property string playUnavailableText: ""
    // The track's own file, for the damaged-audio patch on its cover
    // (PlayableCover): the one played, unless the page says otherwise.
    property string trackFilePath: delegate.playFilePath
    // What Seabass said of the track's damaged audio: the cover's own
    // look-up by playSource and trackFilePath, unless the page says.
    property alias damagedRemark: artworkTile.damagedRemark
    readonly property bool isCurrentTrack: artworkTile.isCurrentTrack
    // This row is the track loaded, and it is playing: the key pauses.
    readonly property bool playingThis: artworkTile.playingThis

    property alias actionItems: actionRow.data
    // Page-specific marks under the artist, in the title's column, wrapping
    // as the row narrows (Beat Grids & Waveforms: what copying does to the
    // track's grid and its waveform). Shown when there are any.
    property alias detailItems: detailFlow.data
    // Items on the title's line, right after the title (a page's one
    // state badge): the title elides to leave them room.
    property alias titleItems: titleExtra.data
    // Page-specific content under the expanded half's facts, lined up with
    // the title like they are. Only shown while expanded.
    property alias expandedItems: expandedExtra.data
    // How far the title sits from the row's left edge: tick box, cover and
    // the gaps after each. What anything lining up with the title needs.
    readonly property real contentInset: (selectBox.visible ? selectBox.width + Theme.rowSpacing : 0)
        + artworkTile.width + Theme.rowSpacing

    readonly property bool hovered: rowHover.hovered

    signal selectionToggled(bool selected)
    signal expandToggled()
    // The play key, pressed on a row that is not the track loaded. The
    // page loads it: the cues it hands the player are the page's to read.
    signal playRequested()

    component DetailLabel: Label {
        textFormat: Text.PlainText
        color: Theme.textMuted
        font.pointSize: Theme.fontTiny
        Layout.alignment: Qt.AlignTop | Qt.AlignLeft
    }
    component DetailValue: Label {
        textFormat: Text.PlainText
        color: Theme.text
        font.pointSize: Theme.fontSmall
        wrapMode: Text.WordWrap
        Layout.fillWidth: true
    }

    width: ListView.view ? ListView.view.width : implicitWidth
    implicitHeight: layout.implicitHeight + 2 * Theme.tightSpacing
    color: rowHover.hovered ? Theme.rowHover
         : (delegate.index % 2 === 0 ? Theme.rowEven : Theme.rowOdd)
    radius: Theme.cornerRadius
    opacity: delegate.markedForRemoval ? 0.55 : 1.0
    // Faded as one picture: the waveform is three layers since #40, which
    // would otherwise each blend with what is behind them.
    layer.enabled: opacity < 1

    // Not rowMouse's own hover: a HoverHandler under the pointer keeps it
    // from the MouseArea below, and the title has one for its tooltip
    // (under org.kde.desktop every Label has one), so the row never
    // shaded with the pointer on its text.
    HoverHandler { id: rowHover }

    MouseArea {
        id: rowMouse
        anchors.fill: parent
        hoverEnabled: true
        // Clicks that land on a control inside the row belong to that
        // control; this only catches the gaps between them.
        onClicked: delegate.expandToggled()
    }

    ColumnLayout {
        id: layout
        anchors.fill: parent
        anchors.margins: Theme.tightSpacing
        // The tick box's left edge is the row's left edge, and the list
        // is already on the page's left line.
        anchors.leftMargin: 0
        // The right-hand end had nothing between the last button and the
        // scrollbar, so every row's action sat hard against it.
        anchors.rightMargin: Theme.rowSpacing
        spacing: Theme.tightSpacing

        RowLayout {
            Layout.fillWidth: true
            spacing: Theme.rowSpacing

            SeabassCheckBox {
                id: selectBox
                objectName: "selectCheckBox"
                visible: delegate.selectable || delegate.reserveSelectionSpace
                opacity: !delegate.selectable ? 0 : delegate.selectionHeld ? 0.4 : 1
                enabled: delegate.selectable
                checked: delegate.selected
                // The selection is the model's to own: the page writes
                // it back and the delegate re-reads it, so a recycled
                // delegate cannot carry one row's tick to the next.
                onToggled: {
                    delegate.selectionToggled(checked);
                    // Back to what the model says. A click sets `checked`
                    // itself, and when the page refuses the change -- a
                    // library another page holds, a row with nothing it
                    // can write -- the model's value never moves, so
                    // nothing re-read it and the box stayed ticked over
                    // nothing staged, out of Select None's reach too.
                    checked = Qt.binding(function() { return delegate.selected; });
                }
                ToolTip.visible: hovered
                ToolTip.delay: 400
                ToolTip.text: delegate.selectTooltip
            }

            // The cover plays the track (PlayableCover, #133), shown while
            // the row is hovered.
            PlayableCover {
                id: artworkTile
                Layout.preferredWidth: Theme.iconSizeNormal
                Layout.preferredHeight: Theme.iconSizeNormal
                color: Theme.groupBackground
                source: delegate.artworkUrl
                asynchronous: true
                playbackController: delegate.playbackController
                playSource: delegate.playSource
                playFilePath: delegate.playFilePath
                trackFilePath: delegate.trackFilePath
                unavailableText: delegate.playUnavailableText
                playText: "Play this track, with its cues marked in the player"
                rowHovered: delegate.hovered
                onPlayRequested: delegate.playRequested()
            }

            ColumnLayout {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                spacing: 0
                RowLayout {
                    objectName: "rowTitleLine"
                    Layout.fillWidth: true
                    spacing: Theme.rowSpacing
                    Label {
                        textFormat: Text.PlainText
                        objectName: "rowTitle"
                        // As wide as its words where something follows it on
                        // the line, eliding first when the line is short.
                        Layout.fillWidth: titleExtra.children.length === 0
                        Layout.maximumWidth: titleExtra.children.length === 0 ? Number.POSITIVE_INFINITY : implicitWidth
                        Layout.minimumWidth: 0
                        text: delegate.title.length > 0 ? delegate.title : delegate.filename
                        color: Theme.text
                        // Explicit, and the line under it is the reason.
                        // Theme.fontSmall has a floor of the system's
                        // smallest readable size, so on a machine whose
                        // default QML font is smaller than that floor an
                        // unsized title came out SMALLER than the artist
                        // beneath it -- the row's own heading set in the
                        // smallest type on it.
                        font.pointSize: Theme.fontNormal
                        elide: Text.ElideRight
                        font.strikeout: delegate.markedForRemoval
                        HoverHandler { id: titleHover }
                        ToolTip.visible: titleHover.hovered && delegate.titleTooltip.length > 0
                        ToolTip.delay: 400
                        ToolTip.text: delegate.titleTooltip
                    }
                    Row {
                        id: titleExtra
                        objectName: "rowTitleItems"
                        Layout.alignment: Qt.AlignVCenter
                        // Never squeezed: the title beside it gives way
                        // (down to nothing) before these lose any width,
                        // so a long label does not run over what follows.
                        Layout.minimumWidth: implicitWidth
                        visible: children.length > 0
                        spacing: Theme.tightSpacing
                    }
                    Item {
                        Layout.fillWidth: true
                        visible: titleExtra.children.length > 0
                    }
                }
                Label {
                    textFormat: Text.PlainText
                    Layout.fillWidth: true
                    text: delegate.artist.length > 0 ? delegate.artist : delegate.relativePath
                    color: Theme.textMuted
                    font.pointSize: Theme.fontSmall
                    elide: Text.ElideRight
                    font.strikeout: delegate.markedForRemoval
                }
                Flow {
                    id: detailFlow
                    objectName: "rowDetailItems"
                    Layout.fillWidth: true
                    Layout.topMargin: visible ? 2 : 0
                    visible: children.length > 0
                    spacing: Theme.tightSpacing
                }
                Label {
                    textFormat: Text.PlainText
                    objectName: "rowNote"
                    Layout.fillWidth: true
                    visible: delegate.note.length > 0 || delegate.noteOnOneLine
                    // A space on a row without one, so the kept line is a
                    // line of text tall.
                    text: delegate.note.length > 0 ? delegate.note : " "
                    color: delegate.noteColor
                    font.pointSize: Theme.fontSmall
                    wrapMode: Text.Wrap
                    maximumLineCount: delegate.noteOnOneLine ? 1 : 2
                    HoverHandler { id: noteHover }
                    ToolTip.visible: noteHover.hovered && truncated
                    ToolTip.delay: 400
                    ToolTip.text: delegate.note
                    elide: Text.ElideRight
                }
                ChangedSinceChosenNote {
                    Layout.fillWidth: true
                    visible: delegate.changedSinceChosen
                }
            }

            Label {
                textFormat: Text.PlainText
                visible: delegate.durationText.length > 0
                text: delegate.durationText
                color: Theme.textMuted
                font.pointSize: Theme.fontSmall
            }

            StarRating {
                objectName: "rowRating"
                // Five stars on every row, grey on an unrated one.
                value: Math.max(0, delegate.rating)
                editable: false
                // StarRating only tracks hover while it is editable, and
                // this one is not, so the hover comes from a handler of
                // its own.
                ToolTip.visible: ratingHover.hovered
                ToolTip.delay: 400
                ToolTip.text: delegate.rating < 0 ? "Not rated"
                    : delegate.rating === 0 ? "Rated zero stars"
                    : "Rated " + delegate.rating + (delegate.rating === 1 ? " star" : " stars")
                HoverHandler { id: ratingHover }
            }

            StatusBadge {
                objectName: "cueBadge"
                visible: delegate.cueBadgeShown
                label: delegate.cueBadgeLabel
                badgeColor: delegate.cueBadgeColor
                // Where the cue list lives now. It used to be visible
                // only in the expanded half, which meant opening a row
                // to answer "which cues?" about the number already on
                // screen.
                tooltipText: delegate.cueBadgeTooltip
            }

            Label {
                textFormat: Text.PlainText
                objectName: "commentMarker"
                visible: delegate.comment.length > 0
                text: "comment"
                color: Theme.textMuted
                font.pointSize: Theme.fontSmall
                // A Label is a Text and has no `hovered`, so the hover
                // comes from a handler.
                ToolTip.visible: commentHover.hovered
                ToolTip.delay: 400
                ToolTip.text: delegate.comment
                HoverHandler { id: commentHover }
            }

            RowLayout {
                id: actionRow
                spacing: Theme.tightSpacing
            }
        }

        Label {
            textFormat: Text.PlainText
            objectName: "choiceNote"
            Layout.fillWidth: true
            Layout.leftMargin: delegate.contentInset
            visible: delegate.rowNote.length > 0
            text: delegate.rowNote
            color: Theme.textMuted
            font.pointSize: Theme.fontSmall
            wrapMode: Text.WordWrap
        }

        // ---- the expanded half -------------------------------------
        Loader {
            id: waveformLoader
            objectName: "waveformLoader"
            Layout.fillWidth: true
            Layout.leftMargin: delegate.contentInset
            Layout.preferredHeight: active ? Theme.scaled(44) : 0
            visible: active
            active: delegate.expanded && delegate.showWaveform
            sourceComponent: WaveformView {
                // A list row's waveform: the lines only, no lane.
                gridStyle: "lines"
                objectName: "rowWaveform"
                waveformData: delegate.waveformData
                look: delegate.waveformLook
                cueData: delegate.waveformCues
                trackDurationMs: delegate.waveformDurationMs
                // A metadata row often has no length; its cues are what
                // the row is for, so they are placed all the same.
                placeCuesWithoutLength: true
                missingText: delegate.waveformMissingText
            }
        }

        //
        // A two-column grid rather than a stack of prefixed sentences.
        // "Comment: ..." and "Playlists: ..." read as prose when what
        // they are is a short list of labelled facts, and the labels
        // could not line up because each one was baked into its string.
        GridLayout {
            objectName: "expandedDetail"
            Layout.fillWidth: true
            // Lines the detail up under the title rather than under the
            // tick box, measured off the controls themselves so it stays
            // right at any font size.
            Layout.leftMargin: delegate.contentInset
            Layout.bottomMargin: Theme.tightSpacing
            visible: delegate.expanded
            columns: 2
            columnSpacing: Theme.rowSpacing
            rowSpacing: 2

            DetailLabel { visible: delegate.detailNote.length > 0; text: "" }
            DetailValue {
                visible: delegate.detailNote.length > 0
                text: delegate.detailNote
                color: Theme.textMuted
            }

            // First of the facts: it is the reason the row is on the
            // page at all, and on a stick whose tracks carry no cues it
            // is the only answer to what a backup of it would hold.
            DetailLabel { visible: delegate.storesSummary.length > 0; text: "Backing up stores" }
            DetailValue {
                objectName: "storesSummaryValue"
                visible: delegate.storesSummary.length > 0
                text: delegate.storesSummary
                wrapMode: Text.WordWrap
            }

            DetailLabel { visible: delegate.relativePath.length > 0; text: "File" }
            DetailValue {
                visible: delegate.relativePath.length > 0
                text: delegate.relativePath
                color: Theme.textMuted
                elide: Text.ElideMiddle
                wrapMode: Text.NoWrap
            }

            DetailLabel { visible: delegate.comment.length > 0; text: "Comment" }
            DetailValue { visible: delegate.comment.length > 0; text: delegate.comment }

            DetailLabel { visible: delegate.cueTooltip.length > 0; text: "Cues" }
            DetailValue {
                visible: delegate.cueTooltip.length > 0
                text: delegate.cueTooltip
                color: Theme.textMuted
            }

            DetailLabel { visible: delegate.playlistNames.length > 0; text: "Playlists" }
            DetailValue {
                visible: delegate.playlistNames.length > 0
                text: delegate.playlistNames
                color: Theme.textMuted
            }

            // Last, because it is the least of them: where a copy was
            // last seen matters once you have already decided this is
            // the track you were looking for.
            DetailLabel { visible: delegate.storedFrom.length > 0; text: "Backed up from" }
            DetailValue {
                visible: delegate.storedFrom.length > 0
                text: delegate.storedFrom + (delegate.storedAt.length > 0 ? " on " + delegate.storedAt : "")
                color: Theme.textMuted
            }
        }

        ColumnLayout {
            id: expandedExtra
            objectName: "expandedExtra"
            Layout.fillWidth: true
            Layout.leftMargin: delegate.contentInset
            Layout.bottomMargin: Theme.tightSpacing
            visible: delegate.expanded && children.length > 0
            spacing: Theme.tightSpacing
        }
    }
}
