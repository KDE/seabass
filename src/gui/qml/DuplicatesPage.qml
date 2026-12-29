// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui
import "common/FileName.js" as FileName
import "common/SaveSummary.js" as SaveSummary

Page {
    id: root
    required property string stickLabel
    required property string rekordboxPath
    required property string enginePath
    required property var playbackController
    required property var appSettingsController

    readonly property bool hasRekordbox: rekordboxPath.length > 0
    readonly property bool hasEngine: enginePath.length > 0
    readonly property bool hasOneLibrary: root.hasRekordbox && duplicatesController.hasOneLibrary(root.rekordboxPath)
    // OneLibrary selection is deliberately page-local, not persisted into
    // appSettingsController.preferredFormat -- that setting is shared
    // with ScanPage (see FormatToggle.qml's own comment), which does not
    // know what to do with "onelibrary" as a value.
    // Rekordbox/Engine still persist exactly as before.
    // The suggestion this page makes before anything else: a copy of a
    // track is a copy, and Clean Up Duplicates is the page that removes it.
    signal cleanupRequested(string stickLabel, string rekordboxPath, string enginePath)
    property string localFormatOverride: ""
    readonly property string format: {
        if (root.localFormatOverride.length > 0) return root.localFormatOverride;
        var pref = appSettingsController.preferredFormat;
        if (pref === "engine" && hasEngine) return "engine";
        if (pref === "rekordbox" && hasRekordbox) return "rekordbox";
        return hasEngine ? "engine" : "rekordbox";
    }
    // A plain function, not a cached property: QML evaluates onFormatChanged
    // before a *dependent* property like a cached "path" has re-settled, so
    // reading a cached path here could see the previous format's value.
    // A function call is always evaluated fresh against the current format.
    function currentPath() {
        // OneLibrary shares rekordbox's own PIONEER root -- exportLibrary.db
        // lives alongside export.pdb there.
        return root.format === "engine" ? root.enginePath : root.rekordboxPath;
    }
    function formatLabel(format) { return FormatLabels.label(format); }
    // A count with its noun in English, singular or plural.
    function plural(n, one, many) {
        return n === 1 ? "1 " + one : n + " " + many;
    }

    // "3 hot cues, 1 memory cue" -- mirrors sync_controller.cpp's
    // own summarizeCueCounts() (no loop/non-loop split available here:
    // duplicates_controller.cpp's TracksRole cue map doesn't carry an
    // isLoop flag the way SyncController's does).
    function cueSummary(track) {
        var hot = 0, memory = 0;
        var cues = track.cues || [];
        for (var i = 0; i < cues.length; i++) {
            (cues[i].kind === "hot" ? hot++ : memory++);
        }
        var parts = [];
        if (hot > 0) parts.push(plural(hot, "hot cue", "hot cues"));
        if (memory > 0) parts.push(plural(memory, "memory cue", "memory cues"));
        return parts.length > 0 ? parts.join(", ") : "no cues";
    }

    // The actual conflicting options, one line per copy -- what the
    // Conflict badge's tooltip shows instead of just "these disagree,"
    // so the choice is legible from the badge alone.
    function conflictDetail(tracks) {
        var lines = [];
        // Copies often have the same file name: with the folder that tells
        // them apart then.
        var names = FileName.tellingNames(tracks.map(t => t.filePath ? t.filePath : ""), Qt.platform.os === "windows");
        for (var i = 0; i < tracks.length; i++) {
            var label = names[i].length > 0 ? names[i] : ("Copy " + (i + 1));
            lines.push(label + ": " + root.cueSummary(tracks[i]));
        }
        return lines.join("\n");
    }

    DuplicatesController {
        id: ownDuplicatesController
        objectName: "duplicatesController"
    }
    // Lets a test hand the page a controller it has prepared.
    property QtObject controllerForTesting: null
    readonly property QtObject duplicatesController: root.controllerForTesting !== null
        ? root.controllerForTesting : ownDuplicatesController
    // How many delegates the list has made so far, so a test can tell a
    // key press that made rows from the list making them on its own.
    property int delegatesMade: 0

    // Edit mode for this library: session, floating Save, leave guard.
    EditSessionHost {
        id: editHost
        // A save that landed whole is said with the toast below and the
        // groups are scanned again, so it opens no summary. Anything
        // short of whole still gets the dialog.
        quietCleanSaves: true
        feature: "dup"
        anchors.fill: parent
        libraryId: typeof EditSessionRegistry !== "undefined"
            ? EditSessionRegistry.libraryIdForPath(root.hasRekordbox ? root.rekordboxPath : root.enginePath) : ""
        stickLabel: root.stickLabel
        rekordboxPath: root.rekordboxPath
        enginePath: root.enginePath
    }

    // The window's line about a stick changed elsewhere (OldRowsLine, #628).
    readonly property var ownEdits: editHost
    function readAgain() { duplicatesController.scan(root.format, root.currentPath()); }

    Component.onCompleted: duplicatesController.scan(root.format, root.currentPath())
    onFormatChanged: duplicatesController.scan(root.format, root.currentPath())

    // A save that landed whole is said on the window's card (#546), in the
    // summary's own words ("2 groups copied"), and the groups are scanned
    // again so the list shows what is left.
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
    function afterSave(summary) {
        if (!summary || !(summary.written > 0)) {
            return;
        }
        // A background save (Clean Up's, reached through this page's link)
        // is said by the window (Main.qml), as CleanupPage leaves it: only
        // the list is read again.
        if (summary.backgroundTag && summary.backgroundTag.length > 0) {
            duplicatesController.scan(root.format, root.currentPath());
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
        duplicatesController.scan(root.format, root.currentPath());
    }
    // The summary's unit is plural ("groups", "tracks"); one of them
    // reads as one. The same rule OperationSummaryDialog uses.
    function singular(unit) {
        if (unit.endsWith("ies")) {
            return unit.substring(0, unit.length - 3) + "y";
        }
        return unit.endsWith("s") ? unit.substring(0, unit.length - 1) : unit;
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
        // Opaque background override -- see AppSettingsPage.qml's header
        // for why (KDE's Breeze style bleeds the window behind Seabass
        // through an unstyled ToolBar).
        background: Rectangle { color: Theme.surface }

        // See ScanPage.qml's header for why this is needed: a ColumnLayout
        // child sized via anchors.fill doesn't feed its implicit size back
        // up, so without this the second row renders past the ToolBar's
        // bottom edge instead of the ToolBar growing to fit it.
        implicitHeight: headerLayout.implicitHeight + 20

        ColumnLayout {
            id: headerLayout
            anchors.fill: parent
            anchors.margins: Theme.pageMargin
            spacing: 8

            RowLayout {
                Layout.fillWidth: true
                spacing: 12
                // The gap a one-row header shows under its crumb (Theme.crumbGap),
                // kept here too, before this header's second row.
                Layout.bottomMargin: Theme.crumbGap - headerLayout.spacing
                BackBreadcrumb {
                    stack: root.StackView.view
                    stickLabel: root.stickLabel
                                        title: "Cues on Duplicate Copies"
                    backEnabled: !duplicatesController.writing
                    backWhileBackgroundSave: editHost.backgroundSaveRunning && !(duplicatesController?.busy ?? false)
                    onHomeRequested: editHost.requestLeave(() => root.StackView.view.pop(null))
                    onBackRequested: editHost.requestLeave(() => root.StackView.view.pop())
                }
                Item { Layout.fillWidth: true }
                LibrarySourceToggle {
                    current: root.format
                    hasRekordbox: root.hasRekordbox
                    hasEngine: root.hasEngine
                    hasOneLibrary: root.hasOneLibrary
                    onSourceRequested: (value) => {
                        if (value === "onelibrary") {
                            root.localFormatOverride = "onelibrary";
                        } else {
                            root.localFormatOverride = "";
                            root.appSettingsController.preferredFormat = value;
                        }
                    }
                }
            }

            // The summary on the left, the page's two buttons on the right.
            // This was one RowLayout of labels at their natural width
            // beside the buttons, and a RowLayout does not wrap: once the
            // group count, what could be freed, the audio note and the
            // staged count added up to more than the window, the row ran
            // off the right edge and took "Stage All Fixable", the button
            // the page is for, with it. The labels are a Flow now, which
            // wraps, and the buttons keep their natural width beside it.
            // tst_DuplicatesPage measures it at 960, 700, 520 and 380.
            // Why this page is the second choice. Levelling cues across
            // copies keeps the copies; a DJ who wants one copy with its
            // cues wants Clean Up Duplicates, and is told so here rather
            // than after staging.
            RowLayout {
                objectName: "cleanupSuggestion"
                visible: plansListView.count > 0
                Layout.fillWidth: true
                spacing: Theme.rowSpacing
                Label {
                    textFormat: Text.PlainText
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: Theme.textMuted
                    text: "These are copies of the same track. Clean Up Duplicates keeps one copy, with every cue "
                        + "the copies hold, and removes the rest. This page keeps every copy and only levels their cues."
                }
                Button {
                    objectName: "cleanUpInsteadButton"
                    text: "Clean Up Duplicates Instead"
                    enabled: !duplicatesController.busy && !duplicatesController.writing
                    onClicked: editHost.requestLeave(() => root.cleanupRequested(root.stickLabel, root.rekordboxPath,
                                                                                 root.enginePath))
                }
            }

            RowLayout {
                id: summaryRow
                objectName: "summaryRow"
                Layout.fillWidth: true
                spacing: Theme.rowSpacing
                // What the labels can have before they would reach the
                // buttons. From the page and the buttons, never from the
                // Flow: a Flow child sized off the Flow is a binding loop
                // (see CleanupPage's filterRow), which Qt settles with a
                // stale number.
                readonly property real textRoom: Math.max(0, root.width - 2 * Theme.pageMargin
                    - summaryButtons.implicitWidth - summaryRow.spacing)

                // Layout.minimumWidth: 0, or the ColumnLayout hands the
                // Flow its unwrapped width and it never wraps at all; see
                // CleanupPage's filterRow, which found this first.
                Flow {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    Layout.alignment: Qt.AlignVCenter
                    spacing: Theme.rowSpacing

                    // Each label is at least as tall as the (i), and
                    // centred in that height, so a line of them reads as
                    // one line with it rather than hanging off its top.
                    //
                    // The count and its (i) wrap as one: the (i) explains
                    // the count, and alone on a line of its own it
                    // explains nothing.
                    Row {
                        spacing: Theme.tightSpacing
                        Label {
                            textFormat: Text.PlainText
                            width: Math.min(implicitWidth, Math.max(0, summaryRow.textRoom
                                - duplicateInfo.width - parent.spacing))
                            height: Math.max(implicitHeight, duplicateInfo.height)
                            verticalAlignment: Text.AlignVCenter
                            text: root.plural(plansListView.count, "duplicate group", "duplicate groups") + " need attention"
                            color: Theme.textMuted
                            wrapMode: Text.WordWrap
                        }
                        // What "duplicate" means here, which is the same thing
                        // it means on Clean Up Duplicates: one rule, one
                        // explanation, and both pages ask Preferences for the
                        // numbers rather than printing their own.
                        InfoButton {
                            id: duplicateInfo
                            readonly property int exactWindow: root.appSettingsController.exactMatchSeconds
                            readonly property int audioWindow: root.appSettingsController.compareAudioSeconds
                            readonly property bool audioCompared:
                                audioWindow > exactWindow && root.appSettingsController.audioComparisonSupported

                            explanationTitle: "What counts as a duplicate?"
                            summaryText: "Same artist, same title, same length (within " + exactWindow
                                + (exactWindow === 1 ? " second" : " seconds") + "). "
                                + "Filenames are ignored, because a re-export renames the same recording."
                            explanationText:
                                  "## Why length matters\n"
                                + "It is what tells a radio edit from an extended mix filed under the same "
                                + "artist and title. Without a length on both sides, nothing is grouped: "
                                + "giving one of those two the other's cues would be worse than leaving both "
                                + "alone.\n\n"
                                + (audioCompared
                                    ? "## When the lengths nearly agree\n"
                                      + "Two copies of one recording often differ by a few seconds that are "
                                      + "silence: encoder padding, a run out kept by a rip, a trimmed "
                                      + "re-export. Where the gap is more than " + exactWindow + " but no more "
                                      + "than " + audioWindow + " seconds, both files are decoded, the silence "
                                      + "at each end is measured, and the length of the music between them is "
                                      + "compared instead of the stored numbers. Both windows are yours to "
                                      + "set, under Preferences, " + PreferencesCategories.cuesAndGrids + ".\n\n"
                                    : "## When the lengths nearly agree\n"
                                      + "Seabass can decode two files whose lengths are close but not close "
                                      + "enough, measure the silence at each end, and compare the length of "
                                      + "the music itself. That is off right now. Turn it on under "
                                      + "Preferences, " + PreferencesCategories.cuesAndGrids + ".\n\n")
                                + "## Nothing here is the only way\n"
                                + "Whatever this page finds or misses, two tracks can always be merged by "
                                + "hand: open Browse Library, use the **Merge** button on a track, and pick "
                                + "the other one. That path takes no notice of lengths at all, so it is the "
                                + "answer for a pair Seabass will not group on its own.\n"
                        }
                    }
                    Label {
                        textFormat: Text.PlainText
                        visible: plansListView.count > 0
                        width: Math.min(implicitWidth, summaryRow.textRoom)
                        height: Math.max(implicitHeight, duplicateInfo.height)
                        verticalAlignment: Text.AlignVCenter
                        text: "(" + duplicatesController.totalWastedBytesHuman + " could be freed if each were on the stick once)"
                        color: Theme.textMuted
                        wrapMode: Text.WordWrap
                    }
                    Label {
                        textFormat: Text.PlainText
                        objectName: "audioComparisonNote"
                        visible: duplicatesController.audioComparisonNote.length > 0
                        width: Math.min(implicitWidth, Theme.scaled(420), summaryRow.textRoom)
                        height: Math.max(implicitHeight, duplicateInfo.height)
                        verticalAlignment: Text.AlignVCenter
                        text: duplicatesController.audioComparisonNote
                        color: Theme.textMuted
                        wrapMode: Text.WordWrap
                    }
                    Label {
                        textFormat: Text.PlainText
                        visible: duplicatesController.stagedCount > 0
                        width: Math.min(implicitWidth, summaryRow.textRoom)
                        height: Math.max(implicitHeight, duplicateInfo.height)
                        verticalAlignment: Text.AlignVCenter
                        text: duplicatesController.stagedCount + " staged, not saved yet"
                        color: Theme.warnText
                        wrapMode: Text.WordWrap
                    }
                }
                RowLayout {
                    id: summaryButtons
                    Layout.alignment: Qt.AlignRight | Qt.AlignVCenter
                    spacing: Theme.rowSpacing
                    Button {
                        objectName: "stageAllButton"
                        text: "Stage All Fixable"
                        enabled: !duplicatesController.busy && !duplicatesController.writing
                        ToolTip.visible: hovered
                        ToolTip.text: "Stage copying cues onto every clear duplicate. Conflicts are left for you."
                        onClicked: duplicatesController.applyAllUnambiguous()
                    }
                    Button {
                        objectName: "undoLastSaveButton"
                        text: "Undo Last Save"
                        visible: duplicatesController.canUndo
                        enabled: !duplicatesController.busy && !duplicatesController.writing
                        ToolTip.visible: hovered
                        ToolTip.text: "Revert the last save: restores every file it touched to what it was before"
                        onClicked: duplicatesController.undoLastOperation()
                    }
                }
            }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 16
        spacing: 8

        Label {
            textFormat: Text.PlainText
            visible: duplicatesController.errorMessage.length > 0
            text: duplicatesController.errorMessage
            color: Theme.danger
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
        Label {
            textFormat: Text.PlainText
            visible: duplicatesController.statusMessage.length > 0
            text: duplicatesController.statusMessage
            color: Theme.good
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }

        // Spelled out because this page sits between two neighbours it is
        // easy to mistake it for: Clean Up Duplicates (same duplicate
        // groups, but it consolidates them onto one copy and drops the
        // rest from the catalog -- the audio itself goes later, under
        // Free Up Space, see CleanupPage.qml's own explanation)
        // and Sync Cue Points (same cue copying, but between two catalogs
        // rather than within one).
        Label {
            textFormat: Text.PlainText
            objectName: "duplicatesMessage"
            text: "Copies of the same track inside this one library. Pick which copy's cues are right and "
                + "they are copied onto the other copies. Every copy stays in the catalog. Clean Up "
                + "Duplicates is where the redundant ones are consolidated away, and the stick's "
                + "other libraries are left alone, which is what Sync Cue Points does instead."
            color: Theme.textMuted
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
            Layout.bottomMargin: 4
        }

        TabListView {
            // Room to scroll the last row clear of the Save overlay (bottom right).
            bottomMargin: 80
            id: plansListView
            objectName: "plansList"
            // Not draggable when everything already fits.
            interactive: contentHeight > height
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            model: duplicatesController.plans
            spacing: 4
            // Which rows can take the keyboard, from the model, so a long
            // list of groups nobody can act on is walked over without
            // making rows to look at them: a group that is neither
            // actionable nor staged has its Copy Cues button hidden, and
            // is passed over unless its row is open (its copies' cards may
            // still be usable; an open row is already made).
            // rowTabbablePlan reads only the kind and the staged mark,
            // not every role.
            rowUsable: (index) => {
                const headerUsable = duplicatesController.rowTabbablePlan(index)
                    && !duplicatesController.busy && !duplicatesController.writing;
                return headerUsable || plansListView.itemAtIndex(index)?.expanded === true;
            }

            ScrollBar.vertical: BigScrollBar {}

            // One frame round each group, header and opened copies alike, so
            // several stacked groups read as distinct sets of the same track
            // rather than one long list -- the same shape as CleanupPage's.
            delegate: Rectangle {
                id: delegateRoot
                objectName: "groupFrame"
                Component.onCompleted: root.delegatesMade++
                width: ListView.view.width
                height: groupBody.implicitHeight
                color: Theme.surface
                border.color: Theme.borderSubtle
                border.width: 1
                radius: Theme.cornerRadius

                required property int index
                required property string kind
                required property string filename
                required property string description
                required property bool actionable
                required property var tracks
                required property string wastedBytesDescription
                required property bool staged
                required property string stagedDescription
                required property string alignmentNote
                required property bool changedSinceChosen

                property bool expanded: false
                // The row's boxes, for TabListView's Tab and Shift+Tab, in
                // the order they appear on screen: the header's Copy Cues
                // button first (it shows only where it can act, and is
                // passed over where it is hidden) and, while the row is
                // open, each copy's card buttons below it.
                readonly property var tabBoxes: {
                    const boxes = [copyCuesButton];
                    if (delegateRoot.expanded) {
                        for (let k = 0; k < copiesRepeater.count; ++k) {
                            const card = copiesRepeater.itemAt(k);
                            if (card) {
                                boxes.push(card.actionButton, card.playButton);
                            }
                        }
                    }
                    return boxes;
                }

                Column {
                    id: groupBody
                    width: parent.width

                    ItemDelegate {
                        id: groupHeader
                        objectName: "groupHeader"
                        width: parent.width
                        hoverEnabled: true
                        onClicked: delegateRoot.expanded = !delegateRoot.expanded
                        // Inside the frame's border, so the hover shade never
                        // paints over it.
                        topInset: delegateRoot.border.width
                        leftInset: delegateRoot.border.width
                        rightInset: delegateRoot.border.width
                        bottomInset: delegateRoot.expanded ? 0 : delegateRoot.border.width
                        background: Rectangle {
                            radius: Theme.cornerRadius
                            color: groupHeader.down ? Theme.rowPressed
                                 : groupHeader.hovered ? Theme.rowHover : "transparent"
                        }

                        ToolTip.visible: hovered
                        ToolTip.text: delegateRoot.filename

                        contentItem: ColumnLayout {
                            spacing: 2
                            RowLayout {
                                Layout.fillWidth: true
                                Label {
                                    textFormat: Text.PlainText
                                    text: delegateRoot.tracks.length > 0
                                        ? (delegateRoot.tracks[0].title + " - " + delegateRoot.tracks[0].artist)
                                        : delegateRoot.filename
                                    font.bold: true
                                    elide: Text.ElideRight
                                    // Less where the button needs the room (#616).
                                    Layout.fillWidth: true
                                    Layout.preferredWidth: 320
                                    Layout.maximumWidth: 320
                                }
                                StatusBadge {
                                    objectName: "kindBadge"
                                    label: delegateRoot.kind === "unambiguous" ? "Fixable"
                                        : delegateRoot.kind === "unaligned" ? "Not lined up" : "Conflict"
                                    badgeColor: delegateRoot.kind === "unambiguous" ? Theme.good : Theme.conflictText
                                    tooltipText: delegateRoot.actionable
                                        ? "Kept: cues, copied onto the copies missing them and moved to match each "
                                          + "copy's timing.\nUntouched: files, playlists, everything else."
                                        : delegateRoot.kind === "unaligned"
                                        ? "The copies' audio could not be lined up, so nobody knows where one copy's "
                                          + "cues belong on another. Nothing is copied.\n\n" + delegateRoot.alignmentNote
                                          // The other way out, and what it costs: Clean Up Duplicates
                                          // does not merge a removed copy's cues it cannot place either.
                                          + "\n\nClean Up Duplicates can remove the extra copies and free their space. "
                                          + "It keeps one copy with its own cues; the cues of a copy it removes "
                                          + "are not carried over."
                                        : "These copies disagree, so nothing is copied automatically; decide per-track with the "
                                          + "Copy buttons below.\n\n" + root.conflictDetail(delegateRoot.tracks)
                                }
                                StatusBadge {
                                    visible: delegateRoot.staged
                                    label: "Staged"
                                    badgeColor: Theme.warnText
                                    tooltipText: delegateRoot.stagedDescription + "\n\nNot on the stick yet: press Save."
                                }
                                Item { Layout.fillWidth: true }
                                Button {
                                    id: copyCuesButton
                                    objectName: "copyCuesButton"
                                    Keys.onTabPressed: (event) => event.accepted = plansListView.focusNextBox(delegateRoot.index, 1)
                                    Keys.onBacktabPressed: (event) => event.accepted = plansListView.focusNextBox(delegateRoot.index, -1)
                                    text: delegateRoot.staged ? "Unstage" : "Copy Cues"
                                    visible: delegateRoot.actionable || delegateRoot.staged
                                    enabled: !duplicatesController.busy && !duplicatesController.writing
                                    ToolTip.visible: hovered
                                    ToolTip.text: delegateRoot.staged
                                        ? "Take this group back out of the changes to save"
                                        : "Stage copying the one copy's cues onto every other copy of this track; Save writes it"
                                    onClicked: delegateRoot.staged
                                        ? duplicatesController.unstage(delegateRoot.index)
                                        : duplicatesController.applyOne(delegateRoot.index)
                                }
                                SeabassIcon {
                                    iconName: delegateRoot.expanded ? "arrow-down" : "arrow-right"
                                    size: Theme.iconSizeSmall * 0.75
                                    color: Theme.textMuted
                                }
                            }
                            ChangedSinceChosenNote {
                                Layout.fillWidth: true
                                visible: delegateRoot.changedSinceChosen
                            }
                            Label {
                                textFormat: Text.PlainText
                                text: delegateRoot.description
                                color: Theme.textMuted
                                Layout.fillWidth: true
                                wrapMode: Text.WordWrap
                            }
                            // What lining the copies up measured: which copy
                            // starts how much later, or could not be lined up.
                            Label {
                                textFormat: Text.PlainText
                                objectName: "alignmentNote"
                                visible: delegateRoot.alignmentNote.length > 0
                                text: delegateRoot.alignmentNote
                                color: Theme.textMuted
                                Layout.fillWidth: true
                                wrapMode: Text.WordWrap
                            }
                            Label {
                                textFormat: Text.PlainText
                                text: delegateRoot.wastedBytesDescription
                                color: Theme.textMuted
                                Layout.fillWidth: true
                                wrapMode: Text.WordWrap
                            }
                        }
                    }

                    Item {
                        objectName: "groupCopies"
                        width: parent.width
                        visible: delegateRoot.expanded
                        height: delegateRoot.expanded ? groupColumn.implicitHeight + 16 : 0

                        ColumnLayout {
                            id: groupColumn
                            anchors.fill: parent
                            anchors.margins: 8
                            spacing: 8

                        // The "meta track" this whole frame is about -- the
                        // logical song every copy below is a physical instance
                        // of. Without this, the frame just contains a bare list
                        // of copies with nothing tying them together as one
                        // group.
                        Label {
                            textFormat: Text.PlainText
                            Layout.fillWidth: true
                            text: (delegateRoot.tracks.length > 0
                                ? delegateRoot.tracks[0].title + " - " + delegateRoot.tracks[0].artist
                                : delegateRoot.filename)
                                + "  (" + delegateRoot.tracks.length + " copies)"
                            font.bold: true
                            elide: Text.ElideRight
                        }

                        Repeater {
                            id: copiesRepeater
                            model: delegateRoot.tracks
                            delegate: TrackWaveformCard {
                                required property var modelData
                                required property int index
                                track: modelData
                                tabRoute: (step) => plansListView.focusNextBox(delegateRoot.index, step)
                                // The number the alignment note calls this
                                // copy by ("Copy 2 starts 21 ms later...").
                                statusBadgeText: "COPY " + (index + 1)
                                formatLabelText: root.formatLabel(root.format)
                                showPlaylists: true
                                actionButtonText: delegateRoot.kind === "conflict" ? "Use These" : ""
                                actionButtonTooltip: delegateRoot.kind === "conflict"
                                    ? "Stage copying this copy's cue points onto the other copies; Save writes it" : ""
                                actionButtonEnabled: modelData.canGiveCues && !duplicatesController.busy
                                    && !duplicatesController.writing
                                onActionTriggered: duplicatesController.copyFromTrack(delegateRoot.index, modelData.sourceId)
                                playbackController: root.playbackController
                                playbackPath: root.currentPath()
                            }
                        }
                        }
                    }
                }
            }

            EmptyState {
                visible: plansListView.count === 0 && !duplicatesController.busy
                tone: "good"
                iconName: "checkmark"
                text: "No duplicate tracks needing attention."
            }
        }
    }

    // A cancelled scan takes the user back to where they came from.
    Connections {
        target: duplicatesController
        function onScanCancelled() { root.StackView.view.pop(); }
    }

    BusyOverlay {
        anchors.fill: parent
        busy: duplicatesController.busy
        current: duplicatesController.scanCurrent
        total: duplicatesController.scanTotal
        unitName: "tracks"
        cancellable: duplicatesController.scanCancellable
        onCancelRequested: duplicatesController.cancelScan()
        // duplicatesController.scanLabel tracks the real current phase
        // ("Scanning rekordbox tracks", then "Finding duplicates..." for
        // the grouping pass that used to leave this stuck at a frozen
        // 100% with no explanation) -- falls back to a generic label only
        // for the brief window before the first phase has reported in.
        label: duplicatesController.scanLabel.length > 0 ? duplicatesController.scanLabel : "Scanning for duplicates..."
    }
}
