// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui
import "common/SaveSummary.js" as SaveSummary

// Sync Cue Points: every track whose copies in the stick's catalogs carry
// different cues, and the one decision each needs.
//
// Laid out like Clean Up, top to bottom: what this does, what is in scope,
// the controls that act on the list, then the list. The header holds only
// the breadcrumb -- the playlist, search and selection controls used to sit
// beside it, as far from the list they act on as the window allowed, and
// ran off the edge of any narrower one.
//
// One list, two sections (see SyncPlanListModel): tracks waiting for a
// decision, then tracks ready to sync. Both are the same row, the shared
// MetadataTrackDelegate, and expand into the same panel: the two copies'
// waveforms side by side at equal width, one under the other on a narrow
// window. They used to be two designs -- amber cards with frames sized to
// whatever text sat next to them, and text rows whose expanded group hung
// off a 160px label column -- so picking a side moved a track from one look
// to the other.
Page {
    id: root
    required property string stickLabel
    // The page this was opened from when that is not Home (Library Statistics), for
    // the breadcrumb. From Home it is empty and the stick is all there is
    // between the house and this page.
    property string hubLabel: ""
    required property string rekordboxPath
    required property string enginePath
    required property var appSettingsController
    required property var playbackController

    // "" scopes analyze() to the whole library (every catalog present),
    // same empty-means-all convention every other picker in this app uses.
    property string selectedPlaylistName: ""
    // Select All was pressed for this list: the questions it leaves are said.
    property bool allSelected: false

    // From a decision whose side carries a 0:00 memory cue: Clean Up Stray
    // Cues is where that gets fixed. Main.qml pushes the page; this one
    // only asks, through the same leave guard Back uses, because changes
    // staged here hold the library's edit session.
    signal junkCueCleanupRequested(string stickLabel, string rekordboxPath, string enginePath)

    // From the inline note over the list: tracks whose plan writes Engine's
    // cue over a 0:00 cue on rekordbox are export noise that Cues at 0:00
    // (Library Health) can clean off. Main.qml pushes that page; this one
    // only asks, through the same leave guard.
    signal cuesAtZeroRequested(string stickLabel, string rekordboxPath, string enginePath)

    // Wide enough for the row's catalog and cue columns beside the title,
    // and for a decision's two waveforms beside each other. Below it both
    // fold: the columns move into the artist line and the waveforms stack.
    readonly property bool wide: width >= 980

    SyncController {
        id: syncController
        objectName: "syncController"
    }

    // Every change staged is this page's own (#371): its Save, pressed
    // once every question is answered, runs in the background on the bar
    // at the foot of the window, and the page may be left meanwhile.
    // Anything another page staged keeps the modal save; so do Undo Last
    // Save and the Save in the unsaved-changes dialog.
    readonly property bool ownBatchStaged: editHost.session !== null && editHost.session !== undefined
        && editHost.session.pendingCount > 0 && editHost.session.editorOwner === editHost.feature

    // Edit mode for this library: session, floating Save, leave guard.
    EditSessionHost {
        id: editHost
        savesInBackground: root.ownBatchStaged
        backgroundTag: root.ownBatchStaged ? "sync" : ""
        // A save that landed whole is said with the toast below and the
        // list is read again from the stick, so it opens no summary.
        // Anything short of whole still gets the dialog.
        quietCleanSaves: true
        feature: "sync"
        anchors.fill: parent
        libraryId: typeof EditSessionRegistry !== "undefined"
            ? EditSessionRegistry.libraryIdForPath(root.rekordboxPath.length > 0 ? root.rekordboxPath : root.enginePath) : ""
        stickLabel: root.stickLabel
        rekordboxPath: root.rekordboxPath
        enginePath: root.enginePath
    }

    // A save that landed whole is said on the window's card (#546), in the
    // page's own words ("12 cues synced"), and the catalogs are read again
    // so the list shows what is left to sync.
    Connections {
        target: editHost.session
        ignoreUnknownSignals: true
        function onSaveFinished(summary) {
            // The page may be gone by the time this runs: a save finishing
            // as the user leaves (the storm walks off mid-save), and root
            // is null then.
            Qt.callLater(() => { if (root) { root.afterSave(summary); } });
        }
    }
    // A save short of whole gets the summary dialog and no toast. The log
    // line is for a trace, which has no dialog in it: it says which part of
    // the summary kept the toast away (#93).
    LoggingCategory {
        id: syncLog
        name: "seabass.gui.sync"
    }
    // Whose save this summary is: this page's own, when it staged the
    // changes the save wrote (the summary's owner is the staged changes'
    // page, and this page's is "sync"), or an undo, which says what every
    // page says. The session is one per library and every page open on it
    // hears saveFinished, so a clean save made on the page a link here
    // opened (Cues at 0:00, Clean Up Stray Cues) must not be said on this
    // page -- it marked nothing imported here.
    function ownSave(summary) {
        return SaveSummary.isUndo(summary) || summary.owner === editHost.feature;
    }
    function afterSave(summary) {
        // A save that wrote or skipped anything is read again: a skipped
        // row left the list with its change, and only the stick can say
        // whether it is still to do. Counts never drop for work not done.
        if (!summary || !(summary.written > 0 || summary.skipped > 0)) {
            return;
        }
        const whole = !(summary.error && summary.error.length > 0)
            && !(summary.warning && summary.warning.length > 0) && summary.cancelled !== true
            && !(summary.skipped > 0) && summary.written === summary.total;
        if (!whole) {
            console.info(syncLog, "Sync Cue Points: no toast, the save was not whole: " + JSON.stringify(summary));
        }
        // A save with notes (what copying rekordbox's analysis did) opens the
        // summary dialog instead, which says them (EditSessionHost). The toast
        // (and its screen-reader announcement) is only for a save this page
        // made itself; another page's save still reads the list again below.
        // A save in the background is said on the bar (#371), once.
        const onTheBar = (summary.backgroundTag || "").length > 0;
        if (whole && summary.written > 0 && editHost.landsQuietly(summary) && ownSave(summary) && !onTheBar) {
            // An Undo Last Save comes through here too, and it synced no
            // cues: in this page's words it read "Marked as already
            // imported". It says what every page says after an undo.
            if (SaveSummary.isUndo(summary)) {
                WindowToast.say(root, SaveSummary.undoneText());
            } else {
                WindowToast.say(root, syncController.syncedCueCount > 0
                                ? root.plural(syncController.syncedCueCount, "cue") + " synced"
                                : "Marked as already imported", {savedTo: root.rekordboxPath.length > 0 ? root.rekordboxPath : root.enginePath});
            }
        }
        root.analyzeInScope();
    }

    // "All tracks" first (no meaningful single count across up to three
    // independent catalogs, so left blank rather than showing a
    // misleading sum), then the union of playlist names across whichever
    // catalogs are present -- built from syncController's own unfiltered
    // scan, so this list doesn't shrink once a playlist is selected.
    readonly property var playlistPickerModel: [{name: "All tracks", count: ""}].concat(
        syncController.playlistNames.map((n) => ({name: n, count: syncController.playlistTrackCounts[n] ?? 0})))

    readonly property bool searching: toolbar.searchText.length > 0

    function formatLabel(format) { return FormatLabels.label(format); }
    function pathForFormat(format) {
        return format === "engine" ? root.enginePath : root.rekordboxPath;
    }
    function analyzeInScope() {
        root.allSelected = false;
        syncController.analyze(root.rekordboxPath, root.enginePath, root.selectedPlaylistName);
    }
    function plural(n, word) {
        return n + " " + word + (n === 1 ? "" : "s");
    }
    function describeCues(cues) {
        var hot = 0;
        var memory = 0;
        for (var i = 0; i < cues.length; i++) {
            if (cues[i].kind === "hot") {
                hot++;
            } else {
                memory++;
            }
        }
        var parts = [];
        if (hot > 0) {
            parts.push(hot + " hot");
        }
        if (memory > 0) {
            parts.push(memory + " memory");
        }
        return parts.length > 0 ? parts.join(" · ") : "no cues";
    }
    function formatDuration(ms) {
        if (!(ms > 0)) {
            return "";
        }
        var totalSeconds = Math.round(ms / 1000);
        var m = Math.floor(totalSeconds / 60);
        var s = totalSeconds % 60;
        return m + ":" + (s < 10 ? "0" : "") + s;
    }

    // What each side's header says next to its catalog. A decision's two
    // sides are just their cues; a ready track's target also says what the
    // write does to it, counted the way the row counts it.
    function sideCueText(row, side) {
        var text = root.describeCues(row.tracks[side].cues);
        if (row.needsDecision || side === 0) {
            return text;
        }
        var change = row.cueChange;
        var gained = change.gainedHot + change.gainedMemory;
        var dropped = change.droppedHot + change.droppedMemory;
        if (gained > 0) {
            text += " · gains " + gained;
        }
        if (dropped > 0) {
            text += " · loses " + dropped;
        }
        return text;
    }

    // The sentence under a row's waveforms: what ticking or picking does,
    // in the numbers the row already showed.
    // A question's reason, then what picking does, as two paragraphs.
    function reasonThen(reason, rest) {
        if (reason.length === 0) {
            return rest;
        }
        return reason + (reason.endsWith(".") || reason.endsWith("?") ? "" : ".") + "\n\n" + rest;
    }

    function panelSentence(row) {
        if (row.needsDecision) {
            // #516: held out, nothing to pick; the reason says what to do.
            if (row.offers[0] !== true && row.offers[1] !== true && row.keepBothLabel.length === 0) {
                return root.reasonThen(row.reason, "Nothing is written for this track.");
            }
            // #516: Engine's loop and a loop on another pad; the reason in
            // full (the row's line may be cut), and what each way out does.
            if (row.keepBothLabel.length > 0) {
                const own = row.tracks.find(t => t.side !== "engine");
                const other = root.formatLabel(own ? own.side : "rekordbox");
                const both = row.keepBothLabel === "Keep Both"
                    ? "Keep Both gives Engine DJ the loop on " + other + "'s pad as well, and the next Sync puts "
                        + "Engine DJ's own loop on a free pad in " + other + ". "
                    : row.keepBothLabel + " gives Engine DJ the loop on " + other + "'s pad as well, and Engine DJ's "
                        + "own loop stays off " + other + ". ";
                // Only the buttons the row offers: one taken away is said
                // in the reason (round 4 of the review, N4).
                const offered = row.optionLabels.filter((l, i) => l.length > 0 && row.offers[i] === true);
                const engineLabel = offered.find(l => l.startsWith("Replace Engine")) || "";
                const ownLabel = offered.find(l => !l.startsWith("Replace Engine")) || "";
                const replaces = [];
                if (engineLabel.length > 0) {
                    replaces.push(engineLabel + " gives Engine DJ's loop the place of the loop in " + other);
                }
                if (ownLabel.length > 0) {
                    replaces.push(ownLabel + " gives the loop in " + other + " the place of Engine DJ's");
                }
                return root.reasonThen(row.reason, (replaces.length > 0 ? replaces.join("; ") + ". " : "") + both
                    + "Nothing is written until Save.");
            }
            // The reason in full first, as above: the row's line may be cut.
            // One side's cues taken away: the reason says why, and only the
            // side still offered is written (round 4 of the review, N4).
            const offered = [0, 1].filter(i => row.offers[i] === true);
            if (row.samePair && offered.length === 1 && row.tracks[offered[0]]) {
                return root.reasonThen(row.reason, root.formatLabel(row.tracks[offered[0]].side) + "'s cues go "
                    + "onto the other copy, replacing its own. Nothing is written until Save.");
            }
            if (row.samePair) {
                return root.reasonThen(row.reason, "Whichever side you pick goes onto the other copy, replacing "
                    + "its cues. Nothing is written until Save.");
            }
            return root.reasonThen(row.reason, root.formatLabel(row.targetFormat) + " needs cues, but "
                + root.formatLabel(row.tracks[0].side) + " and " + root.formatLabel(row.tracks[1].side)
                + " disagree. The side you pick goes onto " + root.formatLabel(row.targetFormat)
                + ". Nothing is written until Save.");
        }
        if (row.analysisOnly) {
            return "The cues are already in step. " + row.analysis + ". " + root.whatSaveDoes(row);
        }
        var change = row.cueChange;
        var source = root.formatLabel(row.sourceFormat);
        var target = root.formatLabel(row.targetFormat);
        var gained = [];
        if (change.gainedHot > 0) {
            gained.push(root.plural(change.gainedHot, "hot cue"));
        }
        if (change.gainedMemory > 0) {
            gained.push(root.plural(change.gainedMemory, "memory cue"));
        }
        var sentence = gained.length > 0
            ? "Adds " + gained.join(" and ") + " from " + source
            : "Copies the " + source + " cues";
        var kept = change.keptHot + change.keptMemory;
        var dropped = change.droppedHot + change.droppedMemory;
        if (kept > 0) {
            sentence += (dropped > 0 ? ", keeps the " : " and keeps the ")
                + root.plural(kept, "cue") + " " + target + " already has";
        }
        if (dropped > 0) {
            sentence += " and replaces " + root.plural(dropped, "cue") + " of its own";
        }
        const analysis = row.analysis.length > 0 ? " " + row.analysis + "." : "";
        return sentence + "." + analysis + " " + root.whatSaveDoes(row);
    }

    // What is ticked is what Save writes (#548); an answered question that is
    // unticked is a row like any other.
    function whatSaveDoes(row) {
        return row.staged ? "Nothing is written until Save." : "Not ticked: Save leaves this track as it is.";
    }

    // The window's line about a stick changed elsewhere (OldRowsLine, #628).
    readonly property var ownEdits: editHost
    function readAgain() { root.analyzeInScope(); }

    // Opens on the playlist last picked on any page with a picker.
    Component.onCompleted: {
        root.selectedPlaylistName = root.appSettingsController.lastPlaylistName;
        root.analyzeInScope();
    }

    // A remembered playlist this library does not have would scan
    // nothing. The picker lists the whole library's playlists whatever
    // the scope, so once a scan is done a missing one falls back to all
    // tracks -- without forgetting it, since the next stick may have it.
    // Checked a turn later, not from inside the controller's own
    // busyChanged, and never after a cancel: a cancelled scan leaves.
    property bool cancellingScan: false
    function dropMissingPlaylist() {
        if (root.cancellingScan || syncController.busy || root.selectedPlaylistName.length === 0
            || syncController.playlistRefused
            || syncController.playlistNames.indexOf(root.selectedPlaylistName) >= 0) {
            return;
        }
        root.selectedPlaylistName = "";
        root.analyzeInScope();
    }

    // Fixed widths for the row's right-hand columns, measured from the
    // widest thing each can hold, so a catalog badge, a cue count and a
    // status badge sit in the same place on every row whatever their text.
    TextMetrics {
        id: catalogNameMetrics
        font.bold: true
        font.pointSize: Theme.fontTiny
        text: FormatLabels.label("rekordbox")
    }
    TextMetrics {
        id: cueSummaryMetrics
        font.family: Theme.dataFamily
        font.pointSize: Theme.fontSmall
        text: "+16 hot, +2 memory, keeps 16"
    }
    TextMetrics {
        id: statusBadgeMetrics
        font.bold: true
        font.pointSize: Theme.fontTiny
        text: "CONFLICT"
    }
    readonly property real catalogBadgeWidth: Math.ceil(catalogNameMetrics.advanceWidth) + 12
    readonly property real directionMarkWidth: Theme.iconSizeSmall * 0.75
    readonly property real cueColumnWidth: Math.ceil(cueSummaryMetrics.advanceWidth) + 1
    readonly property real statusColumnWidth: Math.ceil(statusBadgeMetrics.advanceWidth) + 12

    // A catalog as Home shows it: an accent badge with its FormatLabels
    // name, in a slot as wide as the longest name so the arrow between two
    // of them never moves. The first badge sits against the arrow from the
    // left and the second from the right, so a short name leaves its gap
    // on the outside rather than between the two. Dimmed for the side a
    // ready track writes to.
    component CatalogSlot: Item {
        id: slot
        property string format: ""
        property bool dimmed: false
        property bool towardsRight: false
        implicitWidth: root.catalogBadgeWidth
        implicitHeight: slotBadge.implicitHeight
        StatusBadge {
            id: slotBadge
            anchors.verticalCenter: parent.verticalCenter
            anchors.right: slot.towardsRight ? parent.right : undefined
            anchors.left: slot.towardsRight ? undefined : parent.left
            label: root.formatLabel(slot.format)
            badgeColor: slot.dimmed ? Theme.textMuted : Theme.accent
        }
    }

    // One copy of a track inside an expanded row.
    component SideCard: ColumnLayout {
        id: card
        required property var track
        property string eyebrow: ""
        property bool dimmed: false
        property string cueText: ""
        property string actionText: ""
        property string actionTooltip: ""
        property bool showJunkNote: false
        signal actionTriggered()
        signal junkLinkActivated()

        objectName: "sideCard"
        Layout.fillWidth: true
        Layout.minimumWidth: 0
        Layout.alignment: Qt.AlignTop
        spacing: Theme.tightSpacing

        RowLayout {
            Layout.fillWidth: true
            Layout.minimumHeight: actionButton.implicitHeight
            spacing: Theme.tightSpacing
            TableHeaderLabel {
                visible: card.eyebrow.length > 0
                label: card.eyebrow
            }
            StatusBadge {
                label: root.formatLabel(card.track.side)
                badgeColor: card.dimmed ? Theme.textMuted : Theme.accent
            }
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                text: card.cueText
                font.family: Theme.dataFamily
                font.pointSize: Theme.fontSmall
                color: Theme.textMuted
                elide: Text.ElideRight
            }
            Button {
                id: actionButton
                objectName: "useTheseCuesButton"
                visible: card.actionText.length > 0
                text: card.actionText
                enabled: !syncController.busy && !syncController.writing
                ToolTip.visible: hovered
                ToolTip.text: card.actionTooltip
                onClicked: card.actionTriggered()
            }
        }

        Item {
            objectName: "sideWaveform"
            Layout.fillWidth: true
            Layout.preferredHeight: 40
            WaveformView {
                // A 40 px card: the lines behind the bars only.
                gridStyle: "lines"
                anchors.fill: parent
                opacity: card.dimmed ? 0.75 : 1.0
                // Fetched on demand, and only for a row someone opened --
                // see SyncPlanListModel::setAnalysis() for why that matters.
                // analysisRevision: asked again when a write ends.
                waveformData: root.playbackController && root.playbackController.analysisRevision !== -1
                    ? root.playbackController.waveformFor(card.track.side, root.pathForFormat(card.track.side),
                                                          card.track.sourceId)
                    : []
                look: root.playbackController && root.playbackController.analysisRevision !== -1
                    && typeof root.playbackController.waveformLookFor === "function"
                    ? root.playbackController.waveformLookFor(card.track.side, root.pathForFormat(card.track.side),
                                                              card.track.sourceId)
                    : ""
                format: card.track.side
                cueData: card.track.cues
                trackDurationMs: card.track.durationMs
            }
            // In the waveform's corner rather than beside it, so both
            // sides' waveforms are exactly as wide as their column.
            ToolButton {
                id: playButton
                anchors.right: parent.right
                anchors.rightMargin: Theme.tightSpacing
                anchors.verticalCenter: parent.verticalCenter
                implicitWidth: Theme.snap(Theme.iconSizeSmall * 0.75)
                implicitHeight: Theme.snap(Theme.iconSizeSmall * 0.75)
                // Every side, not `padding`: a style that sets a side itself
                // (FluentWinUI3 does) wins over it, and moved this off the line.
                leftPadding: 0
                rightPadding: 0
                topPadding: 0
                bottomPadding: 0
                display: AbstractButton.IconOnly
                text: "Play"
                // SeabassIcon, as the Re-Analyze button: icon.source drew
                // an empty square under the KDE style.
                contentItem: Item {
                    SeabassIcon {
                        anchors.centerIn: parent
                        iconName: "media-playback-start"
                        size: Theme.iconSizeSmall * 0.5
                        color: playButton.enabled ? Theme.text : Theme.textMuted
                    }
                }
                enabled: card.track.filePath.length > 0 && root.playbackController !== null
                background: Rectangle {
                    radius: Theme.cornerRadius
                    color: playButton.hovered ? Theme.rowHover : Theme.surface
                    opacity: 0.9
                }
                ToolTip.visible: hovered
                ToolTip.text: "Play this copy of the track"
                onClicked: root.playbackController.load(card.track.side, root.pathForFormat(card.track.side),
                    card.track.sourceId, card.track.filePath, card.track.title, card.track.artist,
                    card.track.artworkPath, card.track.cues)
            }
        }

        CueFallbackNotice {
            cues: card.track.cues
            durationMs: card.track.durationMs
        }

        RowLayout {
            objectName: "junkCueNote"
            visible: card.showJunkNote
            Layout.fillWidth: true
            spacing: Theme.tightSpacing
            SeabassIcon {
                Layout.alignment: Qt.AlignTop
                iconName: "dialog-warning"
                size: junkLabel.font.pixelSize > 0 ? junkLabel.font.pixelSize * 1.3 : Theme.iconSizeSmall * 0.5
                color: Theme.conflictText
            }
            Label {
                id: junkLabel
                objectName: "junkCueLink"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                color: Theme.conflictText
                font.pointSize: Theme.fontSmall
                textFormat: Text.StyledText
                linkColor: Theme.accent
                text: "A cue at 0:00 on this side is usually accidental. "
                    + "<a href=\"clean-up-stray-cues\">Clean Up Stray Cues</a>"
                onLinkActivated: card.junkLinkActivated()
                HoverHandler {
                    cursorShape: junkLabel.hoveredLink.length > 0 ? Qt.PointingHandCursor : Qt.ArrowCursor
                }
            }
        }
    }

    component StatFigure: RowLayout {
        id: figure
        property string value: ""
        property string label: ""
        property color valueColor: Theme.text
        spacing: Theme.tightSpacing
        StatValue {
            Layout.alignment: Qt.AlignBaseline
            text: figure.value
            color: figure.valueColor
        }
        TableHeaderLabel {
            Layout.alignment: Qt.AlignBaseline
            label: figure.label
        }
    }

    header: ToolBar {
        // Every side zeroed so the header's inset is Theme.pageMargin
        // and nothing else. `padding` alone does not do it: styles set
        // horizontalPadding or leftPadding of their own on top of it,
        // 4px under Breeze and 6 under the default style, and that is
        // exactly how far right of the body the breadcrumb used to sit.
        leftPadding: 0
        rightPadding: 0
        topPadding: 0
        bottomPadding: Theme.headerBottomPadding
        // Opaque background override, see AppSettingsPage.qml's header
        // for why (KDE's Breeze style bleeds the window behind Seabass
        // through an unstyled ToolBar).
        background: Rectangle { color: Theme.surface }

        RowLayout {
            anchors.fill: parent
            anchors.margins: Theme.pageMargin
            BackBreadcrumb {
                stack: root.StackView.view
                stickLabel: root.stickLabel
                middleLabel: root.hubLabel
                title: "Sync Cue Points"
                backEnabled: !syncController.writing
                backWhileBackgroundSave: editHost.backgroundSaveRunning && !(syncController?.busy ?? false)
                onHomeRequested: editHost.requestLeave(() => root.StackView.view.pop(null))
                onBackRequested: editHost.requestLeave(() => root.StackView.view.pop())
            }
            Item { Layout.fillWidth: true }
        }
    }

    // A tick is not destructive (Save is the step that writes, and
    // unticking takes it back), so nothing asks before it. The
    // one thing worth a word is a track Engine cannot take whole: its
    // eight pads were full, and the rest of the memory cues stay off it.
    MessageDialog {
        id: leftOutDialog
        objectName: "cuesLeftOutDialog"
        severity: SeabassDialog.Info
        showReject: false
        acceptText: "OK"
        property var tracks: []
        function tracks_(n) { return n + (n === 1 ? " track has" : " tracks have"); }
        title: "More cues than Engine can hold"
        headline: leftOutDialog.tracks_(tracks.length) + " more cues than an Engine library can store. "
            + "Engine holds eight pads per track; the memory cues that found no free pad are left off it."
        onAccepted: {
            if (theseTracksBox.checked || everBox.checked) {
                syncController.suppressCuesLeftOutNotice(theseTracksBox.checked, everBox.checked);
            }
            theseTracksBox.checked = false;
            everBox.checked = false;
        }
        Repeater {
            model: leftOutDialog.tracks
            delegate: Label {
                textFormat: Text.PlainText
                required property var modelData
                Layout.fillWidth: true
                text: modelData.title + (modelData.artist.length > 0 ? ", " + modelData.artist : "")
                    + ": " + root.plural(modelData.count, "cue") + " left out"
                wrapMode: Text.WordWrap
                elide: Text.ElideRight
            }
        }
        SeabassCheckBox {
            id: theseTracksBox
            objectName: "leftOutTheseTracksBox"
            text: "Don't show this again for these tracks"
        }
        SeabassCheckBox {
            id: everBox
            objectName: "leftOutEverBox"
            text: "Don't show this again"
        }
    }

    Connections {
        target: syncController
        function onCuesLeftOutNoticed(tracks) {
            leftOutDialog.tracks = tracks;
            leftOutDialog.open();
        }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: Theme.pageMargin
        spacing: Theme.sectionSpacing

        RowLayout {
            objectName: "introRow"
            Layout.fillWidth: true
            spacing: Theme.rowSpacing
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                color: Theme.textMuted
                text: "Lists every track whose cues differ between this stick's catalogs. Tick, then Save. "
                    + "Every catalog is backed up first; \"Undo Last Save\" puts every file back, as long as "
                    + "nothing else has written to the stick since."
            }
            InfoButton {
                Layout.alignment: Qt.AlignTop
                explanationTitle: "How Sync Cue Points decides"
                summaryText: "Copies are matched by file. Cues on one side only are ready to sync; "
                    + "different hot cues on both sides wait for your pick."
                explanationText:
                      "## Matching\n"
                    + "Same audio file, same track. Title, artist and length only when a catalog has no "
                    + "file path.\n\n"
                    + "## Ready to sync\n"
                    + "One side lacks cues the other has. A cue already on the same pad at the same place "
                    + "is kept, not copied: that is *keeps 1* on a row.\n\n"
                    + "## Needs a decision\n"
                    + "Both sides have hot cues and they differ. No timestamp can tell which you meant, "
                    + "so you pick; the track is then ticked, and Save writes it.\n\n"
                    + "## Memory cues on Engine\n"
                    + "Engine has no memory cues: a track there has eight hot-cue pads, eight saved loops "
                    + "and one cue point. Seabass does what Engine DJ's own import does: memory cues "
                    + "become hot cues on the free pads, memory loops become saved loops, and the earliest "
                    + "memory cue is the cue point. Pads full: the rest stay off Engine, and the row says "
                    + "so. An Engine hot cue sitting where rekordbox has a memory cue is that memory cue, "
                    + "so a sync back never duplicates it.\n\n"
                    + "## Cues at 0:00\n"
                    + "With *Treat cues in the first second as accidental* on (Preferences, " + PreferencesCategories.cuesAndGrids + "), cues inside the first second are "
                    + "not compared and not copied. They stay where they are, and their pads count as taken. "
                    + "When the other library has a real cue for such a pad, you pick; only where "
                    + "rekordbox has the early cue does Engine's real one go over it, and the row says so. "
                    + "Clean them off on Library Health.\n\n"
                    + "## Positions\n"
                    + "Cues within half a second are the same cue: rekordbox's own lists disagree by that "
                    + "much, and every conversion rounds. Quantize snaps where a cue *fires* to the beat "
                    + "grid; it changes nothing stored.\n\n"
                    + "## DeviceLibrary and OneLibrary\n"
                    + "One library in two formats, never synced against each other; every write to one is "
                    + "mirrored into the other.\n\n"
                    + "## Saving\n"
                    + "What is ticked is what Save writes, and nothing is written before. Every catalog is backed up first; *Undo Last Save* "
                    + "restores every file the last save touched. If a player or another program has written "
                    + "to the stick since, it restores nothing and says so, so that their changes stay.\n"
            }
        }

        RowLayout {
            objectName: "scopeRow"
            Layout.fillWidth: true
            spacing: Theme.rowSpacing

            Flow {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                Layout.alignment: Qt.AlignVCenter
                spacing: Theme.tightSpacing
                StatusBadge {
                    visible: root.rekordboxPath.length > 0
                    label: root.formatLabel("rekordbox") + "  " + syncController.rekordboxTrackCount
                    badgeColor: Theme.accent
                    tooltipText: root.plural(syncController.rekordboxTrackCount, "DeviceLibrary track") + " in scope"
                }
                StatusBadge {
                    visible: root.enginePath.length > 0
                    label: root.formatLabel("engine") + "  " + syncController.engineTrackCount
                    badgeColor: Theme.accent
                    tooltipText: root.plural(syncController.engineTrackCount, "Engine track") + " in scope"
                }
                StatusBadge {
                    visible: syncController.oneLibraryTrackCount > 0
                    label: root.formatLabel("onelibrary") + "  " + syncController.oneLibraryTrackCount
                    badgeColor: Theme.accent
                    tooltipText: root.plural(syncController.oneLibraryTrackCount, "OneLibrary track") + " in scope"
                }
                Label {
                    textFormat: Text.PlainText
                    height: parent.children[0].implicitHeight
                    verticalAlignment: Text.AlignVCenter
                    color: Theme.textMuted
                    font.pointSize: Theme.fontSmall
                    text: root.selectedPlaylistName.length > 0
                        ? "tracks in “" + root.selectedPlaylistName + "”"
                        : "tracks on the stick"
                }
            }

            StatFigure {
                objectName: "needSyncFigure"
                value: syncController.planCount
                label: "need sync"
            }
            // With "Copy beat grids/waveforms from rekordbox to Engine" on:
            // how many of the tracks that need sync have their cues in step
            // and get only rekordbox's analysis. Each is a row below.
            StatFigure {
                objectName: "analysisOnlyFigure"
                visible: syncController.analysisOnlyCount > 0
                Layout.leftMargin: Theme.rowSpacing
                value: syncController.analysisOnlyCount
                label: "analysis only"
            }
            StatFigure {
                Layout.leftMargin: Theme.rowSpacing
                value: syncController.conflictCount
                label: "conflicts"
                valueColor: syncController.conflictCount > 0 ? Theme.conflictText : Theme.text
            }
            StatFigure {
                Layout.leftMargin: Theme.rowSpacing
                objectName: "selectedFigure"
                // Every ticked track, those the list does not show too.
                value: syncController.stagedCount
                label: "selected"
                valueColor: syncController.stagedCount > 0 ? Theme.warnText : Theme.text
            }
        }

        GridLayout {
            id: toolsRow
            objectName: "filterRow"
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            columns: root.wide ? 3 : 1
            columnSpacing: Theme.sectionSpacing
            rowSpacing: Theme.tightSpacing

            RowLayout {
                Layout.minimumWidth: 0
                spacing: Theme.tightSpacing
                Label {
                    textFormat: Text.PlainText
                    text: "Playlist:"
                    color: Theme.textMuted
                }
                PlaylistPickerCombo {
                    objectName: "playlistPicker"
                    Layout.preferredWidth: Theme.snap(Math.max(160, Math.min(240, root.width * 0.2)))
                    Layout.minimumWidth: 0
                    enabled: !syncController.busy
                    model: root.playlistPickerModel
                    currentIndex: {
                        if (root.selectedPlaylistName.length === 0) {
                            return 0;
                        }
                        for (var i = 1; i < root.playlistPickerModel.length; i++) {
                            if (root.playlistPickerModel[i].name === root.selectedPlaylistName) {
                                return i;
                            }
                        }
                        return 0;
                    }
                    ToolTip.visible: hovered
                    ToolTip.text: "Scope Sync Cue Points to one playlist instead of the whole library"
                    onPlaylistPicked: (index, modelData) => {
                        root.selectedPlaylistName = index === 0 ? "" : modelData.name;
                        root.appSettingsController.lastPlaylistName = root.selectedPlaylistName;
                        root.analyzeInScope();
                    }
                }
                IconToolButton {
                    id: reanalyzeButton
                    objectName: "reanalyzeButton"
                    implicitWidth: Theme.iconSizeSmall
                    implicitHeight: Theme.iconSizeSmall
                    // Every side, not `padding`: a style that sets a side itself
                    // (FluentWinUI3 does) wins over it, and moved this off the line.
                    leftPadding: 0
                    rightPadding: 0
                    topPadding: 0
                    bottomPadding: 0
                    flat: true
                    text: "Re-Analyze"
                    iconName: "view-refresh"
                    iconSize: Theme.iconSizeSmall * 0.5
                    enabled: !syncController.busy && !syncController.writing
                    ToolTip.visible: hovered
                    ToolTip.text: "Re-scan the catalogs and recompute what needs syncing"
                    onClicked: root.analyzeInScope()
                }
            }

            MetadataListToolbar {
                id: toolbar
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                placeholder: "Search title or artist"
                selectionEnabled: !syncController.busy && !syncController.writing
                    && syncController.visiblePlanCount > 0
                selectAllTooltip: root.searching ? "Tick every track ready to sync that the search shows"
                                                 : "Tick every track ready to sync"
                summary: {
                    var shown = syncController.visiblePlanCount + syncController.visibleConflictCount;
                    var total = syncController.planCount + syncController.conflictCount;
                    return root.searching
                        ? shown + " of " + total + " shown · " + syncController.selectedVisibleCount + " selected"
                        : root.plural(total, "track") + " · " + syncController.selectedCount + " selected";
                }
                onSelectAllRequested: {
                    syncController.setAllIncluded(true);
                    root.allSelected = true;
                }
                onSelectNoneRequested: {
                    syncController.setAllIncluded(false);
                    root.allSelected = false;
                }
                onSearchChanged: (text) => syncController.search(text)
            }

            // Not in a layout of its own: one with nothing to show in it takes
            // half the page's height from the list on a narrow window.
            Button {
                objectName: "undoLastSaveButton"
                Layout.alignment: Qt.AlignRight | Qt.AlignVCenter
                text: "Undo Last Save"
                visible: syncController.canUndo
                enabled: !syncController.busy && !syncController.writing
                ToolTip.visible: hovered
                ToolTip.text: "Revert the last save: restores every file it touched to what it was before"
                onClicked: syncController.undoLastOperation()
            }
        }

        // What the ticks on show do not say (#548).
        Label {
            objectName: "selectionNote"
            textFormat: Text.PlainText
            readonly property int elsewhere: syncController.selectedElsewhereCount
            readonly property int unanswered: root.allSelected ? syncController.visibleConflictCount : 0
            visible: text.length > 0
            text: [
                elsewhere === 1 ? "1 ticked track is not in this list. Save writes it too."
                    : elsewhere > 1 ? elsewhere + " ticked tracks are not in this list. Save writes them too." : "",
                unanswered === 1 ? "1 conflict still needs your answer."
                    : unanswered > 1 ? unanswered + " conflicts still need your answer." : "",
                syncController.untickedText
            ].filter(t => t.length > 0).join(" ")
            color: Theme.warnText
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
        Label {
            textFormat: Text.PlainText
            visible: syncController.errorMessage.length > 0
            text: syncController.errorMessage
            color: Theme.danger
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
        Label {
            textFormat: Text.PlainText
            visible: syncController.statusMessage.length > 0
            text: syncController.statusMessage
            color: Theme.good
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }

        // The player's import prompt, the same offer Library Health makes.
        // Said here because a sync is where it bites: the player offers to
        // import the rekordbox library and accepting replaces the Engine
        // side, the cues just levelled included.
        //
        // A banner, like every other warning that has to be read before
        // going on; as a line of yellow text it read as a status note.
        WarningBanner {
            objectName: "importPromptRow"
            visible: syncController.playerWillOfferImport || syncController.importMarkStaged
            // What will happen, and nothing else; what to do about it is
            // on the button.
            text: "Denon players will offer importing this library."
            Button {
                objectName: "markImportedButton"
                text: syncController.importMarkStaged ? "Unstage" : "Mark As Already Imported"
                enabled: !syncController.busy && !syncController.writing
                ToolTip.visible: hovered
                ToolTip.text: syncController.importMarkStaged
                    ? "Take this back out of the changes to save"
                    : "Accepting that import would overwrite Engine's cues with rekordbox's. After syncing, mark it "
                      + "as already imported and Save, and the player stops asking.\n\n"
                      + "Writes the rekordbox library's own sequence number into the Engine library, which is what "
                      + "the player compares. Nothing else changes, and importing stays available on the player "
                      + "if you ever do want it."
                onClicked: syncController.importMarkStaged
                    ? syncController.unstageRekordboxImportMark()
                    : syncController.markRekordboxImported()
            }
            Label {
                textFormat: Text.PlainText
                visible: syncController.importMarkStaged
                text: "staged, not saved yet"
                color: Theme.warnText
            }
        }

        // The analysis' preview could not check rekordbox's beat grids and
        // waveforms for some tracks (or at all): unsure, so said, never
        // shown as in step.
        WarningBanner {
            objectName: "analysisUncheckedBanner"
            visible: syncController.analysisUncheckedText.length > 0 && !syncController.busy
            text: syncController.analysisUncheckedText
        }

        WarningBanner {
            objectName: "unreadCuesNote"
            visible: syncController.unreadCuesText.length > 0 && !syncController.busy
            text: syncController.unreadCuesText
        }

        // Tracks whose plan writes Engine's cue over a 0:00 cue on
        // rekordbox (startCuesOverEngine, "Ignore cues at 0:00" on): each
        // row's reason says it of that track; this says how many, and that
        // they can simply be cleaned off. Hidden at 0, and with the
        // preference off no plan carries the reason, so it stays hidden.
        WarningBanner {
            objectName: "cuesAtZeroNote"
            visible: syncController.startCueOverEngineCount > 0 && !syncController.busy
            text: {
                const count = syncController.startCueOverEngineCount;
                return count + (count === 1 ? " track has" : " tracks have")
                    + " a cue at 0:00 on rekordbox, most likely left by the export. Engine's cue goes over it.";
            }
            Button {
                objectName: "cleanUpCuesAtZeroButton"
                text: "Clean Up Cues at 0:00"
                enabled: !syncController.busy && !syncController.writing
                ToolTip.visible: hovered
                ToolTip.text: "Open Library Health's Cues at 0:00 page, where those cues can be removed"
                onClicked: editHost.requestLeave(() => root.cuesAtZeroRequested(
                    root.stickLabel, root.rekordboxPath, root.enginePath))
            }
        }

        // #516: tracks whose rekordbox copy has a hot cue and a loop on one
        // pad, which a player shows only one of. Sync writes nothing for
        // them; the pad's menu in Browse Library separates them.
        WarningBanner {
            objectName: "padPairsNote"
            visible: syncController.padPairTrackCount > 0 && !syncController.busy
            text: {
                const count = syncController.padPairTrackCount;
                return count + (count === 1 ? " track has" : " tracks have")
                    + " a hot cue and a loop on one pad in rekordbox or OneLibrary, and a player shows only one. "
                    + "Separate them in the pad's menu in Browse Library.";
            }
        }

        // #516: tracks with a loop of Engine's that no rekordbox pad was
        // free for: not copied, and kept on Engine.
        WarningBanner {
            objectName: "loopsLeftOutNote"
            visible: syncController.loopsLeftOutTrackCount > 0 && !syncController.busy
            text: {
                const count = syncController.loopsLeftOutTrackCount;
                return count + (count === 1 ? " track has" : " tracks have")
                    + " a loop of Engine DJ that found no free pad in rekordbox or OneLibrary, so it was not copied. "
                    + "Clear a pad in Browse Library, then Sync again.";
            }
        }

        // Cues a few milliseconds off (#121): pairs this list calls the
        // same cue, one side of which sits off the sound by what an older
        // build or the player's first load left. Hidden when there are none.
        CueOffsetsSection {
            controller: syncController
        }

        ListView {
            id: plansListView
            objectName: "plansList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            // Not draggable when everything already fits.
            interactive: contentHeight > height
            clip: true
            model: syncController.plans
            spacing: 2
            // Scrolls the last row clear of the floating Save button, which
            // it would otherwise sit behind for good.
            bottomMargin: editHost.saveClearance
            ScrollBar.vertical: BigScrollBar {}

            // BigScrollBar overlays the list rather than reserving its own
            // layout space, so rows stop short of it instead of running
            // underneath the thumb.
            readonly property real delegateWidth: width - 14

            section.property: "section"
            section.criteria: ViewSection.FullString
            section.delegate: Item {
                id: sectionHeader
                required property string section
                readonly property bool decisions: section === "decision"
                // Room above the second section, none above the first.
                readonly property real gapAbove: !decisions && syncController.visibleConflictCount > 0
                    ? Theme.sectionSpacing : 0
                width: plansListView.delegateWidth
                height: gapAbove + headerRow.implicitHeight + Theme.tightSpacing

                RowLayout {
                    id: headerRow
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    anchors.bottomMargin: Theme.tightSpacing
                    spacing: Theme.rowSpacing
                    Subtitle {
                        Layout.alignment: Qt.AlignBaseline
                        text: sectionHeader.decisions ? "Needs a decision" : "Ready to sync"
                    }
                    Label {
                        textFormat: Text.PlainText
                        Layout.alignment: Qt.AlignBaseline
                        text: sectionHeader.decisions ? syncController.visibleConflictCount : syncController.visiblePlanCount
                        font.family: Theme.dataFamily
                        color: Theme.textMuted
                    }
                    Label {
                        textFormat: Text.PlainText
                        Layout.fillWidth: true
                        Layout.alignment: Qt.AlignBaseline
                        horizontalAlignment: Text.AlignRight
                        elide: Text.ElideRight
                        color: Theme.textMuted
                        font.pointSize: Theme.fontSmall
                        text: sectionHeader.decisions
                            ? "Seabass cannot tell which side is right. Pick the side that should be on both."
                            : syncController.analysisOnlyCount > 0
                            ? "One side has cues, a beat grid or a waveform the other lacks. Tick the tracks to sync: Save writes them."
                            : "One side has cues the other lacks. Tick the tracks to sync, or Select All: Save writes them."
                    }
                }
            }

            delegate: MetadataTrackDelegate {
                id: row
                required property string section
                required property bool needsDecision
                required property int planIndex
                required property int conflictIndex
                required property bool samePair
                required property string sourceFormat
                required property string targetFormat
                required property string filename
                required property var tracks
                required property string cueSummary
                required property var cueChange
                required property var junkCues
                required property string reason
                // #516: a decision's own button texts (empty for "Use These
                // Cues") and its third way out (empty for none).
                required property var optionLabels
                required property string keepBothLabel
                // Whether each side may be picked: #516's last check takes
                // away an answer that would lose a loop.
                required property var offers
                required property bool staged
                required property string stagedDescription
                // Cues in step, only rekordbox's analysis to copy.
                required property bool analysisOnly
                // What the Engine copy gets of rekordbox's analysis, in
                // words; empty for nothing.
                required property string analysis
                required changedSinceChosen

                // The row is about the track, not one copy of it; the
                // first copy stands for it.
                readonly property var shown: tracks[0]
                readonly property string directionText: root.formatLabel(tracks[0].side)
                    + (needsDecision ? " vs " : " → ") + root.formatLabel(tracks[1].side)

                width: plansListView.delegateWidth
                title: shown.title
                // Narrow, the catalog and cue columns fold into this line.
                artist: root.wide ? shown.artist : shown.artist + " · " + directionText + " · " + cueSummary
                artworkUrl: shown.artworkPath
                // The patch for damaged audio, said of either copy: each
                // side's own grid may be Seabass's or not.
                damagedRemark: (DamagedAudioMarks.revision, row.tracks.map(
                    t => DamagedAudioMarks.remarkFor(t.side || "", root.pathForFormat(t.side || ""), t.filePath || ""))
                    .find(r => r.length > 0) ?? "")
                // A decision's reason; a ready track's line on Engine's loops
                // (#516) and its rekordbox analysis.
                note: needsDecision ? reason : [reason, analysis].filter(t => t.length > 0).join(" ")
                selectable: !needsDecision
                reserveSelectionSpace: true
                selected: staged
                // Both would write this track's cues.
                readonly property bool cuesMoving: syncController.cueOffsetStagedCount > 0 && !needsDecision
                    && syncController.cuesBeingMoved(planIndex)
                selectionHeld: cuesMoving || syncController.busy || syncController.writing
                selectTooltip: syncController.writing ? "A save is running. Tick or untick tracks when it is done."
                    : syncController.busy ? "The list is being read. Tick tracks when that is done."
                    : cuesMoving ? "This track's cues are being moved. Save or unstage that first."
                    : staged ? stagedDescription + "\n\nNot on the stick yet: press Save."
                    : "Sync this track: Save writes it"
                onSelectionToggled: (checked) => syncController.setIncluded(row.planIndex, checked)
                onExpandToggled: row.expanded = !row.expanded

                actionItems: [
                    RowLayout {
                        objectName: "directionColumn"
                        visible: root.wide
                        spacing: 0
                        CatalogSlot {
                            format: row.tracks[0].side
                            towardsRight: true
                        }
                        Item {
                            implicitWidth: root.directionMarkWidth
                            implicitHeight: Theme.snap(Theme.iconSizeSmall * 0.5)
                            Label {
                                textFormat: Text.PlainText
                                anchors.centerIn: parent
                                visible: row.needsDecision
                                text: "vs"
                                color: Theme.textMuted
                                font.pointSize: Theme.fontSmall
                            }
                            SeabassIcon {
                                anchors.centerIn: parent
                                visible: !row.needsDecision
                                iconName: "arrow-right"
                                size: Theme.iconSizeSmall * 0.5
                                color: Theme.textMuted
                            }
                        }
                        CatalogSlot {
                            format: row.tracks[1].side
                            dimmed: !row.needsDecision
                        }
                    },
                    Label {
                        textFormat: Text.PlainText
                        objectName: "cueSummaryColumn"
                        visible: root.wide
                        Layout.preferredWidth: root.cueColumnWidth
                        Layout.leftMargin: Theme.rowSpacing
                        text: row.cueSummary
                        font.family: Theme.dataFamily
                        font.pointSize: Theme.fontSmall
                        color: Theme.textMuted
                        elide: Text.ElideRight
                    },
                    RowLayout {
                        objectName: "statusColumn"
                        // Not fillWidth, though a layout holding a filler
                        // defaults to it: it would then share the row's
                        // spare width with the title, in proportion to the
                        // title's length, and move from row to row.
                        Layout.fillWidth: false
                        Layout.preferredWidth: root.statusColumnWidth
                        spacing: Theme.tightSpacing
                        Item { Layout.fillWidth: true }
                        StatusBadge {
                            visible: row.needsDecision
                            label: "CONFLICT"
                            badgeColor: Theme.conflictText
                            tooltipText: row.samePair
                                ? root.formatLabel(row.tracks[0].side) + " (" + root.describeCues(row.tracks[0].cues)
                                  + ") and " + root.formatLabel(row.tracks[1].side) + " ("
                                  + root.describeCues(row.tracks[1].cues) + ") disagree about this track. "
                                  + "Choose the side whose cues should be on both."
                                : root.formatLabel(row.targetFormat) + " needs cues, but "
                                  + root.formatLabel(row.tracks[0].side) + " and "
                                  + root.formatLabel(row.tracks[1].side) + " disagree."
                        }
                    },
                    SeabassIcon {
                        iconName: row.expanded ? "arrow-down" : "arrow-right"
                        size: Theme.iconSizeSmall * 0.75
                        color: Theme.textMuted
                    }
                ]

                expandedItems: [
                    Rectangle {
                        objectName: "syncPanel"
                        Layout.fillWidth: true
                        implicitHeight: panelColumn.implicitHeight + 2 * Theme.rowSpacing
                        color: Theme.surface
                        border.color: Theme.borderSubtle
                        radius: Theme.cornerRadius

                        // Takes clicks on the panel's own background, which
                        // would otherwise reach the row underneath and fold
                        // it shut.
                        MouseArea {
                            anchors.fill: parent
                        }

                        ColumnLayout {
                            id: panelColumn
                            anchors.fill: parent
                            anchors.margins: Theme.rowSpacing
                            spacing: Theme.rowSpacing

                            // The file and its facts: here rather than in
                            // the row, where they competed with the title.
                            Flow {
                                Layout.fillWidth: true
                                spacing: Theme.sectionSpacing
                                Label {
                                    textFormat: Text.PlainText
                                    text: row.filename
                                    font.family: Theme.dataFamily
                                    font.pointSize: Theme.fontSmall
                                    color: Theme.textMuted
                                    width: Math.min(implicitWidth, panelColumn.width)
                                    elide: Text.ElideMiddle
                                }
                                Label {
                                    textFormat: Text.PlainText
                                    visible: text.length > 0
                                    text: root.formatDuration(row.shown.durationMs)
                                    font.family: Theme.dataFamily
                                    font.pointSize: Theme.fontSmall
                                    color: Theme.textMuted
                                }
                                Label {
                                    textFormat: Text.PlainText
                                    visible: row.shown.bpm > 0
                                    text: Math.round(row.shown.bpm * 10) / 10 + " BPM"
                                    font.family: Theme.dataFamily
                                    font.pointSize: Theme.fontSmall
                                    color: Theme.textMuted
                                }
                                Label {
                                    textFormat: Text.PlainText
                                    visible: row.shown.key.length > 0
                                    text: row.shown.key
                                    font.family: Theme.dataFamily
                                    font.pointSize: Theme.fontSmall
                                    color: Theme.textMuted
                                }
                            }

                            GridLayout {
                                objectName: "sidesGrid"
                                Layout.fillWidth: true
                                // uniformCellWidths splits a width the columns
                                // do not divide into half pixels, which the
                                // layout rounds one up and one down; giving up
                                // the remainder keeps the two copies the same.
                                Layout.maximumWidth: parent.width
                                    - (parent.width - (columns - 1) * columnSpacing) % columns
                                columns: root.wide ? 2 : 1
                                uniformCellWidths: true
                                columnSpacing: Theme.rowSpacing
                                rowSpacing: Theme.rowSpacing

                                // Built only while the row is open, so a
                                // waveform is read only for a row someone
                                // looks at.
                                Repeater {
                                    model: row.expanded ? 2 : 0
                                    delegate: SideCard {
                                        id: sideCard
                                        required property int index
                                        track: row.tracks[index]
                                        eyebrow: row.needsDecision ? "" : (index === 0 ? "source" : "target")
                                        dimmed: !row.needsDecision && index === 1
                                        cueText: root.sideCueText(row, index)
                                        actionText: !row.needsDecision || row.offers[index] !== true ? ""
                                            : (row.optionLabels[index] || "Use These Cues")
                                        actionTooltip: row.samePair
                                            ? "Put these cues onto the other catalog's copy of this track, "
                                              + "replacing its own; Save writes it"
                                            : "Copy these cue points onto the "
                                              + root.formatLabel(row.targetFormat) + " copy; Save writes it"
                                        showJunkNote: row.needsDecision && row.junkCues[index] === true
                                        onActionTriggered: syncController.resolveConflict(row.conflictIndex, sideCard.index === 0)
                                        onJunkLinkActivated: editHost.requestLeave(() => root.junkCueCleanupRequested(
                                            root.stickLabel, root.rekordboxPath, root.enginePath))
                                    }
                                }
                            }

                            // #516: a decision between two loops has a third
                            // way out, keeping both (or, with no free pad,
                            // the loop on the other side's pad).
                            Button {
                                objectName: "keepBothButton"
                                visible: row.needsDecision && row.keepBothLabel.length > 0
                                text: row.keepBothLabel
                                enabled: !syncController.busy && !syncController.writing
                                HoverHandler { id: keepBothHover }
                                ToolTip.visible: keepBothHover.hovered
                                ToolTip.text: {
                                    const own = row.tracks.find(t => t.side !== "engine");
                                    const other = root.formatLabel(own ? own.side : "rekordbox");
                                    return "Give Engine DJ the loop on " + other + "'s pad as well; "
                                        + (row.keepBothLabel === "Keep Both" ? "Engine DJ keeps its own loop too"
                                                                             : "Engine DJ's own loop stays off " + other)
                                        + ". Save writes it";
                                }
                                onClicked: syncController.keepBoth(row.conflictIndex)
                            }

                            Label {
                                textFormat: Text.PlainText
                                objectName: "panelSentence"
                                Layout.fillWidth: true
                                wrapMode: Text.WordWrap
                                color: Theme.textMuted
                                font.pointSize: Theme.fontSmall
                                text: root.panelSentence(row)
                            }
                        }
                    }
                ]
            }

            EmptyState {
                objectName: "nothingToSyncLabel"
                // No rows at all: a track that gets only rekordbox's
                // analysis is a row, so it is never "nothing to sync".
                visible: plansListView.count === 0 && !syncController.busy
                    && syncController.errorMessage.length === 0
                // Not the green check while beat grids and waveforms were
                // not all checked: the cues are in step, the rest unsure.
                readonly property bool unsure: syncController.analysisUncheckedText.length > 0
                tone: root.searching || unsure ? "info" : "good"
                iconName: root.searching ? "edit-find" : unsure ? "help-about" : "checkmark"
                // Names the playlist when one is picked: the result is about
                // that playlist only, and the picker above is easy to forget
                // -- "nothing to sync" is not true of the whole library.
                text: root.searching
                    ? "No track needing sync matches “" + toolbar.searchText + "”."
                    : root.selectedPlaylistName.length > 0
                        ? "Nothing to sync in playlist “" + root.selectedPlaylistName
                          + "”. Its matched tracks' cues are already consistent."
                        : "Nothing to sync. Matched tracks' cues are already consistent."
            }
        }
    }

    // A cancelled scan takes the user back to where they came from.
    Connections {
        target: syncController
        function onScanCancelled() { root.StackView.view.pop(); }
        function onBusyChanged() {
            if (!syncController.busy && !root.cancellingScan) {
                Qt.callLater(root.dropMissingPlaylist);
            }
        }
    }

    BusyOverlay {
        anchors.fill: parent
        busy: syncController.busy
        current: syncController.scanCurrent
        total: syncController.scanTotal
        label: syncController.scanLabel.length > 0 ? syncController.scanLabel : "Scanning for sync differences..."
        // How far along, not a count: the count is the scan's work, each
        // pass weighed by what a unit of it costs (SyncController::
        // scanWeights()), which means nothing to read.
        unitName: "%"
        cancellable: syncController.scanCancellable
        onCancelRequested: {
            root.cancellingScan = true;
            syncController.cancelScan();
        }
    }
}
