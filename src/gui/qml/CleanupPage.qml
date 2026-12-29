// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui
import "common/SaveSummary.js" as SaveSummary

Page {
    id: root
    required property string stickLabel
    // The page it was opened from, for the breadcrumb: empty from the
    // home's card, "Cues on Duplicate Copies" from that page's suggestion.
    property string hubLabel: ""
    required property string rekordboxPath
    required property string enginePath
    required property var appSettingsController
    required property var playbackController

    readonly property bool hasRekordbox: rekordboxPath.length > 0
    readonly property bool hasEngine: enginePath.length > 0
    readonly property string format: {
        var pref = appSettingsController.preferredFormat;
        if (pref === "engine" && hasEngine) return "engine";
        if (pref === "rekordbox" && hasRekordbox) return "rekordbox";
        return hasEngine ? "engine" : "rekordbox";
    }
    function currentPath() {
        return root.format === "engine" ? root.enginePath : root.rekordboxPath;
    }
    function formatLabel(format) { return FormatLabels.label(format); }
    // A count with its noun in English, singular or plural.
    function plural(n, one, many) {
        return n === 1 ? "1 " + one : n + " " + many;
    }
    readonly property bool hasOneLibrary: root.hasRekordbox && cleanupController.hasOneLibrary(root.rekordboxPath)

    CleanupController {
        id: ownCleanupController
        objectName: "cleanupController"
    }
    // Lets a test hand the page a controller it has prepared.
    property QtObject controllerForTesting: null
    readonly property QtObject cleanupController: root.controllerForTesting !== null
        ? root.controllerForTesting : ownCleanupController

    // Escape backs out of staging, the way Escape backs out of anything
    // else not yet committed. Only unstages -- it never leaves the page
    // and never touches the stick, since nothing staged has been written
    // yet. Deliberately no confirmation: unstaging loses no work, the
    // checkboxes keep their state, and pressing Stage again restores it.
    Shortcut {
        sequences: [StandardKey.Cancel]
        enabled: cleanupController.stagedCount > 0 && !cleanupController.writing
        onActivated: cleanupController.unstageAll()
    }

    // Of this page's part: Free Up Space's changes beside it are saved by
    // their own Save, not this one (#471).
    readonly property bool dedupOnlyStaged: cleanupController.stagedCount > 0 && editHost.session !== null
        && editHost.session !== undefined
        && (editHost.session.pendingCount, editHost.session.pendingCountOf("cleanup")) === cleanupController.stagedCount

    // Edit mode for this library: session, floating Save, leave guard.
    EditSessionHost {
        id: editHost
        feature: "cleanup"
        // Only duplicate groups staged: the save runs in the background, the
        // DJ is free to leave, and the window says when it is done (#387).
        // Anything else staged with them keeps the modal save.
        savesInBackground: root.dedupOnlyStaged
        backgroundTag: root.dedupOnlyStaged ? "dedup" : ""
        // "Save" is right on a page that edits one thing; here the
        // button is the moment a stack of removals becomes real, and
        // saying so is worth more than consistency with pages whose
        // save is reversible in one step.
        saveLabel: "Clean Up"
        // A save that landed whole is said with the toast below, so it
        // opens no summary to close (#80). Anything short of whole still
        // gets the dialog.
        quietCleanSaves: true
        anchors.fill: parent
        libraryId: typeof EditSessionRegistry !== "undefined"
            ? EditSessionRegistry.libraryIdForPath(root.rekordboxPath.length > 0 ? root.rekordboxPath : root.enginePath) : ""
        stickLabel: root.stickLabel
        rekordboxPath: root.rekordboxPath
        enginePath: root.enginePath
    }

    // "" scopes the review to the whole library; a real name narrows it
    // to one playlist. Distinct from the search box below, which filters
    // the groups already found -- this one changes what is scanned, so
    // it re-runs the scan.
    property string selectedPlaylistName: ""

    readonly property var playlistPickerModel: [{name: "All tracks", count: ""}].concat(
        cleanupController.playlistNames.map((n) => ({name: n, count: ""})))

    function rescanInScope() {
        cleanupController.scan(root.format, root.currentPath(), root.selectedPlaylistName, "");
    }

    // The window's line about a stick changed elsewhere (OldRowsLine, #628).
    readonly property var ownEdits: editHost
    function readAgain() {
        root.rescanInScope();
        cleanupController.refreshUnusedFiles(root.currentPath());
    }

    // Opens on the playlist last picked on any page with a picker, so
    // going from a playlist in Browse Library to cleaning it up keeps it.
    Component.onCompleted: {
        root.selectedPlaylistName = root.appSettingsController.lastPlaylistName;
        root.rescanInScope();
        cleanupController.refreshUnusedFiles(root.currentPath());
    }

    // A remembered playlist this library does not have would scan
    // nothing. The picker lists the whole library's playlists whatever
    // the scope, so once a scan is done a missing one falls back to all
    // tracks -- without forgetting it, since the next stick may have it.
    // Checked a turn later, not from inside the controller's own
    // busyChanged, and never after a cancel: a cancelled scan leaves.
    property bool cancellingScan: false
    function dropMissingPlaylist() {
        if (root.cancellingScan || cleanupController.busy || root.selectedPlaylistName.length === 0
            || cleanupController.playlistRefused
            || cleanupController.playlistNames.indexOf(root.selectedPlaylistName) >= 0) {
            return;
        }
        root.selectedPlaylistName = "";
        root.rescanInScope();
    }
    onFormatChanged: root.rescanInScope()

    function formatDuration(ms) {
        var totalSeconds = Math.round(ms / 1000);
        var m = Math.floor(totalSeconds / 60);
        var s = totalSeconds % 60;
        return m + ":" + (s < 10 ? "0" : "") + s;
    }

    // Scrolling the groups folds the header's description away (the
    // paragraph and the uncatalogued files), slims the space card down to
    // a bar, and leaves the crumb and the one row of controls: what is
    // read once gives its room to the list, what is used stays. Back at
    // the top of the list it unfolds again. See ScrollCollapse for when.
    ScrollCollapse {
        id: headerCollapse
        flickable: plansListView
        // At most what the header gives back: all of it but the crumb row,
        // which never folds. An over-estimate only makes it fold a little
        // later on a list that barely overflows, and header plus list is
        // the same height at every point of the fold, so the bound holds
        // mid-fold too.
        collapsibleHeight: root.header ? root.header.height - crumbRow.height : 0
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
        // through an unstyled ToolBar). This page is the one that made the
        // bug visible: with real "pending deletions" content behind a
        // translucent header, System Settings text bled through the top
        // strip of the window.
        background: Rectangle { color: Theme.surface }

        implicitHeight: headerLayout.implicitHeight + 20

        ColumnLayout {
            id: headerLayout
            anchors.fill: parent
            anchors.margins: Theme.pageMargin
            spacing: 8

            RowLayout {
                id: crumbRow
                objectName: "crumbRow"
                Layout.fillWidth: true
                spacing: 12
                // The gap a one-row header shows under its crumb (Theme.crumbGap),
                // kept here too, before this header's second row. While the
                // description folds, its own spacing is taken off here as it
                // goes, so the gap closes to exactly this and does not jump
                // by a spacing when the folded part finally hides.
                Layout.bottomMargin: Theme.crumbGap - headerLayout.spacing
                    - (headerDetails.visible ? headerLayout.spacing * headerCollapse.progress : 0)
                BackBreadcrumb {
                    stack: root.StackView.view
                    stickLabel: root.stickLabel
                    middleLabel: root.hubLabel
                    title: "Clean Up Duplicates"
                    backEnabled: !cleanupController.writing || (editHost.session && editHost.session.writingPassively === true)
                    onHomeRequested: editHost.requestLeave(() => root.StackView.view.pop(null))
                    onBackRequested: editHost.requestLeave(() => root.StackView.view.pop())
                }
                Item { Layout.fillWidth: true }
                // No library-type toggle here any more. A cleanup save
                // now writes every catalog that lists the file, so the
                // format only ever chose which catalog was scanned for
                // duplicates -- a distinction with no consequence the
                // user could act on, presented as a choice they had to
                // make before they could start. The global preference in
                // Preferences still decides it.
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
                visible: headerCollapse.progress < 1
                opacity: 1 - headerCollapse.progress
                clip: true

                ColumnLayout {
                    id: detailsColumn
                    width: parent.width
                    spacing: headerLayout.spacing

                    // What this page is for, in three sentences. Real libraries
                    // accumulate several files of one track through repeated
                    // exports, and someone about to let a tool merge their cue
                    // points deserves to know what it considers a duplicate
                    // before they trust a checkbox. The third sentence matters
                    // most: this page consolidates catalog rows and records what
                    // it orphaned, it does NOT delete audio -- "Delete Orphaned
                    // Files" does that, and saying so here stops the space
                    // figures above reading as a promise this page keeps.
                    RowLayout {
                        id: explanationRow
                        Layout.fillWidth: true
                        spacing: 8
                        Label {
                            textFormat: Text.PlainText
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            color: Theme.textMuted
                            text: "Exporting the same track more than once leaves several copies of it on the stick, "
                                + "each catalogued separately and each taking up space. In this step Seabass groups "
                                + "the copies that agree on artist, track title and length, and consolidates their "
                                + "metadata (cue points, ratings, playlist membership) onto the single copy it "
                                + "keeps. No audio is deleted here: the files this leaves unneeded are removed "
                                + "afterwards under \"Free Up Space\", which is where the space is actually "
                                + "freed."
                        }
                        // Holds the InfoButton's place while it is up in the crumb row,
                        // so the paragraph keeps its width and does not rewrap mid fold.
                        Item {
                            id: infoSlot
                            implicitWidth: duplicateInfo.implicitWidth
                            implicitHeight: duplicateInfo.implicitHeight
                            InfoButton {
                                id: duplicateInfo
                                objectName: "duplicateInfo"
                                // A control, so it stays when the description folds:
                                // it moves up to the end of the crumb row, halfway
                                // through the fold, where it is the only thing on the
                                // right.
                                parent: headerCollapse.progress > 0.5 ? crumbRow : infoSlot
                                // The crumb row placed it; back in its slot
                                // nothing does, so it goes to the corner.
                                onParentChanged: if (parent === infoSlot) { x = 0; y = 0; }
                                // The window is a setting now (Preferences),
                                // so the text asks for it rather than repeating the
                                // old hardcoded "two seconds" -- which would have
                                // gone on saying two the moment anybody changed it.
                                readonly property int exactWindow: root.appSettingsController.exactMatchSeconds
                                readonly property int audioWindow: root.appSettingsController.compareAudioSeconds
                                readonly property bool audioCompared:
                                    audioWindow > exactWindow && root.appSettingsController.audioComparisonSupported

                                explanationTitle: "What counts as a duplicate?"
                                summaryText: "Same artist, same title, same length (within " + exactWindow
                                    + (exactWindow === 1 ? " second" : " seconds") + "). "
                                    + "Filenames are ignored, because a re-export renames the same recording."
                                explanationText:
                                      "## Why filenames are ignored\n"
                                    + "A re-export writes the same recording out under a new name: the leading "
                                    + "track number follows playlist position, and a copy landing beside an "
                                    + "existing file gets `-1` or `-2` appended.\n\n"
                                    + "- `05_Kollektiv Turmstrasse-Flaschenpost.mp3`\n"
                                    + "- `21_Kollektiv Turmstrasse-Flaschenpost.mp3`\n"
                                    + "- `33_Kollektiv Turmstrasse-Flaschenpost.mp3`\n\n"
                                    + "One track, exported three times. The numbering is an artifact.\n\n"
                                    + "## Why length matters\n"
                                    + "It is what stops a real mistake. A radio edit and an extended mix share "
                                    + "artist and title, so matching on those alone would offer to delete one of "
                                    + "them. Paul Kalkbrenner's *No Goodbye* is here as both a 2:47 edit and a "
                                    + "6:31 extended mix. Those are never grouped.\n\n"
                                    + "Where a catalog recorded no length, Seabass reads it from the audio and "
                                    + "remembers it on the stick, so only the first scan pays for it. A track "
                                    + "whose length cannot be established is left alone rather than guessed at.\n\n"
                                    + (audioCompared
                                        ? "## When the lengths nearly agree\n"
                                          + "Two copies of one recording often differ by a few seconds that are "
                                          + "silence: encoder padding, a run out kept by a rip, a trimmed "
                                          + "re-export. Where the gap is more than " + exactWindow + " but no more "
                                          + "than " + audioWindow + " seconds, both files are decoded, the silence "
                                          + "at each end is measured, and the length of the music between them is "
                                          + "compared instead of the stored numbers. Decoding costs real time, so "
                                          + "it only runs for a pair that is genuinely in doubt, and the answers "
                                          + "are cached on the stick. Both windows are yours to set, under "
                                          + "Preferences, " + PreferencesCategories.cuesAndGrids + ".\n\n"
                                        : "## When the lengths nearly agree\n"
                                          + "Seabass can decode two files whose lengths are close but not close "
                                          + "enough, measure the silence at each end, and compare the length of "
                                          + "the music itself. That is off right now. Turn it on under "
                                          + "Preferences, " + PreferencesCategories.cuesAndGrids + ".\n\n")
                                    + "## Nothing here is the only way\n"
                                    + "Whatever this page finds or misses, two tracks can always be merged by "
                                    + "hand: open Browse Library, use the **Merge** button on a track, and pick "
                                    + "the other one. That path takes no notice of lengths at all, so it is the "
                                    + "answer for a pair Seabass will not group on its own.\n\n"
                                    + "## What is kept\n"
                                    + "- **Cues** are merged onto the survivor, in each library. A pad holds one "
                                    + "hot cue: where copies have different ones on the same pad, the survivor's "
                                    + "own stays, else that of one of the removed copies.\n"
                                    + "- **Playlist membership** is preserved in every catalog\n"
                                    + "- **Missing bpm, key and artwork** are filled in from whichever copy has them\n"
                                    + "- **Play counts** are added up, and the latest last-played date is kept\n\n"
                                    + "Use *what's conserved* on any group to see exactly what the surviving copy "
                                    + "would end up with.\n\n"
                                    + "## What is not kept\n"
                                    + "**Ratings and comments** are never discarded without "
                                    + "asking. A group whose copies disagree on either is left unchecked for you "
                                    + "to decide, as is one where the copies differ in a way that might be "
                                    + "deliberate.\n"
                            }
                        }
                    }

                    // The files no catalog references -- see the component for
                    // why this never shows a count without its basis.
                    UnreferencedFilesNotice {
                        Layout.fillWidth: true
                        info: cleanupController.unreferencedFiles
                    }

                    // The analysis, artwork and leftover files no library
                    // uses: told, not yet offered.
                    UnusedFilesNotice {
                        objectName: "unusedFilesNotice"
                        Layout.fillWidth: true
                        info: cleanupController.unusedFiles
                    }
                    RowLayout {
                        Layout.fillWidth: true
                        visible: cleanupController.unusedFiles.state === "list" || cleanupController.unusedFilesStaged
                        spacing: Theme.tightSpacing
                        Button {
                            objectName: "reviewUnusedFilesButton"
                            visible: !cleanupController.unusedFilesStaged
                            enabled: !cleanupController.writing
                            text: "Review the Files..."
                            onClicked: unusedFilesDialog.open()
                        }
                        Label {
                            textFormat: Text.PlainText
                            objectName: "unusedFilesStagedLabel"
                            visible: cleanupController.unusedFilesStaged
                            Layout.fillWidth: true
                            wrapMode: Text.WordWrap
                            color: Theme.textMuted
                            text: "Their removal is staged. Save puts it on the stick; Undo puts the files back."
                        }
                        Button {
                            objectName: "takeBackUnusedFilesButton"
                            visible: cleanupController.unusedFilesStaged
                            enabled: !cleanupController.writing
                            text: "Take Back"
                            onClicked: cleanupController.unstageUnusedFilesRemoval()
                        }
                    }
                }
            }

            // What all this actually buys, drawn against the stick's real
            // capacity. A byte count alone says nothing about whether it
            // matters; the same figure as a block on a nearly-full stick
            // says it immediately. Folded, it stays as a slim bar with the
            // figure on one line above it, and goes on following the
            // ticks: it is the one number the scrolling is for.
            Rectangle {
                objectName: "spaceCard"
                Layout.fillWidth: true
                Layout.topMargin: 4 * (1 - headerCollapse.progress)
                visible: plansListView.count > 0 && spaceBar.known
                readonly property real padding: 14 + (Theme.tightSpacing - 14) * headerCollapse.progress
                implicitHeight: spaceBar.implicitHeight + 2 * padding
                color: Theme.surface
                border.color: Theme.borderSubtle
                border.width: 1
                radius: Theme.cornerRadius

                SpaceReclaimBar {
                    id: spaceBar
                    anchors.fill: parent
                    anchors.margins: parent.padding
                    compactness: headerCollapse.progress
                    totalBytes: cleanupController.stickTotalBytes
                    freeBytes: cleanupController.stickFreeBytes
                    reclaimBytes: cleanupController.includedWastedBytes
                    reclaimableBytes: cleanupController.totalWastedBytes
                }
            }

            // Every control on one row: the playlist, the search, what the
            // scan found, and the buttons. It was two rows and a label,
            // which the header could spare while it was showing its
            // paragraph but not once it folds, and one row reads as well
            // unfolded too, so it is one row both ways.
            //
            // Still a Flow, so a window too narrow for one row wraps onto
            // a second instead of clipping. The widths are decided below,
            // from the page's width and never from the Flow's: a Flow's
            // width comes from its children, and a child sized from it is
            // a loop Qt breaks by leaving a stale number. Layout.minimumWidth
            // 0 lets the column hand the Flow less than its one-line width,
            // without which it never wraps at all (tst_CleanupPage renders
            // the page at 960, 700, 520 and 380 to keep that true).
            Flow {
                id: filterRow
                objectName: "filterRow"
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                spacing: Theme.rowSpacing

                // Who gets what. The counts give way first, down to their
                // first clause; then the picker and the search, down to
                // their floors. Past that the row does not fit, and each
                // takes its own width and the Flow wraps.
                QtObject {
                    id: rowWidths
                    readonly property real available: root.width - 2 * Theme.pageMargin
                    readonly property real buttons: selectAllButton.implicitWidth + deselectAllButton.implicitWidth
                        + stageButton.implicitWidth + (undoButton.visible ? undoButton.implicitWidth + filterRow.spacing : 0)
                        + (stagedLabel.visible ? stagedLabel.implicitWidth + filterRow.spacing : 0)
                    // Picker, search, counts and three buttons: five gaps.
                    readonly property real room: available - buttons - 5 * filterRow.spacing
                    readonly property real pickerFull: Theme.snap(Math.max(160, Math.min(260, root.width * 0.28)))
                    readonly property real searchFull: Theme.snap(Math.max(110, Math.min(280, root.width * 0.3)))
                    readonly property real pickerFloor: 160
                    readonly property real searchFloor: 110
                    readonly property real countsFloor: Math.min(countsLabel.implicitWidth, Math.ceil(countsFirstClause.advanceWidth))
                    readonly property bool oneRow: room >= pickerFloor + searchFloor + countsFloor
                    // What the picker and the search have between them once
                    // the counts have given way as far as they go.
                    readonly property real controls: Math.min(pickerFull + searchFull, room - countsFloor)
                    readonly property real shrink: (pickerFull + searchFull - controls)
                        / Math.max(1, pickerFull - pickerFloor + searchFull - searchFloor)
                    // Down, not to the nearest: both rounded up would take the
                    // counts below their floor.
                    readonly property real picker: oneRow ? Math.floor((pickerFull - (pickerFull - pickerFloor) * shrink) * Theme.devicePixelRatio) / Theme.devicePixelRatio : pickerFull
                    readonly property real search: oneRow ? Math.floor((searchFull - (searchFull - searchFloor) * shrink) * Theme.devicePixelRatio) / Theme.devicePixelRatio : searchFull
                    readonly property real counts: oneRow ? Math.min(countsLabel.implicitWidth, room - picker - search)
                                                          : Math.min(countsLabel.implicitWidth, available)
                }
                TextMetrics {
                    id: countsFirstClause
                    font: countsLabel.font
                    // With the "…" that stands for the rest, or it would
                    // take the clause's own last letters.
                    text: root.plural(plansListView.count, "duplicate group", "duplicate groups") + "…"
                }

                PlaylistPickerCombo {
                    objectName: "playlistPicker"
                    width: rowWidths.picker
                    enabled: !cleanupController.busy && !cleanupController.writing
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
                    ToolTip.text: "Clean up one playlist instead of the whole library"
                    onPlaylistPicked: (index, modelData) => {
                        root.selectedPlaylistName = index === 0 ? "" : modelData.name;
                        root.appSettingsController.lastPlaylistName = root.selectedPlaylistName;
                        root.rescanInScope();
                    }
                }
                TextField {
                    id: searchField
                    objectName: "searchField"
                    placeholderText: "Search title or artist..."
                    width: rowWidths.search
                    onTextChanged: cleanupController.search(text)
                }
                // What the scan found, in one line that gives way first.
                // The whole of it is on hover once it has had to.
                Label {
                    textFormat: Text.PlainText
                    id: countsLabel
                    objectName: "countsLabel"
                    text: root.plural(plansListView.count, "duplicate group", "duplicate groups")
                        + (cleanupController.includedCount > 0 ? ", " + cleanupController.includedCount + " selected" : "")
                        + (plansListView.count > 0 ? ", " + cleanupController.totalWastedBytesHuman + " reclaimable" : "")
                    color: Theme.textMuted
                    elide: Text.ElideRight
                    width: rowWidths.counts
                    height: stageButton.height
                    verticalAlignment: Text.AlignVCenter
                    HoverHandler { id: countsHover }
                    ToolTip.visible: countsHover.hovered && truncated
                    ToolTip.text: text
                }
                Label {
                    textFormat: Text.PlainText
                    id: stagedLabel
                    visible: cleanupController.stagedCount > 0
                    text: cleanupController.stagedCount + " staged, not saved yet"
                    color: Theme.warnText
                    height: stageButton.height
                    verticalAlignment: Text.AlignVCenter
                }
                Button {
                    id: selectAllButton
                    objectName: "selectAllButton"
                    text: "Select All"
                    enabled: !cleanupController.busy && confirmSelectAllDialog.taken > 0
                    onClicked: confirmSelectAllDialog.open()
                }
                Button {
                    id: deselectAllButton
                    objectName: "deselectAllButton"
                    text: "Deselect All"
                    enabled: !cleanupController.busy && plansListView.count > 0
                    onClicked: cleanupController.setAllIncluded(false)
                }
                Button {
                    id: stageButton
                    objectName: "stageButton"
                    text: "Stage to Deduplicate"
                    enabled: !cleanupController.busy && !cleanupController.writing && cleanupController.includedCount > 0
                    ToolTip.visible: hovered
                    ToolTip.text: "Stage cleaning up every checked group; Clean Up writes them"
                    // Staging asks nothing (#80): nothing is written until
                    // Clean Up, and a staged group is taken back with
                    // Escape. The one question left is which groups, when
                    // the search hides some of the selected ones.
                    onClicked: {
                        if (confirmCleanupDialog.searchHidesSome) {
                            confirmCleanupDialog.open();
                        } else {
                            cleanupController.apply(false);
                        }
                    }
                }
                Button {
                    id: undoButton
                    objectName: "undoLastSaveButton"
                    text: "Undo Last Save"
                    visible: cleanupController.canUndo
                    enabled: !cleanupController.busy && !cleanupController.writing
                    ToolTip.visible: hovered
                    ToolTip.text: "Revert the last save: restores every file it touched to what it was before"
                    onClicked: cleanupController.undoLastOperation()
                }
            }
        }
    }

    MessageDialog {
        id: confirmSelectAllDialog
        objectName: "confirmSelectAllDialog"
        severity: SeabassDialog.Question
        // Changed on the stick since they were chosen: left out (#425).
        readonly property int changed: cleanupController.changedSinceChosenCount ?? 0
        readonly property int taken: plansListView.count - changed
        title: "Select All " + root.plural(taken, "Duplicate Group", "Duplicate Groups") + "?"
        headline: (changed > 0 ? "This marks " : "This marks all ")
            + root.plural(taken, "currently listed duplicate group", "currently listed duplicate groups") + " - "
            + cleanupController.totalWastedBytesHuman + " total if every copy kept only one file - "
            + "for the next \"Clean Up Selected\" click, including groups excluded by default because "
            + "their copies differ in quality (marked “copies differ” below)."
        detailText: (changed === 0 ? ""
                : changed === 1 ? "1 group changed on the stick since you chose it and is left out. Look at it, then "
                    + "tick it on its own.\n\n"
                : changed + " groups changed on the stick since you chose them and are left out. Look at them, then "
                    + "tick each on its own.\n\n")
            + (searchField.text.length > 0
            ? "Your search (\"" + searchField.text + "\") is currently narrowing this list. Clear it "
                + "first if you meant to select across your whole library, or leave it as-is to select "
                + "only these matching groups."
            : (changed > 0 ? "No search filter is active, so this selects every other duplicate group found across your "
                           : "No search filter is active, so this selects every duplicate group found across your ")
                + "whole library.")
        acceptText: "Select All"
        onAccepted: cleanupController.setAllIncluded(true)
    }

    // Asked only when the search hides some of the selected groups: the
    // hidden ones were ticked at some point, but not looked at just now,
    // so staging takes the shown ones unless asked for all of them.
    MessageDialog {
        id: confirmCleanupDialog
        objectName: "confirmCleanupDialog"
        severity: SeabassDialog.Question
        readonly property int shownSelected: cleanupController.includedVisibleCount
        readonly property int hiddenSelected: cleanupController.includedCount - shownSelected
        readonly property bool searchHidesSome: searchField.text.length > 0 && hiddenSelected > 0
        function groups(n) { return n + (n === 1 ? " Group" : " Groups"); }
        title: "Stage only what the search shows?"
        headline: "Your search (\"" + searchField.text + "\") hides " + confirmCleanupDialog.hiddenSelected
            + " of the " + cleanupController.includedCount + " selected groups. Only the "
            + confirmCleanupDialog.shownSelected + " it shows are staged unless you stage all selected; "
            + "the hidden ones stay selected either way."
        detailText: "Nothing is written until you press Clean Up."
        acceptText: "Stage " + groups(shownSelected) + " Matching the Search"
        acceptEnabled: shownSelected > 0
        alternateText: "Stage All " + groups(cleanupController.includedCount) + " Selected"
        onAlternateRequested: cleanupController.apply(false)
        onAccepted: cleanupController.apply(true)
    }

    // What would be removed, shown before anything is staged: every file, with its size. Nothing is
    // removed by this; Save does it, and Undo puts the files back.
    MessageDialog {
        id: unusedFilesDialog
        objectName: "unusedFilesDialog"
        severity: SeabassDialog.Question
        title: "Remove the files no library uses?"
        headline: root.plural(cleanupController.unusedFiles.fileCount || 0, "file", "files") + ", "
            + (cleanupController.unusedFiles.bytesHuman || "") + ", that no library on this stick uses."
        detailText: "Each is backed up on the stick first, and Undo puts them all back. Nothing is removed until you press Save."
        acceptText: "Stage the Removal"
        acceptEnabled: (cleanupController.unusedFiles.fileCount || 0) > 0
        onAccepted: cleanupController.stageUnusedFilesRemoval()
        ListView {
            objectName: "unusedFilesList"
            width: parent ? parent.width : 400
            implicitHeight: 220
            clip: true
            model: cleanupController.unusedFilesList
            ScrollBar.vertical: ScrollBar {}
            delegate: Label {
                textFormat: Text.PlainText
                required property var modelData
                width: ListView.view.width
                elide: Text.ElideMiddle
                text: modelData.path + "   " + modelData.bytesHuman
            }
        }
    }

    // A save that landed whole, said on the window's card (#546) in the
    // summary's own words ("3 groups cleaned up").
    Connections {
        target: editHost.session
        ignoreUnknownSignals: true
        function onSaveFinished(summary) {
            // The page may be gone by the time this runs (a save finishing
            // as the user leaves), and root is null then.
            Qt.callLater(() => { if (root) { root.sayWholeSave(summary); } });
        }
    }
    function sayWholeSave(summary) {
        // The window says a background save (Main.qml).
        if (!summary || !(summary.written > 0) || (summary.backgroundTag && summary.backgroundTag.length > 0)) {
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
    // The summary's unit is plural ("groups", "tracks"); one of them
    // reads as one. The same rule OperationSummaryDialog uses.
    function singular(unit) {
        if (unit.endsWith("ies")) {
            return unit.substring(0, unit.length - 3) + "y";
        }
        return unit.endsWith("s") ? unit.substring(0, unit.length - 1) : unit;
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 16
        spacing: 8

        StickWriteWarning {
            visible: false
            text: "Cleaning up duplicates. Do not remove the stick until this finishes."
        }

        Label {
            textFormat: Text.PlainText
            visible: cleanupController.errorMessage.length > 0
            text: cleanupController.errorMessage
            color: Theme.danger
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
        Label {
            textFormat: Text.PlainText
            visible: cleanupController.statusMessage.length > 0
            text: cleanupController.statusMessage
            color: Theme.good
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
        // The clean-up running in the background (#387): the page stays free
        // to leave, and says why nothing more can be staged meanwhile.
        Label {
            textFormat: Text.PlainText
            objectName: "backgroundRunningNote"
            visible: !!editHost.session && editHost.session.writingPassively === true
            text: "Seabass is cleaning up duplicates on this stick. Do not remove the stick until it is done. "
                + "You can leave this page; stage more once it has finished."
            color: Theme.textMuted
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
        // What the scan did about pairs whose lengths nearly agreed.
        // Muted, not green: it is a note on how the answer was reached,
        // not a success.
        Label {
            textFormat: Text.PlainText
            objectName: "audioComparisonNote"
            visible: cleanupController.audioComparisonNote.length > 0
            text: cleanupController.audioComparisonNote
            color: Theme.textMuted
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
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
            model: cleanupController.plans
            spacing: Theme.tightSpacing
            // Which rows can take the keyboard, from the model, so a long
            // list is walked over without making rows to look at them: a
            // staged group being written has both its boxes unusable, and
            // is passed over unless its row is open (its copies' Play
            // buttons may still be usable; an open row is already made).
            // rowTabbablePlan reads only the staged mark, not every role.
            rowUsable: (index) => {
                return (cleanupController.rowTabbablePlan(index) || !cleanupController.writing)
                    || plansListView.itemAtIndex(index)?.expanded === true;
            }

            ScrollBar.vertical: BigScrollBar {}

            // One frame per group, round the header row and, opened, round
            // the copies under it too: a group is one thing, and two boxes
            // read as two. Its edge is the page's left line; what is inside
            // sits one row spacing in from it.
            delegate: Rectangle {
                id: delegateRoot
                objectName: "groupFrame"
                width: ListView.view.width
                height: groupBody.implicitHeight
                color: Theme.surface
                border.color: Theme.borderSubtle
                border.width: 1
                radius: Theme.cornerRadius

                required property int index
                required property var survivor
                required property var toRemove
                required property bool differs
                required property bool hasUnpreservableDataAtRisk
                required property int unreferencedCount
                required property int unreferencedHeldBackCount
                required property string wastedBytesHuman
                required property int newCueCount
                required property bool included
                required property bool staged
                required property string stagedDescription
                required property string survivorReason
                required property bool hasCuesOnUnalignedCopy
                required property int cuesLeftOut
                required property bool mixedFormats
                required property string mixedFormatsNote
                required property string alignmentNote
                required property bool changedSinceChosen

                property bool expanded: false
                // The row's boxes, for TabListView's Tab and Shift+Tab, in
                // the order they appear on screen: the header's tick and
                // Unstage button first (Unstage shows only on a staged row,
                // and is passed over where it is hidden) and, while the row
                // is open, each copy's card buttons below it.
                readonly property var tabBoxes: {
                    const boxes = [groupIncluded, unstageButton];
                    if (delegateRoot.expanded) {
                        boxes.push(survivorCard.actionButton, survivorCard.playButton);
                        for (let k = 0; k < removalsRepeater.count; ++k) {
                            const card = removalsRepeater.itemAt(k);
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
                        horizontalPadding: Theme.rowSpacing
                        verticalPadding: Theme.tightSpacing
                        // Inside the frame's border, so hover never covers it.
                        topInset: delegateRoot.border.width
                        leftInset: delegateRoot.border.width
                        rightInset: delegateRoot.border.width
                        bottomInset: delegateRoot.expanded ? 0 : delegateRoot.border.width
                        // A row that lights up a little under the pointer, the
                        // way the playlist rows do, instead of the style's
                        // accent fill: hovering says the row opens, and an
                        // accent there read as a selection. The checkbox is
                        // what says a group is selected.
                        background: Rectangle {
                            objectName: "groupHeaderShade"
                            radius: Theme.cornerRadius
                            color: groupHeader.down ? Theme.rowPressed
                                : groupHeader.hovered ? Theme.rowHover : "transparent"
                        }

                        contentItem: ColumnLayout {
                            spacing: 2
                            RowLayout {
                                Layout.fillWidth: true
                                SeabassCheckBox {
                                    id: groupIncluded
                                    objectName: "groupIncluded"
                                    Keys.onTabPressed: (event) => event.accepted = plansListView.focusNextBox(delegateRoot.index, 1)
                                    Keys.onBacktabPressed: (event) => event.accepted = plansListView.focusNextBox(delegateRoot.index, -1)
                                    checked: delegateRoot.included
                                    enabled: !delegateRoot.staged
                                    onToggled: cleanupController.setIncluded(delegateRoot.index, checked)
                                    ToolTip.visible: hovered
                                    ToolTip.text: delegateRoot.staged ? "Staged; unstage it first to change the selection"
                                        : "Include this group when staging"
                                }
                                StatusBadge {
                                    visible: delegateRoot.staged
                                    label: "Staged"
                                    badgeColor: Theme.warnText
                                    tooltipText: delegateRoot.stagedDescription + "\n\nNot on the stick yet: press Save."
                                }
                                ToolButton {
                                    id: unstageButton
                                    objectName: "unstageButton"
                                    visible: delegateRoot.staged
                                    Keys.onTabPressed: (event) => event.accepted = plansListView.focusNextBox(delegateRoot.index, 1)
                                    Keys.onBacktabPressed: (event) => event.accepted = plansListView.focusNextBox(delegateRoot.index, -1)
                                    text: "Unstage"
                                    enabled: !cleanupController.writing
                                    onClicked: cleanupController.unstage(delegateRoot.index)
                                }
                                Label {
                                    textFormat: Text.PlainText
                                    text: "Keeps: " + delegateRoot.survivor.title + " - " + delegateRoot.survivor.artist
                                    font.bold: true
                                    elide: Text.ElideRight
                                    // Less where the badges need the room (#616).
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: Theme.scaled(140)
                                    Layout.preferredWidth: 320
                                    Layout.maximumWidth: 320
                                }
                                WrappingRow {
                                    id: groupBadges
                                    objectName: "groupBadges"
                                    Layout.fillWidth: true
                                    Layout.minimumWidth: Theme.scaled(150)
                                    Layout.preferredWidth: oneLineWidth
                                    Layout.maximumWidth: oneLineWidth
                                    spacing: Theme.tightSpacing
                                    Label {
                                        textFormat: Text.PlainText
                                        height: groupBadges.lineHeight
                                        verticalAlignment: Text.AlignVCenter
                                        text: "(removes " + delegateRoot.toRemove.length + " cop"
                                            + (delegateRoot.toRemove.length === 1 ? "y" : "ies") + ")"
                                        color: Theme.textMuted
                                    }
                                    StatusBadge {
                                        label: "what's conserved"
                                        iconName: "help-about"
                                        badgeColor: Theme.textMuted
                                        // Was 558 characters of prose. A hover
                                        // tooltip is read standing up, with the
                                        // mouse held still -- two labelled lists
                                        // can be taken in at a glance, a
                                        // paragraph cannot. The conditional
                                        // clauses that made it long are the ones
                                        // a reader cannot act on either way.
                                        tooltipText: "Kept: cues (merged), playlist membership, and any missing BPM"
                                            + (root.format === "engine" ? " or key." : ", key or artwork.")
                                            + "\nMerged: play counts (added up), last played (the latest)."
                                            + "\nLost: rating, comment."
                                    }
                                    StatusBadge {
                                        visible: delegateRoot.differs
                                        label: "copies differ"
                                        iconName: "dialog-warning"
                                        badgeColor: Theme.conflictText
                                        // The "why" (a shorter edit kept on
                                        // purpose) is what the exclusion is FOR,
                                        // not something the reader decides with.
                                        tooltipText: "The highest-bitrate copy is not the longest one, so this group is "
                                            + "excluded by default. Tick it to include it."
                                    }
                                    StatusBadge {
                                        visible: delegateRoot.unreferencedCount > 0
                                        label: root.plural(delegateRoot.unreferencedCount, "uncatalogued file", "uncatalogued files")
                                        badgeColor: Theme.textMuted
                                        // What it is, then where it goes. The
                                        // re-check before deleting is a promise
                                        // the Free Up Space page makes;
                                        // it does not belong on a count badge.
                                        tooltipText: "Audio files on the stick that no catalog lists. Saving puts them "
                                            + "under \"Free Up Space\"."
                                    }
                                    StatusBadge {
                                        visible: delegateRoot.unreferencedHeldBackCount > 0
                                        label: root.plural(delegateRoot.unreferencedHeldBackCount, "file kept back", "files kept back")
                                        iconName: "dialog-warning"
                                        badgeColor: Theme.conflictText
                                        tooltipText: "Left on the stick either way: these copies may not be the same "
                                            + "recording, and nothing is deleted on a guess."
                                    }
                                    StatusBadge {
                                        visible: delegateRoot.hasUnpreservableDataAtRisk
                                        label: "data would be lost"
                                        iconName: "dialog-warning"
                                        badgeColor: Theme.conflictText
                                        tooltipText: "The copies' ratings or comments differ, or a copy's comment could not be read "
                                            + "from export.pdb, and only one can be kept. Excluded by default; tick to "
                                            + "include."
                                    }
                                    StatusBadge {
                                        objectName: "cuesNotLinedUpBadge"
                                        visible: delegateRoot.hasCuesOnUnalignedCopy
                                        label: "cues would be lost"
                                        iconName: "dialog-warning"
                                        badgeColor: Theme.conflictText
                                        tooltipText: "A copy being removed could not be lined up with the copy kept, so "
                                            + "its cues have no known place on it and are not merged. "
                                            + "Excluded by default; tick to include."
                                    }
                                    StatusBadge {
                                        objectName: "cuesLeftOutBadge"
                                        visible: delegateRoot.cuesLeftOut > 0
                                        label: "cues would be lost"
                                        iconName: "dialog-warning"
                                        badgeColor: Theme.conflictText
                                        tooltipText: root.plural(delegateRoot.cuesLeftOut, "cue", "cues") + " of a copy being removed would land "
                                            + "outside the copy kept once lined up with it, so they have no place on it and "
                                            + "are not merged. Excluded by default; tick to include."
                                    }
                                    StatusBadge {
                                        objectName: "mixedFormatsBadge"
                                        visible: delegateRoot.mixedFormats
                                        label: "different formats"
                                        iconName: "dialog-warning"
                                        badgeColor: Theme.conflictText
                                        tooltipText: delegateRoot.mixedFormatsNote
                                            + " Excluded by default; tick to include."
                                    }
                                }
                                Item { Layout.fillWidth: true }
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
                            // Which copy stays and which go, by file, before
                            // anything is staged. Byte-identical copies share
                            // every other field on this row, so the path and
                            // the playlists are the only way to tell them
                            // apart -- and the reason says whether the copies
                            // really differ or a tie was broken.
                            Label {
                                textFormat: Text.PlainText
                                visible: delegateRoot.survivorReason.length > 0
                                text: delegateRoot.survivorReason
                                color: Theme.textMuted
                                wrapMode: Text.WordWrap
                                Layout.fillWidth: true
                            }
                            // Why a group whose copies mix formats starts
                            // unticked, in a sentence of its own.
                            Label {
                                textFormat: Text.PlainText
                                objectName: "mixedFormatsNote"
                                visible: delegateRoot.mixedFormatsNote.length > 0
                                text: delegateRoot.mixedFormatsNote
                                color: Theme.textMuted
                                wrapMode: Text.WordWrap
                                Layout.fillWidth: true
                            }
                            // What lining the copies up measured: a removed
                            // copy that starts later or earlier than the
                            // one kept, or could not be lined up with it.
                            Label {
                                textFormat: Text.PlainText
                                objectName: "alignmentNote"
                                visible: delegateRoot.alignmentNote.length > 0
                                text: delegateRoot.alignmentNote
                                color: Theme.textMuted
                                wrapMode: Text.WordWrap
                                Layout.fillWidth: true
                            }
                            GridLayout {
                                columns: 3
                                columnSpacing: Theme.pageMargin
                                rowSpacing: 2
                                Layout.fillWidth: true

                                Repeater {
                                    model: [delegateRoot.survivor].concat(delegateRoot.toRemove)
                                    delegate: Label {
                                        textFormat: Text.PlainText
                                        required property var modelData
                                        required property int index
                                        // Same three outcomes as the cards'
                                        // badges below, in the same words.
                                        text: index === 0 ? "Keep"
                                            : modelData.heldBack ? "Kept back"
                                            : modelData.isUnreferenced ? "Remove file" : "Remove"
                                        font.bold: true
                                        color: index === 0 ? Theme.good
                                            : modelData.heldBack ? Theme.textMuted : Theme.danger
                                        Layout.row: index
                                        Layout.column: 0
                                    }
                                }
                                Repeater {
                                    model: [delegateRoot.survivor].concat(delegateRoot.toRemove)
                                    delegate: Label {
                                        textFormat: Text.PlainText
                                        required property var modelData
                                        required property int index
                                        text: modelData.shownPath.length > 0 ? modelData.shownPath : "(file not found)"
                                        elide: Text.ElideMiddle
                                        Layout.maximumWidth: 420
                                        Layout.row: index
                                        Layout.column: 1

                                        HoverHandler { id: pathHover }
                                        ToolTip.visible: pathHover.hovered && modelData.filePath.length > 0
                                        ToolTip.text: modelData.filePath
                                        ToolTip.delay: 300
                                    }
                                }
                                Repeater {
                                    model: [delegateRoot.survivor].concat(delegateRoot.toRemove)
                                    delegate: Label {
                                        textFormat: Text.PlainText
                                        required property var modelData
                                        required property int index
                                        // A removed copy's own reason
                                        // leads, when the group's sentence
                                        // cannot cover every copy.
                                        text: (modelData.removedReason ? modelData.removedReason + "; " : "")
                                            + (modelData.playlists.length === 0 ? "in no playlist"
                                            : "in " + modelData.playlists.length
                                                + (modelData.playlists.length === 1 ? " playlist: " : " playlists: ")
                                                + modelData.playlists.join(", "))
                                        color: Theme.textMuted
                                        elide: Text.ElideRight
                                        Layout.fillWidth: true
                                        Layout.row: index
                                        Layout.column: 2

                                        HoverHandler { id: playlistHover }
                                        ToolTip.visible: playlistHover.hovered && modelData.playlists.length > 0
                                        ToolTip.text: modelData.playlists.join("\n")
                                        ToolTip.delay: 300
                                    }
                                }
                            }
                            Label {
                                textFormat: Text.PlainText
                                text: delegateRoot.wastedBytesHuman + " freed"
                                    + (delegateRoot.newCueCount > 0 ? "; " + root.plural(delegateRoot.newCueCount, "cue", "cues") + " merged onto the survivor" : "")
                                color: Theme.textMuted
                            }
                        }
                    }

                    Item {
                        objectName: "groupCopies"
                        width: parent.width
                        visible: delegateRoot.expanded
                        height: delegateRoot.expanded ? groupColumn.implicitHeight + Theme.rowSpacing : 0

                        ColumnLayout {
                            id: groupColumn
                            x: Theme.rowSpacing
                            width: parent.width - 2 * Theme.rowSpacing
                            spacing: Theme.tightSpacing

                            // Richer per-copy view (waveform + real cues, not
                            // just bitrate/duration/size) so it's directly
                            // visible -- not just claimed in the text above --
                            // that a removed copy's cues really do end up on
                            // the kept one. Status pill makes which is which
                            // impossible to miss at a glance.
                            TrackWaveformCard {
                                id: survivorCard
                                track: delegateRoot.survivor
                                tabRoute: (step) => plansListView.focusNextBox(delegateRoot.index, step)
                                formatLabelText: root.formatLabel(delegateRoot.survivor.side) + " - "
                                    + (delegateRoot.survivor.bitrate > 0 ? delegateRoot.survivor.bitrate + " kbps, " : "")
                                    + root.formatDuration(delegateRoot.survivor.durationMs) + ", "
                                    + delegateRoot.survivor.sizeHuman
                                statusBadgeText: "KEEPING"
                                statusBadgeBg: Theme.groupBackground
                                statusBadgeBorder: Theme.good
                                statusBadgeTextColor: Theme.good
                                playbackController: root.playbackController
                                playbackPath: root.currentPath()
                            }

                            Repeater {
                                id: removalsRepeater
                                model: delegateRoot.toRemove
                                delegate: TrackWaveformCard {
                                    required property var modelData
                                    track: modelData
                                    tabRoute: (step) => plansListView.focusNextBox(delegateRoot.index, step)
                                    formatLabelText: root.formatLabel(modelData.side) + " - "
                                        + (modelData.bitrate > 0 ? modelData.bitrate + " kbps, " : "")
                                        + root.formatDuration(modelData.durationMs) + ", " + modelData.sizeHuman
                                    // Three different things happen to a
                                    // copy here, so it says which: a catalog
                                    // row goes, a file is listed for
                                    // deletion, or nothing happens at all.
                                    statusBadgeText: modelData.heldBack ? "KEPT BACK"
                                        : modelData.isUnreferenced ? "FILE ONLY" : "REMOVING"
                                    statusBadgeBg: modelData.heldBack ? Theme.groupBackground : Theme.dangerBg
                                    statusBadgeBorder: modelData.heldBack ? Theme.borderSubtle : Theme.dangerBorder
                                    statusBadgeTextColor: modelData.heldBack ? Theme.textMuted : Theme.dangerText
                                    playbackController: root.playbackController
                                    playbackPath: root.currentPath()
                                }
                            }
                        }
                    }
                }
            }

            EmptyState {
                objectName: "nothingToCleanUp"
                visible: plansListView.count === 0 && !cleanupController.busy
                    && cleanupController.errorMessage.length === 0
                // An empty list with groups offered is the search's doing.
                readonly property bool searchHidesAll: cleanupController.groupsOffered > 0
                // A library the scan could not read: copies may be missing.
                readonly property bool librariesUnread: (cleanupController.librariesUnread || "").length > 0
                // No tick while the note above names groups left out, or a
                // library that could not be read.
                readonly property bool allClear: !searchHidesAll && cleanupController.groupsLeftOut === 0
                    && !librariesUnread
                tone: allClear ? "good" : "info"
                iconName: allClear ? "checkmark" : "help-about"
                text: searchHidesAll
                    ? "No duplicate group matches your search. Clear it to see them all."
                    : cleanupController.groupsLeftOut > 0
                        ? "Duplicate tracks were found, but none of them can be offered. The note above says why."
                        : librariesUnread
                            ? cleanupController.librariesUnread + ", so some duplicate copies may be missing from "
                                + "this list. Check the stick, then scan again."
                            : "No duplicate tracks with a removable copy found."
            }
        }
    }

    // A cancelled scan takes the user back to where they came from.
    Connections {
        target: cleanupController
        function onScanCancelled() { root.StackView.view.pop(); }
        function onBusyChanged() {
            if (!cleanupController.busy && !root.cancellingScan) {
                Qt.callLater(root.dropMissingPlaylist);
            }
        }
    }

    BusyOverlay {
        anchors.fill: parent
        busy: cleanupController.busy
        current: cleanupController.scanCurrent
        total: cleanupController.scanTotal
        label: "Scanning for duplicates..."
        cancellable: cleanupController.scanCancellable
        onCancelRequested: {
            root.cancellingScan = true;
            cleanupController.cancelScan();
        }
    }
}
