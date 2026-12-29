// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui
import "common/SaveSummary.js" as SaveSummary

// Beat Grids & Waveforms (Sync): rekordbox's beat grids and waveforms
// copied into the stick's Engine library, for the playlists and tracks the
// user ticks. Years of work go into rekordbox grids, and a Denon player's
// own analysis is not always as good; replacing it is the point.
//
// Top to bottom: what the page does, what to copy (beat grids, waveforms,
// and whether over grids set on the player and waveforms it drew), what the ticked tracks would
// get and the action that stages it; then a "Playlist:" combo of rekordbox's
// playlists, each with a box that ticks all of it, picking the one whose
// tracks the list below shows, in its order, each with a box of its own.
// Nothing is ticked at first.
//
// A track's row says what copying would do to its grid and to its
// waveform. That is worked out by a preview (BeatGridsController), which
// writes nothing, for the tracks shown and the ticked ones only: a row
// says "Checking" until its answer comes. "Stage Selected" stages one
// change per ticked track that would change; Save writes them, backed up
// first, with the usual floating Save, Cancel and summary.
//
// The way back, as two secondary actions under it: the player's own
// analysis of a row is kept on the stick before a copy replaces it, and
// "Restore Engine's Analysis" puts it back; "Let the Player Analyse Again"
// has the player analyse the ticked rows anew, their analysis kept first.
// It leaves out beat grids locked or moved on the player, unless the box
// under it, which gives their number, includes them. Each stages one change
// per track into the same session. A track row says when its analysis is
// kept.
//
// Experimental (docs/experimental-features.md): its card is behind the
// setting, and the page says so under its title.
//
// A rekordbox track with no Engine row cannot be ticked; when the list
// shows such tracks the page says how many and asks for the libraries to
// be synced first, with a link to Sync after Rekordbox Export.
Page {
    id: root
    required property string stickLabel
    required property string rekordboxPath
    required property string enginePath
    property var appSettingsController: null
    property var playbackController: null

    // Overridable so a test can hand in its own; the app never sets it.
    property var controller: realController

    // The link in the sentence about tracks not in the Engine library.
    signal rekordboxExportSyncRequested(string stickLabel, string rekordboxPath, string enginePath)
    // The stick is mounted read-only (its filesystem needs checking).
    // Overridable for a test, which has no read-only stick to hand.
    property bool stickReadOnly: root.controller.stickReadOnly

    BeatGridsController {
        id: realController
        objectName: "beatGridsController"
    }
    // Analyse again for a waveform's Damaged badge (#366), staged into the
    // same session as the page's other changes and written by its Save.
    // Experimental, as Analyse again is; the app's setting is bound here.
    // Its run, refusal and outcome are read below, as Browse reads its own
    // controller's: a repair that fails or is refused is never silent.
    TrackImportController {
        id: damagedRepairer
        objectName: "damagedRepairer"
        experimentalEnabled: root.appSettingsController !== null
            && root.appSettingsController.experimentalFeaturesEnabled === true
    }
    // An Analyse again running now (the badge's repair): said in the body
    // while it runs.
    readonly property bool repairing: damagedRepairer.busy

    // The window's line about a stick changed elsewhere (OldRowsLine, #628).
    function leaveForStart() { editHost.requestLeave(() => root.StackView.view.pop(null)); }

    Component.onCompleted: root.controller.load(root.rekordboxPath, root.enginePath)
    // Back in front after another page saved to this stick (the link below
    // goes to Sync after Rekordbox Export, which adds Engine rows): the
    // libraries are read again, the ticks that still apply kept.
    StackView.onActivated: root.controller.reloadIfStale()

    // Every change staged is this page's own (#371): its Save, pressed
    // once every question is answered, runs in the background on the bar
    // at the foot of the window, and the page may be left meanwhile.
    // Anything another page staged keeps the modal save; so do Undo Last
    // Save and the Save in the unsaved-changes dialog.
    readonly property bool ownBatchStaged: editHost.session !== null && editHost.session !== undefined
        && editHost.session.pendingCount > 0 && editHost.session.editorOwner === editHost.feature
    // The bar's name for a save of what is staged: each action is said as
    // what it does (EditSessionRegistry::backgroundSaveDoing).
    function tagFor(action) {
        switch (action) {
        case "restore": return "beat-grids-restore";
        case "letPlayerAnalyse": return "beat-grids-reanalyse";
        default: return "beat-grids";
        }
    }
    // The save running now is said on the bar: the toast below then says
    // nothing, the bar's line says how it ended.
    property bool saveOnBar: false

    EditSessionHost {
        id: editHost
        savesInBackground: root.ownBatchStaged
        backgroundTag: root.ownBatchStaged ? root.tagFor(root.controller.stagedAction) : ""
        // A save that landed whole is said with the toast below, in this
        // page's words; anything short of that gets the summary dialog.
        quietCleanSaves: true
        feature: "beat-grids"
        anchors.fill: parent
        libraryId: typeof EditSessionRegistry !== "undefined"
            ? EditSessionRegistry.libraryIdForPath(root.rekordboxPath.length > 0 ? root.rekordboxPath : root.enginePath) : ""
        stickLabel: root.stickLabel
        rekordboxPath: root.rekordboxPath
        enginePath: root.enginePath
    }

    // What the badge's repair was refused with (#366): the words say what
    // happened, why and what to do next; the title heads it as what did not
    // happen, as Browse heads the same controller's errors (Analyse again
    // imports nothing).
    MessagePopup {
        id: repairMessage
        objectName: "repairMessage"
    }
    Connections {
        target: damagedRepairer
        function onErrorMessageChanged() {
            if (damagedRepairer.errorMessage.length > 0) {
                repairMessage.show(damagedRepairer.errorMessage, true,
                                   damagedRepairer.errorSource === "reanalysis" ? qsTr("Not analysed again")
                                                                         : qsTr("Not imported"));
            }
        }
        function onReanalysisReady() {
            repairResultDialog.outcome = damagedRepairer.lastReanalysis;
            repairResultDialog.open();
        }
    }
    // What the badge's repair came to (#366): how many tracks wait for
    // Save with a new analysis, and which were left as they are, with why.
    SeabassDialog {
        id: repairResultDialog
        objectName: "repairResultDialog"
        property var outcome: ({})
        readonly property int analysed: outcome.analysed ?? 0
        readonly property string track: outcome.track ?? ""
        readonly property int cuesToMove: outcome.cuesToMove ?? 0
        readonly property var leftAloneTracks: outcome.leftAloneTracks ?? []
        severity: analysed > 0 ? SeabassDialog.Info : SeabassDialog.Warning
        title: qsTr("Analyse again")
        headline: analysed > 0
            ? (analysed === 1 ? qsTr("1 track analysed again.") : qsTr("%n tracks analysed again.", "", analysed))
            : qsTr("\"%1\" could not be analysed again.").arg(track)
        detailText: (analysed > 0 ? qsTr("Nothing is written until you save.") : "")
            + (cuesToMove > 0
                ? (analysed > 0 ? " " : "") + qsTr("%n cue points or loops would move with the new grid on Save.",
                                                   "", cuesToMove)
                : "")
            + (leftAloneTracks.length > 0
                ? "\n\n" + leftAloneTracks.map(t => t.name + ": " + t.why).join("\n")
                : "")
        footer: DialogButtonBox {
            Button {
                objectName: "repairResultOkButton"
                text: qsTr("OK")
                highlighted: true
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
        }
    }
    Connections {
        target: root.controller
        function onSaveCounted(whole) {
            if (whole && !root.saveOnBar) {
                // Said on the window's card (#546), naming the stick.
                WindowToast.say(root, root.controller.lastSaveText, {savedTo: root.rekordboxPath.length > 0 ? root.rekordboxPath : root.enginePath});
            }
        }
        // A cancelled read takes the user back to where they came from.
        function onLoadCancelled() { root.StackView.view.pop(); }
    }
    // An Undo Last Save says what every page says after one (#98): the
    // session marks the summary (undo: true), and the words are
    // SaveSummary's.
    Connections {
        target: editHost.session
        ignoreUnknownSignals: true
        function onStateChanged() {
            if (editHost.session.writing) {
                root.saveOnBar = editHost.session.backgroundSaveTag.length > 0;
            }
        }
        function onSaveFinished(summary) {
            if (SaveSummary.isUndo(summary) && !(summary.error && summary.error.length > 0)
                    && summary.written > 0) {
                WindowToast.say(root, SaveSummary.undoneText());
            }
        }
    }

    // What the rows of controls have to fit in (#616).
    readonly property real columnWidth: root.width - 2 * Theme.pageMargin

    // Read, and an Engine library Seabass writes to.
    readonly property bool usable: root.controller.loaded && !root.controller.engineTooOld
    // What is ticked, and what to copy, can change: not while a batch is
    // staged (it was worked out with them), saved, or another page edits.
    readonly property bool ticksEnabled: root.usable && !root.stickReadOnly && root.controller.stagedCount === 0
        && !root.controller.writing && !editHost.blockedByOtherPage
    readonly property bool staged: root.controller.stagedCount > 0

    // Why a playlist's box is off, from what turns it off (ticksEnabled's
    // parts, and the playlist's own tracks): each its own sentence, the
    // playlist's first, since unstaging or waiting would not change it.
    // "" when nothing does: the box then says what it shows.
    function boxOffReason(tickable, writing, otherPage, staged, readOnly) {
        if (tickable === 0) {
            return qsTr("Nothing here to copy: only tracks in the %1 can be ticked").arg(FormatLabels.engineDjLibrary);
        }
        if (writing) {
            return "Saving changes: wait until it is done";
        }
        if (otherPage.length > 0) {
            return "Unsaved changes on " + otherPage + " for this stick: save or discard them there first";
        }
        if (staged) {
            return "Unstage to change what is copied";
        }
        if (readOnly) {
            return "This stick is mounted read-only";
        }
        return "";
    }

    // The playlist combo's rows: "All tracks", then rekordbox's playlists,
    // each with its track count and small cover.
    readonly property var playlistPickerModel: {
        const c = root.controller;
        const counts = c.playlistTrackCounts || {};
        const covers = c.playlistThumbnails || {};
        return [{name: "All tracks", count: c.totalTrackCount, thumbnail: covers[""] ?? ""}].concat(
            c.playlistNames.map(n => ({name: n, count: counts[n] ?? 0, thumbnail: covers[n] ?? ""})));
    }
    // How many playlists are ticked, all of them or in part, for beside
    // the closed combo; "" when none is.
    readonly property string tickedPlaylistsText: {
        if (root.controller.tickRevision < 0) {
            return "";
        }
        let whole = 0;
        let partly = 0;
        for (const name of root.controller.playlistNames) {
            const state = root.controller.playlistCheckState(name);
            if (state === Qt.Checked) {
                ++whole;
            } else if (state === Qt.PartiallyChecked) {
                ++partly;
            }
        }
        const playlists = n => n + (n === 1 ? " playlist" : " playlists");
        if (whole > 0 && partly > 0) {
            return playlists(whole) + " ticked, " + partly + " in part";
        }
        if (whole > 0) {
            return playlists(whole) + " ticked";
        }
        if (partly > 0) {
            return playlists(partly) + " ticked in part";
        }
        return "";
    }

    function formatBpm(bpm) {
        const oneDecimal = bpm.toFixed(1);
        return oneDecimal.endsWith(".0") ? oneDecimal.slice(0, -2) : oneDecimal;
    }
    // The damage marks of one file (#197), as the stick's analysis ledger
    // says them, asked again when that read is in or a save rewrote the
    // ledger; the rows' waveforms draw them.
    function damageMarksOf(format, libraryPath, filePath) {
        DamagedAudioMarks.revision;
        if (!(filePath || "").length) {
            return ({});
        }
        return DamagedAudioMarks.marksFor(format || "", libraryPath || "", filePath);
    }
    function toneColor(tone) {
        switch (tone) {
        case "good": return Theme.good;
        case "warn": return Theme.warnText;
        case "danger": return Theme.danger;
        default: return Theme.textMuted;
        }
    }

    // Scrolling the tracks folds the header's explanation away (the intro
    // and the grey notes) and leaves the crumb, the boxes, the summary and
    // the buttons: what is read once gives its room to the list, what is
    // used stays. Back at the top of the list it unfolds
    // again (#134). The mechanism is Clean Up Duplicates'
    // (CleanupPage.qml); see ScrollCollapse for when.
    ScrollCollapse {
        id: headerCollapse
        flickable: trackList
        // At most what the header gives back: all of it but the crumb row,
        // which never folds. An over-estimate only makes it fold a little
        // later on a list that barely overflows.
        collapsibleHeight: root.header ? root.header.height - crumbRow.height : 0
    }

    header: ToolBar {
        // Every side zeroed so the header's inset is Theme.pageMargin and
        // nothing else (see SyncPage.qml's header for why).
        leftPadding: 0
        rightPadding: 0
        topPadding: 0
        bottomPadding: Theme.headerBottomPadding
        background: Rectangle { color: Theme.surface }
        implicitHeight: headerLayout.implicitHeight + Theme.headerBottomPadding

        ColumnLayout {
            id: headerLayout
            anchors.fill: parent
            anchors.margins: Theme.pageMargin
            spacing: Theme.sectionSpacing

            RowLayout {
                id: crumbRow
                objectName: "crumbRow"
                Layout.fillWidth: true
                Layout.bottomMargin: Theme.crumbGap - headerLayout.spacing
                spacing: Theme.rowSpacing
                BackBreadcrumb {
                    objectName: "breadcrumb"
                    stack: root.StackView.view
                    stickLabel: root.stickLabel
                    title: "Beat Grids & Waveforms"
                    backEnabled: !root.controller.writing
                    backWhileBackgroundSave: editHost.backgroundSaveRunning && !(root.controller?.busy ?? false)
                    onHomeRequested: editHost.requestLeave(() => root.StackView.view.pop(null))
                    onBackRequested: editHost.requestLeave(() => root.StackView.view.pop())
                }
                // Experimental (docs/experimental-features.md): the card
                // that opens this page is behind the setting.
                ExperimentalBadge {
                    Layout.alignment: Qt.AlignVCenter
                }
                Item { Layout.fillWidth: true }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: Theme.tightSpacing

                // Everything the header says rather than offers, in one
                // block so it folds as one. Clipped while it folds; hidden
                // once it has, so it gives back its spacing too.
                Item {
                    id: headerDetails
                    objectName: "headerDetails"
                    Layout.fillWidth: true
                    Layout.preferredHeight: detailsColumn.implicitHeight * (1 - headerCollapse.progress)
                    implicitHeight: detailsColumn.implicitHeight
                    visible: headerCollapse.progress < 1
                    opacity: 1 - headerCollapse.progress
                    clip: true

                    ColumnLayout {
                        id: detailsColumn
                        width: parent.width
                        spacing: Theme.tightSpacing

                        // What this page does, in a few words.
                        Label {
                            textFormat: Text.PlainText
                            objectName: "introLabel"
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            text: "Copies rekordbox's beat grids and waveforms into Engine."
                        }
                    }
                }

                // What to copy, which playlist is listed, and the actions on
                // the ticks, in one row: the boxes on the page's left line,
                // the playlist and the buttons on the right. Where the boxes
                // and the actions do not fit beside each other, the actions
                // go onto a line of their own, on the left line too; and a
                // box that does not fit beside the others onto its own.
                GridLayout {
                    id: controlsRow
                    objectName: "controlsRow"
                    Layout.fillWidth: true
                    // While the explanation folds, the spacing under it is
                    // taken off as it goes, so the row ends up the crumb's
                    // gap under it without a jump when it hides.
                    Layout.topMargin: headerDetails.visible ? -Theme.tightSpacing * headerCollapse.progress : 0
                    visible: root.usable
                    columnSpacing: Theme.rowSpacing
                    rowSpacing: Theme.tightSpacing
                    // The boxes on one line, as wide as they ask.
                    readonly property real boxesWidth: {
                        let sum = 0;
                        for (const box of optionsRow.children) {
                            sum += box.implicitWidth;
                        }
                        return sum + optionsRow.spacing * Math.max(0, optionsRow.children.length - 1);
                    }
                    readonly property real pickerWidth: Theme.snap(Math.max(Theme.scaled(180), Math.min(Theme.scaled(280), root.columnWidth * 0.25)))
                    // Asked of the page and the controls, not of this row's
                    // width or of what the row inside it asks for: those come
                    // while they are laid out, and columns that change then
                    // are not laid out again. The actions stood over the row
                    // below (#616).
                    readonly property bool oneLine: root.columnWidth >= boxesWidth + columnSpacing + pickerWidth
                        + actionsRow.spacing + stageButton.implicitWidth
                    columns: oneLine ? 2 : 1

                    Flow {
                        id: optionsRow
                        objectName: "optionsRow"
                        Layout.fillWidth: true
                        Layout.alignment: Qt.AlignVCenter
                        spacing: Theme.rowSpacing
                        SeabassCheckBox {
                            objectName: "gridsCheckBox"
                            width: Math.min(implicitWidth, optionsRow.width)
                            leftPadding: 0
                            text: "Beat Grids"
                            checked: root.controller.grids
                            enabled: root.ticksEnabled
                            ToolTip.visible: hovered
                            ToolTip.delay: 400
                            ToolTip.text: root.staged ? "Unstage to change what is copied"
                                : "rekordbox's beat grid becomes the one the player plays by"
                            onToggled: {
                                root.controller.grids = checked;
                                checked = Qt.binding(() => root.controller.grids);
                            }
                        }
                        SeabassCheckBox {
                            objectName: "waveformsCheckBox"
                            width: Math.min(implicitWidth, optionsRow.width)
                            text: "Waveforms"
                            checked: root.controller.waveforms
                            enabled: root.ticksEnabled
                            ToolTip.visible: hovered
                            ToolTip.delay: 400
                            ToolTip.text: root.staged ? "Unstage to change what is copied"
                                : "rekordbox's waveform, also over one the player drew, unless the track's beat grid stays"
                            onToggled: {
                                root.controller.waveforms = checked;
                                checked = Qt.binding(() => root.controller.waveforms);
                            }
                        }
                        // A grid locked or moved on the player is the DJ's
                        // own: it and its waveform stay unless this is ticked.
                        SeabassCheckBox {
                            objectName: "overwriteCheckBox"
                            width: Math.min(implicitWidth, optionsRow.width)
                            text: "Overwrite Locked (Hand-Edited) Beat Grids"
                            checked: root.controller.replaceEngineEdits
                            enabled: root.ticksEnabled && root.controller.grids
                            ToolTip.visible: hovered
                            ToolTip.delay: 400
                            ToolTip.text: root.staged ? "Unstage to change what is copied"
                                : "Also replace a beat grid the DJ locked or moved on the player, and its waveform. "
                                  + "Off, they stay as they are"
                            onToggled: {
                                root.controller.replaceEngineEdits = checked;
                                checked = Qt.binding(() => root.controller.replaceEngineEdits);
                            }
                        }
                    }

                    // The playlist listed, and Stage: Stage always at the
                    // page's right line, beside the boxes where they fit and
                    // on a line of its own under them where they do not.
                    RowLayout {
                        id: actionsRow
                        objectName: "actionsRow"
                        Layout.alignment: Qt.AlignRight | Qt.AlignVCenter
                        // On a page too narrow even for the actions, the
                        // combo gives way.
                        Layout.maximumWidth: root.columnWidth
                        // As wide as it asks beside the boxes; across the
                        // row under them, so Stage ends on the right line.
                        Layout.fillWidth: !controlsRow.oneLine
                        spacing: Theme.rowSpacing
                        // Which playlist's tracks are listed, picked as on Sync
                        // Cue Points and Clean Up Duplicates (#115), with a box on
                        // each playlist in the combo that ticks all of its tracks,
                        // half filled when some are.
                        PlaylistPickerCombo {
                            id: playlistPicker
                            objectName: "playlistPicker"
                            Layout.preferredWidth: controlsRow.pickerWidth
                            Layout.alignment: Qt.AlignVCenter
                            // Fill, or its preferred width would be its least.
                            Layout.fillWidth: true
                            Layout.minimumWidth: Theme.scaled(80)
                            Layout.maximumWidth: Layout.preferredWidth
                            model: root.playlistPickerModel
                            currentIndex: root.controller.shownPlaylist.length === 0 ? 0
                                : root.controller.playlistNames.indexOf(root.controller.shownPlaylist) + 1
                            checkable: true
                            checksEnabled: root.ticksEnabled
                            checkRevision: root.controller.tickRevision
                            checkStateOf: name => root.controller.playlistCheckState(name)
                            checkEnabledFor: name => root.controller.tickablePlaylistTracks(name) > 0
                            checkOffReason: name => root.boxOffReason(root.controller.tickablePlaylistTracks(name),
                                root.controller.writing,
                                editHost.blockedByOtherPage ? editHost.pageNameFor(editHost.editorOwner) : "",
                                root.staged, root.stickReadOnly)
                            ToolTip.visible: hovered && !popup.visible
                            ToolTip.delay: 400
                            ToolTip.text: "The playlist whose tracks are listed; a playlist's box ticks all of its tracks"
                            onPlaylistPicked: (index, modelData) => root.controller.shownPlaylist = index === 0 ? "" : modelData.name
                            onPlaylistCheckToggled: (name, checked) => root.controller.setPlaylistTicked(name, checked)
                        }
                        Item {
                            Layout.fillWidth: true
                            visible: !controlsRow.oneLine
                        }
                        Button {
                            id: stageButton
                            objectName: "stageButton"
                            highlighted: !root.staged
                            text: root.staged ? "Unstage" : "Stage Selected"
                            enabled: root.staged ? !root.controller.writing
                                : root.controller.canStage && !root.stickReadOnly && !editHost.blockedByOtherPage
                            ToolTip.visible: hovered
                            ToolTip.text: root.staged ? "Take these changes back out of the changes to save"
                                : "Stage a copy for every ticked track that would change; Save writes them"
                            onClicked: root.staged ? root.controller.unstage() : root.controller.stage()
                        }
                    }
                }

                // Helpers for the common selections, on the list shown: a
                // line of their own under the controls, on the page's left
                // line, apart from Stage. What is ticked goes below them
                // where it gets too little room beside them (#616).
                GridLayout {
                    id: selectRow
                    objectName: "selectRow"
                    readonly property bool fits: root.columnWidth >= selectButtons.oneLineWidth
                        + Math.min(summaryLabel.implicitWidth, Theme.scaled(160)) + Theme.rowSpacing
                        + tickedPlaylistsLabel.implicitWidth + 2 * columnSpacing
                    Layout.fillWidth: true
                    visible: root.usable
                    columns: fits ? 3 : 1
                    columnSpacing: Theme.tightSpacing
                    rowSpacing: Theme.tightSpacing
                    WrappingRow {
                        id: selectButtons
                        objectName: "selectButtons"
                        // Flat, so that the first one's words, on each line,
                        // are on the page's left line.
                        Layout.leftMargin: -selectAllButton.leftPadding
                        Layout.fillWidth: !selectRow.fits
                        Layout.preferredWidth: oneLineWidth
                        spacing: Theme.tightSpacing
                        // Every row the list shows ticked, as the shown
                        // playlist's box (or All tracks') ticks them; and every
                        // tick taken off. Each is off where it would change
                        // nothing, and while a batch is staged, as the row
                        // boxes are.
                        Button {
                            id: selectAllButton
                            objectName: "selectAllButton"
                            flat: true
                            text: "Select All"
                            // Asked again when the ticks move and when the
                            // library is read again (playlistNames' signal),
                            // which can change what can be ticked.
                            enabled: root.ticksEnabled && root.controller.tickRevision >= 0
                                && root.controller.playlistNames !== undefined
                                && root.controller.tickablePlaylistTracks(root.controller.shownPlaylist) > 0
                                && root.controller.playlistCheckState(root.controller.shownPlaylist) !== Qt.Checked
                            ToolTip.visible: hovered
                            ToolTip.text: root.controller.shownPlaylist.length > 0
                                ? "Tick every track of this playlist" : "Tick every track"
                            onClicked: root.controller.setPlaylistTicked(root.controller.shownPlaylist, true)
                        }
                        // The shown tracks of one kind, ticked, and the rest
                        // of them unticked. Off until every shown track's
                        // preview is in, and where it would change nothing.
                        Button {
                            objectName: "selectUneditedButton"
                            flat: true
                            text: "Select Unedited"
                            enabled: root.ticksEnabled && root.controller.statesRevision >= 0
                                && root.controller.tickRevision >= 0
                                && root.controller.shownPlaylist !== undefined
                                && root.controller.selectionCount("unedited") > 0
                            ToolTip.visible: hovered
                            ToolTip.text: "Select all but hand-edited (locked) tracks"
                            onClicked: root.controller.selectOnly("unedited")
                        }
                        Button {
                            objectName: "selectUnanalysedButton"
                            flat: true
                            text: "Select Unanalysed"
                            enabled: root.ticksEnabled && root.controller.statesRevision >= 0
                                && root.controller.tickRevision >= 0
                                && root.controller.shownPlaylist !== undefined
                                && root.controller.selectionCount("unanalysed") > 0
                            ToolTip.visible: hovered
                            ToolTip.text: "Select all tracks that have no beat grid or waveform on Engine"
                            onClicked: root.controller.selectOnly("unanalysed")
                        }
                        Button {
                            objectName: "selectNoneButton"
                            flat: true
                            text: "Select None"
                            enabled: root.ticksEnabled && root.controller.tickedCount > 0
                            ToolTip.visible: hovered
                            ToolTip.text: "Untick every track, in every playlist"
                            onClicked: root.controller.setPlaylistTicked("", false)
                        }
                    }
                    // What the ticked tracks would get, on the helpers' line
                    // rather than a line of its own: one line, the whole of
                    // it on hover. Below them it says the whole of it.
                    Label {
                        textFormat: Text.PlainText
                        id: summaryLabel
                        objectName: "summaryLabel"
                        Layout.fillWidth: true
                        Layout.leftMargin: selectRow.fits ? Theme.rowSpacing : 0
                        visible: selectRow.fits || text.length > 0
                        horizontalAlignment: selectRow.fits ? Text.AlignRight : Text.AlignLeft
                        elide: selectRow.fits ? Text.ElideRight : Text.ElideNone
                        wrapMode: selectRow.fits ? Text.NoWrap : Text.WordWrap
                        color: Theme.textMuted
                        text: root.controller.summaryText
                        ToolTip.visible: summaryHover.hovered && truncated
                        ToolTip.text: text
                        HoverHandler {
                            id: summaryHover
                        }
                    }
                    // How many playlists are ticked, which the closed combo
                    // cannot show.
                    Label {
                        textFormat: Text.PlainText
                        id: tickedPlaylistsLabel
                        objectName: "tickedPlaylistsLabel"
                        Layout.fillWidth: !selectRow.fits
                        wrapMode: selectRow.fits ? Text.NoWrap : Text.WordWrap
                        visible: text.length > 0
                        color: Theme.textMuted
                        font.pointSize: Theme.fontSmall
                        text: root.tickedPlaylistsText
                    }
                }

                // Why ticked tracks are left alone, and the save's state.
                GridLayout {
                    id: summaryRow
                    objectName: "summaryRow"
                    Layout.fillWidth: true
                    // Gone, spacing and all, when everything in it has
                    // folded away or has nothing to say.
                    // (Their own conditions, not their `visible`: that is
                    // false while this row is hidden, and it would stay so.)
                    visible: root.usable && ((leftAloneLabel.text.length > 0 && headerCollapse.progress < 1) || root.staged
                        || undoOffered)
                    readonly property bool undoOffered: editHost.session !== null && editHost.session.canUndo === true
                    // Below the reasons where those get too little room (#616).
                    readonly property bool fits: root.columnWidth >= Theme.scaled(200) + columnSpacing + saveState.oneLineWidth
                    columns: fits ? 2 : 1
                    columnSpacing: Theme.rowSpacing
                    rowSpacing: Theme.tightSpacing
                    ColumnLayout {
                        Layout.fillWidth: true
                        Layout.alignment: Qt.AlignVCenter
                        spacing: 2
                        // A note, not a control: it folds away with the
                        // explanation when the list is scrolled.
                        Label {
                            textFormat: Text.PlainText
                            id: leftAloneLabel
                            objectName: "leftAloneLabel"
                            Layout.fillWidth: true
                            Layout.preferredHeight: implicitHeight * (1 - headerCollapse.progress)
                            visible: text.length > 0 && headerCollapse.progress < 1
                            opacity: 1 - headerCollapse.progress
                            clip: true
                            wrapMode: Text.WordWrap
                            color: Theme.textMuted
                            font.pointSize: Theme.fontSmall
                            text: root.controller.leftAloneText
                        }
                    }
                    WrappingRow {
                        id: saveState
                        visible: root.staged || summaryRow.undoOffered
                        Layout.fillWidth: !summaryRow.fits
                        Layout.preferredWidth: oneLineWidth
                        Label {
                            textFormat: Text.PlainText
                            objectName: "stagedNote"
                            height: saveState.lineHeight
                            verticalAlignment: Text.AlignVCenter
                            visible: root.staged
                            text: "staged, not saved yet"
                            color: Theme.warnText
                        }
                        Button {
                            id: undoLastSaveButton
                            objectName: "undoLastSaveButton"
                            height: saveState.lineHeight
                            text: "Undo Last Save"
                            visible: summaryRow.undoOffered
                            enabled: !editHost.writing && !editHost.dirty
                            ToolTip.visible: hovered
                            ToolTip.text: "Revert the last save: restores every file it touched to what it was before"
                            onClicked: editHost.session.undoLastSave()
                        }
                    }
                }

                // The way back from a copy, for the ticked tracks: two
                // secondary actions, on the right, or below the note where
                // that gets too little room beside them (#616).
                GridLayout {
                    id: engineAnalysisRow
                    objectName: "engineAnalysisRow"
                    readonly property bool fits: root.columnWidth >= Theme.scaled(200) + columnSpacing + engineActions.oneLineWidth
                    Layout.fillWidth: true
                    visible: root.usable && root.controller.tickedCount > 0
                    columns: fits ? 2 : 1
                    columnSpacing: Theme.rowSpacing
                    rowSpacing: Theme.tightSpacing
                    // A note beside the two actions: it folds away with the
                    // explanation when the list is scrolled, the actions stay.
                    Label {
                        textFormat: Text.PlainText
                        objectName: "engineAnalysisLabel"
                        Layout.fillWidth: true
                        // Folded to nothing rather than hidden, so it keeps
                        // its width and the actions stay on the right.
                        Layout.preferredHeight: implicitHeight * (1 - headerCollapse.progress)
                        opacity: 1 - headerCollapse.progress
                        clip: true
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        font.pointSize: Theme.fontSmall
                        text: root.controller.engineAnalysisText
                        ToolTip.visible: engineAnalysisHover.hovered && root.controller.engineAnalysisTip !== ""
                        ToolTip.delay: 400
                        ToolTip.text: root.controller.engineAnalysisTip
                        HoverHandler {
                            id: engineAnalysisHover
                        }
                    }
                    WrappingRow {
                        id: engineActions
                        Layout.fillWidth: !engineAnalysisRow.fits
                        Layout.preferredWidth: oneLineWidth
                        Button {
                            objectName: "restoreButton"
                            text: "Restore Engine's Analysis"
                            enabled: !root.staged && root.controller.canRestore && !root.stickReadOnly
                                && !editHost.blockedByOtherPage
                            ToolTip.visible: hovered
                            ToolTip.text: "Stage putting back the player's own analysis, kept on the stick when a "
                                + "copy replaced it, for every ticked track that has it; Save writes it"
                            onClicked: root.controller.stageRestore()
                        }
                        Button {
                            objectName: "letPlayerAnalyseButton"
                            text: "Let the Player Analyse Again"
                            enabled: !root.staged && root.controller.canLetPlayerAnalyse && !root.stickReadOnly
                                && !editHost.blockedByOtherPage
                            ToolTip.visible: hovered
                            ToolTip.text: "Stage marking every ticked track the player has analysed so that it "
                                + "analyses it anew when it is next loaded; Save writes it. The player's own "
                                + "analysis is kept on the stick first and can be put back until the player has analysed "
                                + "them"
                            onClicked: root.controller.stageLetPlayerAnalyse()
                        }
                    }
                }
                // A beat grid locked or moved on the player is the DJ's own
                // (#633): the player is only asked to analyse those tracks
                // again with this ticked, for the number it gives.
                SeabassCheckBox {
                    objectName: "includeEditedCheckBox"
                    Layout.fillWidth: true
                    Layout.maximumWidth: implicitWidth
                    leftPadding: 0
                    visible: root.usable && root.controller.editedTickedCount > 0
                    text: root.controller.includeEditedText
                    checked: root.controller.includeEditedGrids
                    enabled: root.ticksEnabled
                    ToolTip.visible: includeEditedHover.hovered
                    ToolTip.delay: 400
                    ToolTip.text: root.staged ? "Unstage to change what the player analyses again"
                        : "Let the Player Analyse Again also takes tracks whose beat grid the DJ locked or moved on the "
                          + "player, or cannot be read. Off, they stay as they are.\n" + root.controller.engineAnalysisTip
                    onToggled: {
                        root.controller.includeEditedGrids = checked;
                        checked = Qt.binding(() => root.controller.includeEditedGrids);
                    }
                    HoverHandler {
                        id: includeEditedHover
                    }
                }
            }
        }
    }

    ColumnLayout {
        id: body
        objectName: "pageBody"
        anchors.fill: parent
        anchors.margins: Theme.pageMargin
        spacing: Theme.sectionSpacing

        Label {
            textFormat: Text.PlainText
            objectName: "errorLabel"
            Layout.fillWidth: true
            visible: text.length > 0
            wrapMode: Text.WordWrap
            color: Theme.danger
            text: root.controller.errorMessage
        }
        Label {
            textFormat: Text.PlainText
            objectName: "engineTooOldLabel"
            Layout.fillWidth: true
            visible: root.controller.engineTooOld
            wrapMode: Text.WordWrap
            color: Theme.warnText
            text: "This Engine library was made by Engine 1.x, whose beat grids and waveforms Seabass does not write. "
                + "Once Engine DJ has updated the library, they can be copied here."
        }
        Label {
            textFormat: Text.PlainText
            objectName: "readOnlyLabel"
            Layout.fillWidth: true
            visible: root.usable && root.stickReadOnly
            wrapMode: Text.WordWrap
            color: Theme.warnText
            text: "This stick cannot be written to. Library Health says why, and what to do. "
                + "Until then nothing can be copied onto it."
        }
        Label {
            textFormat: Text.PlainText
            objectName: "ledgerWarningLabel"
            Layout.fillWidth: true
            visible: text.length > 0
            wrapMode: Text.WordWrap
            color: Theme.warnText
            text: root.controller.ledgerWarning
        }
        // Tracks listed that have no Engine row: sync first.
        Label {
            id: notInEngineLabel
            objectName: "notInEngineLabel"
            Layout.fillWidth: true
            visible: root.usable && root.controller.notInEngineShown > 0
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            textFormat: Text.StyledText
            linkColor: Theme.accent
            text: root.controller.notInEngineText
            onLinkActivated: editHost.requestLeave(() => root.rekordboxExportSyncRequested(
                root.stickLabel, root.rekordboxPath, root.enginePath))
            HoverHandler {
                cursorShape: notInEngineLabel.hoveredLink.length > 0 ? Qt.PointingHandCursor : Qt.ArrowCursor
            }
        }
        Label {
            textFormat: Text.PlainText
            objectName: "nothingMatchedLabel"
            Layout.fillWidth: true
            visible: root.usable && root.controller.matchedCount === 0
            wrapMode: Text.WordWrap
            text: "No track is in both libraries, so there is nothing to copy."
        }
        Label {
            textFormat: Text.PlainText
            objectName: "noPlaylistsLabel"
            Layout.fillWidth: true
            visible: root.usable && root.controller.playlistNames.length === 0
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            text: "This rekordbox export has no playlists. All tracks lists every track in it."
        }

        // The one bar of a preview batch: the tracks being checked. It says
        // what the page does with them (#135), as a preview: each track's
        // data is converted to see what syncing it would change, and
        // nothing is written (a save has its own dialog).
        ProgressReport {
            id: previewProgress
            objectName: "previewProgress"
            Layout.fillWidth: true
            // Done, it fades out rather than vanishing; it comes back at
            // once.
            readonly property bool active: root.controller.previewBusy && root.controller.previewTotal > 0
            opacity: active ? 1 : 0
            // Its room goes as it fades, so the list slides up rather than
            // jumping when it is gone.
            Layout.preferredHeight: implicitHeight * opacity
            visible: opacity > 0
            // Animated only from shown (fading out); from hidden it is at
            // once whole.
            Behavior on opacity {
                enabled: previewProgress.opacity > 0.5
                NumberAnimation { duration: Theme.fadeTransitionDuration }
            }
            unitsDone: root.controller.previewCurrent
            unitsTotal: root.controller.previewTotal
            unitName: "tracks"
            // Only the parts ticked above are named.
            currentItem: "Converting "
                + (root.controller.grids && !root.controller.waveforms ? "beat grid"
                   : root.controller.waveforms && !root.controller.grids ? "waveform"
                   : "waveform and beat grid")
                + " data to check what syncing would change..."
        }

        // A write on this stick holds the checks and the rows' waveforms
        // back (#371): the rows say "Checking", and this says why and that
        // nothing needs doing. Only while something is held.
        Label {
            textFormat: Text.PlainText
            objectName: "readsHeldLabel"
            Layout.fillWidth: true
            visible: root.usable && root.controller.readsHeld
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            text: "Seabass is writing to this stick right now. The checks and waveforms go on by themselves once that "
                + "is done."
        }

        // The Damaged badge's repair while it runs (#366): the track being
        // analysed again and how far along it is, so a run is never
        // invisible. Its refusal and outcome come as dialogs above.
        RowLayout {
            objectName: "repairProgressRow"
            Layout.fillWidth: true
            visible: root.repairing
            spacing: Theme.rowSpacing
            SeabassBusyIndicator {
                running: root.repairing
                implicitWidth: Theme.scaled(20)
                implicitHeight: Theme.scaled(20)
                Layout.alignment: Qt.AlignVCenter
            }
            Label {
                textFormat: Text.PlainText
                objectName: "repairProgressLabel"
                Layout.fillWidth: true
                elide: Text.ElideRight
                color: Theme.textMuted
                text: damagedRepairer.reanalysingTrack.length > 0
                    ? qsTr("Analysing \"%1\" again...").arg(damagedRepairer.reanalysingTrack)
                    : qsTr("Analysing again...")
            }
            ProgressTrack {
                objectName: "repairProgressBar"
                visible: damagedRepairer.progressPlanned
                barHeight: Theme.scaled(6)
                Layout.preferredWidth: Theme.scaled(160)
                Layout.alignment: Qt.AlignVCenter
                to: 1
                value: damagedRepairer.progressFraction
            }
        }

        ListView {
            id: trackList
            objectName: "trackList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: root.usable
            clip: true
            model: root.controller.tracks
            bottomMargin: editHost.saveClearance
            spacing: 0
            interactive: contentHeight > height
            ScrollBar.vertical: BigScrollBar {}

            delegate: MetadataTrackDelegate {
                id: trackRow
                // The roles by name would shadow the delegate's own
                // title and artist, so the row reads them off `model`.
                required property var model
                readonly property string rekordboxId: trackRow.model.rekordboxId
                readonly property bool matched: trackRow.model.matched
                readonly property bool pending: trackRow.model.pending
                objectName: "trackRow_" + rekordboxId
                // BigScrollBar overlays the list: the row stops short of it.
                width: trackList.width - Theme.scaled(10)
                title: trackRow.model.title
                artist: trackRow.model.artist
                artworkUrl: trackRow.model.artworkUrl.length > 0 ? trackRow.model.artworkUrl
                                                                 : trackRow.model.fallbackArtworkUrl
                readonly property bool conflict: trackRow.model.conflict
                // A conflict row cannot be ticked, but one ticked where the
                // lists agree can be unticked.
                selectable: trackRow.matched && root.ticksEnabled && (!trackRow.conflict || trackRow.model.ticked)
                reserveSelectionSpace: true
                selected: trackRow.model.ticked
                selectTooltip: trackRow.conflict ? "rekordbox export and OneLibrary disagree about this track in this playlist"
                    : trackRow.matched ? "Copy this track's beat grid and waveform"
                    : qsTr("Not in the %1 yet: sync the libraries first").arg(FormatLabels.engineDjLibrary)
                onSelectionToggled: selected => root.controller.setTicked(trackRow.rekordboxId, selected)

                // The cover plays rekordbox's copy of the track (#133),
                // as the row's waveform does when it opens it zoomed.
                // The track as it is loaded, so the cover and the
                // player name it by the same library path.
                readonly property var playTrack: trackRow.rekordboxId.length > 0
                    ? root.controller.zoomTrack(trackRow.rekordboxId) : ({})
                playbackController: root.playbackController
                playSource: ({format: trackRow.playTrack.format || "", libraryPath: trackRow.playTrack.libraryPath || "",
                              sourceId: trackRow.playTrack.sourceId || ""})
                playFilePath: trackRow.analysis.playable === true ? trackRow.playTrack.filePath || "" : ""
                trackFilePath: trackRow.playTrack.filePath || ""
                playUnavailableText: trackRow.analysis.ready === true ? "No audio file on the stick for this track" : ""
                onPlayRequested: {
                    const t = trackRow.playTrack;
                    root.playbackController.load(t.format, t.libraryPath, t.sourceId, t.filePath, t.title, t.artist,
                                                 t.artworkPath || "", t.cues || [], t.fallbackArtworkPath || "", true,
                                                 t.bpm || 0, t.key || "");
                }

                // rekordbox's analysis of the track, for its small
                // waveform: asked for while the row is built, let go
                // when it goes, read off the GUI thread (see
                // requestRowAnalysis()). `analysisId` is the track
                // `analysis` is of: an answer for any other track is
                // never taken.
                property var analysis: ({ready: false})
                property string analysisId: ""
                property string askedFor: ""
                function takeAnalysis() {
                    trackRow.analysisId = trackRow.rekordboxId;
                    trackRow.analysis = root.controller.rowAnalysis(trackRow.rekordboxId);
                }
                function ask() {
                    if (trackRow.askedFor !== trackRow.rekordboxId) {
                        if (trackRow.askedFor.length > 0) {
                            root.controller.releaseRowAnalysis(trackRow.askedFor);
                        }
                        trackRow.askedFor = trackRow.rekordboxId;
                    }
                    root.controller.requestRowAnalysis(trackRow.rekordboxId);
                    trackRow.takeAnalysis();
                }
                onRekordboxIdChanged: {
                    trackRow.ask();
                    trackRow.askEngine();
                }
                // Built and holding what was already read: from now on
                // an answer arriving blends in (rowWaveform).
                property bool built: false
                Component.onCompleted: {
                    trackRow.ask();
                    trackRow.askEngine();
                    trackRow.built = true;
                }
                Component.onDestruction: {
                    // The page itself may be going (Back during a save,
                    // #371): its controller goes with it, nothing to tell.
                    const controller = root ? root.controller : null;
                    if (!controller) {
                        return;
                    }
                    if (trackRow.askedFor.length > 0) {
                        controller.releaseRowAnalysis(trackRow.askedFor);
                    }
                    if (trackRow.engineAskedFor.length > 0) {
                        controller.releaseEngineAnalysis(trackRow.engineAskedFor);
                    }
                }
                Connections {
                    target: root.controller
                    function onRowAnalysisReady(id) {
                        if (id === trackRow.rekordboxId) {
                            trackRow.takeAnalysis();
                        }
                    }
                    function onRowAnalysesStale() { trackRow.ask(); }
                }

                // Opened by a click on the row: rekordbox's analysis
                // over the Engine library's, on one time axis, each
                // with its grid, and what differs between the grids in
                // words. One row open at a time. Engine's side is read
                // only for the open row (requestEngineAnalysis()).
                expanded: root.openTrackId.length > 0 && root.openTrackId === trackRow.rekordboxId
                onExpandToggled: root.openTrackId = trackRow.expanded ? "" : trackRow.rekordboxId
                property var engineSide: ({ready: false})
                property string engineAskedFor: ""
                function askEngine() {
                    const want = trackRow.expanded ? trackRow.rekordboxId : "";
                    if (trackRow.engineAskedFor !== want && trackRow.engineAskedFor.length > 0) {
                        root.controller.releaseEngineAnalysis(trackRow.engineAskedFor);
                    }
                    trackRow.engineAskedFor = want;
                    if (want.length > 0) {
                        root.controller.requestEngineAnalysis(want);
                    }
                    trackRow.engineSide = want.length > 0 ? root.controller.engineAnalysis(want) : {ready: false};
                }
                onExpandedChanged: trackRow.askEngine()
                // A delegate built for the open row (scrolled back into
                // view, or the list rebuilt after a read) starts
                // expanded, and onExpandedChanged does not run for the
                // value it starts with; one reused for another track
                // asks for that one's.
                // (askEngine() is called from the row's own
                // onRekordboxIdChanged and Component.onCompleted above,
                // and let go in its Component.onDestruction.)
                Connections {
                    target: root.controller
                    function onEngineAnalysisReady(id) {
                        if (id === trackRow.engineAskedFor) {
                            trackRow.engineSide = root.controller.engineAnalysis(id);
                        }
                    }
                    function onRowAnalysesStale() {
                        if (trackRow.expanded) {
                            trackRow.askEngine();
                        }
                    }
                }
                // rekordbox's grid in figures, on Engine's timeline: once
                // both sides are in (the shift comes with Engine's).
                readonly property var rekordboxGrid: trackRow.analysis.ready === true
                    && trackRow.engineSide.ready === true
                    ? root.controller.rowGridFacts(trackRow.analysisId) : ({ready: false})

                expandedItems: [
                    ColumnLayout {
                        id: comparison
                        objectName: "analysisComparison"
                        Layout.fillWidth: true
                        spacing: Theme.tightSpacing
                        readonly property real laneHeight: Math.round(Theme.scaled(56))

                        Label {
                            textFormat: Text.PlainText
                            objectName: "comparisonSummary"
                            Layout.fillWidth: true
                            wrapMode: Text.Wrap
                            color: Theme.text
                            text: root.comparisonText(trackRow.matched, trackRow.rekordboxGrid, trackRow.engineSide)
                        }
                        Label {
                            textFormat: Text.PlainText
                            Layout.fillWidth: true
                            text: "rekordbox" + root.gridFactsText(trackRow.rekordboxGrid)
                            color: Theme.textMuted
                            font.pointSize: Theme.fontSmall
                        }
                        WaveformView {
                            id: rekordboxLane
                            objectName: "comparisonRekordbox"
                            Layout.fillWidth: true
                            Layout.preferredHeight: comparison.laneHeight
                            gridStyle: "lines"
                            beatsSelected: true
                            // On Engine's timeline, as Engine's lane: an
                            // MP3's waveform and grid moved by its lead-in
                            // (rowGridFacts().shiftMs), so a grid copied
                            // across lines up with the copy.
                            readonly property bool ready: trackRow.rekordboxGrid.ready === true
                            readonly property int columnCount: rekordboxLane.ready && trackRow.analysis.columns
                                ? trackRow.analysis.columns.byteLength / 3 : 0
                            columnBytes: rekordboxLane.ready ? trackRow.analysis.columns : null
                            look: rekordboxLane.ready ? trackRow.analysis.look || "" : ""
                            trackDurationMs: rekordboxLane.ready ? trackRow.analysis.durationMs : 0
                            columnMs: rekordboxLane.columnCount > 0
                                ? trackRow.analysis.durationMs / rekordboxLane.columnCount : 0
                            columnStartMs: rekordboxLane.ready ? trackRow.rekordboxGrid.shiftMs || 0 : 0
                            beatData: rekordboxLane.ready && rekordboxLane.width > 0
                                ? root.controller.comparisonBeatTicks(trackRow.analysisId, rekordboxLane.width) : []
                            // Drawn once both sides are in (the shift comes
                            // with Engine's): until then it is reading,
                            // not missing.
                            missingText: trackRow.analysis.ready !== true || trackRow.engineSide.ready !== true
                                ? "Reading..." : "rekordbox has no analysis of this track"
                            // Where rekordbox's copy of the track is damaged
                            // (#197): its own file, the stick's ledger.
                            readonly property var damageMarks: root.damageMarksOf(trackRow.playTrack.format,
                                trackRow.playTrack.libraryPath || root.rekordboxPath, trackRow.playTrack.filePath)
                            damageRemark: rekordboxLane.damageMarks.remark || ""
                            damageAtMs: rekordboxLane.damageMarks.damagedAtMs !== undefined
                                ? rekordboxLane.damageMarks.damagedAtMs : -1
                            damageUnreadableFromMs: rekordboxLane.damageMarks.unreadableFromMs !== undefined
                                ? rekordboxLane.damageMarks.unreadableFromMs : -1
                            // A click opens rekordbox's waveform zoomed,
                            // as the row's small one does.
                            readonly property bool opensZoom: rekordboxLane.ready && rekordboxLane.hasWaveform
                                && trackRow.analysis.playable === true && rekordboxLane.trackDurationMs > 0
                                && root.playbackController !== null
                            pointerShape: rekordboxLane.opensZoom ? Qt.PointingHandCursor : Qt.ArrowCursor
                            onPositionClicked: {
                                if (rekordboxLane.opensZoom) {
                                    root.openZoom(trackRow.analysisId, "rekordbox");
                                }
                            }
                            // The waveform's file is damaged (#366): the
                            // badge on the lane, but only where no waveform
                            // is drawn, so a lane with one never starts a
                            // check.
                            DamagedWaveformBadge {
                                objectName: "rekordboxLaneDamagedBadge"
                                anchors.right: parent.right
                                anchors.verticalCenter: parent.verticalCenter
                                damageState: {
                                    DamagedAnalysisMarks.revision;
                                    const t = trackRow.playTrack;
                                    return !rekordboxLane.hasWaveform && (t.filePath || "").length > 0
                                        ? DamagedAnalysisMarks.stateFor(t.format || "rekordbox",
                                                                        t.libraryPath || root.rekordboxPath, t.filePath)
                                        : "";
                                }
                                filePath: trackRow.playTrack.filePath || ""
                                rekordboxPath: root.rekordboxPath
                                enginePath: root.enginePath
                                repairer: damagedRepairer
                                experimental: root.appSettingsController !== null
                                    && root.appSettingsController.experimentalFeaturesEnabled === true
                            }
                        }
                        Label {
                            textFormat: Text.PlainText
                            Layout.fillWidth: true
                            text: FormatLabels.label("engine") + root.gridFactsText(trackRow.engineSide)
                            color: Theme.textMuted
                            font.pointSize: Theme.fontSmall
                        }
                        WaveformView {
                            id: engineLane
                            objectName: "comparisonEngine"
                            Layout.fillWidth: true
                            Layout.preferredHeight: comparison.laneHeight
                            gridStyle: "lines"
                            beatsSelected: true
                            // Drawn as Engine draws it, as every view
                            // draws Engine's analysis, at full strength.
                            // The grid's lines are the same in every look.
                            look: trackRow.engineSide.look || "engine"
                            unplayedOpacity: 1
                            readonly property bool ready: trackRow.engineSide.ready === true
                            columnBytes: engineLane.ready ? trackRow.engineSide.columns : null
                            trackDurationMs: engineLane.ready ? trackRow.engineSide.durationMs : 0
                            beatData: engineLane.ready && engineLane.width > 0
                                ? root.controller.engineBeatTicks(trackRow.engineAskedFor, engineLane.width) : []
                            missingText: !engineLane.ready ? "Reading..."
                                : trackRow.engineSide.readFailed === true ? "Engine's analysis could not be read"
                                : trackRow.engineSide.hasEngineTrack !== true ? qsTr("Not in the %1").arg(FormatLabels.engineDjLibrary)
                                : "Engine has no waveform for this track"
                            // Where Engine's own copy of the track is
                            // damaged (#197): its file in the Engine library.
                            readonly property var damageMarks: root.damageMarksOf("engine", root.enginePath,
                                engineLane.zoomTrack.filePath || "")
                            damageRemark: engineLane.damageMarks.remark || ""
                            damageAtMs: engineLane.damageMarks.damagedAtMs !== undefined
                                ? engineLane.damageMarks.damagedAtMs : -1
                            damageUnreadableFromMs: engineLane.damageMarks.unreadableFromMs !== undefined
                                ? engineLane.damageMarks.unreadableFromMs : -1
                            // A click opens Engine's own copy of the track
                            // zoomed: its waveform, grid and cues.
                            readonly property var zoomTrack: engineLane.ready && engineLane.hasWaveform
                                ? root.controller.engineZoomTrack(trackRow.engineAskedFor) : ({})
                            readonly property bool opensZoom: trackRow.engineSide.playable === true
                                && engineLane.zoomTrack.filePath !== undefined && engineLane.trackDurationMs > 0
                                && root.playbackController !== null
                            pointerShape: engineLane.opensZoom ? Qt.PointingHandCursor : Qt.ArrowCursor
                            onPositionClicked: {
                                if (engineLane.opensZoom) {
                                    root.openZoom(trackRow.engineAskedFor, "engine");
                                }
                            }
                        }
                    }
                ]

                // One label, on the title's line: the beat grid's and the
                // waveform's states said once (the model's `state`), the
                // reasons on hover. "Checking" while the preview is out.
                titleItems: [
                    Label {
                        textFormat: Text.PlainText
                        objectName: "pendingLabel"
                        visible: trackRow.pending && trackRow.matched
                        text: "Checking"
                        color: Theme.textMuted
                        font.pointSize: Theme.fontTiny
                        font.italic: true
                    },
                    StatusBadge {
                        id: stateBadge
                        objectName: "stateBadge"
                        readonly property bool shown: !trackRow.pending && trackRow.model.state.length > 0
                        visible: stateBadge.shown
                        // Blended in when its check comes back, as the
                        // row's waveform is: a page of rows whose states
                        // arrive together does not switch them all on at
                        // once. Always from nothing, by an animation
                        // started on its arrival (a binding with a
                        // Behavior left a fade out cut short to start the
                        // next one part way). A row built with its state
                        // worked out shows it at once (trackRow.built).
                        onShownChanged: {
                            if (stateBadge.shown && trackRow.built) {
                                stateArrival.restart();
                            }
                        }
                        NumberAnimation {
                            id: stateArrival
                            target: stateBadge
                            property: "opacity"
                            from: 0
                            to: 1
                            duration: Theme.arrivalTransitionDuration
                            easing.type: Easing.OutCubic
                        }
                        label: trackRow.model.state
                        badgeColor: root.toneColor(trackRow.model.stateTone)
                        tooltipText: trackRow.model.stateTip
                    }
                ]
                actionItems: [
                    // #453: the kept analysis left for cue points set on
                    // today's grid; this row's own way to put it back.
                    Button {
                        objectName: "restoreAnywayButton"
                        visible: trackRow.model.restoreAnyway === true
                        text: "Restore the grid anyway"
                        enabled: root.controller.stagedCount === 0
                        Layout.alignment: Qt.AlignVCenter
                        ToolTip.visible: restoreAnywayHover.hovered
                        ToolTip.delay: 400
                        ToolTip.text: trackRow.model.note
                        onClicked: root.controller.stageRestoreAnyway(trackRow.rekordboxId)
                        HoverHandler { id: restoreAnywayHover }
                    },
                    // rekordbox's waveform and beat grid, what copying
                    // would put on the player: as wide on every row
                    // whether it has one or not, so the columns beside
                    // it line up, and lower than the text beside it, so
                    // the row is no taller. A click opens it zoomed in,
                    // the track loaded into the player, where there is
                    // a file to play.
                    Item {
                        objectName: "rowWaveformSlot"
                        visible: root.rowWaveformWidth > 0
                        Layout.preferredWidth: root.rowWaveformWidth
                        Layout.preferredHeight: root.rowWaveformHeight
                        Layout.alignment: Qt.AlignVCenter
                        WaveformView {
                            id: rowWaveform
                            objectName: "rowSourceWaveform"
                            anchors.fill: parent
                            readonly property string trackId: trackRow.analysisId
                            readonly property bool shown: trackRow.analysis.ready === true && rowWaveform.hasWaveform
                            visible: rowWaveform.shown
                            // Blended in when its read comes back, so a
                            // page of rows filling in does not flicker.
                            // A row built with its answer already there
                            // (scrolled back to) shows it at once: the
                            // fade is armed only once the row is built
                            // and has taken what was there.
                            opacity: rowWaveform.shown ? 1 : 0
                            Behavior on opacity {
                                enabled: trackRow.built
                                NumberAnimation {
                                    duration: Theme.arrivalTransitionDuration
                                    easing.type: Easing.OutCubic
                                }
                            }
                            gridStyle: "lines"
                            columnBytes: trackRow.analysis.ready === true ? trackRow.analysis.columns : null
                            look: trackRow.analysis.ready === true ? trackRow.analysis.look || "" : ""
                            trackDurationMs: trackRow.analysis.ready === true ? trackRow.analysis.durationMs : 0
                            beatsSelected: true
                            beatData: trackRow.analysis.ready === true
                                ? root.controller.rowBeatTicks(trackRow.analysisId, rowWaveform.width) : []
                            // Where the track's audio is damaged (#197):
                            // rekordbox's copy of it, the stick's ledger.
                            readonly property var damageMarks: root.damageMarksOf(trackRow.playTrack.format,
                                trackRow.playTrack.libraryPath || root.rekordboxPath, trackRow.playTrack.filePath)
                            damageRemark: rowWaveform.damageMarks.remark || ""
                            damageAtMs: rowWaveform.damageMarks.damagedAtMs !== undefined
                                ? rowWaveform.damageMarks.damagedAtMs : -1
                            damageUnreadableFromMs: rowWaveform.damageMarks.unreadableFromMs !== undefined
                                ? rowWaveform.damageMarks.unreadableFromMs : -1
                            readonly property bool opensZoom: rowWaveform.visible
                                && trackRow.analysis.playable === true && rowWaveform.trackDurationMs > 0
                                && root.playbackController !== null
                            pointerShape: rowWaveform.opensZoom ? Qt.PointingHandCursor : Qt.ArrowCursor
                            onPositionClicked: {
                                if (rowWaveform.opensZoom) {
                                    root.openZoom(trackRow.analysisId, "both");
                                }
                            }
                        }
                        // The waveform's file is damaged (#366): the badge
                        // on the row's own waveform, as on the lane above.
                        // Beside the waveform view, not in it: the view is
                        // invisible while it draws no waveform, and a child
                        // of an invisible item never shows.
                        DamagedWaveformBadge {
                            objectName: "rowWaveformDamagedBadge"
                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            damageState: {
                                DamagedAnalysisMarks.revision;
                                const t = trackRow.playTrack;
                                return !rowWaveform.hasWaveform && (t.filePath || "").length > 0
                                    ? DamagedAnalysisMarks.stateFor(t.format || "rekordbox",
                                                                    t.libraryPath || root.rekordboxPath, t.filePath)
                                    : "";
                            }
                            filePath: trackRow.playTrack.filePath || ""
                            rekordboxPath: root.rekordboxPath
                            enginePath: root.enginePath
                            repairer: damagedRepairer
                            experimental: root.appSettingsController !== null
                                && root.appSettingsController.experimentalFeaturesEnabled === true
                        }
                    },
                    Label {
                        textFormat: Text.PlainText
                        objectName: "bpmLabel"
                        visible: trackRow.model.bpm > 0
                        text: root.formatBpm(trackRow.model.bpm) + " BPM"
                        color: Theme.textMuted
                        font.family: Theme.dataFamily
                        font.pointSize: Theme.fontSmall
                    },
                    KeyBadge {
                        objectName: "keyBadge"
                        visible: trackRow.model.keyName.length > 0
                        keyName: trackRow.model.keyName
                        notation: root.appSettingsController ? root.appSettingsController.keyNotation : "camelot"
                    }
                ]
            }
        }
    }

    // A row's waveform: up to rowWaveformMaximumWidth, narrower on a
    // narrow page and none at all where the title column would have too
    // little left (the title and its label need it more). Taken from
    // the page's width, not the list's: it is then known before the rows
    // are laid out again, and the title column beside it moves once per
    // change of width. As tall as the expanded
    // waveform of a metadata row, below the height of the row's text.
    readonly property real rowWaveformMaximumWidth: Theme.scaled(160)
    readonly property real rowWaveformWidth: {
        const room = Math.round(Math.min(root.rowWaveformMaximumWidth, (root.width - Theme.scaled(640)) / 2));
        return room >= Theme.scaled(64) ? room : 0;
    }
    readonly property real rowWaveformHeight: Math.round(Theme.scaled(32))

    // The row opened for comparing, by rekordbox id; empty for none.
    property string openTrackId: ""

    // A grid's figures after a lane's name: its tempo and where its first
    // downbeat is.
    function gridFactsText(facts) {
        if (!facts || facts.ready !== true) {
            return "";
        }
        if (facts.hasGrid !== true) {
            return ", no beat grid";
        }
        return ", " + facts.bpm.toFixed(2) + " BPM, first downbeat at "
            + (facts.firstDownbeatMs / 1000).toFixed(3) + " s";
    }

    // What differs between the two grids, in one sentence. The offset is
    // taken within one beat of rekordbox's grid (grids a whole number of
    // beats apart put the same lines in the same places); a downbeat on
    // another beat of the bar is said separately.
    function comparisonText(matched, rekordbox, engine) {
        if (!matched) {
            return qsTr("Not in the %1 yet: there is nothing to compare with.").arg(FormatLabels.engineDjLibrary);
        }
        if (!rekordbox || rekordbox.ready !== true || !engine || engine.ready !== true) {
            return "Reading both analyses...";
        }
        if (engine.readFailed === true) {
            return "Engine's analysis of this track could not be read. Is the stick still there?";
        }
        if (engine.hasEngineTrack !== true) {
            return qsTr("Not in the %1 yet: there is nothing to compare with.").arg(FormatLabels.engineDjLibrary);
        }
        if (rekordbox.hasGrid !== true && engine.hasGrid !== true) {
            return "Neither library has a beat grid for this track.";
        }
        if (rekordbox.hasGrid !== true) {
            return "rekordbox has no beat grid for this track; Engine has one.";
        }
        if (engine.hasGrid !== true) {
            return "Engine has no beat grid for this track yet.";
        }
        const parts = [];
        const tempo = engine.bpm - rekordbox.bpm;
        if (Math.abs(tempo) >= 0.005) {
            parts.push("Engine's tempo is " + Math.abs(tempo).toFixed(2) + " BPM "
                       + (tempo > 0 ? "faster" : "slower"));
        }
        if (engine.shiftUnknown === true) {
            // Without the lead-in the two timelines cannot be lined up:
            // the tempo still compares, the places of the beats do not.
            parts.push("where the beats fall is not compared: this MP3's lead-in could not be read");
            const said = parts.join("; ");
            return said.charAt(0).toUpperCase() + said.slice(1) + ".";
        }
        const beatMs = 60000 / rekordbox.bpm;
        const apart = engine.firstDownbeatMs - rekordbox.firstDownbeatMs;
        let phase = apart - Math.round(apart / beatMs) * beatMs;
        if (Math.abs(phase) >= 1) {
            parts.push("Engine's beats fall " + Math.round(Math.abs(phase)) + " ms "
                       + (phase > 0 ? "later" : "earlier"));
        }
        const beatsApart = Math.round(apart / beatMs);
        if (((beatsApart % 4) + 4) % 4 !== 0) {
            parts.push("Engine's bars start on another beat");
        }
        if (parts.length === 0) {
            return "The two beat grids agree.";
        }
        return parts.join("; ") + ".";
    }

    // One zoomed waveform for the page, opened from a row's waveform.
    // It has both sides of the track (#131): opened from a comparison
    // lane it shows that side, from the row's own waveform both, one
    // above the other; its box switches between them.
    WaveformZoomPopup {
        id: zoomPopup
        playbackController: root.playbackController
        settings: root.appSettingsController
        sides: zoomSides.sides
        // Closed: a read of its detail under way stops.
        onClosed: zoomSides.close()
    }
    // The popup's two sides and what they ask of the controller.
    StickZoomSides {
        id: zoomSides
        controller: root.controller
        popup: zoomPopup
    }
    // Opens the popup on a track: "rekordbox" or "engine" for that side's
    // copy, "both" for the two stacked (rekordbox's copy in the player).
    function openZoom(id, view) {
        zoomSides.open(id, view);
    }

    BusyOverlay {
        anchors.fill: parent
        busy: root.controller.loading
        current: root.controller.loadCurrent
        total: root.controller.loadTotal
        label: root.controller.loadLabel.length > 0 ? root.controller.loadLabel : "Reading the libraries..."
        cancellable: true
        onCancelRequested: root.controller.cancelLoad()
    }
}
