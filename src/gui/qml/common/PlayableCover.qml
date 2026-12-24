// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// A track row's cover with its play key (#133): every row that shows a
// cover plays its track from it, the same way. The key shows while the
// pointer is on the cover, or anywhere on the row where the row says so
// (rowHovered), and while the row is the track loaded, as a pause key
// then. A track that cannot be played from here gets the key disabled,
// and the cover says why (unavailableText).
//
// The page plays the track (playRequested): what it hands the player,
// cues included, is the page's to read. A press on the track already
// loaded plays or pauses it.
//
// A track whose audio Seabass found damaged when it analysed it wears a
// patch in the cover's corner (damagedRemark), saying so in its tooltip
// as the track's details do. Above the key and anything a page declares
// inside, so it stays in sight, but it takes no press: a press on it is
// the key's (or the page's drag area's), as anywhere on the cover.
//
// A Rectangle, so a page sizes and colours it as it did its own tile;
// anything declared inside lands over the key (Browse's drag area).
Rectangle {
    id: cover

    // The cover image, as ArtworkImage takes it.
    property alias source: art.source
    property alias fallbackSource: art.fallbackSource
    property alias asynchronous: art.asynchronous
    property alias artworkObjectName: art.objectName

    property var playbackController: null
    // Who the track is to the player, {format, libraryPath, sourceId}: what
    // the page hands load(), and how the key knows its track is loaded. No
    // format, no key.
    property var playSource: ({})
    // The audio file, or empty where it cannot be played from here.
    property string playFilePath: ""
    property string unavailableText: ""
    // What the key says over a track not loaded.
    property string playText: "Play this track"
    // The row is hovered, for a row that shows the key from anywhere on
    // it; false shows it only over the cover itself.
    property bool rowHovered: false
    // The audio file the ledger knows the track by: the one played, and
    // where a page cannot play it from here, still the track's own.
    property string trackFilePath: cover.playFilePath
    // What Seabass said of the track's damaged audio (DamagedAudioMarks),
    // or empty: the patch shows only with something said.
    // Asked again whenever the marks' revision moves.
    property string damagedRemark: (DamagedAudioMarks.revision,
        DamagedAudioMarks.remarkFor(cover.playSource.format || "", cover.playSource.libraryPath || "",
                                    cover.trackFilePath))

    // Also while the player shows another library's side of it (#397).
    readonly property bool isCurrentTrack: cover.playbackController !== null
        && cover.playbackController.hasTrack
        && (cover.playSource.format || "").length > 0
        && ((cover.playbackController.currentFormat === cover.playSource.format
             && cover.playbackController.currentSourceId === (cover.playSource.sourceId || "")
             && cover.playbackController.currentLibraryPath === (cover.playSource.libraryPath || ""))
            || ((cover.playSource.sourceId || "").length > 0
                && typeof cover.playbackController.loadedIdIn === "function"
                && cover.playbackController.loadedIdIn(cover.playSource.format, cover.playSource.libraryPath || "")
                    === cover.playSource.sourceId))
    // Its track is the one loaded, and it is playing or about to: the key
    // pauses.
    readonly property bool playingThis: cover.isCurrentTrack
        && (cover.playbackController.playing || cover.playbackController.playWhenExtracted === true)
    readonly property bool coverHovered: coverHover.hovered
    // The pointer is on the patch: its tooltip shows, not the cover's.
    readonly property bool badgeHovered: badge.hovered
    readonly property alias playKey: key
    // A row that routes Tab through its list (a TabListView) sets this:
    // called with 1 for Tab and -1 for Shift+Tab, returns whether the key
    // was taken. Key events do not reach a parent item, so the play key
    // itself has to hand them on.
    property var tabRoute: null
    readonly property alias damagedBadge: badge
    // The key's glyph: Theme's size, in the middle, unless the patch is
    // on: then it keeps to the room above the patch, with a pixel between,
    // moving up as little as it can (on a 40 px cover a little), and
    // smaller only where that room is shorter than the glyph (a cover
    // under about 36 px at a type scale of 1).
    readonly property real patchTop: badge.y + badge.drawnTop
    // Whole pixels, so the glyph is not resampled and never reaches a
    // fraction into the patch.
    readonly property real glyphSize: badge.visible
        ? Math.floor(Math.min(Theme.iconSizeSmall * 0.6, cover.patchTop - 2))
        : Theme.iconSizeSmall * 0.6
    readonly property real glyphCentreY: badge.visible
        ? Math.min(cover.height / 2, cover.patchTop - 1 - cover.glyphSize / 2)
        : cover.height / 2

    // The key, pressed over a track that is not the one loaded.
    signal playRequested()
    // The key's press, as the key does it: pauses or plays the track
    // loaded, asks for any other. For a page whose own area over the cover
    // takes the click (Browse's drag area).
    function press() {
        if (cover.isCurrentTrack) {
            cover.playbackController.togglePlay();
            return;
        }
        cover.playRequested();
    }

    radius: Theme.coverRadius(Math.min(width, height))
    color: Theme.surface

    // A cover the catalog names but the stick does not have draws
    // nothing; the tile behind it shows.
    ArtworkImage {
        id: art
        objectName: "rowArtwork"
        anchors.fill: parent
    }

    // On the cover rather than the key: a disabled key gets no hover, and
    // that is the one that most needs explaining.
    HoverHandler { id: coverHover }
    // And only with something to say: a page may give a disabled key no
    // reason, and an empty bubble is noise.
    ToolTip.visible: coverHover.hovered && !badge.hovered && key.visible && ToolTip.text.length > 0
    ToolTip.delay: 400
    ToolTip.text: cover.isCurrentTrack
        ? (cover.playingThis ? "Pause" : "Play")
        : (key.enabled ? cover.playText : cover.unavailableText)

    ToolButton {
        id: key
        objectName: "rowPlayButton"
        anchors.fill: parent
        Keys.onTabPressed: (event) => event.accepted = cover.tabRoute !== null && cover.tabRoute(1)
        Keys.onBacktabPressed: (event) => event.accepted = cover.tabRoute !== null && cover.tabRoute(-1)
        // Every side, not `padding`: a style that sets a side itself
        // (FluentWinUI3 does) wins over it, and moved this off the line.
        leftPadding: 0
        rightPadding: 0
        topPadding: 0
        bottomPadding: 0
        display: AbstractButton.IconOnly
        text: cover.playingThis ? "Pause" : "Play"
        visible: cover.playbackController !== null && (cover.playSource.format || "").length > 0
            && (cover.rowHovered || coverHover.hovered || cover.isCurrentTrack)
        enabled: cover.isCurrentTrack || cover.playFilePath.length > 0
        contentItem: Item {
            SeabassIcon {
                anchors.horizontalCenter: parent.horizontalCenter
                y: Math.round(cover.glyphCentreY - height / 2)
                iconName: cover.playingThis ? "media-playback-pause" : "media-playback-start"
                size: cover.glyphSize
                color: "white"
                opacity: key.enabled ? 1 : 0.4
            }
        }
        background: Rectangle {
            radius: cover.radius
            color: "black"
            opacity: key.hovered ? 0.55 : 0.4
        }
        onClicked: cover.press()
    }

    // The patch, on the bottom right corner, up to a quarter of its drawn
    // width and height past the edges, as designed, but never more than
    // the row's inset less a pixel, turned corners included: the patch
    // grows with the type (Theme.scaled), the inset does not, and a list
    // that clips (Sync after rekordbox Export) would cut what passed it.
    DamagedAudioBadge {
        id: badge
        objectName: "damagedAudioBadge"
        readonly property real overhangX: Math.min(Math.round(badge.drawnWidth / 4), Theme.tightSpacing - 1)
        readonly property real overhangY: Math.min(Math.round(badge.drawnHeight / 4), Theme.tightSpacing - 1)
        remark: cover.damagedRemark
        z: 2
        // On whole pixels, the overhang rounded down, so the drawing is not
        // resampled and its far edge never passes the inset by a fraction.
        x: Math.floor(cover.width + badge.overhangX - badge.drawnRight)
        y: Math.floor(cover.height + badge.overhangY - badge.drawnBottom)
    }
}
