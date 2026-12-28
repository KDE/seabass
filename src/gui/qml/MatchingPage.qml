// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// The Matching panel (see docs/experimental-features.md for its history):
// finds tracks compatible in key/BPM/
// rating with whichever Browse row was last marked as the anchor (via
// that row's own edit button), scoped to This Playlist -- a filter here
// just like key/rating/BPM, not a separate write-target concept (see
// findCompatibleTracks()'s own doc comment). Each result has Browse's
// row menu (menuRequested), so a match is added to a playlist from here
// the way a Browse row is, or dragged to one. Its PREVIEW badge came off
// on 2026-11-19.
ColumnLayout {
    id: root
    required property var scanController
    required property string keyNotation
    required property string anchorSourceId
    required property string anchorTitle
    required property string anchorArtist
    required property string anchorKey
    required property double anchorBpm
    required property string anchorArtworkPath
    // The anchor row's fallbackArtworkPath, for an Engine row whose own
    // art is not on the stick. Not required: a caller without one leaves
    // it empty and the anchor shows its own art or nothing.
    property string anchorFallbackArtworkPath: ""
    // Every playlist the anchor track already belongs to -- shown as
    // quick picks at the top of the This Playlist combo (see
    // playlistComboModel below).
    required property var anchorPlaylistNames
    // Browse's own current playlist filter ("the playlist we're
    // currently in") -- read-only reference here, only used to seed
    // targetPlaylistIndex below each time a new track becomes the
    // anchor. This Playlist is a genuinely separate selection from
    // Browse's own: picking a different write target here must never
    // change what Browse itself is showing.
    required property int browseSelectedPlaylistIndex
    signal closeRequested()
    // A track of Browse's was dragged onto the panel and dropped: it is
    // to become the Source. Its drag card's roles: sourceId, title, artist,
    // key, bpm, artworkPath, fallbackArtworkPath, playlistNames.
    signal anchorDropped(var track)
    // Opened in a window of its own (the header's "Open as popup", as "Open
    // playlist as popup" does for playlists): ScanPage reparents this very
    // page into MatchingPopupWindow, so the Source, the filters and the
    // results stay the panel's own and in step with Browse.
    signal popupRequested()
    // While the page is in that window: its result rows drag through the
    // window system (seabass/track with the page's token) instead of
    // dragging the card, which lives in the main window.
    property bool inPopup: false
    property string popupDragToken: ""
    // Off in the tests: a row's drag is then only reported, not started.
    property bool popupDragLive: true
    signal popupDragStarted(string payload)
    function popupDragPayloadOf(track) {
        return JSON.stringify({
            token: root.popupDragToken,
            playlist: "matching",
            track: {
                sourceId: track.sourceId, filePath: track.filePath, title: track.title, artist: track.artist,
                durationSeconds: track.durationSeconds, bpm: track.bpm, key: track.key,
                artworkPath: track.artworkPath, fallbackArtworkPath: track.fallbackArtworkPath,
                streamingSource: track.streamingSource, playlistNames: track.playlistNames
            }
        });
    }
    // A candidate's cover was clicked: play it, as a Browse row's cover does.
    signal playRequested(var candidate)
    // A candidate's menu button was clicked: Browse opens its row menu
    // for it there.
    signal menuRequested(var candidate, Item at)
    // Browse's drag card (TrackDragItem): a result is dragged to a
    // playlist as a Browse row is. Null, nothing drags.
    property var trackDrag: null
    // The kick filter, the groove order and the listen pass behind them
    // are Experimental (docs/experimental-features.md): measurable, never
    // tested by ear. Off, the page asks and shows exactly what it did
    // before them.
    property bool experimentalFeaturesEnabled: false
    // ScanController's mixFit (MixFitController); null, none of it shows.
    property var mixFitController: null
    readonly property bool mixFitShown: root.experimentalFeaturesEnabled && root.mixFitController !== null
    // The stick's cache is read when the panel is first shown with
    // Experimental on, not with every scan.
    onMixFitShownChanged: root.activateMixFit()
    onVisibleChanged: root.activateMixFit()
    function activateMixFit() {
        if (root.mixFitShown && root.visible && root.mixFitController.activate !== undefined) {
            root.mixFitController.activate();
        }
    }
    property bool kicksAlike: false
    // "keyAndTempo" (the order the page always had) or "groove".
    property string mixOrder: "keyAndTempo"
    // The order by groove fit is built and tested but not offered: on ten
    // pairs listened to, the mix it called apart was the cleaner one as often
    // as the one it called together (4 and 4, 2 alike), so it does not yet
    // order by anything heard (docs/experimental-features.md). The one switch
    // to offer it once listening shows a winner; tests set it to test it.
    property bool grooveOrderOffered: false
    // The order actually asked for and shown: key and tempo while the groove
    // order is not offered, whatever mixOrder holds.
    readonly property string shownMixOrder: root.grooveOrderOffered ? root.mixOrder : "keyAndTempo"
    spacing: 0

    // This panel's own target playlist -- follows whatever Browse is
    // showing: seeded each time a new track is picked as the anchor, and
    // again each time Browse moves to another playlist while the panel is
    // open (until 2026-10-17 it kept the playlist it was opened from, so
    // the panel and the list behind it showed two different playlists,
    // Sebastian 2026-10-17). The combo can still pick another target
    // meanwhile; it writes to this only, never back to Browse's own
    // selectedPlaylistIndex.
    property int targetPlaylistIndex: 0
    // "Exclude tracks already in [playlist]": the checkbox, and the playlist
    // it names, by name (an index into playlistNames would point at another
    // playlist once one is staged to be made or deleted). Seeded with This
    // Playlist, from Browse's playlist: checked when Browse has a playlist
    // open, and then This Playlist starts at All tracks, since searching a
    // playlist for tracks not in it finds nothing.
    property bool excludeChecked: false
    property string excludePick: ""
    // The playlist the last track was added to, if any (ScanPage hands it over).
    property string lastAddPlaylist: ""
    // The playlist the box names: the pick while it still exists, else the
    // one the playlist edits last used, else the anchor's first playlist,
    // else the first one. Never blank while there is any playlist.
    readonly property string excludeShownName: {
        const names = root.scanController.playlistNames;
        if (names.indexOf(root.excludePick) >= 0) {
            return root.excludePick;
        }
        for (const name of [root.lastAddPlaylist].concat(root.anchorPlaylistNames)) {
            if (names.indexOf(name) >= 0) {
                return name;
            }
        }
        return names.length > 0 ? names[0] : "";
    }
    // Not a playlist that is gone: see onPlaylistNamesChanged below.
    readonly property string excludePlaylistName: root.excludeChecked
        && root.scanController.playlistNames.indexOf(root.excludePick) >= 0 ? root.excludeShownName : ""
    // The playlist picked is deleted or renamed (staged): the exclusion
    // goes with it rather than moving to another playlist.
    Connections {
        target: root.scanController
        function onPlaylistNamesChanged() {
            if (root.excludeChecked && root.excludePick.length > 0
                && root.scanController.playlistNames.indexOf(root.excludePick) < 0) {
                root.excludeChecked = false;
            }
        }
    }
    // The playlist edits staged but not saved ({playlist: [file paths]}): a
    // match added to the excluded playlist leaves the results at once, and
    // a track staged out of it shows again.
    property var pendingAdditions: ({})
    property var pendingRemovals: ({})
    function seedPlaylists() {
        const browse = root.browseSelectedPlaylistIndex;
        // Not before the controller is there: the first seed is Component.onCompleted.
        const browsed = browse > 0 ? (root.scanController?.playlistNames[browse - 1] ?? "") : "";
        root.excludePick = browsed;
        root.excludeChecked = browsed.length > 0;
        root.targetPlaylistIndex = root.excludeChecked ? 0 : Math.max(0, browse);
    }
    // This Playlist picked: searching the playlist that is left out would
    // find nothing, so the exclusion goes.
    function pickTargetPlaylist(canonicalIndex) {
        root.targetPlaylistIndex = canonicalIndex;
        if (canonicalIndex > 0 && root.excludeChecked
            && root.scanController.playlistNames[canonicalIndex - 1] === root.excludePlaylistName) {
            root.excludeChecked = false;
        }
    }
    onAnchorSourceIdChanged: root.seedPlaylists()
    onBrowseSelectedPlaylistIndexChanged: root.seedPlaylists()

    // "" if "All tracks" is the target: there's no real playlist to
    // write into.
    readonly property string targetPlaylistName: root.targetPlaylistIndex === 0
        ? "" : (root.scanController.playlistNames[root.targetPlaylistIndex - 1] ?? "")

    // Additive: any subset of "match"/"relative"/"harmonic"/"energymix"
    // may be active at once (a track matches if its relation to the
    // anchor is any tier in the set), unlike the old single cumulative
    // keyMode this replaced -- see toggleKeyTier()/clearKeyTiers() below
    // and domain::keyRelationMatchesAnyMode(). Empty means no key
    // filtering at all ("All").
    property var selectedKeyTiers: ["match", "relative", "harmonic"]
    property int minRating: 0
    property string resultQuery: ""
    property var candidates: []
    // Driven by hovering a wedge or a legend row in a Camelot Wheel
    // popup opened from any KeyBadge on this panel (the anchor's own, or
    // a candidate row's): wheelHoverCamelot (a specific wedge) and
    // wheelHoverRelationLabel (a legend row -- every candidate at that
    // exact relation tier) both highlight matching rows live while
    // hovering, whichever's active. Purely ephemeral -- the wheel is a
    // visual aid only, it never sets a real filter (see
    // CamelotWheelPopup.qml's own doc comment).
    property string wheelHoverCamelot: ""
    property string wheelHoverRelationLabel: ""

    // BPM Range's steps aren't linear: 1% granularity close in, where it
    // actually matters for beatmatching, widening to 5% jumps further out
    // where the exact number stops mattering, ending in "ignore BPM
    // entirely" -- the same fixed-tolerance/ignore-scale relationship
    // Ignore Key already has, so the two sliders read consistently.
    readonly property var bpmSteps: [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 15, 20, 25, 30, -1]
    property int bpmStepIndex: 4
    readonly property bool bpmIgnored: root.bpmSteps[root.bpmStepIndex] < 0
    // A very large tolerance rather than a separate "ignore" code path
    // through findCompatibleTracks() -- every real BPM falls inside it,
    // so the backend's own BPM filter never excludes anything, without it
    // needing to know about a distinct ignore mode.
    readonly property real bpmTolerancePct: root.bpmIgnored ? 100000 : root.bpmSteps[root.bpmStepIndex]

    // This Playlist's combo model: "All tracks" always first (the
    // obvious, always-present way back to searching the whole library),
    // then the anchor's own current playlists (quick picks -- jump
    // straight back to a playlist you're already looking at this track
    // from), then every playlist in their normal order. Deliberately
    // duplicates a name that appears in both the quick-pick and normal
    // sections rather than deduplicating; canonicalIndex is what
    // actually drives root.targetPlaylistIndex, so two rows sharing one
    // name is harmless.
    readonly property var playlistComboModel: {
        var full = ["All tracks"].concat(root.scanController.playlistNames);
        var items = [{ name: full[0], canonicalIndex: 0, count: root.scanController.totalTrackCount }];
        root.anchorPlaylistNames.forEach(function (name) {
            var canonicalIndex = full.indexOf(name);
            if (canonicalIndex > 0) {
                items.push({ name: name, canonicalIndex: canonicalIndex,
                    count: root.scanController.playlistTrackCounts[name] ?? 0 });
            }
        });
        for (var i = 1; i < full.length; i++) {
            items.push({ name: full[i], canonicalIndex: i, count: root.scanController.playlistTrackCounts[full[i]] ?? 0 });
        }
        return items;
    }

    // Mirrors ScanPage.qml's own formatDuration().
    function formatDuration(seconds) {
        var total = Math.round(seconds);
        var m = Math.floor(total / 60);
        var s = total % 60;
        return m + ":" + (s < 10 ? "0" : "") + s;
    }

    readonly property bool hasAnchor: root.anchorSourceId.length > 0

    // One-decimal BPM, only when there actually is a fraction -- mirrors
    // ScanPage.qml's own formatBpm(); no shared utils module exists to
    // pull this from instead.
    function formatBpm(bpm) {
        if (bpm <= 0) {
            return "-";
        }
        var oneDecimal = bpm.toFixed(1);
        return oneDecimal.endsWith(".0") ? oneDecimal.slice(0, -2) : oneDecimal;
    }

    // Additive toggle for the key-tier row: clicking a tier that isn't
    // active yet adds it to the set (on top of whatever else is already
    // checked); clicking one that's already active instead solos it --
    // exclusively that tier, dropping every other one that was also
    // checked. There's no third click state to remove just one tier from
    // a multi-tier selection; "All" (clearKeyTiers()) is the way back to
    // no filtering at all.
    function toggleKeyTier(tier) {
        root.selectedKeyTiers = root.selectedKeyTiers.indexOf(tier) !== -1
            ? [tier]
            : root.selectedKeyTiers.concat([tier]);
    }

    function clearKeyTiers() {
        root.selectedKeyTiers = [];
    }

    // The one-stop reset for the empty-results state: every filter this
    // panel applies, back to its default, including This Playlist (the
    // exception among them since it's normally set independently of the
    // others -- but "clear everything" should mean everything).
    function clearAllFilters() {
        root.selectedKeyTiers = ["match", "relative", "harmonic"];
        root.minRating = 0;
        root.bpmStepIndex = 4;
        root.resultQuery = "";
        root.seedPlaylists();
        root.targetPlaylistIndex = 0;
        root.kicksAlike = false;
    }

    function formatCount(n) {
        return Number(n).toLocaleString(Qt.locale(), "f", 0);
    }

    // False when this library cannot be listened to at all.
    readonly property bool listenAvailable: root.mixFitController !== null && root.mixFitController.available

    // What the listen button says on hover: why listening is needed, how far
    // it is, what the rest costs; and why the last try failed, if it did.
    function listenTooltip() {
        const fit = root.mixFitController;
        if (fit === null) {
            return "";
        }
        if (!fit.ready) {
            return "Seabass is reading what it has already listened to.";
        }
        const total = fit.measuredCount + fit.unmeasuredCount + fit.noGridCount + fit.unreadableCount;
        const minutes = fit.minutesToListen;
        const cannot = fit.noGridCount + fit.unreadableCount;
        let words = "Seabass needs to \"listen\" to your library first to use this feature. "
            + root.formatCount(fit.measuredCount) + " of " + root.formatCount(total) + " tracks done; "
            + root.formatCount(fit.unmeasuredCount) + " still to do, about " + root.formatCount(minutes)
            + (minutes === 1 ? " minute" : " minutes") + "."
            + (cannot > 0 ? " " + root.formatCount(cannot) + " cannot be listened to." : "")
            + " The stick is busy meanwhile.";
        const problem = fit.problem ?? "";
        if (problem.length > 0) {
            words += " " + problem + (/[.!?]$/.test(problem) ? "" : ".");
        }
        return words;
    }
    readonly property string listenMeanwhileWords: "Playback stops after the current track, and closing the window "
        + "asks whether to cancel listening. With rekordbox or Engine DJ running, a second warning appears; "
        + "it can be ignored while Seabass listens."


    function grooveStepName(step) {
        return ["", "weak", "fair", "strong"][step] ?? "";
    }

    // The tooltip of a row's kick mark: how its kick sits against the
    // anchor's, in words.
    function kickWords(diffMs) {
        const ms = Math.round(Math.abs(diffMs));
        if (ms === 0) {
            return "Its kick lands with the picked track's.";
        }
        return "Its kick lands " + ms + " ms " + (diffMs > 0 ? "later" : "sooner") + " than the picked track's.";
    }

    // Recomputed whenever any filter input -- or the anchor/target
    // playlist -- changes; batched into one string so a single
    // onXChanged handles every trigger instead of six separate ones.
    // Debounced (see refreshDebounce below) rather than calling refresh()
    // directly, so dragging the BPM slider or typing in the result filter
    // doesn't re-run findCompatibleTracks() on every intermediate value.
    readonly property string refreshKeySignature: root.anchorSourceId + "|" + root.selectedKeyTiers.join(",")
        + "|" + root.minRating + "|" + root.bpmTolerancePct + "|" + root.resultQuery + "|" + root.targetPlaylistName
        + "|" + root.excludePlaylistName + "|" + (root.excludePlaylistName.length > 0 ? JSON.stringify(root.pendingAdditions) + JSON.stringify(root.pendingRemovals) : "")
        + (root.mixFitShown
            ? "|" + root.kicksAlike + "|" + root.shownMixOrder + "|" + root.mixFitController.measuresRevision : "")
    onRefreshKeySignatureChanged: {
        // The wheel's hover-fade is only ever meant as an ephemeral cue
        // while actively pointing at the wheel -- clearing it here (not
        // just on mouse-exit) means a filter change never leaves stale
        // rows faded against a hover target from before the list
        // changed underneath it.
        root.wheelHoverCamelot = "";
        root.wheelHoverRelationLabel = "";
        refreshDebounce.restart();
    }
    Component.onCompleted: {
        root.seedPlaylists();
        root.activateMixFit();
        root.refresh();
    }

    Timer {
        id: refreshDebounce
        objectName: "refreshDebounce"
        interval: 200
        onTriggered: root.refresh()
    }

    function refresh() {
        if (!root.hasAnchor) {
            root.candidates = [];
        } else {
            root.candidates = root.scanController.findCompatibleTracks(root.anchorSourceId, root.selectedKeyTiers,
                root.minRating, root.bpmTolerancePct, root.resultQuery, root.targetPlaylistName,
                root.mixFitShown ? { kicksAlike: root.kicksAlike, order: root.shownMixOrder } : {},
                root.excludePlaylistName, root.pendingRemovals);
        }
    }

    // Contains every overflow risk this panel has (long playlist names,
    // three-way segmented labels, candidate rows) -- without this, content
    // that's briefly wider than the panel's own allocated width (dragging
    // the splitter narrow, a small window) painted straight through into
    // Browse or past the window edge instead of staying inside the
    // panel's own margins.
    clip: true

    // Over the whole panel, out of the layout's way: a zero-sized item
    // (the layout gives it no room) whose drop area is as large as the
    // panel and stands over what is in it. Only a track of Browse's drag
    // card (it has an id) is taken; files and text pass by.
    Item {
        Layout.preferredWidth: 0
        Layout.preferredHeight: 0
        z: 1000
        DropArea {
            id: anchorDropArea
            objectName: "anchorDropArea"
            width: root.width
            height: root.height
            keys: ["seabass/track"]
            // A drag that began inside the panel (a result dragged out and
            // back) is not a new Source.
            function beganHere(card) {
                for (let item = card ? card.armedFrom : null; item; item = item.parent) {
                    if (item === root) {
                        return true;
                    }
                }
                return false;
            }
            onEntered: drag => {
                if (!drag.source || drag.source.sourceId === undefined || drag.hasUrls
                        || anchorDropArea.beganHere(drag.source)) {
                    drag.accepted = false;
                }
            }
            onDropped: drop => {
                const card = drop.source;
                if (!card || card.sourceId === undefined || anchorDropArea.beganHere(card)) {
                    drop.accepted = false;
                    return;
                }
                drop.accept(Qt.CopyAction);
                root.anchorDropped({
                    sourceId: card.sourceId, title: card.title, artist: card.artist, key: card.key,
                    bpm: card.bpm, artworkPath: card.artworkPath,
                    fallbackArtworkPath: card.fallbackArtworkPath, playlistNames: card.playlistNames});
            }
        }
    }

    ColumnLayout {
        Layout.fillWidth: true
        Layout.margins: Theme.scaled(14)
        spacing: Theme.scaled(8)

        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            ColumnLayout {
                Layout.fillWidth: true
                spacing: 1
                PageTitle { text: "Matching Tracks"; level: "section" }
                // The track this panel is actually matching against, right
                // under the title where it's immediately visible -- the
                // instructional placeholder only shows before one's picked.
                RowLayout {
                    visible: root.hasAnchor
                    Layout.fillWidth: true
                    spacing: 6
                    Rectangle {
                        Layout.preferredWidth: Theme.iconSizeSmall
                        Layout.preferredHeight: Theme.iconSizeSmall
                        color: Theme.surface
                        radius: Theme.coverRadius(Math.min(width, height))
                        ArtworkImage {
                            objectName: "anchorArtwork"
                            anchors.fill: parent
                            source: root.anchorArtworkPath
                            fallbackSource: root.anchorFallbackArtworkPath
                        }
                    }
                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 1
                        Label {
                            textFormat: Text.PlainText
                            text: root.anchorTitle
                            font.bold: true
                            elide: Text.ElideRight
                            Layout.fillWidth: true
                        }
                        Label {
                            textFormat: Text.PlainText
                            visible: root.anchorArtist.length > 0
                            text: root.anchorArtist
                            color: Theme.textMuted
                            font.pointSize: Theme.fontSmall
                            elide: Text.ElideRight
                            Layout.fillWidth: true
                        }
                    }
                    Label {
                        textFormat: Text.PlainText
                        objectName: "anchorTempo"
                        text: root.formatBpm(root.anchorBpm)
                        font.family: Theme.dataFamily
                        color: Theme.textMuted
                        font.pointSize: Theme.fontSmall
                    }
                    KeyBadge {
                        keyName: root.anchorKey
                        notation: root.keyNotation
                        onKeyHovered: (number, isMinor, hovering) =>
                            root.wheelHoverCamelot = hovering ? (number + (isMinor ? "A" : "B")) : ""
                        onRelationHovered: (relationLabel, hovering) =>
                            root.wheelHoverRelationLabel = hovering ? relationLabel : ""
                    }
                }
                Label {
                    textFormat: Text.PlainText
                    visible: !root.hasAnchor
                    text: "Pick a track in Browse to find tracks that match it in key and tempo."
                    color: Theme.textMuted
                    font.pointSize: Theme.fontSmall
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                }
            }
            RowLayout {
                Layout.alignment: Qt.AlignTop
                spacing: 0
                IconToolButton {
                    objectName: "matchingPopupButton"
                    text: qsTr("Open as popup")
                    iconName: "view-fullscreen"
                    onClicked: root.popupRequested()
                }
                IconToolButton {
                    objectName: "matchingCloseButton"
                    text: "Close"
                    iconName: "window-close"
                    onClicked: root.closeRequested()
                }
            }
        }

        // This Playlist gets its own row rather than competing with the
        // title for width -- a real playlist name plus the title/badge
        // above was exactly what was overflowing past the panel's own
        // edge before.
        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            Label {
                textFormat: Text.PlainText
                text: "This Playlist:"
                color: Theme.textMuted
                font.pointSize: Theme.fontSmall
            }
            ComboBox {
                id: playlistCombo
                objectName: "playlistCombo"
                Layout.fillWidth: true
                Layout.minimumWidth: 70
                model: root.playlistComboModel
                textRole: "name"
                // The combo's own display index (into playlistComboModel,
                // which may list the real selection twice -- once as a
                // quick pick, once in its normal place) rather than
                // root.targetPlaylistIndex directly; picks the first
                // (quick-pick, when there is one) row whose canonicalIndex
                // matches.
                currentIndex: {
                    for (var i = 0; i < root.playlistComboModel.length; i++) {
                        if (root.playlistComboModel[i].canonicalIndex === root.targetPlaylistIndex) {
                            return i;
                        }
                    }
                    return -1;
                }
                delegate: PlaylistRowDelegate {
                    // index isn't redeclared here -- see
                    // PlaylistListView.qml's own delegate for why that
                    // silently breaks rendering.
                    required property var modelData
                    name: modelData.name
                    count: modelData.count
                    // The sidebar's thumbnails, the same per playlist.
                    showsThumbnail: true
                    thumbnailSource: (root.scanController.playlistThumbnails || {})[modelData.canonicalIndex === 0 ? "" : modelData.name] ?? ""
                    isCurrent: modelData.canonicalIndex === root.targetPlaylistIndex
                    // Sets this panel's own target only -- deliberately
                    // never touches Browse's own playlist filter (see
                    // root.targetPlaylistIndex's own doc comment above).
                    onPicked: {
                        root.pickTargetPlaylist(modelData.canonicalIndex);
                        playlistCombo.popup.close();
                    }
                }
                // The default popup doesn't size itself correctly against
                // a custom item delegate (PlaylistRowDelegate is a plain
                // Rectangle, not an ItemDelegate the style already knows
                // how to measure) -- came out oversized with the rows
                // barely visible inside it. Sizing it explicitly, the
                // documented way to customize a ComboBox popup, fixes
                // that: width matches the combo, height matches the real
                // row count up to a cap, with its own scrollbar past that.
                popup: Popup {
                    y: playlistCombo.height
                    width: playlistCombo.width
                    // + topPadding/bottomPadding: without them the popup's
                    // own bounding box comes out `padding`-times-2 short of
                    // what the ListView actually needs, so the last row's
                    // real geometry ends up partly below the popup's OWN
                    // outer bounds -- and a click there reads as "outside
                    // the popup" (closing it) rather than reaching the
                    // row's MouseArea. Same bug, same fix, as
                    // PlaylistPickerCombo.qml's own popup.
                    implicitHeight: Math.min(contentItem.implicitHeight, 320) + topPadding + bottomPadding
                    // Every side named: FluentWinUI3, the Windows style, gives a Popup
                    // 16 on each side itself, which `padding` alone does not reach (#230).
                    padding: 1
                    topPadding: 1
                    bottomPadding: 1
                    leftPadding: 1
                    rightPadding: 1

                    contentItem: ListView {
                        clip: true
                        implicitHeight: contentHeight
                        // Rows of its own, not the combo's delegateModel.
                        // Under org.kde.breeze (Plasma's style) that model
                        // has other ListViews on it besides this one, and Qt
                        // 6.11 hands every view a row any one of them made
                        // (QQuickItemView::createdItem): this list kept rows
                        // it never asked for in its unrequestedItems, never
                        // heard when they were destroyed (the combo makes a
                        // new delegateModel and deletes the old one whenever
                        // playlistComboModel changes; the list leaves the
                        // model while the popup is shut), and its next scroll
                        // called y() on one that was gone. Both Browse
                        // crashes of 2026-10-17 (02:12 and 16:57) were this
                        // list: 320 high, 33 rows, a model it did not own,
                        // a dead row 30 (tst_ScanPageStorm reproduces it).
                        model: playlistCombo.popup.visible ? root.playlistComboModel : null
                        // A custom popup replaces the default wiring that
                        // would otherwise apply ComboBox's own `delegate:`
                        // automatically -- without this, the popup sizes
                        // correctly (real rows, real height) but renders
                        // nothing into any of them.
                        delegate: playlistCombo.delegate
                        currentIndex: playlistCombo.highlightedIndex
                        ScrollBar.vertical: BigScrollBar {}
                    }
                    background: Rectangle {
                        color: Theme.surface
                        border.color: Theme.border
                        radius: Theme.cornerRadius
                    }
                }
                ToolTip.visible: hovered
                ToolTip.text: "Which playlist to search within. Changing it here does not change Browse."
            }
        }

        // Tracks already in a playlist are left out of the matches: the
        // playlist being built wants tracks it does not have yet.
        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            SeabassCheckBox {
                objectName: "excludeCheckBox"
                text: "Exclude tracks already in"
                enabled: root.scanController.playlistNames.length > 0
                checked: root.excludeChecked
                onToggled: {
                    root.excludeChecked = checked;
                    if (checked && root.excludePick === "") {
                        root.excludePick = root.excludeShownName;
                    }
                }
            }
            ComboBox {
                id: excludeCombo
                objectName: "excludeCombo"
                Layout.fillWidth: true
                Layout.minimumWidth: 70
                // This Playlist's rows without "All tracks": a playlist is
                // named by its canonicalIndex into playlistNames.
                model: root.playlistComboModel.filter(item => item.canonicalIndex > 0)
                textRole: "name"
                currentIndex: {
                    for (let i = 0; i < model.length; i++) {
                        if (model[i].name === root.excludeShownName) {
                            return i;
                        }
                    }
                    return -1;
                }
                onActivated: index => {
                    root.excludePick = model[index].name;
                    root.excludeChecked = true;
                    // The playlist searched is not the one left out.
                    if (root.targetPlaylistName === root.excludePick) {
                        root.targetPlaylistIndex = 0;
                    }
                }
                ToolTip.visible: hovered
                ToolTip.text: "Matches already in this playlist are not shown. Changing it here does not change Browse."
            }
        }

        // Additive: any combination of the four real tiers may be active
        // at once, same colors as the Camelot Wheel popup's own legend
        // (see CamelotWheelPopup.qml) but no longer wired to it -- the
        // wheel is a pure visual aid now, this row is the only place that
        // actually sets the filter. Clicking an unchecked tier adds it;
        // clicking an already-checked one solos it (see toggleKeyTier()).
        // All clears every tier, showing every track regardless of key.
        RowLayout {
            Layout.fillWidth: true
            spacing: 0
            Repeater {
                model: [
                    { value: "match", label: "Match", color: Theme.accent, tip: "Only the exact same key" },
                    { value: "relative", label: "Relative", color: Theme.good,
                        tip: "Relative major/minor of the anchor's key" },
                    { value: "harmonic", label: "Harmonic", color: Theme.warnIcon,
                        tip: "One step around the wheel, same mode: the classic harmonic-mixing move" },
                    { value: "energymix", label: "Energy Mix", color: Theme.danger,
                        tip: "One step around the wheel, opposite mode: a bigger energy shift" },
                    { value: "all", label: "All", color: Theme.textMuted,
                        tip: "Show every track regardless of key" },
                ]
                delegate: Button {
                    id: modeButton
                    required property var modelData
                    Layout.fillWidth: true
                    Layout.minimumWidth: 56
                    text: modelData.label
                    checkable: true
                    checked: modelData.value === "all"
                        ? root.selectedKeyTiers.length === 0
                        : root.selectedKeyTiers.indexOf(modelData.value) !== -1
                    ToolTip.visible: hovered
                    ToolTip.text: modelData.tip
                    onClicked: modelData.value === "all"
                        ? root.clearKeyTiers()
                        : root.toggleKeyTier(modelData.value)

                    background: Rectangle {
                        color: modeButton.checked
                            ? Qt.rgba(modeButton.modelData.color.r, modeButton.modelData.color.g,
                                modeButton.modelData.color.b, 0.22)
                            : Theme.groupBackground
                        border.width: modeButton.checked ? 2 : 1
                        border.color: modeButton.checked ? modeButton.modelData.color : Theme.borderSubtle
                    }
                    contentItem: Label {
                        textFormat: Text.PlainText
                        text: modeButton.text
                        color: modeButton.checked ? modeButton.modelData.color : Theme.textMuted
                        font.bold: modeButton.checked
                        horizontalAlignment: Text.AlignHCenter
                        elide: Text.ElideRight
                    }
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            Button {
                Layout.fillWidth: true
                Layout.minimumWidth: 40
                text: "Genre: Ignore"
                enabled: false
                ToolTip.visible: hovered
                ToolTip.text: "Duplicates are not matched by genre"
            }
            Button {
                objectName: "kicksAlikeButton"
                visible: root.mixFitShown
                text: "Kick: Alike"
                checkable: true
                checked: root.kicksAlike
                onClicked: root.kicksAlike = checked
                ToolTip.visible: hovered
                ToolTip.text: "Only tracks whose kick body comes as late after its attack as the picked track's, "
                    + "within a few ms, so the two can be laid over each other. "
                    + "Nothing is filtered when the picked track has no steady kick."
            }
            Item {
                id: listenHolder
                visible: root.mixFitShown && root.listenAvailable && root.mixFitController.unmeasuredCount > 0
                implicitWidth: listenButton.implicitWidth
                implicitHeight: listenButton.implicitHeight
                // Hovered even while the button is disabled, so a tooltip
                // can say why it is.
                HoverHandler { id: listenHover }
                Button {
                    id: listenButton
                    objectName: "listenButton"
                    anchors.fill: parent
                    // Not before the stick's cache is read: what it holds
                    // would be listened to again.
                    enabled: root.mixFitController !== null && root.mixFitController.ready
                        && !root.mixFitController.busy
                    // Only after a pass that started: a refusal at the
                    // start leaves the button as it was.
                    property bool passRan: false
                    readonly property bool failed: passRan && (root.mixFitController?.problem ?? "").length > 0
                    text: listenButton.failed ? "Listen again"
                        : "Listen (" + root.formatCount(root.mixFitController?.minutesToListen ?? 0) + " min)"
                    // The warning is an icon: the label's colour is the
                    // style's, not the palette's, under Plasma.
                    contentItem: RowLayout {
                        spacing: Theme.tightSpacing
                        Item { Layout.fillWidth: true }
                        SeabassIcon {
                            objectName: "listenWarnIcon"
                            visible: listenButton.failed
                            iconName: "dialog-warning"
                            size: Theme.iconSizeSmall * 0.5
                            color: Theme.warnText
                        }
                        Label {
                            textFormat: Text.PlainText
                            text: listenButton.text
                            color: Theme.text
                            elide: Text.ElideRight
                        }
                        Item { Layout.fillWidth: true }
                    }
                    onClicked: {
                        listenButton.passRan = false;
                        // A refusal is told at once, by onProblemChanged:
                        // listen() clears the last problem first.
                        root.mixFitController.listen();
                    }
                    ToolTip.visible: listenHover.hovered
                    ToolTip.text: root.listenTooltip()
                    Connections {
                        target: root.mixFitController
                        function onBusyChanged() {
                            if (root.mixFitController.busy) {
                                listenButton.passRan = true;
                            }
                        }
                        function onProblemChanged() {
                            const problem = root.mixFitController.problem ?? "";
                            if (problem.length === 0) {
                                listenButton.passRan = false;
                            } else {
                                listenButton.ToolTip.show(root.listenTooltip(), 8000);
                            }
                        }
                    }
                }
            }
            Label {
                textFormat: Text.PlainText
                text: "Rating:"
                color: Theme.textMuted
                font.pointSize: Theme.fontSmall
                ToolTip.visible: ratingLabelHover.hovered
                ToolTip.text: "Click to reset to Ignore"
                HoverHandler { id: ratingLabelHover }
                TapHandler { onTapped: root.minRating = 0 }
            }
            StarRating {
                value: root.minRating
                ToolTip.visible: hovered
                ToolTip.text: root.minRating > 0
                    ? "Only showing tracks rated " + root.minRating + "★ or higher; click again to ignore rating"
                    : "Rating: Ignore; click a star to only show tracks rated at least that high"
                onRatingPicked: (rating) => root.minRating = (rating === root.minRating ? 0 : rating)
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 10
            Label { textFormat: Text.PlainText; text: "BPM Range"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
            ColumnLayout {
                Layout.fillWidth: true
                spacing: 2
                Slider {
                    id: bpmSlider
                    Layout.fillWidth: true
                    from: 0
                    to: root.bpmSteps.length - 1
                    stepSize: 1
                    snapMode: Slider.SnapAlways
                    value: root.bpmStepIndex
                    onMoved: root.bpmStepIndex = Math.round(value)
                }
                // Tick marks under the slider's own track, one per step in
                // bpmSteps -- an approximation of the handle's real groove
                // (ignores the small end-padding QQC2's default Slider
                // reserves for the handle radius), close enough to read as
                // "here's where each stop is" without reimplementing the
                // control's own geometry.
                Item {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 4
                    Repeater {
                        model: root.bpmSteps.length
                        delegate: Rectangle {
                            required property int index
                            width: 2
                            height: 4
                            // parent is null for a moment while the page is torn down.
                            x: parent ? Theme.snap((parent.width - width) * index / (root.bpmSteps.length - 1)) : 0
                            color: index === root.bpmStepIndex ? Theme.accent : Theme.borderSubtle
                        }
                    }
                }
            }
            Label {
                textFormat: Text.PlainText
                text: root.bpmIgnored ? "Ignore" : "± " + root.bpmSteps[root.bpmStepIndex] + "%"
                font.family: Theme.dataFamily
                Layout.preferredWidth: 44
                horizontalAlignment: Text.AlignRight
            }
        }

        // Experimental: the groove order (not offered) and why listening is
        // not possible. The kick filter and the listen button are on the
        // Genre row above.
        ColumnLayout {
            objectName: "mixFitSection"
            visible: root.mixFitShown && (root.grooveOrderOffered || !root.listenAvailable)
            Layout.fillWidth: true
            spacing: Theme.scaled(8)

            RowLayout {
                Layout.fillWidth: true
                spacing: Theme.rowSpacing
                visible: root.grooveOrderOffered
                Label {
                    textFormat: Text.PlainText
                    text: "Sort:"
                    color: Theme.textMuted
                    font.pointSize: Theme.fontSmall
                }
                ComboBox {
                    id: mixOrderCombo
                    objectName: "mixOrderCombo"
                    Layout.fillWidth: true
                    Layout.minimumWidth: Theme.scaled(110)
                    model: [
                        { value: "keyAndTempo", label: "Key and tempo" },
                        { value: "groove", label: "Groove" },
                    ]
                    textRole: "label"
                    valueRole: "value"
                    currentIndex: root.mixOrder === "groove" ? 1 : 0
                    onActivated: index => root.mixOrder = mixOrderCombo.model[index].value
                    ToolTip.visible: hovered
                    ToolTip.text: "Groove puts first the tracks whose rhythm fits the picked track's: "
                        + "the same swing, the bass between its kicks"
                }
            }

            Label {
                textFormat: Text.PlainText
                objectName: "listenUnavailable"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                color: Theme.textMuted
                font.pointSize: Theme.fontSmall
                visible: !root.listenAvailable
                text: root.mixFitController?.unavailableReason ?? ""
            }
        }

        TextField {
            Layout.fillWidth: true
            placeholderText: "Filter results by title or artist…"
            enabled: root.hasAnchor
            // Bound both ways (unlike a plain onTextChanged-only field)
            // so clearAllFilters() setting root.resultQuery back to ""
            // actually clears what's shown here too, not just the
            // property backing it.
            text: root.resultQuery
            onTextChanged: root.resultQuery = text
        }
    }

    ListView {
        id: candidatesListView
        objectName: "candidatesList"
        // Two rows of room past the last one: the edit mode's Save button
        // floats over this corner of the page.
        bottomMargin: 80
        // Not draggable when everything already fits.
        interactive: contentHeight > height
        Layout.fillWidth: true
        Layout.fillHeight: true
        clip: true
        model: root.candidates
        ScrollBar.vertical: BigScrollBar {}

        delegate: Rectangle {
            id: candidateDelegate
            required property int index
            required property var modelData
            width: ListView.view.width
            height: 40
            // Hovering a specific wedge highlights that exact key;
            // hovering a legend row highlights every candidate at that
            // exact relation tier instead. Only one is ever active at
            // once in practice (you're hovering one or the other), but
            // either can drive the fade below.
            readonly property bool wheelHoverActive: root.wheelHoverCamelot.length > 0
                || root.wheelHoverRelationLabel.length > 0
            readonly property bool wheelHoverMatch:
                (root.wheelHoverCamelot.length > 0 && candidateDelegate.modelData.camelotLabel === root.wheelHoverCamelot)
                || (root.wheelHoverRelationLabel.length > 0
                    && candidateDelegate.modelData.keyRelation === root.wheelHoverRelationLabel)
            color: candidateDelegate.index % 2 === 0 ? Theme.rowEven : Theme.rowOdd
            // Fade everything that *isn't* the hovered key/relation
            // rather than outlining what is -- a border around every
            // match in a longer list read as visual noise; dimming the
            // rest makes the matches stand out by contrast instead.
            opacity: candidateDelegate.wheelHoverActive && !candidateDelegate.wheelHoverMatch ? 0.35 : 1.0
            Behavior on opacity { NumberAnimation { duration: Theme.shortTransitionDuration } }

            // Behind the row's controls: press and move drags the result
            // to a playlist. The buttons and the cover keep their clicks.
            // In the popup window the drag goes out as a system drag.
            TrackDragArea {
                objectName: "candidateDragArea"
                anchors.fill: parent
                trackDrag: root.trackDrag
                track: candidateDelegate.modelData
                systemDrag: root.inPopup
                systemDragLive: root.popupDragLive
                dragText: root.inPopup ? root.popupDragPayloadOf(candidateDelegate.modelData) : ""
                onSystemDragStarted: payload => root.popupDragStarted(payload)
            }

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 10
                anchors.rightMargin: 10
                spacing: 6

                Rectangle {
                    Layout.preferredWidth: Theme.iconSizeSmall
                    Layout.preferredHeight: Theme.iconSizeSmall
                    color: Theme.surface
                    radius: Theme.coverRadius(Math.min(width, height))
                    ArtworkImage {
                        objectName: "candidateArtwork"
                        anchors.fill: parent
                        source: candidateDelegate.modelData.artworkPath || ""
                        fallbackSource: candidateDelegate.modelData.fallbackArtworkPath || ""
                    }
                    // Play from the cover, as in Browse: a play mark on
                    // hover, and the click plays it. Not for a streaming
                    // track, which has no file here to play.
                    readonly property bool playable: (candidateDelegate.modelData.streamingSource || "").length === 0
                    Rectangle {
                        anchors.fill: parent
                        visible: candidateArtHover.hovered && parent.playable
                        color: "#80000000"
                        // The cover's own corners.
                        radius: parent.radius
                        SeabassIcon {
                            anchors.centerIn: parent
                            iconName: "media-playback-start"
                            size: Theme.iconSizeSmall * 0.6
                            color: "white"
                        }
                    }
                    HoverHandler { id: candidateArtHover }
                    TrackDragArea {
                        objectName: "candidatePlayArea"
                        anchors.fill: parent
                        trackDrag: root.trackDrag
                        track: candidateDelegate.modelData
                        systemDrag: root.inPopup
                        systemDragLive: root.popupDragLive
                        dragText: root.inPopup ? root.popupDragPayloadOf(candidateDelegate.modelData) : ""
                        onSystemDragStarted: payload => root.popupDragStarted(payload)
                        cursorShape: held ? Qt.ClosedHandCursor : parent.playable ? Qt.PointingHandCursor : Qt.ArrowCursor
                        onClicked: {
                            if (parent.playable) {
                                root.playRequested(candidateDelegate.modelData);
                            }
                        }
                    }
                }
                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 1
                    Label {
                        textFormat: Text.PlainText
                        text: candidateDelegate.modelData.title
                        font.bold: true
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                    Label {
                        textFormat: Text.PlainText
                        text: candidateDelegate.modelData.artist
                            + (candidateDelegate.modelData.keyRelation.length > 0
                                ? "  ·  " + candidateDelegate.modelData.keyRelation : "")
                        color: Theme.textMuted
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                }
                // Experimental: how far its kick is from the anchor's, while
                // the kick filter is on.
                Label {
                    textFormat: Text.PlainText
                    objectName: "kickMark"
                    readonly property var diffMs: candidateDelegate.modelData.kickDiffMs
                    visible: root.mixFitShown && root.kicksAlike && diffMs !== undefined && diffMs !== null
                    text: visible ? Math.round(Math.abs(diffMs)) + " ms" : ""
                    font.family: Theme.dataFamily
                    font.pointSize: Theme.fontSmall
                    color: Theme.textMuted
                    ToolTip.visible: kickMarkHover.hovered
                    ToolTip.text: visible ? root.kickWords(diffMs) : ""
                    Accessible.role: Accessible.StaticText
                    Accessible.name: visible ? root.kickWords(diffMs) : ""
                    HoverHandler { id: kickMarkHover }
                }
                // Experimental: the groove fit in three steps, weak, fair,
                // strong, while the list is ordered by it.
                Row {
                    objectName: "grooveMark"
                    readonly property int step: candidateDelegate.modelData.grooveStep ?? 0
                    readonly property string words: "Groove fit: " + root.grooveStepName(step) + ". "
                        + (candidateDelegate.modelData.grooveWords ?? "")
                    visible: root.mixFitShown && root.shownMixOrder === "groove" && step > 0
                    spacing: Theme.chartSliceGap
                    Repeater {
                        model: 3
                        delegate: Rectangle {
                            required property int index
                            width: Theme.scaled(4)
                            height: Theme.scaled(6 + 3 * index)
                            anchors.bottom: parent?.bottom
                            radius: 1
                            color: index < candidateDelegate.modelData.grooveStep ? Theme.accent : Theme.borderSubtle
                        }
                    }
                    ToolTip.visible: grooveMarkHover.hovered
                    ToolTip.text: words
                    Accessible.role: Accessible.StaticText
                    // Hidden, nothing of the groove is read out either.
                    Accessible.name: visible ? words : ""
                    HoverHandler { id: grooveMarkHover }
                }
                // No groove score, and why (too little above the kick and
                // bass to compare): said in place of the mark.
                Label {
                    textFormat: Text.PlainText
                    objectName: "grooveNoneMark"
                    readonly property string words: candidateDelegate.modelData.grooveWords ?? ""
                    visible: root.mixFitShown && root.shownMixOrder === "groove"
                        && (candidateDelegate.modelData.grooveStep ?? 0) === 0 && words.length > 0
                    text: "No groove"
                    color: Theme.textMuted
                    font.pointSize: Theme.fontSmall
                    ToolTip.visible: grooveNoneHover.hovered
                    ToolTip.text: words
                    Accessible.role: Accessible.StaticText
                    Accessible.name: visible ? "No groove fit. " + words : ""
                    HoverHandler { id: grooveNoneHover }
                }
                Label {
                    textFormat: Text.PlainText
                    objectName: "candidateTempo"
                    text: root.formatBpm(candidateDelegate.modelData.bpm)
                    font.family: Theme.dataFamily
                    color: Theme.textMuted
                }
                KeyBadge {
                    keyName: candidateDelegate.modelData.key
                    notation: root.keyNotation
                    additionalText: candidateDelegate.modelData.keyRelation
                    onKeyHovered: (number, isMinor, hovering) =>
                        root.wheelHoverCamelot = hovering ? (number + (isMinor ? "A" : "B")) : ""
                    onRelationHovered: (relationLabel, hovering) =>
                        root.wheelHoverRelationLabel = hovering ? relationLabel : ""
                }
                IconToolButton {
                    objectName: "candidateInfoButton"
                    text: "About this match"
                    iconName: "help-about"
                    Layout.preferredWidth: Theme.iconSizeSmall
                    ToolTip.visible: hovered
                    ToolTip.text: "About this match"
                    onClicked: candidateInfoPopup.showFor(candidateDelegate.modelData)
                }
                // The same menu a Browse row has: merge, find matching
                // tracks, add to a playlist.
                IconToolButton {
                    id: candidateMenuButton
                    objectName: "candidateMenuButton"
                    text: "Track actions"
                    iconName: "application-menu"
                    Layout.preferredWidth: Theme.iconSizeSmall
                    ToolTip.visible: hovered
                    ToolTip.text: "Track actions"
                    onClicked: root.menuRequested(candidateDelegate.modelData, candidateMenuButton)
                }
            }
        }

        EmptyState {
            visible: root.hasAnchor && candidatesListView.count === 0
            iconName: "edit-find"
            text: "No matching tracks."
            detail: "Try a looser key range, widen the BPM range, or pick All as This Playlist to search the "
                + "whole library."
            actionText: "Clear All Filters"
            onActionTriggered: root.clearAllFilters()
        }
    }

    // Lightweight track-details popup for a candidate row's (i) button --
    // for now at least, just the fields findCompatibleTracks() already
    // returns (no waveform/cue editing the way Browse's own trackInfoPopup
    // has, since that's about editing cues on a track you're about to
    // play, not one you're just considering adding).
    PanelPopup {
        id: candidateInfoPopup
        objectName: "candidateInfoPopup"
        modal: true
        focus: true
        // Centred on the window, like every dialog.
        parent: Overlay.overlay
        x: parent ? Theme.snap((parent.width - width) / 2) : 0
        y: parent ? Theme.snap((parent.height - height) / 2) : 0
        width: 340

        property string infoTitle: ""
        property string infoArtist: ""
        property string infoArtworkPath: ""
        property string infoFallbackArtworkPath: ""
        property string infoKey: ""
        property double infoBpm: 0
        property int infoRating: -1
        property double infoDurationSeconds: 0
        property var infoPlaylistNames: []
        property string infoKeyRelation: ""

        function showFor(candidate) {
            candidateInfoPopup.infoTitle = candidate.title;
            candidateInfoPopup.infoArtist = candidate.artist;
            candidateInfoPopup.infoArtworkPath = candidate.artworkPath;
            candidateInfoPopup.infoFallbackArtworkPath = candidate.fallbackArtworkPath || "";
            candidateInfoPopup.infoKey = candidate.key;
            candidateInfoPopup.infoKeyRelation = candidate.keyRelation;
            candidateInfoPopup.infoBpm = candidate.bpm;
            candidateInfoPopup.infoRating = candidate.rating;
            candidateInfoPopup.infoDurationSeconds = candidate.durationSeconds;
            candidateInfoPopup.infoPlaylistNames = candidate.playlistNames;
            candidateInfoPopup.open();
        }

        ColumnLayout {
            width: parent.width
            spacing: 10

            RowLayout {
                Layout.fillWidth: true
                spacing: 10
                Rectangle {
                    Layout.preferredWidth: Theme.iconSizeLarge
                    Layout.preferredHeight: Theme.iconSizeLarge
                    color: Theme.surface
                    radius: Theme.coverRadius(Math.min(width, height))
                    ArtworkImage {
                        anchors.fill: parent
                        source: candidateInfoPopup.infoArtworkPath
                        fallbackSource: candidateInfoPopup.infoFallbackArtworkPath
                    }
                }
                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 2
                    Label {
                        textFormat: Text.PlainText
                        text: candidateInfoPopup.infoTitle
                        font.bold: true
                        font.pointSize: Theme.fontMedium
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                    Label {
                        textFormat: Text.PlainText
                        text: candidateInfoPopup.infoArtist
                        color: Theme.textMuted
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                    RowLayout {
                        spacing: 8
                        KeyBadge {
                            keyName: candidateInfoPopup.infoKey
                            notation: root.keyNotation
                            additionalText: candidateInfoPopup.infoKeyRelation
                        }
                        Label {
                            textFormat: Text.PlainText
                            objectName: "candidateInfoTempo"
                            text: root.formatBpm(candidateInfoPopup.infoBpm) + (candidateInfoPopup.infoBpm > 0 ? " BPM" : "")
                            font.family: Theme.dataFamily
                            color: Theme.textMuted
                        }
                        Label {
                            textFormat: Text.PlainText
                            visible: candidateInfoPopup.infoKeyRelation.length > 0
                            objectName: "candidateInfoRelation"
                            text: "· " + candidateInfoPopup.infoKeyRelation
                            color: Theme.textMuted
                        }
                    }
                }
            }

            RowLayout {
                spacing: 8
                Label { textFormat: Text.PlainText; text: "Rating:"; color: Theme.textMuted }
                StarRating {
                    value: candidateInfoPopup.infoRating > 0 ? candidateInfoPopup.infoRating : 0
                    editable: false
                }
            }
            Label {
                textFormat: Text.PlainText
                text: "Duration: " + root.formatDuration(candidateInfoPopup.infoDurationSeconds)
                color: Theme.textMuted
            }

            Label {
                textFormat: Text.PlainText
                text: "Playlists"
                font.bold: true
                color: Theme.textMuted
                font.pointSize: Theme.fontSmall
            }
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                text: candidateInfoPopup.infoPlaylistNames.length > 0
                    ? candidateInfoPopup.infoPlaylistNames.join("\n") : "Not in any playlist"
            }

            Button {
                text: "Close"
                Layout.alignment: Qt.AlignRight
                onClicked: candidateInfoPopup.close()
            }
        }
    }

    // The listen pass takes the stick like any stick operation: the shared
    // progress panel shows it for as long as it runs, Cancel ending it after
    // the tracks in hand. In a modal popup over the whole window, so no key
    // (Ctrl+S included) and no click reaches the page meanwhile, and neither
    // Escape nor a click outside closes it.
    Popup {
        id: listenPopup
        objectName: "listenPopup"
        parent: Overlay.overlay
        x: 0
        y: 0
        width: parent ? parent.width : 0
        height: parent ? parent.height : 0
        padding: 0
        modal: true
        dim: false
        focus: true
        closePolicy: Popup.NoAutoClose
        visible: root.mixFitController !== null && root.mixFitController.busy === true
        background: null
        // What had the focus before the panel took it gets it back, so a
        // field being typed in goes on taking keys.
        property Item focusBefore: null
        onAboutToShow: listenPopup.focusBefore = root.Window.activeFocusItem
        onClosed: {
            if (listenPopup.focusBefore !== null) {
                listenPopup.focusBefore.forceActiveFocus();
                listenPopup.focusBefore = null;
            }
        }
        contentItem: BusyOverlay {
            objectName: "listenOverlay"
            busy: listenPopup.visible
            label: root.mixFitController?.stopping ? "Stopping after the tracks in hand" : "Listening to the tracks"
            phases: ["reading", "listening"]
            phase: root.mixFitController?.readingGrids ? "reading" : "listening"
            phaseLabel: function(id) { return id === "reading" ? "Reading beat grids" : "Listening"; }
            determinatePhases: ["listening"]
            current: root.mixFitController?.progressDone ?? 0
            total: root.mixFitController?.progressTotal ?? 0
            unitName: "tracks"
            currentItem: root.mixFitController?.currentTrack ?? ""
            cancellable: true
            cancelEnabled: root.mixFitController !== null && !root.mixFitController.stopping
            onCancelRequested: root.mixFitController.cancel()
            note: "The stick is taken while Seabass listens: no other stick task can run meanwhile. "
                + root.listenMeanwhileWords
        }
    }
}
