// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Free Up Space: the audio files earlier cleanups orphaned and left on
// the stick, the backups of earlier saves nothing can restore from any
// more, and the original analyses Seabass kept. It saves as every other
// saving page does (#388): a tick stages, untick unstages, Select All and
// Select None tick or untick everything, and Save in the corner writes
// what is ticked, backed up first, with Undo Last Save after. Before Save
// writes it asks, naming what cannot come back: the backup holds the
// lists Seabass keeps (freeUpSpaceBackupSet()), not the files, old
// backups or kept analyses themselves, and Undo leaves out of those lists
// what is gone. The session takes the lock, asks
// when leaving or quitting with something staged, and refuses a save to
// another stick put in at the same place (#383).
Page {
    id: root
    required property string stickLabel
    required property string rekordboxPath
    required property string enginePath

    readonly property bool hasRekordbox: rekordboxPath.length > 0
    readonly property bool hasEngine: enginePath.length > 0
    // The page works on the stick, not on one of its catalogs: a file is
    // listed whichever cleanup orphaned it, and the save reads every
    // catalog before it removes anything. The controller still wants a
    // catalog path to find the stick by; either will do.
    readonly property string format: hasEngine ? "engine" : "rekordbox"
    function currentPath() {
        return root.format === "engine" ? root.enginePath : root.rekordboxPath;
    }
    // A count with its noun in English, singular or plural.
    function plural(n, one, many) {
        return n === 1 ? "1 " + one : n + " " + many;
    }
    // A value that is not there shows as "-".
    function shown(text) {
        return text && text.length > 0 ? text : "-";
    }

    CleanupController {
        id: ownCleanupController
    }
    // Lets a test hand the page a controller it has prepared.
    property QtObject controllerForTesting: null
    readonly property QtObject cleanupController: root.controllerForTesting !== null
        ? root.controllerForTesting : ownCleanupController
    readonly property QtObject keptController: keptAnalysisSection.controller

    // What the rows of controls have to fit in (#616).
    readonly property real columnWidth: root.width - 2 * Theme.pageMargin

    // Free Up Space was confirmed while an import copies its tracks to the
    // stick, and runs once those are there: what was confirmed stays as it
    // was, so nothing can be ticked until then (#650). The session takes
    // that Save back should it change all the same (owedSaveTakenBack).
    readonly property bool waitsForImport: {
        const session = editHost.session;
        return !!session && session.saveOwed === true
            && (session.owedPart === "" || session.owedPart === editHost.feature);
    }
    property string takenBackText: ""
    Connections {
        target: editHost.session
        ignoreUnknownSignals: true
        function onOwedSaveTakenBack(said) { root.takenBackText = said; }
        function onSaveFinished() { root.takenBackText = ""; }
    }
    onWaitsForImportChanged: if (root.waitsForImport) root.takenBackText = ""
    onStagedCountChanged: if (root.stagedCount === 0) root.takenBackText = ""

    // Nothing can be ticked while a save writes or is still to run, or while
    // another page holds this library's staged edits.
    readonly property bool canTick: !editHost.writing && !editHost.blockedByOtherPage && !root.waitsForImport
    // What a row says when a change staged on another page reads its file
    // when saved (#471): Free Up Space leaves it, and its box cannot be
    // ticked.
    readonly property string neededText: "A change you haven't saved yet needs this file. Save or discard that first."
    function neededByStagedChange(path) {
        const session = editHost.session;
        if (!session || typeof session.stagedChangeNeeds !== "function" || !path) {
            return false;
        }
        void session.pendingCount;
        void session.pendingDescriptions;
        return session.stagedChangeNeeds(path);
    }
    readonly property int stagedCount: (root.cleanupController.pendingDeletionsIncludedCount ?? 0)
        + (root.cleanupController.staleBackupsIncludedCount ?? 0) + (root.keptController.includedCount ?? 0)
    readonly property int tickableCount: pendingListView.count + staleBackupsListView.count
        + (root.keptController.groups ? root.keptController.groups.length : 0)

    // What Save removes for good, as the confirmation and the summary
    // both say it.
    readonly property var cannotBeUndone: {
        void root.stagedCount;
        void root.keptController.includedBytes;
        return typeof root.cleanupController.cannotBeUndone === "function"
            ? root.cleanupController.cannotBeUndone(root.keptController.includedCount ?? 0,
                                                    root.keptController.includedBytes ?? 0)
            : [];
    }

    // Select All and Select None: every list at once. Stops at the first
    // one the session would not take; it said why.
    function tickAll(ticked) {
        if (!root.canTick) {
            return;
        }
        if (pendingListView.count > 0 && !root.cleanupController.setAllPendingDeletionIncluded(ticked)) {
            return;
        }
        if (staleBackupsListView.count > 0 && !root.cleanupController.setAllStaleBackupsIncluded(ticked)) {
            return;
        }
        if (root.keptController.totalCount > 0) {
            root.keptController.setAllIncluded(ticked);
        }
    }

    // The window's line about a stick changed elsewhere (OldRowsLine, #628).
    readonly property var ownEdits: editHost
    function readAgain() { cleanupController.loadPendingDeletionsOnly(root.format, root.currentPath()); }

    // loadPendingDeletionsOnly(), not scan(): this page only ever shows
    // the pending-deletions list, so there's no reason to pay for a full
    // whole-library duplicate-group rescan just to get here.
    Component.onCompleted: cleanupController.loadPendingDeletionsOnly(root.format, root.currentPath())

    EditSessionHost {
        id: editHost
        objectName: "editHost"
        feature: "free-up-space"
        saveLabel: "Free Up Space"
        saveHeld: root.waitsForImport
        anchors.fill: parent
        libraryId: typeof EditSessionRegistry !== "undefined"
            ? EditSessionRegistry.libraryIdForPath(root.currentPath()) : ""
        stickLabel: root.stickLabel
        rekordboxPath: root.rekordboxPath
        enginePath: root.enginePath
        saveConfirmTitle: "Remove for good?"
        saveConfirmAccept: "Remove"
        saveConfirmText: root.cannotBeUndone.join(" ")
        saveConfirmDetail: {
            const parts = [];
            const noUndoCopy = !!editHost.session && editHost.session.undoCopyLeftOut === true;
            // Never both: with no room for the undo copy there is no undo at
            // all after this save, not even of the lists (#471).
            parts.push(noUndoCopy
                ? "Undo Last Save cannot bring these back, and this time it is not offered afterwards: "
                  + "the stick has no room for the copy it needs."
                : "Undo Last Save cannot bring these back.");
            if (noUndoCopy && editHost.session.interruptedSave === true) {
                parts.push("The last save may not be complete on this stick. Undo Last Save cannot repair it after this: "
                           + "undo it first if you want that.");
            }
            if ((root.cleanupController.pendingDeletionsIncludedCount ?? 0) > 0) {
                parts.push("Each file is checked against every library on the stick right before it goes. One "
                           + "that a track uses again is left alone, and the summary names it.");
            }
            const kept = keptAnalysisSection.consequences();
            if (kept.length > 0) {
                parts.push(kept);
            }
            return parts.join("\n\n");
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
        // Opaque background override: see AppSettingsPage.qml's header
        // for why (KDE's Breeze style bleeds the window behind Seabass
        // through an unstyled ToolBar).
        background: Rectangle { color: Theme.surface }

        RowLayout {
            anchors.fill: parent
            anchors.margins: Theme.pageMargin
            spacing: 12
            BackBreadcrumb {
                stack: root.StackView.view
                stickLabel: root.stickLabel
                title: "Free Up Space"
                backEnabled: !editHost.writing
                backWhileBackgroundSave: EditSessionRegistry.backgroundSaveLibraryIds.indexOf(EditSessionRegistry.libraryIdForPath(root.hasEngine ? root.enginePath : root.rekordboxPath)) >= 0 && !cleanupController.busy
                onHomeRequested: editHost.requestLeave(() => root.StackView.view.pop(null))
                onBackRequested: editHost.requestLeave(() => root.StackView.view.pop())
            }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: Theme.pageMargin
        anchors.bottomMargin: editHost.saveClearance
        spacing: 8

        Label {
            textFormat: Text.PlainText
            objectName: "errorLabel"
            visible: text.length > 0
            text: root.cleanupController.errorMessage.length > 0 ? root.cleanupController.errorMessage
                : (root.keptController.errorMessage ?? "")
            color: Theme.danger
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }

        // The two buttons go below the words where those would get too
        // little room beside them (#616).
        GridLayout {
            id: introRow
            objectName: "introRow"
            readonly property bool fits: root.columnWidth >= Theme.scaled(220) + columnSpacing + selectButtons.oneLineWidth
            Layout.fillWidth: true
            columns: fits ? 2 : 1
            columnSpacing: Theme.rowSpacing
            rowSpacing: Theme.tightSpacing
            Label {
                textFormat: Text.PlainText
                objectName: "freeUpSpaceIntro"
                text: root.waitsForImport
                    ? "Waits until the import has copied its tracks. The ticks can't be changed until then. To take "
                      + "this back, discard the changes with the button beside Free Up Space."
                    : root.takenBackText.length > 0 ? root.takenBackText
                    : "Tick what to remove, then press Free Up Space. Nothing is removed before that."
                color: root.waitsForImport || root.takenBackText.length > 0 ? Theme.warnText : Theme.textMuted
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
            WrappingRow {
                id: selectButtons
                Layout.fillWidth: !introRow.fits
                Layout.preferredWidth: oneLineWidth
                Button {
                    objectName: "selectAllButton"
                    text: "Select All"
                    enabled: root.canTick && !root.cleanupController.busy && root.stagedCount < root.tickableCount
                    HoverHandler { id: selectAllHover }
                    ToolTip.visible: selectAllHover.hovered
                    ToolTip.delay: 400
                    ToolTip.text: "Tick everything on this page. Free Up Space removes it, after asking."
                    onClicked: root.tickAll(true)
                }
                Button {
                    objectName: "selectNoneButton"
                    text: "Select None"
                    enabled: root.canTick && root.stagedCount > 0
                    HoverHandler { id: selectNoneHover }
                    ToolTip.visible: selectNoneHover.hovered
                    ToolTip.delay: 400
                    ToolTip.text: "Untick everything. Nothing was removed."
                    onClicked: root.tickAll(false)
                }
            }
        }

        // The total and what is selected go below the count where the three
        // don't fit beside each other (#616).
        GridLayout {
            id: pendingRow
            objectName: "pendingRow"
            readonly property bool fits: root.columnWidth >= pendingCount.implicitWidth + pendingTotal.implicitWidth
                + pendingSelected.implicitWidth + 3 * columnSpacing
            Layout.fillWidth: true
            columns: fits ? 4 : 2
            columnSpacing: Theme.rowSpacing
            rowSpacing: 0
            Label {
                id: pendingCount
                textFormat: Text.PlainText
                objectName: "pendingCountLabel"
                Layout.columnSpan: pendingRow.fits ? 1 : 2
                Layout.fillWidth: !pendingRow.fits
                wrapMode: Text.WordWrap
                text: root.plural(pendingListView.count, "file from earlier cleanups is orphaned but still on disk",
                                  "files from earlier cleanups are orphaned but still on disk")
                font.bold: true
            }
            Label {
                id: pendingTotal
                textFormat: Text.PlainText
                objectName: "pendingTotalLabel"
                Layout.alignment: Qt.AlignTop
                visible: pendingListView.count > 0
                text: "(" + root.cleanupController.totalPendingBytesHuman + " total)"
                color: Theme.textMuted
            }
            Item {
                visible: pendingRow.fits
                Layout.fillWidth: true
            }
            Label {
                id: pendingSelected
                textFormat: Text.PlainText
                objectName: "pendingSelectedLabel"
                Layout.fillWidth: !pendingRow.fits
                Layout.alignment: Qt.AlignTop
                wrapMode: Text.WordWrap
                visible: root.cleanupController.pendingDeletionsIncludedCount > 0
                text: root.cleanupController.pendingDeletionsIncludedCount + " selected ("
                    + root.cleanupController.includedPendingBytesHuman + ")"
                color: Theme.textMuted
            }
        }

        TabListView {
            id: pendingListView
            objectName: "pendingListView"
            // Not draggable when everything already fits.
            interactive: contentHeight > height
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            model: root.cleanupController.pendingDeletions
            spacing: 2

            ScrollBar.vertical: BigScrollBar {}

            delegate: ItemDelegate {
                id: pendingDelegate
                width: ListView.view.width
                hoverEnabled: false
                // The row's box, for TabListView's Tab and Shift+Tab (the
                // row itself is NoFocus, so not a tab stop of its own).
                readonly property var tabBoxes: [includeBox]

                required property int index
                required property string title
                required property string artist
                required property string filePath
                required property string sizeHuman
                required property bool included
                required property string format
                readonly property bool needed: root.neededByStagedChange(pendingDelegate.filePath)

                contentItem: RowLayout {
                    spacing: 8
                    SeabassCheckBox {
                        id: includeBox
                        objectName: "includeTick"
                        Keys.onTabPressed: (event) => event.accepted = pendingListView.focusNextBox(pendingDelegate.index, 1)
                        Keys.onBacktabPressed: (event) => event.accepted = pendingListView.focusNextBox(pendingDelegate.index, -1)
                        checked: pendingDelegate.included && !pendingDelegate.needed
                        enabled: root.canTick && !pendingDelegate.needed
                        onToggled: {
                            root.cleanupController.setPendingDeletionIncluded(pendingDelegate.index, checked);
                            // The session may have refused: the tick shows what is staged.
                            checked = Qt.binding(() => pendingDelegate.included && !pendingDelegate.needed);
                        }
                        ToolTip.visible: hovered
                        ToolTip.text: pendingDelegate.needed ? root.neededText
                                                             : "Delete this file when you press Free Up Space"
                    }
                    Label {
                        textFormat: Text.PlainText
                        text: pendingDelegate.title.length > 0 || pendingDelegate.artist.length > 0
                            ? root.shown(pendingDelegate.title) + ", " + root.shown(pendingDelegate.artist) : "-"
                        elide: Text.ElideRight
                        Layout.preferredWidth: 260
                    }
                    Label {
                        textFormat: Text.PlainText
                        objectName: "pendingPathLabel"
                        text: pendingDelegate.needed ? root.neededText : root.shown(pendingDelegate.filePath)
                        elide: Text.ElideMiddle
                        color: pendingDelegate.needed ? Theme.warnText : Theme.textMuted
                        Layout.fillWidth: true
                    }
                    // Which catalog's cleanup orphaned it; the save
                    // checks every catalog regardless.
                    Label {
                        textFormat: Text.PlainText
                        objectName: "orphanedByLabel"
                        text: pendingDelegate.format === "engine" ? "Engine cleanup" : "rekordbox cleanup"
                        color: Theme.textMuted
                        Layout.preferredWidth: 120
                    }
                    Label {
                        textFormat: Text.PlainText
                        text: root.shown(pendingDelegate.sizeHuman)
                        color: Theme.textMuted
                        Layout.preferredWidth: 70
                        horizontalAlignment: Text.AlignRight
                    }
                }
            }

            EmptyState {
                visible: pendingListView.count === 0 && !root.cleanupController.busy
                tone: "good"
                iconName: "checkmark"
                text: "Nothing orphaned."
                detail: "Every earlier cleanup's files are either still in use or already deleted."
            }
        }

        WrappingRow {
            id: staleBackupRow
            Layout.fillWidth: true
            Layout.topMargin: 8
            Label {
                textFormat: Text.PlainText
                objectName: "staleBackupCountLabel"
                width: Math.min(implicitWidth, staleBackupRow.width)
                wrapMode: Text.WordWrap
                text: root.plural(root.cleanupController.staleBackupCount, "backup from earlier saves is no longer needed",
                                  "backups from earlier saves are no longer needed")
                font.bold: true
            }
            Label {
                textFormat: Text.PlainText
                objectName: "staleBackupTotalLabel"
                visible: root.cleanupController.staleBackupCount > 0
                text: "(" + root.cleanupController.staleBackupBytesHuman + " total)"
                color: Theme.textMuted
            }
        }
        Label {
            textFormat: Text.PlainText
            text: "Seabass backs up the files it is about to change before every save. Only the latest save "
                + "can be undone from inside Seabass, so earlier backups only take space. Backups you asked "
                + "for yourself are not listed here."
            color: Theme.textMuted
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }

        // A bounded height of its own, so a long list of orphaned files
        // above never squeezes it away, and a long list here never takes
        // the page from the files.
        ListView {
            id: staleBackupsListView
            objectName: "staleBackupsList"
            interactive: contentHeight > height
            Layout.fillWidth: true
            Layout.preferredHeight: 180
            Layout.minimumHeight: 100
            clip: true
            model: root.cleanupController.staleBackups
            spacing: 2

            ScrollBar.vertical: BigScrollBar {}

            delegate: ItemDelegate {
                id: backupDelegate
                width: ListView.view.width
                hoverEnabled: false

                required property var modelData
                required property int index
                readonly property bool needed: root.neededByStagedChange(backupDelegate.modelData.path)

                contentItem: RowLayout {
                    spacing: 8
                    SeabassCheckBox {
                        objectName: "backupTick"
                        checked: backupDelegate.modelData.included === true && !backupDelegate.needed
                        enabled: root.canTick && !backupDelegate.needed
                        onToggled: {
                            root.cleanupController.setStaleBackupIncluded(backupDelegate.index, checked);
                            checked = Qt.binding(() => backupDelegate.modelData.included === true
                                                       && !backupDelegate.needed);
                        }
                        HoverHandler { id: backupTickHover }
                        ToolTip.visible: backupTickHover.hovered
                        ToolTip.text: backupDelegate.needed ? root.neededText
                                                            : "Delete this backup when you press Free Up Space"
                    }
                    Label {
                        textFormat: Text.PlainText
                        text: root.shown(backupDelegate.modelData.when)
                        elide: Text.ElideRight
                        Layout.preferredWidth: 260
                    }
                    Label {
                        textFormat: Text.PlainText
                        text: backupDelegate.needed ? root.neededText : root.shown(backupDelegate.modelData.label)
                        elide: Text.ElideMiddle
                        color: backupDelegate.needed ? Theme.warnText : Theme.textMuted
                        Layout.fillWidth: true
                    }
                    Label {
                        textFormat: Text.PlainText
                        text: root.shown(backupDelegate.modelData.sizeHuman)
                        color: Theme.textMuted
                        Layout.preferredWidth: 70
                        horizontalAlignment: Text.AlignRight
                    }
                }
            }

            EmptyState {
                objectName: "staleBackupsEmptyState"
                visible: staleBackupsListView.count === 0 && !root.cleanupController.busy
                    && !root.cleanupController.listingStaleBackups
                tone: "good"
                iconName: "checkmark"
                text: "No old backups."
                detail: "Every backup on this stick is one Seabass can still undo from, or one you asked for."
            }
        }

        // The analyses rekordbox and the player made, kept by Analyse
        // again so they can be restored.
        KeptAnalysisSection {
            id: keptAnalysisSection
            Layout.fillWidth: true
            columnWidth: root.columnWidth
            rekordboxPath: root.rekordboxPath
            enginePath: root.enginePath
            canTick: root.canTick
        }
    }

    BusyOverlay {
        anchors.fill: parent
        busy: root.cleanupController.busy
        current: root.cleanupController.scanCurrent
        total: root.cleanupController.scanTotal
        label: "Loading..."
    }
}
