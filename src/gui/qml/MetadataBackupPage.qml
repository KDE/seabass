// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Metadata Backup: read what the DJ added to a stick's tracks into a
// database on this computer, and browse what is in there.
//
// The two halves sit on one page on purpose. "Back up" and "look at what
// I have backed up" are the same question asked before and after, and a
// browse view on its own page would be a place nobody visits until
// something has already gone wrong.
//
// One list answers both, and the source picker chooses which question it
// is answering. Pick a stick and the list is that stick measured against
// the store -- only the tracks a backup would actually change, ticked to
// add. Pick the local database and it is the store itself, ticked to
// forget. Two lists side by side was the alternative and it made a tall
// page where the thing you were looking at was never the whole width.
//
// Nothing here writes to a stick. Putting metadata back is a different
// page, linked from the line at the top, because it is a different
// decision. But the shape is the standard one either way: nothing
// happens until Save, the button says what it would do, and leaving with
// something staged asks first.
Page {
    id: root
    required property string stickLabel
    required property string rekordboxPath
    required property string enginePath
    required property string libraryId
    required property var appSettingsController
    // For the source picker. Optional so the QML tests can build the
    // page without the whole media stack behind it; the picker then
    // offers the stick the page was opened on and the store, which is
    // exactly what it offered before there was a picker at all.
    property var mediaController: null
    // For an opened row's waveform. Optional for the same reason: without
    // it every opened row shows the placeholder.
    property var playbackController: null

    readonly property bool hasStick: root.rekordboxPath.length > 0 || root.enginePath.length > 0
    // requestLeave() refuses while a scan is running and says so, which
    // a test of requestLeave has to be able to wait out. Exposed rather
    // than reached through the BusyIndicator, which is a detail of the
    // toolbar and not the state itself.
    readonly property bool busy: controller.busy
    // Any catalog directory will do: the controller reads every catalog
    // on the stick that one belongs to.
    readonly property string libraryPath: root.rekordboxPath.length > 0 ? root.rekordboxPath : root.enginePath

    // The row whose detail is showing, or -1/"" . One at a time: this is
    // a list to scan, not a tree to keep open. The two populations keep
    // their own, because a store row id and a stick path are not
    // comparable and a shared one would open a row in the other list.
    property var expandedTrackId: -1
    property string expandedProposalPath: ""

    signal metadataRestoreRequested()

    // A count with its noun in English, singular or plural.
    function plural(n, one, many) {
        return n === 1 ? "1 " + one : n + " " + many;
    }

    function formatBytes(bytes) {
        if (bytes <= 0) return "0 MB";
        if (bytes < 1024 * 1024) return (bytes / 1024).toFixed(0) + " KB";
        if (bytes < 1024 * 1024 * 1024) return (bytes / (1024 * 1024)).toFixed(1) + " MB";
        return (bytes / (1024 * 1024 * 1024)).toFixed(2) + " GB";
    }

    // ---- the source picker's model ------------------------------------
    //
    // Index 0 is the store, and every stick that has a library on it
    // follows. Rebuilt whenever the detected sticks change rather than
    // bound per row: a ComboBox wants a plain array, and this one is a
    // handful of entries that changes when someone plugs something in.
    property var sourceModel: []

    function rebuildSourceModel() {
        var list = [{
            // Named for what it is rather than for how much of it there
            // is: the other entries are sticks, and "the database on this
            // computer" is the distinction that matters when choosing.
            name: "Local Cue backup database",
            label: "",
            isStore: true,
            catalogPath: "",
            rekordboxPath: "",
            enginePath: "",
            libraryId: "",
        }];
        var seen = {};
        if (root.mediaController && root.mediaController.sticks) {
            var sticks = root.mediaController.sticks;
            for (var i = 0; i < sticks.count; i++) {
                var stick = sticks.get(i);
                if (!stick.hasRekordbox && !stick.hasEngine) {
                    continue;
                }
                var path = stick.rekordboxPath.length > 0 ? stick.rekordboxPath : stick.enginePath;
                seen[path] = true;
                list.push({
                    name: "USB Stick " + stick.label,
                    label: stick.label,
                    isStore: false,
                    catalogPath: path,
                    rekordboxPath: stick.rekordboxPath,
                    enginePath: stick.enginePath,
                    libraryId: stick.libraryId,
                });
            }
        }
        // The stick this page was opened on, when the media controller
        // is not there to list it (tests) or has not caught up yet.
        // Without this the picker could open on a page whose own stick
        // was not among its options.
        if (root.hasStick && !seen[root.libraryPath]) {
            seen[root.libraryPath] = true;
            list.push({
                name: "USB Stick " + root.stickLabel,
                label: root.stickLabel,
                isStore: false,
                catalogPath: root.libraryPath,
                rekordboxPath: root.rekordboxPath,
                enginePath: root.enginePath,
                libraryId: root.libraryId,
            });
        }
        // And the stick the list is actually showing, if it has gone
        // away since it was scanned. Without this the picker fell back
        // to "Everything stored" while the proposal list went on showing
        // that stick's tracks -- the picker contradicting the list,
        // which is exactly what the derived index exists to prevent. The
        // proposals are still real and still worth staging: they were
        // read before the stick left, and they write to this computer.
        if (!controller.browsingStore && controller.sourceLibraryPath.length > 0
            && !seen[controller.sourceLibraryPath]) {
            list.push({
                name: "USB Stick " + controller.sourceStickLabel + " (not connected)",
                label: controller.sourceStickLabel,
                connected: false,
                isStore: false,
                catalogPath: controller.sourceLibraryPath,
                rekordboxPath: controller.sourceLibraryPath,
                enginePath: "",
                libraryId: "",
            });
        }
        root.sourceModel = list;
        // Where a stored row's file may be: every stick the picker offers
        // that is still there.
        root.stickLibraries = list.filter(entry => !entry.isStore && entry.connected !== false)
            .map(entry => ({ label: entry.label, catalogPath: entry.catalogPath }));
    }

    // {label, catalogPath} per plugged-in stick with a library, for
    // controller.storedTrackFile().
    property var stickLibraries: []

    // The window's line about a stick changed elsewhere (OldRowsLine, #628).
    function leaveForStart() { root.requestLeave(() => root.StackView.view.pop(null)); }
    // The stick picked here, which need not be the one it was opened from.
    readonly property var alsoReads: controller.browsingStore ? [] : [controller.sourceLibraryPath]

    Component.onCompleted: {
        root.rebuildSourceModel();
        // Opened from a stick: show that stick, which is the question
        // someone who just pressed "Metadata Backup" on it is asking.
        // The store is one pick away and was what this opened on before,
        // which meant every arrival began by choosing the stick again.
        // Opened from the menu, with no stick, it stays on the store.
        if (root.hasStick) {
            controller.selectStick(root.rekordboxPath.length > 0 ? root.rekordboxPath : root.enginePath,
                                   root.libraryId, root.stickLabel);
        }
    }

    // Each stick opens on the playlist last picked on any page with a
    // picker, when it has that playlist. The controller drops the
    // playlist whenever the source changes, since it belonged to the one
    // left, so this applies afresh to every source once it is read.
    property bool rememberedPlaylistApplied: false
    function applyRememberedPlaylist() {
        if (root.rememberedPlaylistApplied || !controller.hasScanned || controller.browsingStore) {
            return;
        }
        root.rememberedPlaylistApplied = true;
        var wanted = root.appSettingsController.lastPlaylistName;
        if (wanted.length > 0 && controller.playlistNames.indexOf(wanted) >= 0) {
            controller.setPlaylist(wanted);
        }
    }

    Connections {
        target: root.mediaController && root.mediaController.sticks ? root.mediaController.sticks : null
        function onCountsChanged() { root.rebuildSourceModel(); }
    }

    Connections {
        target: controller
        function onSourceChanged() {
            EditSessionRegistry.pageReadsAgain(root);
            root.rebuildSourceModel();
            root.rememberedPlaylistApplied = false;
        }
        function onAnalysisChanged() { root.applyRememberedPlaylist(); }
    }

    // Which entry the combo should be showing, derived from the
    // controller rather than held beside it: the controller can refuse a
    // switch (staged changes), and a combo holding its own index would
    // then show a source the list is not actually showing.
    readonly property int currentSourceIndex: {
        if (controller.browsingStore) {
            return 0;
        }
        // Matched on the catalog path, not the label. Two sticks called
        // NO NAME or REKORDBOX is the ordinary case, not a corner one,
        // and matching on the label highlighted whichever of them came
        // first while the scan -- which is keyed on the path -- was
        // reading the other.
        for (var i = 1; i < root.sourceModel.length; i++) {
            if (root.sourceModel[i].catalogPath === controller.sourceLibraryPath) {
                return i;
            }
        }
        return 0;
    }

    // ---- leaving with something staged --------------------------------
    property var pendingLeave: null
    // What pressing the commit button will actually do to what is staged.
    // A function of the two counts and nothing else, so it can be checked
    // without a populated store behind it.
    function verbFor(toBackUp, toForget) {
        if (toBackUp > 0 && toForget > 0) {
            return "Save";
        }
        return toForget > 0 ? "Forget" : "Back Up";
    }

    readonly property string saveVerb: root.verbFor(controller.stagedAddCount, controller.stagedForDeletionCount)

    // The line under the list while something is staged: what a Save
    // would do, the beat grids and waveforms of stored tracks (#149)
    // among it, and that nothing has happened yet.
    function stagingLine(toBackUp, toForget, analysesToKeep, cueOriginsToKeep) {
        const parts = [];
        if (toBackUp > 0) {
            parts.push(toBackUp + " to back up");
        }
        if (toForget > 0) {
            parts.push(toForget + " to forget");
        }
        if (analysesToKeep > 0) {
            parts.push("the beat grids and waveforms of " + analysesToKeep
                       + (analysesToKeep === 1 ? " track" : " tracks") + " to keep");
        }
        if (cueOriginsToKeep > 0) {
            parts.push("the first places of the cue points of " + cueOriginsToKeep
                       + (cueOriginsToKeep === 1 ? " track" : " tracks") + " to keep");
        }
        const line = parts.join(", ");
        return line.charAt(0).toUpperCase() + line.slice(1) + ". Nothing has happened yet.";
    }

    // What the beat grids and waveforms cost, under their tick box: the
    // whole part, in or out together. The detailed waveforms are nearly all
    // of it.
    function detailedWaveformsCost(stick, bytesOnStick, bytesInBackup) {
        return (bytesOnStick > 0
                ? "Beat grids and waveforms take up to " + root.formatBytes(bytesOnStick)
                  + " of this computer's disk for " + stick + ", nearly all of it detailed waveforms. "
                : "The beat grids and waveforms of " + stick + " take little room. ")
            + "The backup holds " + root.formatBytes(bytesInBackup) + " of them now. "
            + "Without this box a backup keeps only the cue points, ratings and other metadata.";
    }

    // What a run kept of the beat grids and waveforms (#149), a line each.
    function analysisKeptLines(run) {
        const lines = [];
        const kept = run.analysisTracksKept || 0;
        const added = run.analysesAdded || 0;
        const unchanged = run.analysesUnchanged || 0;
        if (kept > 0 || unchanged > 0) {
            lines.push("Beat grids and waveforms: " + kept + (kept === 1 ? " track" : " tracks") + " kept ("
                       + added + " new), " + unchanged + " already in the backup as the stick has them.");
        }
        const origins = run.cueOriginsKept || 0;
        if (origins > 0) {
            lines.push("Kept where the cue points of " + origins + (origins === 1 ? " track" : " tracks") + " were first.");
        }
        return lines;
    }

    // What a run could not keep of them: lines the user has to read, so a
    // run that has any is never said as a toast alone (#316). The problems
    // are counted with the first twenty named (the log names every one),
    // and a failure after the rows closes them (not when withError is false:
    // alone, the failure is the dialog's error).
    function analysisNotes(run, withError) {
        const lines = [];
        if (run.analysisEngine1xNotKept) {
            lines.push("The Engine library on this stick is Engine 1.x: its beat grids and waveforms are not backed up.");
        }
        const count = run.analysisProblemCount || 0;
        const named = run.analysisProblems || [];
        if (count > 0) {
            lines.push(count + (count === 1 ? " problem" : " problems") + " with beat grids and waveforms"
                       + (count > named.length ? ", the first " + named.length + " named here, every one in the log"
                                               : "") + ":");
            for (let i = 0; i < named.length; ++i) {
                lines.push(named[i]);
            }
        }
        if (withError !== false && run.analysisError && run.analysisError.length > 0) {
            lines.push("The beat grids and waveforms were not kept: " + run.analysisError);
        }
        return lines;
    }

    function analysisLines(run) {
        return root.analysisKeptLines(run).concat(root.analysisNotes(run));
    }

    // The summary dialog's contents for a run (lastRun). A run that stored
    // no rows (only beat grids and waveforms were staged) is summed up by
    // those, not as "0 of 0 tracks stored". What the user has to read goes
    // in `notes`, and the counts in `detail` only beside it: a run with
    // nothing to read is a toast of its headline (#316).
    function runSummary(run) {
        if (!(run.tracksSeen > 0)) {
            const kept = run.analysisTracksKept || 0;
            const onlyOrigins = kept === 0 && run.cueOriginsKept > 0;
            const counted = onlyOrigins ? run.cueOriginsKept : kept;
            // The failure itself is the dialog's error below.
            const notes = root.analysisNotes(run, false);
            return {
                headline: onlyOrigins ? "First places of cue points kept" : "Beat grids and waveforms kept",
                written: counted,
                total: counted,
                unit: "tracks",
                verb: "backed up",
                cancelled: run.cancelled === true,
                error: run.analysisError || "",
                detail: (notes.length > 0 || run.analysisError || run.cancelled)
                        ? root.analysisKeptLines(run).join("\n") : "",
                notes: notes.join("\n")
            };
        }
        const detail = [];
        if (run.tracksAdded > 0) detail.push(run.tracksAdded + " newly stored");
        if (run.tracksUpdated > 0) detail.push(run.tracksUpdated + " brought up to date");
        if (run.tracksSkipped > 0) detail.push(run.tracksSkipped + " where the stored copy won");
        if (run.tracksUnchanged > 0) detail.push(run.tracksUnchanged + " already current");
        const lines = [];
        if (detail.length > 0) {
            lines.push(detail.join(", ") + ".");
        }
        lines.push(run.cuesStored + (run.cuesStored === 1 ? " cue" : " cues") + " stored"
                   + (run.artworkFilesAdded > 0
                       ? ", " + run.artworkFilesAdded + " new cover "
                         + (run.artworkFilesAdded === 1 ? "image" : "images")
                       : "") + ".");
        const notes = [];
        if (run.tracksWithoutIdentity > 0) {
            notes.push(run.tracksWithoutIdentity + (run.tracksWithoutIdentity === 1 ? " track" : " tracks")
                       + " with too little to go on.");
        }
        // Cues in the first second left out is the preference's own doing
        // (Treat cues in the first second as accidental, on by default), so
        // it rides with the save as information: said in the toast after a
        // clean save, in the dialog when one opens for another reason, and
        // it never makes a finished save a modal popup on its own (#390).
        const cuesLeftOut = run.cuesAtStartLeftOut > 0
            ? run.cuesAtStartLeftOut + (run.cuesAtStartLeftOut === 1 ? " cue" : " cues")
              + " in the first second left out, as Preferences asks (Treat cues in the first second as accidental)."
            : "";
        // Tracks that would have replaced more than their row said (#460).
        const leftCount = run.tracksLeftAloneCount || 0;
        const left = run.tracksLeftAlone || [];
        if (leftCount > 0) {
            const one = leftCount === 1;
            notes.push(leftCount + (one ? " track was" : " tracks were") + " left as " + (one ? "it is" : "they are")
                       + ": the backup or the stick changed after the list was read, and " + (one ? "it" : "they")
                       + " would have replaced more in the backup than the list said. The list is read again: check "
                       + (one ? "its row and tick it again" : "their rows and tick them again")
                       + " to back " + (one ? "it" : "them") + " up"
                       + (leftCount > left.length ? ". The first " + left.length + " are named here, every one in the log" : "")
                       + ":");
            for (let i = 0; i < left.length; ++i) {
                notes.push(left[i]);
            }
        }
        // Covers that did not read whole (#296): the first twenty named,
        // every one in the log.
        const coverCount = run.artworkProblemCount || 0;
        const covers = run.artworkProblems || [];
        if (coverCount > 0) {
            notes.push(coverCount + (coverCount === 1 ? " cover" : " covers") + " not backed up"
                       + (coverCount > covers.length ? ", the first " + covers.length + " named here, every one in the log"
                                                     : "") + ":");
            for (let i = 0; i < covers.length; ++i) {
                notes.push(covers[i]);
            }
        }
        const problems = root.analysisNotes(run);
        // Counts that say a choice went the stored copy's way are read too.
        const mustRead = notes.length > 0 || problems.length > 0 || run.tracksSkipped > 0;
        const stored = run.tracksAdded + run.tracksUpdated;
        if (!mustRead && run.cancelled !== true) {
            // Nothing to read: a toast, with both counts so a re-run never
            // looks like tracks failed.
            const fresh = stored + (stored === 1 ? " track" : " tracks") + " stored";
            const headline = stored === 0 && run.tracksUnchanged > 0
                ? "All " + run.tracksUnchanged + " already current"
                : run.tracksUnchanged > 0 ? fresh + ", " + run.tracksUnchanged + " already current" : fresh;
            return {
                headline: headline,
                written: run.tracksSeen,
                total: run.tracksSeen,
                unit: "tracks",
                verb: "stored",
                cancelled: false,
                detail: "",
                notes: "",
                info: cuesLeftOut
            };
        }
        return {
            written: stored,
            total: run.tracksSeen,
            unit: "tracks",
            verb: "stored",
            cancelled: run.cancelled,
            detail: lines.concat(root.analysisKeptLines(run)).join("\n"),
            notes: notes.concat(problems).join("\n"),
            info: cuesLeftOut
        };
    }

    // Set when the user answered the leave dialog with "Back Up". The
    // leaving then waits for saveCompleted rather than happening beside
    // the save: popping this page destroys the controller, whose
    // destructor cancels the write and waits for the thread, so leaving
    // and saving at the same moment wrote a partial backup and showed no
    // summary. And when deletions are staged, save() does not save at
    // all -- it stops to ask -- so leaving straight away threw every
    // staged change away with the dialog still on its way up.
    property bool leaveAfterSave: false

    function requestLeave(leaveFn) {
        if (controller.busy) {
            // Silently doing nothing reads as a broken button. The scan
            // is cancellable and the bar beside it says so, so this
            // points at that rather than inventing a second way out.
            // Titled, so it stays a dialog: this is not the outcome of
            // an action but what to do about one still running (#316).
            messagePopup.show("Still reading " + controller.sourceStickLabel
                              + ". Cancel it first, or wait for it to finish.", false, qsTr("Still reading"));
            return;
        }
        if (controller.dirty) {
            root.pendingLeave = leaveFn;
            unsavedDialog.open();
            return;
        }
        leaveFn();
    }

    // The rows staged outside the picked playlist, which a Save leaves
    // alone and leaving or changing source drops.
    // `withSave`: the dialog has a Save to say they are not part of.
    function outsideLine(verb, withSave) {
        const n = controller.stagedOutsideCount;
        if (n === 0) {
            return "";
        }
        const one = n === 1;
        const noun = n + (one ? " track" : " tracks");
        const where = "\u201c" + controller.selectedPlaylist + "\u201d";
        const drops = verb + " drops " + (one ? "it." : "them.");
        return withSave
            ? noun + " staged outside " + where + (one ? " is" : " are") + " not part of this Save; " + drops
            : noun + (one ? " is" : " are") + " staged outside " + where + "; " + drops;
    }

    function runPendingLeave() {
        var fn = root.pendingLeave;
        root.pendingLeave = null;
        root.leaveAfterSave = false;
        if (fn) {
            fn();
        }
    }

    // Whoever was leaving is no longer leaving: the save was cancelled,
    // refused at the delete confirmation, or failed. Staying put with
    // the staging intact is the right answer to all three.
    function abandonPendingLeave() {
        root.pendingLeave = null;
        root.leaveAfterSave = false;
    }

    MetadataBackupController {
        id: controller
    }

    Connections {
        target: controller
        function onActionFeedback(message, isError) {
            messagePopup.show(message, isError);
        }
        // A save that would only add things just runs. One that would
        // forget something asks first.
        function onDeletionConfirmationRequired() {
            confirmDeleteDialog.open();
        }
        // The save is done and everything staged is safe. Only now is it
        // right to leave, if leaving is what started it.
        function onSaveLeftWork() {
            root.abandonPendingLeave();
        }
        function onSaveCompleted() {
            if (root.leaveAfterSave) {
                root.runPendingLeave();
            }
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
        // Opaque background override: KDE's Breeze style bleeds the
        // window behind Seabass through an unstyled ToolBar.
        background: Rectangle { color: Theme.surface }
        RowLayout {
            anchors.fill: parent
            anchors.margins: Theme.pageMargin
            spacing: Theme.rowSpacing
            BackBreadcrumb {
                stack: root.StackView.view
                stickLabel: root.stickLabel
                title: "Metadata Backup"
                onHomeRequested: root.requestLeave(() => root.StackView.view.pop(null))
                onBackRequested: root.requestLeave(() => root.StackView.view.pop())
            }
            Item { Layout.fillWidth: true }
            SeabassBusyIndicator {
                running: controller.busy
                visible: controller.busy
                implicitWidth: Theme.iconSizeSmall
                implicitHeight: Theme.iconSizeSmall
            }
        }
    }

    // Scrolling the list folds the top section away (the intro, the
    // pickers, the summaries and the warnings) and leaves the toolbar,
    // and the progress with its Cancel while it reads: what is needed
    // to act on the list stays, what is read once gives its room to the
    // rows. Back at the top of the list it unfolds again. The mechanism
    // is Clean Up Duplicates' (CleanupPage.qml); see ScrollCollapse for
    // when.
    ScrollCollapse {
        id: topCollapse
        objectName: "topCollapse"
        flickable: controller.browsingStore ? trackList : proposalList
        // At most what the top section gives back: all of it. An
        // over-estimate only makes it fold a little later on a list that
        // barely overflows.
        collapsibleHeight: topSection.implicitHeight + Theme.sectionSpacing
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: Theme.pageMargin
        spacing: Theme.sectionSpacing

        // Everything the top section says rather than offers, in one
        // block so it folds as one. Clipped while it folds; hidden once it
        // has, so it gives back its spacing too. The progress report and
        // the toolbar below are not in it: they stay reachable while the
        // section is folded.
        Item {
            id: topSection
            objectName: "topSection"
            Layout.fillWidth: true
            Layout.preferredHeight: topColumn.implicitHeight * (1 - topCollapse.progress)
            implicitHeight: topColumn.implicitHeight
            visible: topCollapse.progress < 1
            opacity: 1 - topCollapse.progress
            clip: true

            ColumnLayout {
                id: topColumn
                width: parent.width
                spacing: Theme.sectionSpacing

                // Body text, not a section heading. It is two sentences of
                // explanation at normal reading size, and setting it in the
                // subtitle face made the first thing on the page compete with
                // the page's own title.
                Label {
                    objectName: "pageIntro"
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: Theme.text
                    font.pointSize: Theme.fontNormal
                    // A link, so the counterpart is reachable from the page that
                    // explains what it would put back, instead of only from the
                    // stick list two screens away.
                    textFormat: Text.StyledText
                    linkColor: Theme.accent
                    text: "Seabass allows you to back up just the metadata, such as cues and ratings from your stick. "
                        + "It saves them in a database on your hard disk, allowing you to "
                        + "<a href=\"restore\">restore</a> the cues, ratings, etc. to USB stick libraries later. "
                        + "It works across libraries and formats by matching track name, artist and length."
                    onLinkActivated: root.requestLeave(() => root.metadataRestoreRequested())
                    // A link that does not say it is one is a link nobody
                    // clicks.
                    MouseArea {
                        anchors.fill: parent
                        acceptedButtons: Qt.NoButton
                        cursorShape: parent.hoveredLink.length > 0 ? Qt.PointingHandCursor : Qt.ArrowCursor
                    }
                }

                // ---- what the list is showing -------------------------------
                //
                // Not in a card. A bordered box indents everything inside it by
                // its own padding, which is how this page ended up with four
                // different left edges at once.
                RowLayout {
                    Layout.fillWidth: true
                    spacing: Theme.rowSpacing

                    Label {
                        textFormat: Text.PlainText
                        text: "Show metadata from:"
                        color: Theme.textMuted
                        font.pointSize: Theme.fontNormal
                    }

                    ComboBox {
                        objectName: "sourcePicker"
                        Layout.preferredWidth: Theme.snap(Math.max(180, Math.min(300, root.width * 0.3)))
                        // Less where the row has no room for that (#616).
                        Layout.fillWidth: true
                        Layout.minimumWidth: Theme.scaled(110)
                        Layout.maximumWidth: Layout.preferredWidth
                        enabled: !controller.busy
                        id: sourcePicker
                        model: root.sourceModel
                        textRole: "name"
                        // A ComboBox assigns its own currentIndex when activated,
                        // which breaks this binding. Every path that does not end
                        // in a source change therefore puts it back by hand --
                        // otherwise refusing a switch left the combo displaying a
                        // stick the list was never showing, which is the exact
                        // failure the derived index exists to prevent.
                        currentIndex: root.currentSourceIndex
                        onActivated: index => {
                            var entry = root.sourceModel[index];
                            if (!entry) {
                                return;
                            }
                            // The controller refuses while anything is staged,
                            // and says so by returning false rather than by
                            // silently doing nothing. The question belongs to
                            // the page, so it is asked here.
                            var accepted = entry.isStore
                                ? controller.browseStore()
                                : controller.selectStick(entry.rekordboxPath.length > 0 ? entry.rekordboxPath
                                                                                        : entry.enginePath,
                                                         entry.libraryId, entry.label);
                            if (!accepted) {
                                switchSourceDialog.pendingEntry = entry;
                                switchSourceDialog.open();
                            }
                            // Whether it was accepted or not, the truth is the
                            // controller's, so re-read it rather than leave the
                            // combo showing what was merely clicked.
                            sourcePicker.currentIndex = Qt.binding(() => root.currentSourceIndex);
                        }
                        ToolTip.visible: hovered
                        ToolTip.delay: 400
                        ToolTip.text: controller.browsingStore
                            ? "Showing everything backed up on this computer. Pick a stick to see what backing it up would change."
                            : "Showing what backing up " + controller.sourceStickLabel + " would change. "
                              + "Pick the local database to browse what is already backed up."
                    }

                    Label {
                        textFormat: Text.PlainText
                        visible: !controller.browsingStore
                        text: "Playlist:"
                        color: Theme.textMuted
                        font.pointSize: Theme.fontNormal
                    }

                    PlaylistPickerCombo {
                        objectName: "playlistPicker"
                        visible: !controller.browsingStore
                        Layout.preferredWidth: Theme.snap(Math.max(160, Math.min(260, root.width * 0.26)))
                        Layout.fillWidth: true
                        Layout.minimumWidth: Theme.scaled(110)
                        Layout.maximumWidth: Layout.preferredWidth
                        enabled: !controller.busy && controller.hasScanned
                        model: {
                            var list = [{ name: "All tracks", count: controller.proposalCount }];
                            for (var i = 0; i < controller.playlistNames.length; i++) {
                                var name = controller.playlistNames[i];
                                list.push({ name: name, count: controller.playlistTrackCounts[name] });
                            }
                            return list;
                        }
                        currentIndex: {
                            if (controller.selectedPlaylist.length === 0) {
                                return 0;
                            }
                            for (var i = 0; i < controller.playlistNames.length; i++) {
                                if (controller.playlistNames[i] === controller.selectedPlaylist) {
                                    return i + 1;
                                }
                            }
                            return 0;
                        }
                        onPlaylistPicked: (index, modelData) => {
                            controller.setPlaylist(index === 0 ? "" : modelData.name);
                            root.appSettingsController.lastPlaylistName = index === 0 ? "" : modelData.name;
                        }
                        ToolTip.visible: hovered
                        ToolTip.delay: 400
                        ToolTip.text: "Back up one playlist instead of the whole stick"
                    }

                    Item { Layout.fillWidth: true }

                    InfoButton {
                        objectName: "backupInfoButton"
                        explanationTitle: "What a metadata backup stores"
                        summaryText: "Everything you added to your tracks yourself, kept on this computer so "
                            + "a reformatted or rebuilt stick does not take it with it."
                        explanationText: "Seabass reads every catalog on the stick (DeviceLibrary, "
                            + "Device Library Plus and Engine) and folds them into one entry per file, so a "
                            + "track all three list is stored once with the union of its cues.\n\n"
                            + "Stored: cues and loops, rating, comment, genre, play count, playlist membership, "
                            + "cover art, and enough of the title, artist and length to find the track "
                            + "again later.\n\n"
                            + "Also stored: each library's beat grid and waveforms, as the stick has them. A "
                            + "grid you set by hand is your work, and Analyse again or Copy Beat Grids can "
                            + "replace it, so the first one backed up is kept, and the last two different "
                            + "ones after it.\n\n"
                            + "Not stored: the audio.\n\n"
                            + "## Only what would change\n\n"
                            + "Picking a stick lists the tracks a backup would actually add to or update in "
                            + "the store, and nothing else. A track the store already holds everything for is "
                            + "counted, not listed: it is not a decision anyone needs to make.\n\n"
                            + "A track that would replace a value the backup already has says which one, the name of "
                            + "a cue included. "
                            + "If the backup has that value from this same stick, it is an ordinary update. "
                            + "If it has it from another stick, or Seabass cannot tell from which, the row is "
                            + "in the warning colour and Select All leaves it, so you decide by ticking it. "
                            + "The same goes for a track where the dates do not tell which copy is newer.\n\n"
                            + "## How a track is recognised\n\n"
                            + "On its title, artist and length, the same rule Seabass uses to match tracks "
                            + "between rekordbox and Engine everywhere else, falling back to the filename "
                            + "when a catalog has no title and artist to offer.\n\n"
                            + "Deliberately not on where the file sits. A path is the strongest signal while "
                            + "two catalogs are describing one stick, and the weakest thing to key a backup "
                            + "on: this store is meant to outlive the stick it came from, and a re-export "
                            + "renames folders, a rebuilt library moves Contents/ around, and the same track "
                            + "bought again lands somewhere else entirely. Title and artist travel with the "
                            + "recording, so a backup taken from one stick can be put back on a different "
                            + "one.\n\n"
                            + "Length is a guard rather than part of the key: two readings of one file differ "
                            + "by a rounding, so it has to agree within a couple of seconds, and a track "
                            + "whose length could not be read is not held against it. What it catches is a "
                            + "radio edit and an extended mix filed under one name.\n\n"
                            + controller.mergeRuleHelp
                    }
                }

                // ---- what this source amounts to ----------------------------
                Label {
                    textFormat: Text.PlainText
                    objectName: "sourceSummary"
                    Layout.fillWidth: true
                    visible: !controller.busy
                    wrapMode: Text.WordWrap
                    color: Theme.textMuted
                    font.pointSize: Theme.fontSmall
                    text: {
                        if (controller.browsingStore) {
                            return "Nothing on any stick is changed or at risk. This only ever writes here: "
                                 + controller.storeLocation;
                        }
                        if (controller.scanCancelled) {
                            return "Reading " + controller.sourceStickLabel
                                 + " was stopped, so there is no list to show. Pick a source again to retry.";
                        }
                        if (!controller.hasScanned) {
                            return "Reading " + controller.sourceStickLabel + "...";
                        }
                        const unread = controller.unreadCuesNote;
                        if (controller.proposalCount === 0 && (unread.length > 0 || controller.playlistsUnreadNote.length > 0)) {
                            return ("There is nothing on " + controller.sourceStickLabel + " to add to the backup. " + unread).trim();
                        }
                        if (controller.proposalCount === 0) {
                            return "Everything on " + controller.sourceStickLabel
                                 + " is already backed up. Nothing to do.";
                        }
                        var line = controller.proposalCount
                                 + (controller.proposalCount === 1 ? " track on " : " tracks on ")
                                 + controller.sourceStickLabel + " would add something to the backup";
                        if (controller.alreadyCurrent > 0) {
                            line += "; " + controller.alreadyCurrent
                                 + (controller.alreadyCurrent === 1 ? " is" : " are") + " already stored and current";
                        }
                        line += ".";
                        if (controller.withoutIdentity > 0) {
                            line += " " + controller.withoutIdentity
                                 + (controller.withoutIdentity === 1
                                     ? " track has too little to go on to be stored"
                                     : " tracks have too little to go on to be stored")
                                 + " and were left out.";
                        }
                        if (controller.otherCopies > 0) {
                            line += " " + controller.otherCopies
                                 + (controller.otherCopies === 1
                                     ? " further copy of a track already covered is left out."
                                     : " further copies of tracks already covered are left out.");
                        }
                        if (unread.length > 0) {
                            line += " " + unread;
                        }
                        return line;
                    }
                }

                // The beat grids and waveforms are one part, in a backup whole or not
                // at all (the detailed waveforms are most of what it takes), its cost
                // beside the box.
                ColumnLayout {
                    objectName: "detailedWaveformsChoice"
                    Layout.fillWidth: true
                    visible: controller.detailedWaveformsOffered
                    spacing: Theme.tightSpacing

                    SeabassCheckBox {
                        id: detailedWaveformsBox
                        objectName: "detailedWaveformsBox"
                        leftPadding: 0
                        text: "Also back up waveforms and beat grids"
                        enabled: !controller.busy
                        checked: controller.beatGridsAndWaveforms
                        onToggled: {
                            controller.beatGridsAndWaveforms = checked;
                            // The controller's, whether it took the click or not.
                            checked = Qt.binding(() => controller.beatGridsAndWaveforms);
                        }
                    }
                    Label {
                        textFormat: Text.PlainText
                        objectName: "detailedWaveformsCost"
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        font.pointSize: Theme.fontSmall
                        text: root.detailedWaveformsCost(controller.sourceStickLabel, controller.detailedWaveformBytes,
                                                         controller.analysisBytes)
                    }
                }

                // Said before the save, not discovered in the log afterwards.
                // What the unreadable catalog alone held is missing from this
                // plan, and a DJ who believes their Engine cues were just backed
                // up when Engine was never opened has been misled.
                WarningBanner {
                    objectName: "unreadableCatalogsLabel"
                    visible: controller.catalogsUnreadable.length > 0 && !controller.busy
                    text: {
                        var names = controller.catalogsUnreadable.join(", ");
                        return (controller.catalogsUnreadable.length === 1
                                 ? "One catalog on this stick could not be read: "
                                 : "Some catalogs on this stick could not be read: ")
                             + names + ". Tracks only " + (controller.catalogsUnreadable.length === 1 ? "it" : "they")
                             + " listed are missing from the list below, and backing up will not store them.";
                    }
                }

                // Engine's tracks were read, its playlists were not; or what the
                // banner above means for the backup.
                WarningBanner {
                    objectName: "playlistsUnreadLabel"
                    visible: controller.playlistsUnreadNote.length > 0 && !controller.busy
                    text: controller.playlistsUnreadNote
                }

                SelectableText {
                    objectName: "errorLabel"
                    Layout.fillWidth: true
                    visible: controller.errorMessage.length > 0
                    text: controller.errorMessage
                    color: Theme.danger
                }

                Rectangle {
                    Layout.fillWidth: true
                    implicitHeight: 1
                    color: Theme.borderSubtle
                }
            }
        }

        // The progress report is not part of the folding top
        // section: while a read runs, its bar and its Cancel stay
        // reachable with the section folded (#356).
        ProgressReport {
            objectName: "progressReport"
            Layout.fillWidth: true
            // Through the re-read that follows a backup too: it is the
            // last stretch of the backup's own bar (#58), which the
            // controller carries over from the store.
            visible: controller.busy
            phase: controller.currentPhase
            currentItem: controller.currentPhase
            unitsDone: controller.progressCurrent
            unitsTotal: controller.progressTotal
            unitName: ""
            cancellable: true
            onCancelRequested: controller.cancel()
        }

        // ---- one toolbar over whichever list is showing --------------
        MetadataListToolbar {
            objectName: "browseToolbar"
            Layout.fillWidth: true
            selectionEnabled: controller.browsingStore
                ? (controller.loadedCount > 0 && !controller.busy)
                : (controller.proposalCount > 0 && !controller.busy)
            selectAllTooltip: controller.browsingStore
                ? (controller.canLoadMore
                    ? "Mark every track loaded so far for deletion. Scroll to the end of the list to load the rest."
                    : "Mark every track in the list for deletion from the Metadata Backup")
                : ((controller.selectedPlaylist.length > 0
                    ? "Stage every track in “" + controller.selectedPlaylist + "”, including any the search is hiding"
                    : "Stage every track on this stick's list, including any the search is hiding")
                   + ". Tracks that would replace something another stick may have brought, or that may be newer, are left as they are")
            summary: {
                if (!controller.browsingStore) {
                    if (controller.stagedAddCount > 0) {
                        return controller.stagedAddCount + " of " + controller.scopedProposalCount + " staged";
                    }
                    if (controller.visibleProposalCount !== controller.scopedProposalCount) {
                        return controller.visibleProposalCount + " of " + controller.scopedProposalCount + " shown";
                    }
                    return controller.scopedProposalCount
                         + (controller.scopedProposalCount === 1 ? " track" : " tracks") + " to back up";
                }
                if (controller.storedTrackCount === 0) {
                    return "Nothing stored yet";
                }
                if (controller.stagedForDeletionCount > 0) {
                    return controller.stagedForDeletionCount + " of " + controller.matchCount + " staged";
                }
                if (controller.matchCount === controller.storedTrackCount) {
                    return controller.storedTrackCount + " tracks stored, "
                         + root.formatBytes(controller.artworkBytes) + " of cover art";
                }
                return controller.matchCount + " of " + controller.storedTrackCount + " tracks";
            }
            onSearchChanged: text => controller.search(text)
            onSelectAllRequested: controller.browsingStore ? controller.stageAllForDeletion()
                                                           : controller.stageAllForAdd()
            onSelectNoneRequested: controller.browsingStore ? controller.clearDeletionStaging()
                                                            : controller.unstageAllForAdd()
        }

        // ---- the stick's list ---------------------------------------
        ListView {
            id: proposalList
            objectName: "proposalList"
            visible: !controller.browsingStore
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            bottomMargin: Theme.pageEndCushion
            model: controller.proposals
            spacing: 2
            ScrollBar.vertical: BigScrollBar {}

            delegate: MetadataTrackDelegate {
                id: proposalRow
                // Roles the shared delegate does not already declare a
                // property for.
                required property bool isNew
                required property int cuesAdded
                required property bool cuesConflict
                required property bool cuesOffered
                required property string cueSummary
                required property string changeSummary
                required property string storesSummary
                required property string replacesNote
                required property bool replacesAnotherSticks
                required property bool staged
                required property var cues
                required property real durationMs

                // And the ones it does, marked required here so the
                // model fills them.
                required index
                required title
                required artist
                required filename
                required relativePath
                required durationText
                required rating
                required comment
                required cueCount
                required artworkUrl
                required storedFrom

                // Ticking a row IS staging it. There is no second
                // selection to keep in step with this one, and so no way
                // for the two to disagree.
                selected: proposalRow.staged
                selectTooltip: "Stage this track to be added to the Metadata Backup"
                cueTooltip: proposalRow.cueSummary
                storesSummary: proposalRow.storesSummary
                expanded: root.expandedProposalPath === proposalRow.relativePath
                // The stick's cues on the stick's own waveform, read only
                // for the open row.
                showWaveform: true
                waveformCues: proposalRow.cues
                waveformDurationMs: proposalRow.durationMs
                waveformData: proposalRow.expanded
                    ? proposalRow.stickWaveform(root.playbackController, proposalRow.stickSource)
                    : []
                waveformLook: proposalRow.expanded
                    ? proposalRow.stickWaveformLook(root.playbackController, proposalRow.stickSource)
                    : ""
                waveformMissingText: "No waveform on the stick for this track"
                // The catalog row behind this one, asked of the controller
                // once, and only for the row under the pointer, the open
                // one, or while the player has a track this row might be:
                // never for every row the list builds as it scrolls.
                readonly property bool wantsSource: proposalRow.hovered || proposalRow.expanded
                    || (root.playbackController !== null && root.playbackController.hasTrack)
                readonly property var stickSource: proposalRow.wantsSource
                    ? controller.waveformSourceAt(proposalRow.index)
                    : ({})
                // Played from the stick, as the catalog row the waveform
                // comes from, so the player reads its beat grid too. A
                // track only OneLibrary lists has no such row and plays
                // as its file.
                playbackController: root.playbackController
                playSource: !proposalRow.wantsSource
                    ? ({})
                    : (proposalRow.stickSource.format
                        ? proposalRow.stickSource
                        : { format: "onelibrary", libraryPath: controller.sourceLibraryPath,
                            sourceId: proposalRow.relativePath })
                playFilePath: proposalRow.relativePath
                // The damaged-audio patch at rest too: playSource above is
                // looked up only for the row under the pointer. The row
                // stands for the track in every library on the stick (the
                // scan folds them into one per file), so said where either
                // rekordbox's or Engine's grid is still Seabass's; the
                // library path only names the stick.
                damagedRemark: (DamagedAudioMarks.revision,
                    DamagedAudioMarks.remarkFor("rekordbox", controller.sourceLibraryPath, proposalRow.relativePath)
                    || DamagedAudioMarks.remarkFor("engine", controller.sourceLibraryPath, proposalRow.relativePath))
                // A track with no file path (a streaming one) has nothing
                // on the stick to play.
                playUnavailableText: "No audio file on the stick for this track"
                onPlayRequested: root.playbackController.load(
                    proposalRow.playSource.format, proposalRow.playSource.libraryPath,
                    proposalRow.playSource.sourceId, proposalRow.playFilePath, proposalRow.title,
                    proposalRow.artist, proposalRow.artworkUrl, proposalRow.cues)
                // What the badge counts is not what is on the track but
                // what a backup would change about it, and on a track
                // the store already partly holds those are different
                // numbers.
                cueBadgeLabel: proposalRow.changeSummary.length > 0
                    ? proposalRow.changeSummary
                    : proposalRow.cueCount + (proposalRow.cueCount === 1 ? " cue" : " cues")
                // Also without cues: a rating or a comment that goes has
                // to be said there too.
                cueBadgeShown: proposalRow.cueCount > 0 || proposalRow.replacesNote.length > 0
                cueBadgeTooltip: [proposalRow.replacesNote, proposalRow.cueSummary].filter(s => s.length > 0).join("\n\n")
                // The warning colour is for exactly the rows Select All leaves.
                cueBadgeColor: proposalRow.replacesAnotherSticks ? Theme.warnIcon : Theme.good
                detailNote: proposalRow.isNew
                    ? "The backup has never seen this track."
                    : [proposalRow.replacesNote,
                       proposalRow.cuesConflict && !proposalRow.cuesOffered
                           ? "The backup's own cues are staying: this stick's did not beat them."
                           : ""].filter(s => s.length > 0).join(" ")

                onSelectionToggled: controller.toggleStagedForAdd(proposalRow.index)
                onExpandToggled: root.expandedProposalPath =
                    proposalRow.expanded ? "" : proposalRow.relativePath

                actionItems: [
                    Button {
                        objectName: "stageAddButton"
                        text: proposalRow.staged ? "Staged" : "Back up"
                        enabled: !controller.busy
                        onClicked: controller.toggleStagedForAdd(proposalRow.index)
                        ToolTip.visible: hovered
                        ToolTip.delay: 400
                        ToolTip.text: proposalRow.staged
                            ? "Staged. Press again to take it back off the list."
                            : "Stage this track to be added to the Metadata Backup"
                    }
                ]
            }

            EmptyState {
                visible: proposalList.count === 0 && !controller.busy
                         && (controller.hasScanned || controller.scanCancelled)
                tone: !controller.scanCancelled && controller.proposalCount === 0 ? "good" : "info"
                iconName: controller.scanCancelled ? "help-about"
                    : (controller.proposalCount === 0 ? "checkmark" : "edit-find")
                text: controller.scanCancelled
                    ? "Nothing was read, so nothing is listed."
                    : (controller.proposalCount === 0
                        ? "Everything on this stick is already in the backup, and up to date."
                        : "No track on this stick matches that search.")
            }
        }

        // ---- what is in the store -----------------------------------
        ListView {
            id: trackList
            objectName: "storedTrackList"
            visible: controller.browsingStore
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            bottomMargin: Theme.pageEndCushion
            model: controller.browseModel
            spacing: 2
            ScrollBar.vertical: BigScrollBar {}

            // Paged from SQL, so the list asks for the next page only
            // when the user has actually scrolled to the end of this one.
            onAtYEndChanged: if (atYEnd && controller.canLoadMore) controller.loadMore()

            delegate: MetadataTrackDelegate {
                id: trackRow
                // Roles the shared delegate does not already declare a
                // property for.
                required property var trackId
                required property int playlistCount
                required property string updatedAt
                required property string stickLabel
                required property string sourceFormat
                required property bool stagedForDeletion
                required property real durationMs

                // The open row's cues and their tooltip, read from the
                // store once when it opens; null while it is closed.
                readonly property var openCues: trackRow.expanded ? controller.cueDetailFor(trackRow.trackId) : null

                // And the ones it does, marked required here so the
                // model fills them.
                required index
                required title
                required artist
                required filename
                required relativePath
                required durationText
                required rating
                required comment
                required cueCount
                required artworkUrl

                // Ticking a row marks it, exactly as the button on the
                // end of it does. One state, so the two cannot disagree
                // and there is no second button to turn one into the
                // other.
                selected: trackRow.stagedForDeletion
                selectTooltip: "Mark this track for deletion from the Metadata Backup"
                storedFrom: trackRow.stickLabel
                // The stored timestamp is an ISO instant; the date is
                // the part a person reads, and the rest is noise in a
                // list.
                storedAt: trackRow.updatedAt.substring(0, 10)
                markedForRemoval: trackRow.stagedForDeletion
                expanded: root.expandedTrackId === trackRow.trackId
                // The stored cues on a flat line: the backup holds no
                // waveform, and the placeholder says so on hover. The cues
                // are fetched for the open row only, like the tooltip below.
                showWaveform: true
                waveformCues: trackRow.openCues ? trackRow.openCues.cues : []
                waveformDurationMs: trackRow.durationMs
                waveformMissingText: "Waveform not part of backup"
                // The backup holds no audio, so a stored row plays from a
                // stick that has its file, looked for only for the row
                // under the pointer or the open one. No catalog row
                // stands behind it: the player gets the backup's cues and
                // reads no analysis (no library path), and the row's own
                // store id names it. The format is the catalog it was
                // backed up from, so the player bar shows that player's
                // transport.
                playbackController: root.playbackController
                playSource: ({ format: trackRow.sourceFormat.length > 0 ? trackRow.sourceFormat : "backup",
                               libraryPath: "", sourceId: "backup:" + trackRow.trackId })
                playFilePath: root.playbackController && (trackRow.hovered || trackRow.expanded)
                    ? controller.storedTrackFile(trackRow.relativePath, trackRow.stickLabel, root.stickLibraries)
                    : ""
                playUnavailableText: trackRow.stickLabel.length > 0
                    ? "Plug in " + trackRow.stickLabel + " to play this track"
                    : "Plug in a stick with this track on it to play it"
                onPlayRequested: {
                    const detail = trackRow.openCues ? trackRow.openCues : controller.cueDetailFor(trackRow.trackId);
                    root.playbackController.load(trackRow.playSource.format, trackRow.playSource.libraryPath,
                        trackRow.playSource.sourceId, trackRow.playFilePath, trackRow.title, trackRow.artist,
                        trackRow.artworkUrl, detail.cues || []);
                }
                // Fetched for the row the pointer is over, or the one
                // that is open, and for no others. The list is paged
                // precisely so that showing twenty rows costs twenty
                // rows, and pulling every cue of every row to fill
                // tooltips nobody opens would undo that. The open row has
                // it already, from the read its waveform made.
                cueTooltip: trackRow.openCues ? trackRow.openCues.summary
                    : (trackRow.hovered && trackRow.cueCount > 0 ? controller.cueSummaryFor(trackRow.trackId) : "")
                playlistNames: trackRow.expanded && trackRow.playlistCount > 0
                    ? controller.playlistsFor(trackRow.trackId).join(", ") : ""
                detailNote: trackRow.stagedForDeletion
                    ? "Staged for deletion from the metadata backup." : ""

                onSelectionToggled: controller.toggleStagedForDeletion(trackRow.index)
                onExpandToggled: root.expandedTrackId = trackRow.expanded ? -1 : trackRow.trackId

                actionItems: [
                    IconToolButton {
                        objectName: "stageDeleteButton"
                        iconName: trackRow.stagedForDeletion ? "edit-undo" : "edit-delete"
                        // The text is what an assistive reader announces.
                        text: trackRow.stagedForDeletion ? "Keep" : "Delete"
                        onClicked: controller.toggleStagedForDeletion(trackRow.index)
                        ToolTip.visible: hovered
                        ToolTip.delay: 400
                        ToolTip.text: trackRow.stagedForDeletion
                            ? "Keep this track in the Metadata Backup after all"
                            : "Stage for deletion from Metadata Backup"
                    }
                ]
            }

            EmptyState {
                visible: trackList.count === 0 && !controller.busy
                iconName: controller.storedTrackCount === 0 ? "backup" : "edit-find"
                text: controller.storedTrackCount === 0
                    ? "Nothing has been backed up yet. Pick a stick above to see what it would add."
                    : "No stored track matches that search."
            }
        }

        // ---- a way out of a staging you did not mean -----------------
        //
        // Under the list rather than beside the Save button: it is the
        // opposite of the primary action, and the two should not be
        // adjacent enough to hit by accident.
        RowLayout {
            Layout.fillWidth: true
            visible: controller.dirty && !controller.busy
            spacing: Theme.rowSpacing

            Label {
                textFormat: Text.PlainText
                objectName: "stagingLine"
                Layout.fillWidth: true
                color: Theme.textMuted
                font.pointSize: Theme.fontSmall
                wrapMode: Text.WordWrap
                text: root.stagingLine(controller.stagedAddCount, controller.stagedForDeletionCount,
                                       controller.analysesToKeep, controller.cueOriginsToKeep)
            }
            Button {
                objectName: "clearStagingButton"
                text: "Clear"
                onClicked: controller.clearAllStaging()
                ToolTip.visible: hovered
                ToolTip.delay: 400
                ToolTip.text: "Unstage everything, in both the stick's list and the backup's"
            }
        }
    }

    // ---- the one button that commits ----------------------------------
    //
    // The standard floating Save, with the word this page's save
    // actually means. Everywhere else in Seabass that button writes to a
    // stick; here it writes to this computer, which is why the dialogs
    // around it say so in their own words rather than borrowing the
    // stick wording.
    //
    // Which word depends on what is staged, because this page stages two
    // opposite things. A button reading "Back Up" over a staged deletion
    // names the one operation that is not about to happen, and the page
    // right above it is already saying "1 to forget". So: the verb when
    // every staged change is the same kind, and the neutral "Save" when
    // they are mixed, which is the rule JunkCuePage's own saveLabel
    // comment sets out -- a page that does one thing says it, a page
    // doing several says Save.
    SaveOverlayButton {
        objectName: "saveOverlay"
        session: controller
        label: root.saveVerb
        destinationPhrase: "stored on this computer"
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.margins: 24
        z: 900
    }

    MessagePopup {
        id: messagePopup
        objectName: "messagePopup"
    }

    UnsavedChangesDialog {
        id: unsavedDialog
        objectName: "unsavedDialog"
        pendingCount: controller.pendingCount
        message: "You have staged changes to your metadata backup. Save them before leaving?"
        // The stock line says "not on the stick yet", which is the one
        // thing that is never true here.
        detailText: (controller.pendingCount > 0
            ? root.plural(controller.pendingCount, "change is staged and not in the backup yet.",
                          "changes are staged and not in the backup yet.") : "")
            + (controller.pendingCount > 0 && controller.stagedOutsideCount > 0 ? " " : "")
            + root.outsideLine("leaving", controller.pendingCount > 0)
        saveText: root.saveVerb
        // Nothing for a Save to do: only the rows outside the playlist are
        // staged, so the way out is to discard them or stay.
        saveOffered: controller.pendingCount > 0
        onSaveRequested: {
            if (controller.pendingCount === 0) {
                return;
            }
            // Not followed by runPendingLeave(): onSaveCompleted does
            // that, once there is actually something to leave behind.
            root.leaveAfterSave = true;
            controller.save();
        }
        onDiscardRequested: {
            controller.clearAllStaging();
            root.runPendingLeave();
        }
        onRejected: root.abandonPendingLeave()
    }

    // Changing source throws the staging away, because it was decided
    // against numbers the next scan replaces. Asked rather than done.
    MessageDialog {
        id: switchSourceDialog
        objectName: "switchSourceDialog"
        property var pendingEntry: null
        severity: SeabassDialog.Warning
        title: "Change source"
        headline: "Discard what you have staged?"
        detailText: (controller.pendingCount > 0
                ? root.plural(controller.pendingCount, "change is staged against ", "changes are staged against ")
                    + (controller.browsingStore ? "the backup" : controller.sourceStickLabel) + ". "
                : "")
            + (controller.stagedOutsideCount > 0 ? root.outsideLine("changing source", false) + " " : "")
            + "Changing source discards what is staged, because what it was decided against is about to be "
            + "read again. Nothing has been written, so nothing is lost but the ticking."
        acceptText: "Discard and change"
        rejectText: "Stay here"
        onAccepted: {
            var entry = switchSourceDialog.pendingEntry;
            switchSourceDialog.pendingEntry = null;
            if (!entry) {
                return;
            }
            if (entry.isStore) {
                controller.discardStagingAndBrowseStore();
            } else {
                controller.discardStagingAndSelectStick(
                    entry.rekordboxPath.length > 0 ? entry.rekordboxPath : entry.enginePath,
                    entry.libraryId, entry.label);
            }
        }
        onRejected: switchSourceDialog.pendingEntry = null
    }

    // A backup is the one copy of these cues that may still exist, so
    // forgetting one is confirmed rather than clicked. The Save button
    // is the same standard one every editing page has; what makes this
    // page's save different is that part of it is destructive, and that
    // part gets said out loud before it happens.
    MessageDialog {
        id: confirmDeleteDialog
        objectName: "confirmDeleteDialog"
        severity: SeabassDialog.Warning
        title: "Delete from the metadata backup"
        headline: controller.stagedForDeletionCount === 1
            ? "Forget the cues, rating, comment and genre stored for this track?"
            : "Forget the cues, ratings, comments and genres stored for these "
              + controller.stagedForDeletionCount + " tracks?"
        detailText: "Nothing on any stick changes. What goes is this computer's copy, which may be the "
            + "only one left if the stick it came from has been rebuilt since."
            + (controller.stagedAddCount > 0
                ? " The " + root.plural(controller.stagedAddCount, "track staged to be backed up is stored first.",
                                         "tracks staged to be backed up are stored first.")
                : "")
        acceptText: "Delete"
        rejectText: "Cancel"
        onAccepted: controller.saveConfirmed()
        // Backing out of the confirmation backs out of the save, and so
        // out of any leaving that save was for.
        onRejected: root.abandonPendingLeave()
    }

    // ---- what the run did ---------------------------------------------
    OperationSummaryDialog {
        id: summaryDialog
        objectName: "summaryDialog"
    }

    Connections {
        target: controller
        function onResultChanged() {
            if (!controller.hasResult) {
                return;
            }
            summaryDialog.show(root.runSummary(controller.lastRun));
        }
    }
}
