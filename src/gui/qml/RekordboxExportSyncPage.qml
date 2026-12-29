// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQml.Models
import SeabassGui
import "common/SaveSummary.js" as SaveSummary

// Sync after Rekordbox Export (docs/sync-after-rekordbox-export-plan.md,
// "The page"): what rekordbox changed since this stick was last saved, as
// a proposal for the Engine library, then one save.
//
// Top to bottom: what the proposal was compared against and what the
// three directions mean (folded away while the list scrolls, as Clean Up
// Duplicates' header is), the counts and the controls that act on the
// list, then the list, one section per kind of change, the conflicts
// first: they are the only rows that need an answer. A
// section heads its rows with a section-wide checkbox; a row has its own,
// its direction, what it is and why, and opens on a click to say exactly
// what the save does with it (the model's details). A conflict has no
// checkbox: it is answered with one of its two buttons, or all of them at
// once from the section's header, and the answer's edits appear as
// selected rows of their own sections. Engine's own, the playlists only
// Engine has and the refused adds are listed and never written.
//
// Nothing is selected when the page opens, and leaving it then asks
// nothing (#570). Selecting is the staging: the controller stages the whole
// selection anew after every choice, with the record of this save last,
// and the floating "Sync Engine" writes it. What is not selected is offered
// again at the next sync; "Leave Out" on a row keeps it out. A choice the
// session refuses changes nothing, and the box springs back.
//
// The list can hold a few thousand rows, so a row is one light delegate
// for every kind, built only while it is in view.
Page {
    id: root
    required property string stickLabel
    required property string rekordboxPath
    required property string enginePath
    property var appSettingsController: null
    // For a cue row's waveforms (PlaybackController::waveformFor), read
    // only for a row someone opens. Without one the strips draw the cues
    // on a flat line.
    property var playbackController: null

    // Overridable so a test can hand in a fake; the app never sets it.
    property var controller: realController

    // Only cues differ: Sync Cue Points shows them with waveforms. Main.qml
    // pushes it; this page only asks, through the leave guard.
    signal syncCuePointsRequested(string stickLabel, string rekordboxPath, string enginePath)

    // From the inline note over the list: tracks whose row puts Engine's
    // cue back over a 0:00 cue on rekordbox are export noise that Cues at
    // 0:00 (Library Health) can clean off. Main.qml pushes that page; this
    // one only asks, through the same leave guard.
    signal cuesAtZeroRequested(string stickLabel, string rekordboxPath, string enginePath)

    RekordboxExportSyncController {
        id: realController
        objectName: "rekordboxExportSyncController"
    }

    // The window's line about a stick changed elsewhere (OldRowsLine, #628).
    readonly property var ownEdits: editHost
    function readAgain() { root.controller.analyze(root.stickLabel, root.rekordboxPath, root.enginePath); }

    Component.onCompleted: root.controller.analyze(root.stickLabel, root.rekordboxPath, root.enginePath)

    // Every change staged is this page's own (#371): its Save, pressed
    // once every question is answered, runs in the background on the bar
    // at the foot of the window, and the page may be left meanwhile.
    // Anything another page staged keeps the modal save; so do Undo Last
    // Save, the Save in the unsaved-changes dialog and Remember this export
    // (a save() of the record alone).
    readonly property bool ownBatchStaged: editHost.session !== null && editHost.session !== undefined
        && editHost.session.pendingCount > 0 && editHost.session.editorOwner === editHost.feature

    EditSessionHost {
        id: editHost
        savesInBackground: root.ownBatchStaged
        backgroundTag: root.ownBatchStaged ? "rekordbox-export-sync" : ""
        feature: "rekordbox-export-sync"
        saveLabel: "Sync Engine"
        // A save that landed whole is the toast below; anything short of
        // that still gets the summary dialog (#97).
        quietCleanSaves: true
        anchors.fill: parent
        libraryId: typeof EditSessionRegistry !== "undefined"
            ? EditSessionRegistry.libraryIdForPath(root.rekordboxPath.length > 0 ? root.rekordboxPath : root.enginePath) : ""
        stickLabel: root.stickLabel
        rekordboxPath: root.rekordboxPath
        enginePath: root.enginePath
    }

    // A save that landed whole is said on the window's card (#546), as the
    // other editing pages say theirs: the summary's own words ("16 changes
    // made"), "Changes undone." after an undo, and for a save of the record
    // alone what the controller says it recorded (recordSaved), since that
    // counts nothing in the summary (#97).
    Connections {
        target: editHost.session
        ignoreUnknownSignals: true
        function onSaveFinished(summary) {
            // The page may be gone by the time this runs (a save finishing
            // as the user leaves), and root is null then.
            Qt.callLater(() => { if (root) { root.sayWholeSave(summary); } });
        }
    }
    Connections {
        target: root.controller
        ignoreUnknownSignals: true
        function onRecordSaved(text) {
            WindowToast.say(root, text);
        }
    }
    function sayWholeSave(summary) {
        // A save in the background is said on the bar (#371), once.
        if (!summary || !(summary.written > 0) || (summary.backgroundTag || "").length > 0) {
            return;
        }
        const whole = !(summary.error && summary.error.length > 0)
            && !(summary.warning && summary.warning.length > 0) && summary.cancelled !== true
            && !(summary.skipped > 0) && summary.written === summary.total;
        if (whole) {
            const unit = summary.written === 1 ? root.singular(summary.unit) : summary.unit;
            if (SaveSummary.isUndo(summary)) {
                WindowToast.say(root, SaveSummary.undoneText());
            } else {
                WindowToast.say(root, summary.written + " " + unit + " " + summary.verb, {savedTo: root.rekordboxPath.length > 0 ? root.rekordboxPath : root.enginePath});
            }
        }
    }
    // The summary's unit is plural ("changes", "playlists"); one of them
    // reads as one. The same rule OperationSummaryDialog uses.
    function singular(unit) {
        if (unit.endsWith("ies")) {
            return unit.substring(0, unit.length - 3) + "y";
        }
        return unit.endsWith("s") ? unit.substring(0, unit.length - 1) : unit;
    }

    // What each section is called, and what its header says beside it.
    readonly property var sectionTitles: ({
        conflicts: "Conflicts",
        playlists: "Playlists to create, rename or delete",
        tracksToAdd: qsTr("Tracks to add to %1").arg(FormatLabels.label("engine")),
        tracksToRemove: qsTr("Tracks to remove from %1").arg(FormatLabels.label("engine")),
        membership: "Playlist membership",
        metadataToEngine: qsTr("Ratings and comments to %1").arg(FormatLabels.label("engine")),
        cuesToEngine: qsTr("Cues to %1").arg(FormatLabels.label("engine")),
        restoresToRekordbox: "Cues and ratings back onto rekordbox",
        engineOwnKept: qsTr("%1's own, kept").arg(FormatLabels.label("engine")),
        engineOnlyPlaylists: qsTr("Playlists only %1 has").arg(FormatLabels.label("engine")),
        notAdded: "Not added",
    })
    readonly property var sectionNotes: ({
        restoresToRekordbox: "What the export dropped that Seabass had written",
        engineOwnKept: qsTr("%1's own changes. Nothing here is written; Sync Cue Points syncs them back to %2.").arg(FormatLabels.label("engine")).arg(FormatLabels.rekordbox),
        engineOnlyPlaylists: qsTr("%1 has no playlist of this name; nothing is written, and nothing is removed").arg(FormatLabels.rekordbox),
        notAdded: qsTr("%1 lists these, but they cannot be added; nothing is written").arg(FormatLabels.rekordbox),
    })
    // What picking a side means, in two sentences: the conflicts' help
    // and the buttons that answer all of them. Each row's buttons say
    // what that answer writes (EngineUpdateConflict's labels).
    readonly property string conflictExplanation: qsTr("%1's side makes "
        + "%2 match what %1 has now, "
        + "for example by removing a track %1 no longer lists. "
        + "%2's side keeps what %2 has, and "
        + "for some cues and ratings puts %2's version back onto "
        + "%1, or for a playlist %1 may "
        + "have renamed adds %1's beside %2's.").arg(FormatLabels.rekordbox).arg(FormatLabels.label("engine"))

    // The sections folded shut, by name, so a fold holds while the list is
    // analysed again after a save; for this page only, never stored. Its
    // rows stay in the model (counts and keys do not move) and fold in
    // their delegate. Engine's own, the playlists only Engine has and the
    // refused adds start folded: nothing in them needs doing.
    property var collapsedSections: ({engineOwnKept: true, engineOnlyPlaylists: true, notAdded: true})
    function isCollapsed(section) {
        return root.collapsedSections[section] === true;
    }
    function toggleSection(section) {
        const next = Object.assign({}, root.collapsedSections);
        next[section] = !root.isCollapsed(section);
        root.collapsedSections = next;
        root.applyFolds();
    }
    // A folded section keeps only its first row in the view, as an empty
    // shell of height 0 that carries the section's header; the rest stay
    // out of the view's "shown" group. Not rows of height 0 each: a
    // thousand of those throw the ListView's estimate of where a row is,
    // and it scrolls to the wrong section. The runs come from the rows'
    // own sections (rowSections), never from counts and an assumed order,
    // so a fold cannot drift onto another section's rows.
    //
    // This is the one place a row joins the view: "shown" includes
    // nothing by default, so after a reset the view gains each row only in
    // the state its fold wants, and never holds a row it then loses. With
    // every row joining first and the fold taking a folded section's rest
    // back out, the first fold on Windows (2026-10-16/17) removed 1175 of
    // 3089 rows from the middle and the end of the list, and the view's
    // anchor jumped: the page opened halfway down.
    function applyFolds() {
        const sections = root.controller.rows.rowSections();
        if (sections.length !== rowsModel.items.count) {
            return;  // the view has not caught up; its signal calls again
        }
        let start = 0;
        while (start < sections.length) {
            const name = sections[start];
            let end = start + 1;
            while (end < sections.length && sections[end] === name) {
                ++end;
            }
            // Its first row always: it carries the section's header.
            rowsModel.items.addGroups(start, 1, "shown");
            if (end - start > 1) {
                if (root.isCollapsed(name)) {
                    rowsModel.items.removeGroups(start + 1, end - start - 1, "shown");
                } else {
                    rowsModel.items.addGroups(start + 1, end - start - 1, "shown");
                }
            }
            start = end;
        }
    }
    // Model row -> the view's index, -1 for a row a fold leaves out.
    function viewIndexOf(modelRow) {
        if (modelRow < 0 || modelRow >= rowsModel.items.count) {
            return -1;
        }
        // The last read's item when it is still this row's (an item's
        // itemsIndex follows the model), so a test asking row by row does
        // not read every row each time.
        const held = root.heldRowItems;
        const item = modelRow < held.length && held[modelRow].itemsIndex === modelRow ? held[modelRow]
                                                                                       : root.rowItems()[modelRow];
        return item.inShown ? item.shownIndex : -1;
    }
    // Every row's item in rowsModel, in model order: what it is in
    // (inShown) and where (shownIndex). Read all at once, and only here.
    //
    // DelegateModelGroup.get() is unsafe (Qt 6.11.1 measured; 6.12 and
    // dev have the same code): it looks the row's item up, then allocates the script object that will
    // hold it, and a collection run inside that allocation can free the
    // item when the only objects still holding it are earlier get()
    // results nobody uses any more. The new object then holds a freed
    // item, and the heap is corrupted when it is collected in turn. The
    // folding tests read every row dozens of times and crashed one run in
    // ten that way (2026-11-10). So the previous read's objects are kept
    // until this one has every row: no row's item is ever held only by
    // dead objects while get() runs.
    property var heldRowItems: []
    function rowItems() {
        const items = [];
        for (let i = 0; i < rowsModel.items.count; ++i) {
            items.push(rowsModel.items.get(i));
        }
        root.heldRowItems = items;
        return items;
    }
    // The view's rows, for tests: which are shown.
    readonly property alias rowsModel: rowsModel
    DelegateModel {
        id: rowsModel
        model: root.controller.rows
        delegate: rowDelegate
        groups: [
            DelegateModelGroup {
                name: "shown"
                // Only applyFolds puts a row here (see there).
                includeByDefault: false
            }
        ]
        filterOnGroup: "shown"
    }
    // Rows come and go (an analysis, an answer): the folds hold. On the
    // view's own "items" group, which changes once the DelegateModel has
    // taken the model's change and before the view hears of it, so the
    // view takes a reset or an insert with its folds already applied.
    // Not on the model's modelReset: that reaches this page before the
    // DelegateModel, whose items are still the old ones then.
    Connections {
        target: rowsModel.items
        function onChanged() { root.applyFolds(); }
    }
    // RekordboxExportSyncListModel::Section's order.
    readonly property var sectionOrder: ["conflicts", "playlists", "tracksToAdd", "tracksToRemove", "membership",
        "metadataToEngine", "cuesToEngine", "restoresToRekordbox", "engineOwnKept", "engineOnlyPlaylists",
        "notAdded"]
    // The first section with rows: no room above its header.
    readonly property string firstSection: {
        const counts = root.controller.sectionCounts;
        for (const name of root.sectionOrder) {
            if ((counts[name] || 0) > 0) {
                return name;
            }
        }
        return "";
    }
    // What the three chips mean, under the intro, each chip as rows show it.
    readonly property var directionLegend: [
        {direction: "to Engine", text: "Will write into the Engine library so it matches rekordbox"},
        {direction: "back to rekordbox",
         text: "Cues or ratings Seabass had put on the rekordbox side that the export dropped will go back onto it"},
        {direction: "kept", text: "Engine's own, nothing will be written"},
    ]

    // What the overview bar draws, left to right: new, changed, removed,
    // other (RekordboxExportSyncController::categoryCounts). Conflicts are
    // not in it: they are questions, not changes yet.
    readonly property var overviewSegments: {
        const counts = root.controller.categoryCounts;
        return [
            // Both kinds of new in good: the playlists washed out with an
            // outline, as SpaceReclaimBar tells two greens apart.
            {key: "newTracks", label: (counts["newTracks"] || 0) === 1 ? "new track" : "new tracks", fill: Theme.good, outline: false, count: counts["newTracks"] || 0},
            {key: "newPlaylists", label: (counts["newPlaylists"] || 0) === 1 ? "new playlist" : "new playlists", fill: Qt.rgba(Theme.good.r, Theme.good.g, Theme.good.b, 0.3),
             outline: true, count: counts["newPlaylists"] || 0},
            {key: "changed", label: "changed", fill: Theme.accent, outline: false, count: counts["changed"] || 0},
            {key: "removed", label: "removed", fill: Theme.danger, outline: false, count: counts["removed"] || 0},
            {key: "other", label: "other", fill: Theme.textMuted, outline: false, count: counts["other"] || 0},
        ];
    }
    readonly property int overviewTotal: root.overviewSegments.reduce((sum, segment) => sum + segment.count, 0)

    // The one row open to show its details, by model row; -1 for none.
    // Kept on its row while rows come and go around it.
    property int expandedIndex: -1
    function toggleExpanded(index) {
        root.expandedIndex = root.expandedIndex === index ? -1 : index;
    }
    Connections {
        target: root.controller.rows
        function onModelReset() { root.expandedIndex = -1; }
        function onRowsInserted(parent, first, last) {
            if (root.expandedIndex >= first) {
                root.expandedIndex += last - first + 1;
            }
        }
        function onRowsRemoved(parent, first, last) {
            if (root.expandedIndex > last) {
                root.expandedIndex -= last - first + 1;
            } else if (root.expandedIndex >= first) {
                root.expandedIndex = -1;
            }
        }
    }

    // The sections a tick writes (RekordboxExportSyncListModel::writable).
    readonly property var writableSections: ["playlists", "tracksToAdd", "tracksToRemove", "membership",
        "metadataToEngine", "cuesToEngine", "restoresToRekordbox"]
    function pathForFormat(format) {
        return format === "engine" ? root.enginePath : root.rekordboxPath;
    }
    function isWritable(section) {
        return root.writableSections.indexOf(section) >= 0;
    }

    // What the rows of controls have to fit in (#616).
    readonly property real columnWidth: root.width - 2 * Theme.pageMargin

    readonly property bool idle: !root.controller.busy && !root.controller.writing

    // A hand-built controller (the QML tests') may not have the counts.
    readonly property var safeCounts: root.controller.safeCounts ?? ({})
    // What "All the safe ones" leaves for a look at each row.
    function ownTickText() {
        const removals = root.safeCounts.removals ?? 0;
        const orders = root.safeCounts.orders ?? 0;
        const parts = [];
        if (removals > 0) {
            parts.push(removals === 1 ? "1 removal" : removals + " removals");
        }
        if (orders > 0) {
            parts.push(orders === 1 ? "the order of 1 playlist" : "the order of " + orders + " playlists");
        }
        if (parts.length === 0) {
            return "";
        }
        return " \"All the safe ones\" leaves out " + parts.join(" and ") + ": select those yourself.";
    }

    function directionColor(direction) {
        if (direction === "to Engine") {
            return Theme.accent;
        }
        if (direction === "back to rekordbox") {
            return Theme.warnText;
        }
        return Theme.textMuted;
    }

    // One width for the row's checkbox slot and its direction chip, so
    // every title starts in the same column whatever the row carries. The
    // box is a row gap from what follows it, in a row and in a section's
    // header alike, so a section's title stands over its rows' chips.
    readonly property real checkSlotWidth: Theme.scaled(18) + Theme.rowSpacing
    // The cover's square, two lines of a row tall (its title and its
    // reason), and its slot after the checkbox: every row keeps the slot,
    // so the chips and titles stay in their columns, and a section's
    // header keeps it too, so its title still stands over the chips.
    readonly property real coverSide: Theme.scaled(40)
    readonly property real coverSlotWidth: root.coverSide + Theme.rowSpacing
    TextMetrics {
        id: chipMetrics
        font.bold: true
        font.pointSize: Theme.fontTiny
        text: "back to rekordbox"
    }
    readonly property real chipSlotWidth: Math.ceil(chipMetrics.advanceWidth) + 12

    // Scrolling the list folds the header's description away (the intro
    // and the legend) and leaves the crumb and the row of counts and
    // buttons: what is read once gives its room to the list, what is used
    // stays. Back at the top of the list it unfolds again. The mechanism
    // is Clean Up Duplicates' (CleanupPage.qml); see ScrollCollapse for
    // when.
    ScrollCollapse {
        id: headerCollapse
        flickable: rowsList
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

        // A ColumnLayout sized by anchors.fill does not feed its implicit
        // size back up (see ScanPage.qml's header). The row overruns the
        // bar by its top margin into bottomPadding, as a one-row header's
        // does (Theme.headerBottomPadding), so this is the one-row
        // header's height for a taller column.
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
                spacing: Theme.rowSpacing
                // The gap a one-row header shows under its crumb
                // (Theme.crumbGap). While the description folds, its own
                // spacing is taken off here as it goes, so the gap closes to
                // exactly this and does not jump when the folded part hides.
                Layout.bottomMargin: Theme.crumbGap - headerLayout.spacing
                    - (headerDetails.visible ? headerLayout.spacing * headerCollapse.progress : 0)
                BackBreadcrumb {
                    objectName: "breadcrumb"
                    stack: root.StackView.view
                    stickLabel: root.stickLabel
                    title: qsTr("Sync after %1 Export").arg(FormatLabels.rekordbox)
                    backEnabled: !root.controller.writing
                    backWhileBackgroundSave: editHost.backgroundSaveRunning && !(root.controller?.busy ?? false)
                    onHomeRequested: editHost.requestLeave(() => root.StackView.view.pop(null))
                    onBackRequested: editHost.requestLeave(() => root.StackView.view.pop())
                }
                Item { Layout.fillWidth: true }
            }

            // Everything the header says rather than offers, in one block
            // so it folds as one. Clipped while it folds; hidden once it
            // has, so it gives back its spacing too.
            Item {
                id: headerDetails
                objectName: "headerDetails"
                Layout.fillWidth: true
                Layout.preferredHeight: detailsColumn.implicitHeight * (1 - headerCollapse.progress)
                implicitHeight: detailsColumn.implicitHeight
                visible: headerCollapse.progress < 1 && detailsColumn.implicitHeight > 0
                opacity: 1 - headerCollapse.progress
                clip: true

                ColumnLayout {
                    id: detailsColumn
                    width: parent.width
                    spacing: Theme.tightSpacing

                    // What this page is for, in his words: the first line.
                    Label {
                        textFormat: Text.PlainText
                        objectName: "explanationLabel"
                        Layout.fillWidth: true
                        visible: root.controller.analyzed
                        wrapMode: Text.WordWrap
                        color: Theme.text
                        // In sync once the record is there; before it, the
                        // row below offers to make one.
                        text: root.controller.proposalEmpty && root.controller.cuesDiffer
                            ? qsTr("The tracks and playlists in %1 match this stick's %2 library. Only cue points "
                              + "differ.").arg(FormatLabels.label("engine")).arg(FormatLabels.rekordbox)
                            : root.controller.proposalEmpty && root.controller.tracksLeftOutNote.length > 0
                            ? "Engine already matches what could be read of this stick's rekordbox library."
                            : root.controller.proposalEmpty && root.controller.hasBaseline
                            ? "This stick is in sync: Engine already matches its rekordbox library."
                            : root.controller.proposalEmpty
                            ? "Engine already matches this stick's rekordbox library."
                            : qsTr("%1 has changed the library on this stick. This page brings everything back "
                              + "in step with %2.").arg(FormatLabels.rekordbox).arg(FormatLabels.label("engine"))
                    }

                    // Track entries of a damaged export.pdb the analysis
                    // left out (#508): counted, with what to do.
                    IconLabel {
                        objectName: "tracksLeftOutNotice"
                        Layout.fillWidth: true
                        visible: root.controller.analyzed && root.controller.tracksLeftOutNote.length > 0
                        iconName: "dialog-warning"
                        color: Theme.conflictText
                        wrapMode: Text.WordWrap
                        text: root.controller.tracksLeftOutNote
                    }

                    Label {
                        textFormat: Text.PlainText
                        id: introLabel
                        objectName: "introLabel"
                        Layout.fillWidth: true
                        visible: text.length > 0
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        text: root.controller.introText
                    }

                    // What Save does with the rows, and what "All the safe
                    // ones" leaves to the person: the same whatever is
                    // selected, so nothing moves with a tick.
                    Label {
                        textFormat: Text.PlainText
                        objectName: "selectionLabel"
                        Layout.fillWidth: true
                        visible: root.controller.analyzed && !root.controller.proposalEmpty
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        text: "Sync Engine writes what you select. The rest stays as it is and is offered again at the "
                            + "next sync." + root.ownTickText()
                    }

                    // What the chips say, one line each, the chip as rows
                    // show it.
                    Repeater {
                        model: root.controller.analyzed ? root.directionLegend : []
                        delegate: RowLayout {
                            id: legendLine
                            required property var modelData
                            objectName: "legendLine"
                            Layout.fillWidth: true
                            spacing: 0
                            Item {
                                Layout.preferredWidth: root.chipSlotWidth
                                Layout.alignment: Qt.AlignVCenter
                                implicitHeight: legendChip.implicitHeight
                                StatusBadge {
                                    id: legendChip
                                    objectName: "legendChip"
                                    label: legendLine.modelData.direction
                                    badgeColor: root.directionColor(legendLine.modelData.direction)
                                }
                            }
                            Label {
                                textFormat: Text.PlainText
                                objectName: "legendText"
                                Layout.fillWidth: true
                                Layout.leftMargin: Theme.tightSpacing
                                Layout.alignment: Qt.AlignVCenter
                                wrapMode: Text.WordWrap
                                color: Theme.textMuted
                                font.pointSize: Theme.fontSmall
                                text: legendLine.modelData.text
                            }
                        }
                    }

                }
            }

            // The counts, the link and the buttons beside each other, or each
            // on lines of its own where they don't fit (#616).
            GridLayout {
                id: summaryRow
                objectName: "summaryRow"
                readonly property bool fits: root.columnWidth >= figures.oneLineWidth + actions.oneLineWidth
                    + (root.controller.cuesDiffer ? Theme.scaled(220) + 2 * columnSpacing : columnSpacing)
                Layout.fillWidth: true
                columns: fits ? 3 : 1
                columnSpacing: 2 * Theme.rowSpacing
                rowSpacing: Theme.tightSpacing
                visible: root.controller.analyzed

                WrappingRow {
                    id: figures
                    Layout.fillWidth: !summaryRow.fits
                    Layout.preferredWidth: oneLineWidth
                    spacing: 2 * Theme.rowSpacing
                    Figure {
                        objectName: "checkedFigure"
                        value: root.controller.checkedCount
                        label: "selected"
                    }
                    Figure {
                        objectName: "conflictFigure"
                        value: root.controller.conflictCount
                        label: "conflicts"
                        valueColor: root.controller.conflictCount > 0 ? Theme.conflictText : Theme.text
                    }
                }
                Label {
                    id: cuesLink
                    objectName: "syncCuePointsLink"
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    visible: root.controller.cuesDiffer
                    wrapMode: Text.WordWrap
                    color: Theme.textMuted
                    textFormat: Text.StyledText
                    linkColor: Theme.accent
                    text: (root.controller.onlyCues || root.controller.proposalEmpty ? "Only cues differ." : "Cue points differ.")
                        + " <a href=\"sync-cue-points\">Sync Cue Points</a> shows them with waveforms."
                    onLinkActivated: editHost.requestLeave(() => root.syncCuePointsRequested(
                        root.stickLabel, root.rekordboxPath, root.enginePath))
                    HoverHandler {
                        cursorShape: cuesLink.hoveredLink.length > 0 ? Qt.PointingHandCursor : Qt.ArrowCursor
                    }
                }
                Item {
                    visible: summaryRow.fits && !root.controller.cuesDiffer
                    Layout.fillWidth: true
                }
                WrappingRow {
                    id: actions
                    visible: root.controller.canUndo || !root.controller.proposalEmpty
                    Layout.fillWidth: !summaryRow.fits
                    Layout.preferredWidth: oneLineWidth
                    Button {
                        objectName: "undoLastSaveButton"
                        height: actions.lineHeight
                        text: "Undo Last Save"
                        visible: root.controller.canUndo
                        enabled: root.idle
                        ToolTip.visible: hovered
                        ToolTip.text: "Revert the last save: restores every file it touched to what it was before"
                        onClicked: root.controller.undoLastOperation()
                    }
                    // Neither while the libraries match: there is nothing to
                    // select then (#97). They keep their places and widths
                    // whatever is selected.
                    Button {
                        objectName: "selectNoneButton"
                        height: actions.lineHeight
                        text: "Select None"
                        visible: !root.controller.proposalEmpty
                        enabled: root.idle && (root.controller.canStage === true || root.ownBatchStaged)
                        ToolTip.visible: hovered
                        ToolTip.text: "Take back every selected row, every answer and every Leave Out chosen here"
                        onClicked: root.controller.selectNone()
                    }
                    // A disabled control gets no hover events of its own, so the
                    // handler sits on the slot around it (as BackBreadcrumb's).
                    Item {
                        id: safeSlot
                        objectName: "safeSlot"
                        visible: !root.controller.proposalEmpty
                        implicitWidth: safeButton.implicitWidth
                        implicitHeight: safeButton.implicitHeight
                        height: actions.lineHeight
                        readonly property bool tipShown: safeHover.hovered
                        Button {
                            id: safeButton
                            objectName: "safeButton"
                            anchors.fill: parent
                            highlighted: true
                            readonly property int offered: root.safeCounts.safe ?? 0
                            readonly property int unticked: root.safeCounts.left ?? 0
                            text: "All the safe ones (" + safeButton.offered + ")"
                            enabled: root.idle && safeButton.unticked > 0
                            readonly property string tip: safeButton.unticked > 0
                                ? "Select everything that takes nothing out of " + FormatLabels.label("engine")
                                  + " and needs no answer from you"
                                : safeButton.offered > 0 ? "All of them are selected"
                                : "There is none. Look at each row and select what you want, or answer a conflict"
                            ToolTip.visible: safeHover.hovered
                            ToolTip.text: safeButton.tip
                            onClicked: root.controller.includeSafe()
                        }
                        HoverHandler { id: safeHover }
                    }
                }
            }

            // The libraries match and the stick has no record yet: the record
            // is what the next sync compares against, so it gets a button of
            // its own that saves it at once, not a Save of nothing
            // (#97). An older one moves on with any save on the stick (#451).
            GridLayout {
                objectName: "rememberRow"
                Layout.fillWidth: true
                columns: root.columnWidth >= Theme.scaled(180) + columnSpacing + rememberButton.implicitWidth ? 2 : 1
                columnSpacing: Theme.rowSpacing
                rowSpacing: Theme.tightSpacing
                visible: root.controller.analyzed && root.controller.canRememberExport
                Label {
                    textFormat: Text.PlainText
                    objectName: "rememberExportText"
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: Theme.textMuted
                    text: "Records this rekordbox export as the starting point, so the next sync can tell what "
                          + "changed."
                }
                Button {
                    id: rememberButton
                    objectName: "rememberExportButton"
                    highlighted: true
                    text: "Remember this export"
                    enabled: root.idle
                    onClicked: root.controller.rememberExport()
                }
            }

            // Where the bar would be, when there is nothing for it.
            Label {
                textFormat: Text.PlainText
                objectName: "overviewNothing"
                Layout.fillWidth: true
                visible: root.controller.analyzed && root.overviewTotal === 0
                color: Theme.textMuted
                text: "Nothing to add, remove or move."
            }

            // What the proposal holds, drawn to scale, in the
            // idiom of SpaceReclaimBar: the same ground, the same
            // height, a legend so nothing rests on colour alone.
            // Under the counts, and it stays when the header folds:
            // slim then, without its legend, as Clean Up
            // Duplicates' space bar does (SpaceReclaimBar's
            // compactness: 26 down to Theme.tightSpacing).
            ColumnLayout {
                objectName: "overview"
                Layout.fillWidth: true
                spacing: 0
                visible: root.controller.analyzed && root.overviewTotal > 0

                Item {
                    objectName: "overviewBar"
                    Layout.fillWidth: true
                    implicitHeight: 26 + (Theme.tightSpacing - 26) * headerCollapse.progress

                    Rectangle {
                        anchors.fill: parent
                        radius: 3
                        color: Theme.groupBackground
                        border.color: Theme.borderSubtle
                        border.width: 1
                    }
                    Row {
                        id: overviewSegmentsRow
                        anchors.fill: parent
                        anchors.margins: 1
                        spacing: 2
                        function span(count) {
                            return count > 0 && root.overviewTotal > 0
                                ? Math.max(2, width * (count / root.overviewTotal) - 2) : 0;
                        }
                        Repeater {
                            model: root.overviewSegments
                            delegate: Rectangle {
                                required property var modelData
                                objectName: "overviewSegment_" + modelData.key
                                width: overviewSegmentsRow.span(modelData.count)
                                height: parent.height
                                radius: 2
                                color: modelData.fill
                                border.color: Theme.good
                                border.width: modelData.outline ? 1 : 0
                                visible: width > 0
                            }
                        }
                    }
                }

                // The legend folds with the header and hides once it
                // has, so nothing jumps.
                Item {
                    objectName: "overviewLegend"
                    Layout.fillWidth: true
                    Layout.preferredHeight: (overviewLegendFlow.implicitHeight + 10) * (1 - headerCollapse.progress)
                    visible: headerCollapse.progress < 1
                    opacity: 1 - headerCollapse.progress
                    clip: true
                    Flow {
                        id: overviewLegendFlow
                        y: 10
                        width: parent.width
                        spacing: 18
                        Repeater {
                            model: root.overviewSegments
                            delegate: Row {
                                id: swatchRow
                                required property var modelData
                                objectName: "overviewLegend_" + modelData.key
                                // A category with nothing in it is left out.
                                visible: modelData.count > 0
                                spacing: 7
                                readonly property int count: modelData.count
                                Rectangle {
                                    id: swatch
                                    width: 10
                                    height: 10
                                    radius: 2
                                    anchors.verticalCenter: parent.verticalCenter
                                    color: swatchRow.modelData.fill
                                    border.color: swatchRow.modelData.outline ? Theme.good : Theme.borderSubtle
                                    border.width: 1
                                }
                                Label {
                                    textFormat: Text.PlainText
                                    objectName: "overviewLegendText"
                                    // The category said in counts of tracks and
                                // playlists (the controller's legendTexts).
                                text: root.controller.legendTexts[swatchRow.modelData.key] || ""
                                    width: Math.max(0, Math.min(implicitWidth, overviewLegendFlow.width - swatch.width - swatchRow.spacing))
                                    wrapMode: Text.WordWrap
                                    font.pointSize: Theme.fontSmall
                                    color: Theme.textMuted
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    component Figure: RowLayout {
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

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: Theme.pageMargin
        spacing: Theme.sectionSpacing

        Label {
            textFormat: Text.PlainText
            objectName: "errorLabel"
            visible: text.length > 0
            text: root.controller.errorMessage
            color: Theme.danger
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
        Label {
            textFormat: Text.PlainText
            objectName: "statusLabel"
            visible: text.length > 0
            text: root.controller.statusMessage
            color: Theme.good
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
        // Selected with copying rekordbox's analysis switched off: how many
        // of the tracks to be written get none of it, and where the switch is;
        // read again whenever a switch changes, so it never says off what
        // is on (#178). No link: Preferences over a page with staged
        // changes could leave them with no page showing them.
        Label {
            objectName: "analysisOffNote"
            // A hand-built controller (the QML tests') may not have it.
            text: {
                const settings = root.appSettingsController;
                if (settings) {
                    void settings.copyBeatGridsOnSync;
                    void settings.copyWaveformsOnSync;
                    void settings.experimentalFeaturesEnabled;
                }
                return root.controller.analysisOffNote ?? "";
            }
            visible: text.length > 0
            textFormat: Text.PlainText
            color: Theme.textMuted
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }

        // Tracks whose row puts Engine's cue back over a 0:00 cue on
        // rekordbox (startCuesOverEngine, "Ignore cues at 0:00" on): this
        // says how many, and that they can simply be cleaned off, counted
        // by what the rows' writes do (a row that also restores a dropped
        // cue carries ExportDropped, not the start-cue reason). Hidden at
        // 0, while busy, and with the preference off no row writes over a
        // 0:00 cue, so it stays hidden. A hand-built controller (the QML
        // tests') may not have the count.
        WarningBanner {
            objectName: "cuesAtZeroNote"
            visible: (root.controller.startCueOverEngineCount ?? 0) > 0 && !root.controller.busy
            text: {
                const count = root.controller.startCueOverEngineCount ?? 0;
                return count + (count === 1 ? " track has" : " tracks have")
                    + " a cue at 0:00 on rekordbox, most likely left by the export. Engine's cue goes over it.";
            }
            Button {
                objectName: "cleanUpCuesAtZeroButton"
                text: "Clean Up Cues at 0:00"
                enabled: !root.controller.busy && !root.controller.writing
                ToolTip.visible: hovered
                ToolTip.text: "Open Library Health's Cues at 0:00 page, where those cues can be removed"
                onClicked: editHost.requestLeave(() => root.cuesAtZeroRequested(
                    root.stickLabel, root.rekordboxPath, root.enginePath))
            }
        }

        // What earlier saves left out ("Leave Out"): the one place that
        // counts them, and lists them again. A hand-built controller (the
        // QML tests') may not have the count.
        RowLayout {
            objectName: "keptOutRow"
            readonly property int count: root.controller.keptOutCount ?? 0
            visible: root.controller.analyzed && count > 0
            Layout.fillWidth: true
            spacing: Theme.rowSpacing
            Label {
                objectName: "keptOutText"
                textFormat: Text.PlainText
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                color: Theme.textMuted
                text: (parent.count === 1 ? "1 change is left out until rekordbox changes it."
                                          : parent.count + " changes are left out until rekordbox changes them.")
                    + (root.controller.keptOutShown ? " They are in the list again, marked \"Left out\"." : "")
            }
            Button {
                objectName: "showKeptOutButton"
                visible: !root.controller.keptOutShown
                text: "Show Them"
                enabled: root.idle
                ToolTip.visible: showKeptOutHover.hovered
                ToolTip.text: "List them with the rest. Offer Again on a row takes it back in"
                onClicked: root.controller.showKeptOut()
                HoverHandler { id: showKeptOutHover }
            }
        }

        ListView {
            id: rowsList
            objectName: "rowsList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            interactive: contentHeight > height
            clip: true
            // No reuse: a pooled row handed back while the "shown" group
            // changes kept another row's data (a Tracks to add row drawn
            // as a playlist, so a section did not open). Rows are built
            // only while in view, and a folded section's are not in it.
            reuseItems: false
            model: rowsModel
            bottomMargin: editHost.saveClearance
            ScrollBar.vertical: BigScrollBar {}
            // BigScrollBar overlays the list, so rows stop short of it.
            readonly property real delegateWidth: width - 14

            section.property: "section"
            section.criteria: ViewSection.FullString
            section.delegate: Item {
                id: sectionHeader
                required property string section
                objectName: "sectionHeader_" + section
                readonly property int total: root.controller.sectionCounts[section] || 0
                readonly property int ticked: root.controller.sectionCheckedCounts[section] || 0
                // Rows its checkbox leaves out: changed on the stick since
                // they were chosen (#425), tracks the DJ deleted, and what
                // would bring one along.
                readonly property int leftOut: (root.controller.sectionLeftOutCounts ?? {})[section] || 0
                readonly property bool allTicked: ticked > 0 && ticked >= total - leftOut
                readonly property bool writable: root.isWritable(section)
                readonly property bool conflicts: section === "conflicts"
                // Room above every section but the list's first.
                readonly property real gapAbove: section === root.firstSection ? 0 : Theme.sectionSpacing
                readonly property bool collapsed: root.isCollapsed(section)
                width: rowsList.delegateWidth
                height: gapAbove + headerColumn.implicitHeight + Theme.tightSpacing

                ColumnLayout {
                    id: headerColumn
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    anchors.bottomMargin: Theme.tightSpacing
                    spacing: Theme.tightSpacing

                    // One line; the conflicts' buttons go below the title where
                    // they do not fit beside it (#616).
                    RowLayout {
                        id: headerRow
                        objectName: "sectionHeaderRow"
                        readonly property bool fits: headerColumn.width >= sectionTitle.implicitWidth
                            + sectionCount.implicitWidth + conflictInfo.implicitWidth + conflictActions.oneLineWidth
                            + Theme.iconSizeSmall + 2 * Theme.rowSpacing + 4 * Theme.tightSpacing
                        Layout.fillWidth: true
                        spacing: 0
                        // The columns alone change: a row and a column set one
                        // after the other are for a moment another item's cell.
                        GridLayout {
                            Layout.fillWidth: true
                            columns: headerRow.fits ? 2 : 1
                            columnSpacing: 0
                            rowSpacing: Theme.tightSpacing
                            RowLayout {
                                id: titleLine
                                Layout.fillWidth: true
                                spacing: 0
                                // The rows' checkbox slot: the title stands over their
                                // chips. None where a tick writes nothing, so that
                                // title is on the page's left line.
                                Item {
                                    visible: sectionHeader.writable
                                    Layout.preferredWidth: root.checkSlotWidth
                                    Layout.alignment: Qt.AlignVCenter
                                    implicitHeight: sectionCheck.implicitHeight
                                    SeabassCheckBox {
                                        id: sectionCheck
                                        objectName: "sectionCheck_" + sectionHeader.section
                                        anchors.verticalCenter: parent.verticalCenter
                                        visible: sectionHeader.writable
                                        // Every side, not `padding`: a style that sets a side itself
                                        // (FluentWinUI3 does) wins over it, and moved this off the line.
                                        leftPadding: 0
                                        rightPadding: 0
                                        topPadding: 0
                                        bottomPadding: 0
                                        enabled: root.idle
                                        // Selected when every row of the section is, but
                                        // for those it leaves out.
                                        checked: sectionHeader.allTicked
                                        ToolTip.visible: hovered
                                        ToolTip.text: checked ? "Deselect every row of this section"
                                            : sectionHeader.leftOut > 0
                                            ? "Select every row of this section, except tracks you deleted and what changed on the stick since you chose it"
                                            : "Select every row of this section"
                                        onToggled: {
                                            root.controller.setSectionIncluded(sectionHeader.section, checked);
                                            // The click broke the binding; the counts decide.
                                            sectionCheck.checked = Qt.binding(() => sectionHeader.allTicked);
                                        }
                                    }
                                }
                                Item {
                                    visible: sectionHeader.writable
                                    Layout.preferredWidth: root.coverSlotWidth
                                }
                                // The title, and its count, fold the section open or
                                // shut, as the chevron does.
                                Subtitle {
                                    id: sectionTitle
                                    objectName: "sectionTitle"
                                    Layout.alignment: Qt.AlignBaseline
                                    text: root.sectionTitles[sectionHeader.section] || sectionHeader.section
                                    HoverHandler { cursorShape: Qt.PointingHandCursor }
                                    TapHandler {
                                        objectName: "sectionTitleTap"
                                        onTapped: root.toggleSection(sectionHeader.section)
                                    }
                                }
                                Label {
                                    id: sectionCount
                                    textFormat: Text.PlainText
                                    objectName: "sectionCount"
                                    Layout.alignment: Qt.AlignBaseline
                                    Layout.leftMargin: Theme.tightSpacing
                                    text: sectionHeader.total
                                    font.family: Theme.dataFamily
                                    color: Theme.textMuted
                                    HoverHandler { cursorShape: Qt.PointingHandCursor }
                                    TapHandler { onTapped: root.toggleSection(sectionHeader.section) }
                                }
                                InfoButton {
                                    id: conflictInfo
                                    objectName: "conflictInfoButton"
                                    visible: sectionHeader.conflicts
                                    Layout.leftMargin: Theme.tightSpacing
                                    Layout.alignment: Qt.AlignVCenter
                                    explanationTitle: "Picking a side"
                                    summaryText: root.conflictExplanation
                                    explanationText: "Seabass cannot tell which library is right about these, so it asks.\n\n"
                                        + "Open a conflict to see, under each button's words, every line that answer writes. "
                                        + "An answer's edits are selected in their own sections and saved with the rest."
                                }
                                Label {
                                    textFormat: Text.PlainText
                                    objectName: "sectionNote"
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: 0
                                    Layout.alignment: Qt.AlignBaseline
                                    Layout.leftMargin: Theme.rowSpacing
                                    // Beside the count: what the section is, read
                                    // with its title.
                                    horizontalAlignment: Text.AlignLeft
                                    elide: Text.ElideRight
                                    color: Theme.textMuted
                                    font.pointSize: Theme.fontSmall
                                    text: root.sectionNotes[sectionHeader.section] || ""
                                }
                            }
                            // Every conflict answered at once, answered ones too;
                            // the ones still open kept as Engine has them; or
                            // every answer taken back.
                            WrappingRow {
                                id: conflictActions
                                objectName: "conflictActions"
                                visible: sectionHeader.conflicts
                                Layout.fillWidth: !headerRow.fits
                                Layout.preferredWidth: headerRow.fits ? oneLineWidth : 0
                                Layout.leftMargin: headerRow.fits ? Theme.rowSpacing : 0
                                Layout.alignment: Qt.AlignVCenter
                                spacing: Theme.tightSpacing
                                Button {
                                    objectName: "rekordboxSideForAllButton"
                                    height: conflictActions.lineHeight
                                    text: qsTr("%1's side for all").arg(FormatLabels.rekordbox)
                                    enabled: root.idle
                                    ToolTip.visible: hovered
                                    // Named, so a test can read what the tip says.
                                    readonly property string toolTipText: "Answer every conflict with rekordbox's side; the "
                                        + "edits are selected in their sections. " + root.conflictExplanation
                                    ToolTip.text: toolTipText
                                    onClicked: root.controller.resolveAllConflicts(true)
                                }
                                Button {
                                    objectName: "keepEngineForTheRestButton"
                                    height: conflictActions.lineHeight
                                    text: qsTr("Keep %1's for the rest (%2)").arg(FormatLabels.label("engine")).arg(root.controller.openAnswerCount)
                                    enabled: root.idle && root.controller.openAnswerCount > 0
                                    ToolTip.visible: hovered
                                    readonly property string toolTipText: qsTr("Answer every conflict that is still open with %1's side. The answers you gave stay, and so does every question whose answer would make or change a playlist in %1. ").arg(FormatLabels.label("engine"))
                                        + root.conflictExplanation
                                    ToolTip.text: toolTipText
                                    onClicked: root.controller.keepEngineForTheRest()
                                }
                                ToolButton {
                                    objectName: "clearAllChoicesButton"
                                    height: conflictActions.lineHeight
                                    text: "Clear all choices"
                                    font.pointSize: Theme.fontSmall
                                    enabled: root.idle && sectionHeader.ticked > 0
                                    ToolTip.visible: hovered
                                    ToolTip.text: "Take back every answer: every conflict is open again"
                                    onClicked: root.controller.clearAllConflictResolutions()
                                }
                            }
                        }
                        // Folds the section open or shut, in the rows'
                        // chevron column.
                        IconToolButton {
                            objectName: "sectionChevron"
                            Layout.leftMargin: Theme.tightSpacing
                            Layout.rightMargin: Theme.tightSpacing
                            Layout.alignment: headerRow.fits ? Qt.AlignVCenter : Qt.AlignTop
                            // Beside the title's line, not the two.
                            Layout.topMargin: headerRow.fits ? 0 : Math.max(0, (titleLine.height - height) / 2)
                            implicitWidth: Theme.iconSizeSmall
                            implicitHeight: Theme.iconSizeSmall
                            // Every side, not `padding`: a style that sets a side itself
                            // (FluentWinUI3 does) wins over it, and moved this off the line.
                            leftPadding: 0
                            rightPadding: 0
                            topPadding: 0
                            bottomPadding: 0
                            flat: true
                            iconName: sectionHeader.collapsed ? "arrow-right" : "arrow-down"
                            iconSize: Theme.iconSizeSmall * 0.5
                            iconColor: Theme.textMuted
                            text: sectionHeader.collapsed ? "Show this section" : "Hide this section"
                            ToolTip.visible: hovered
                            ToolTip.text: sectionHeader.collapsed ? "Show this section's rows" : "Hide this section's rows"
                            onClicked: root.toggleSection(sectionHeader.section)
                        }
                    }

                    // One line over the conflicts; the help says what the
                    // two sides mean.
                    Label {
                        textFormat: Text.PlainText
                        objectName: "conflictExplanation"
                        visible: sectionHeader.conflicts
                        Layout.fillWidth: true
                        Layout.rightMargin: Theme.tightSpacing
                        elide: Text.ElideRight
                        color: Theme.textMuted
                        text: "Each button says what it writes. Nothing is written for a conflict you leave open."
                    }
                }
            }

            // A row of the list (rowsModel's delegate).
            Component {
                id: rowDelegate
                Rectangle {
                    id: row
                    required property int index
                    // The row in the controller's model: rows of a folded
                    // section are left out of the view (rowsModel), so the
                    // view's index is not it.
                    readonly property int modelRow: DelegateModel.itemsIndex
                    required property string section
                    required property string kind
                    required property string key
                    required property string title
                    required property string artist
                    required property string detail
                    required property string reason
                    required property bool isConflict
                    required property string rekordboxChoiceLabel
                    required property string engineChoiceLabel
                    required property string resolvedSide
                    required property bool included
                    required property string direction
                    required property bool fromConflict
                    required property var details
                    required property bool hasTrack
                    required property string artworkPath
                    required property string fallbackArtworkPath
                    required property var cueSides
                    required property var playTrack
                    required property bool changedSinceChosen
                    required property bool canKeepOut
                    required property bool keptOut

                    readonly property bool writable: root.isWritable(section)
                    readonly property bool expanded: root.expandedIndex === modelRow
                    // Where everything under the title row starts: the title's column.
                    readonly property real textIndent: root.checkSlotWidth + root.coverSlotWidth + root.chipSlotWidth
                        + Theme.tightSpacing

                    // Its section folded (root.collapsedSections): no height,
                    // not shown, nothing built inside.
                    readonly property bool folded: root.isCollapsed(section)

                    width: rowsList.delegateWidth
                    implicitHeight: row.folded ? 0 : rowContent.implicitHeight
                    height: implicitHeight
                    visible: !row.folded
                    color: hover.hovered ? Theme.rowHover : (row.modelRow % 2 === 0 ? Theme.rowEven : Theme.rowOdd)
                    HoverHandler {
                        id: hover
                        cursorShape: Qt.PointingHandCursor
                    }
                    // A click on the row's text opens it; the checkbox and the
                    // buttons take their own clicks first.
                    TapHandler {
                        objectName: "rowTap"
                        onTapped: root.toggleExpanded(row.modelRow)
                    }

                    // The row itself, built only while its section is open: a
                    // folded section's rows are this shell alone, height 0 and
                    // hidden, so even Engine's own (a thousand rows and more)
                    // stay light when they all fit in the view at once.
                    Loader {
                        id: rowContent
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.top: parent.top
                        active: !row.folded
                        sourceComponent: Item {
                            implicitHeight: Math.max(rowColumn.implicitHeight, row.hasTrack ? root.coverSide : 0)
                                + 2 * Theme.tightSpacing
                            // The track's cover, read off the GUI thread at the size it
                            // is drawn (ArtworkImage), on the square a row without one
                            // shows; it plays the row's copy of the track (#133), the
                            // key shown while the row is hovered. A playlist's row
                            // leaves the slot empty.
                            PlayableCover {
                                objectName: "rowCoverSlot"
                                visible: row.hasTrack
                                x: root.checkSlotWidth
                                y: Theme.tightSpacing
                                width: root.coverSide
                                height: root.coverSide
                                // Outlined: the surface is the odd rows' own tone.
                                border.color: Theme.borderSubtle
                                border.width: 1
                                source: row.artworkPath
                                fallbackSource: row.fallbackArtworkPath
                                playbackController: root.playbackController
                                playSource: ({format: row.playTrack.side || "",
                                              libraryPath: root.pathForFormat(row.playTrack.side || ""),
                                              sourceId: row.playTrack.sourceId || ""})
                                playFilePath: row.playTrack.filePath || ""
                                unavailableText: "No audio file on the stick for this track"
                                playText: row.playTrack.side === "engine" ? "Play Engine's copy of the track"
                                                                         : "Play rekordbox's copy of the track"
                                rowHovered: hover.hovered
                                onPlayRequested: {
                                    const t = row.playTrack;
                                    root.playbackController.load(t.side, root.pathForFormat(t.side), t.sourceId,
                                        t.filePath, t.title, t.artist, t.artworkPath, t.cues);
                                }
                            }

                            ColumnLayout {
                                id: rowColumn
                                anchors.left: parent.left
                                anchors.right: parent.right
                                anchors.top: parent.top
                                anchors.topMargin: Theme.tightSpacing
                                spacing: 2

                                RowLayout {
                                    Layout.fillWidth: true
                                    spacing: 0
                                    Item {
                                        Layout.preferredWidth: root.checkSlotWidth
                                        Layout.alignment: Qt.AlignVCenter
                                        implicitHeight: rowCheck.implicitHeight
                                        SeabassCheckBox {
                                            id: rowCheck
                                            objectName: "rowCheck"
                                            visible: row.writable
                                            // Every side, not `padding`: a style that sets a side itself
                                            // (FluentWinUI3 does) wins over it, and moved this off the line.
                                            leftPadding: 0
                                            rightPadding: 0
                                            topPadding: 0
                                            bottomPadding: 0
                                            enabled: root.idle
                                            checked: row.included
                                            ToolTip.visible: hovered
                                            // The delete of a playlist whose id rekordbox gave to another
                                            // one: left alone, the record cannot hold it beside that one.
                                            ToolTip.text: !row.included ? "Write this with Sync Engine"
                                                : row.key.startsWith("reused:") ? qsTr("Keep this playlist in %1").arg(FormatLabels.label("engine"))
                                                : "Not now. The next sync offers it again"
                                            onToggled: {
                                                root.controller.setIncluded(row.modelRow, checked);
                                                rowCheck.checked = Qt.binding(() => row.included);
                                            }
                                        }
                                    }
                                    // The cover's slot; the cover itself is drawn over
                                    // it below, two lines tall.
                                    Item {
                                        Layout.preferredWidth: root.coverSlotWidth
                                    }
                                    Item {
                                        Layout.preferredWidth: root.chipSlotWidth
                                        Layout.alignment: Qt.AlignVCenter
                                        implicitHeight: chip.implicitHeight
                                        StatusBadge {
                                            id: chip
                                            objectName: "directionChip"
                                            visible: row.direction.length > 0
                                            label: row.direction
                                            badgeColor: root.directionColor(row.direction)
                                        }
                                    }
                                    Label {
                                        objectName: "rowTitle"
                                        Layout.leftMargin: Theme.tightSpacing
                                        Layout.fillWidth: true
                                        // A short title is never cut for the detail
                                        // beside it; a long one gives way past a third.
                                        Layout.minimumWidth: Math.min(implicitWidth, rowsList.width / 3)
                                        elide: Text.ElideRight
                                        textFormat: Text.PlainText
                                        font.bold: true
                                        text: row.title
                                    }
                                    Label {
                                        objectName: "rowArtist"
                                        Layout.maximumWidth: rowsList.width * 0.25
                                        visible: row.artist.length > 0
                                        Layout.leftMargin: Theme.rowSpacing
                                        elide: Text.ElideRight
                                        textFormat: Text.PlainText
                                        color: Theme.textMuted
                                        text: row.artist
                                    }
                                    Label {
                                        objectName: "rowDetail"
                                        Layout.maximumWidth: rowsList.width * 0.3
                                        visible: row.detail.length > 0
                                        Layout.leftMargin: Theme.rowSpacing
                                        elide: Text.ElideMiddle
                                        textFormat: Text.PlainText
                                        font.family: Theme.dataFamily
                                        font.pointSize: Theme.fontSmall
                                        color: Theme.textMuted
                                        text: row.detail
                                    }
                                    // Shown on the row under the pointer, and
                                    // to the keyboard; its room is kept, so
                                    // nothing beside it moves.
                                    ToolButton {
                                        id: keepOutButton
                                        objectName: "keepOutButton"
                                        visible: row.canKeepOut
                                        opacity: row.keptOut || hover.hovered || activeFocus ? 1 : 0
                                        Layout.leftMargin: Theme.tightSpacing
                                        Layout.alignment: Qt.AlignVCenter
                                        font.pointSize: Theme.fontSmall
                                        enabled: root.idle
                                        text: row.keptOut ? "Offer Again" : "Leave Out"
                                        ToolTip.visible: keepOutHover.hovered
                                        ToolTip.text: row.keptOut ? "Take this back in: the next sync offers it again"
                                                                  : "Leave this out until rekordbox changes it"
                                        onClicked: root.controller.setKeptOut(row.modelRow, !row.keptOut)
                                        HoverHandler { id: keepOutHover }
                                    }
                                    IconToolButton {
                                        objectName: "expandButton"
                                        Layout.leftMargin: Theme.tightSpacing
                                        Layout.rightMargin: Theme.tightSpacing
                                        Layout.alignment: Qt.AlignVCenter
                                        implicitWidth: Theme.iconSizeSmall
                                        implicitHeight: Theme.iconSizeSmall
                                        // Every side, not `padding`: a style that sets a side itself
                                        // (FluentWinUI3 does) wins over it, and moved this off the line.
                                        leftPadding: 0
                                        rightPadding: 0
                                        topPadding: 0
                                        bottomPadding: 0
                                        flat: true
                                        iconName: row.expanded ? "arrow-down" : "arrow-right"
                                        iconSize: Theme.iconSizeSmall * 0.5
                                        iconColor: Theme.textMuted
                                        text: row.expanded ? "Hide details" : "Show details"
                                        ToolTip.visible: hovered
                                        ToolTip.text: row.expanded ? "Hide what happens to this" : "Show exactly what happens to this"
                                        onClicked: root.toggleExpanded(row.modelRow)
                                    }
                                }

                                Label {
                                    objectName: "rowReason"
                                    Layout.fillWidth: true
                                    Layout.leftMargin: row.textIndent
                                    Layout.rightMargin: Theme.tightSpacing
                                    visible: row.reason.length > 0
                                    wrapMode: Text.WordWrap
                                    maximumLineCount: 2
                                    elide: Text.ElideRight
                                    textFormat: Text.PlainText
                                    color: Theme.textMuted
                                    font.pointSize: Theme.fontSmall
                                    text: row.reason
                                }

                                Label {
                                    objectName: "keptOutLabel"
                                    Layout.fillWidth: true
                                    Layout.leftMargin: row.textIndent
                                    Layout.rightMargin: Theme.tightSpacing
                                    visible: row.keptOut
                                    elide: Text.ElideRight
                                    textFormat: Text.PlainText
                                    color: Theme.warnText
                                    font.pointSize: Theme.fontSmall
                                    text: "Left out until rekordbox changes it"
                                }

                                ChangedSinceChosenNote {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: row.textIndent
                                    Layout.rightMargin: Theme.tightSpacing
                                    visible: row.changedSinceChosen
                                }

                                // A conflict: one button per side, the chosen one
                                // highlighted, and the answer can be taken back.
                                RowLayout {
                                    objectName: "conflictChoices"
                                    visible: row.isConflict
                                    Layout.leftMargin: row.textIndent
                                    Layout.rightMargin: Theme.tightSpacing
                                    Layout.fillWidth: true
                                    spacing: Theme.tightSpacing
                                    Button {
                                        objectName: "rekordboxChoiceButton"
                                        visible: row.rekordboxChoiceLabel.length > 0
                                        text: row.rekordboxChoiceLabel
                                        highlighted: row.resolvedSide === "rekordbox"
                                        enabled: root.idle
                                        ToolTip.visible: hovered
                                        ToolTip.text: "Take rekordbox's side; its edits are selected in their sections"
                                        onClicked: root.controller.resolveConflict(row.modelRow, true)
                                    }
                                    Button {
                                        objectName: "engineChoiceButton"
                                        visible: row.engineChoiceLabel.length > 0
                                        text: row.engineChoiceLabel
                                        highlighted: row.resolvedSide === "engine"
                                        enabled: root.idle
                                        ToolTip.visible: hovered
                                        ToolTip.text: qsTr("Keep %1's side").arg(FormatLabels.label("engine"))
                                        onClicked: root.controller.resolveConflict(row.modelRow, false)
                                    }
                                    Label {
                                        textFormat: Text.PlainText
                                        objectName: "chosenSideLabel"
                                        visible: row.resolvedSide.length > 0
                                        Layout.leftMargin: Theme.rowSpacing
                                        color: Theme.good
                                        font.pointSize: Theme.fontSmall
                                        text: row.resolvedSide === "rekordbox" ? qsTr("%1's side chosen").arg(FormatLabels.rekordbox) : qsTr("%1's side chosen").arg(FormatLabels.label("engine"))
                                    }
                                    ToolButton {
                                        objectName: "undoChoiceButton"
                                        visible: row.resolvedSide.length > 0
                                        text: "Undo choice"
                                        font.pointSize: Theme.fontSmall
                                        enabled: root.idle
                                        onClicked: root.controller.clearConflictResolution(row.modelRow)
                                    }
                                    Item { Layout.fillWidth: true }
                                }

                                // Opened: exactly what the save does with this row,
                                // one line each (the model's details).
                                Label {
                                    objectName: "rowDetails"
                                    Layout.fillWidth: true
                                    Layout.leftMargin: row.textIndent
                                    Layout.rightMargin: Theme.tightSpacing
                                    Layout.topMargin: Theme.tightSpacing
                                    Layout.bottomMargin: Theme.tightSpacing
                                    visible: row.expanded
                                    wrapMode: Text.WordWrap
                                    textFormat: Text.PlainText
                                    font.family: Theme.dataFamily
                                    font.pointSize: Theme.fontSmall
                                    text: row.expanded ? row.details.join("\n") : ""
                                }

                                // A row with cues, opened: each copy's cues on
                                // its waveform, as Sync Cue Points' open rows
                                // draw them, side by side, rekordbox's first.
                                // The copy the save writes is the target,
                                // dimmed, and says what it gains and loses.
                                // Built only while the row is open, so a
                                // waveform is read only for a row someone
                                // looks at; nothing on a closed row, as on
                                // Sync Cue Points.
                                GridLayout {
                                    id: cueStrips
                                    objectName: "cueStrips"
                                    readonly property bool hasTarget: row.cueSides.some((side) => side.written)
                                    Layout.fillWidth: true
                                    Layout.leftMargin: row.textIndent
                                    Layout.rightMargin: Theme.tightSpacing
                                    Layout.bottomMargin: Theme.tightSpacing
                                    visible: row.expanded && row.cueSides.length > 0
                                    columns: row.cueSides.length > 1 ? 2 : 1
                                    uniformCellWidths: true
                                    columnSpacing: Theme.rowSpacing
                                    rowSpacing: Theme.tightSpacing
                                    Repeater {
                                        model: row.expanded ? row.cueSides : []
                                        delegate: ColumnLayout {
                                            id: strip
                                            required property var modelData
                                            objectName: "cueStrip"
                                            Layout.fillWidth: true
                                            Layout.minimumWidth: 0
                                            spacing: Theme.tightSpacing
                                            RowLayout {
                                                Layout.fillWidth: true
                                                spacing: Theme.tightSpacing
                                                TableHeaderLabel {
                                                    visible: cueStrips.hasTarget
                                                    label: strip.modelData.written ? "target" : "source"
                                                }
                                                StatusBadge {
                                                    label: FormatLabels.label(strip.modelData.side)
                                                    badgeColor: strip.modelData.written ? Theme.textMuted : Theme.accent
                                                }
                                                Label {
                                                    textFormat: Text.PlainText
                                                    objectName: "cueStripText"
                                                    Layout.fillWidth: true
                                                    Layout.minimumWidth: 0
                                                    text: strip.modelData.cueText
                                                    font.family: Theme.dataFamily
                                                    font.pointSize: Theme.fontSmall
                                                    color: Theme.textMuted
                                                    elide: Text.ElideRight
                                                }
                                            }
                                            WaveformView {
                                                // A 40 px card: the lines behind the bars only.
                                                gridStyle: "lines"
                                                objectName: "cueStripWaveform"
                                                Layout.fillWidth: true
                                                Layout.preferredHeight: 40
                                                opacity: strip.modelData.written ? 0.75 : 1.0
                                                // analysisRevision: asked again when a write ends.
                                                waveformData: root.playbackController && root.playbackController.analysisRevision !== -1
                                                    ? root.playbackController.waveformFor(strip.modelData.side,
                                                        root.pathForFormat(strip.modelData.side), strip.modelData.sourceId)
                                                    : []
                                                look: root.playbackController && root.playbackController.analysisRevision !== -1
                                                    && typeof root.playbackController.waveformLookFor === "function"
                                                    ? root.playbackController.waveformLookFor(strip.modelData.side,
                                                        root.pathForFormat(strip.modelData.side), strip.modelData.sourceId)
                                                    : ""
                                                // The same cached read as the waveform's,
                                                // only the beats drawn at this width.
                                                beatsSelected: true
                                                beatData: root.playbackController && root.playbackController.analysisRevision !== -1
                                                    ? root.playbackController.beatTicksFor(strip.modelData.side,
                                                        root.pathForFormat(strip.modelData.side), strip.modelData.sourceId,
                                                        strip.modelData.durationMs, width)
                                                    : []
                                                format: strip.modelData.side
                                                cueData: strip.modelData.cues
                                                trackDurationMs: strip.modelData.durationMs
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            EmptyState {
                objectName: "nothingToSyncLabel"
                visible: rowsList.count === 0 && root.controller.analyzed && !root.controller.busy
                tone: "good"
                iconName: "checkmark"
                text: "Engine already matches this export."
            }
        }
    }

    // A cancelled analysis takes the user back to where they came from.
    Connections {
        target: root.controller
        function onScanCancelled() { root.StackView.view.pop(); }
    }

    BusyOverlay {
        anchors.fill: parent
        busy: root.controller.busy
        current: root.controller.scanCurrent
        total: root.controller.scanTotal
        label: root.controller.scanLabel.length > 0 ? root.controller.scanLabel
                                                    : "Comparing the rekordbox export with Engine..."
        unitName: "tracks"
        cancellable: root.controller.scanCancellable
        onCancelRequested: root.controller.cancelScan()
    }
}
