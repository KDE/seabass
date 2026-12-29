// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui
import "SaveSummary.js" as SaveSummary

// The frame every one of Library Health's check pages sits in: one check,
// its findings, its repair, and nothing else.
//
// These used to be one page. Every card on the hub opened the same
// scroll holding every check's repair UI at once -- missing files, stray
// cues, the import prompt, sample rates, OneLibrary leftovers -- so a
// press on "Review sample rates" landed on a page whose first thing was
// a list of missing files. Now each card opens a page of its own, and
// this is the part they share: the header, the edit session with its
// floating Save, the scan overlay, and the controller handed over from
// the hub.
//
// The controller stays one. The hub has usually just scanned this
// library, and a scan reads three catalogs and stats a few thousand files
// -- minutes on a full stick -- so the pages are views over the hub's
// controller rather than each running their own. Opened on its own (no
// hub), a page scans for itself.
//
// A page puts its own content in the body; it is laid out below the error
// and status lines, down the one left line the header shares.
Page {
    id: root
    required property string stickLabel
    required property string rekordboxPath
    required property string enginePath

    // What the breadcrumb calls this page: the check's own name.
    property string checkTitle: ""
    // What the breadcrumb's middle segment names, the page one level up:
    // the hub when opened from Library Health, the Sync page when opened
    // from one of the Sync pages' links.
    property string hubLabel: "Library Health"
    // What the floating save button says; see EditSessionHost.
    property alias saveLabel: editHost.saveLabel
    // How much room the floating Save button takes out of the bottom of
    // the page, as EditSessionHost measures it: a list's bottomMargin, so
    // its last row can scroll clear of the button.
    readonly property alias saveClearance: editHost.saveClearance
    // The edit-session registry. The app's singleton unless a test hands
    // in a fake, as tst_EditSessionHost does; read when the page is built.
    property alias editSessionRegistry: editHost.registry
    // A save that landed whole is said over the list with the countdown
    // toast, in the summary's own words ("12 cues removed"), and opens no
    // summary dialog, on every check page as on the other pages that
    // stage and save (#82). Anything short of whole still gets the
    // dialog. A page set to false gets the dialog after every save.
    property alias quietCleanSaves: editHost.quietCleanSaves

    // The hub can be torn down before the page, taking its controller with
    // it (a stick pulled and its changes discarded does exactly that). So
    // this is an object-typed property, which turns null when that happens,
    // and consistencyController then falls back to ownController. Bindings
    // re-read in between, while it is null, so every read of it here and
    // on the pages goes through ?., with the type's own default where a
    // bare read lands in a typed property (?? false, ?? 0, ?? "").
    property QtObject sharedController: null
    readonly property QtObject consistencyController: root.sharedController !== null
        ? root.sharedController : ownController

    default property alias content: body.data

    // How deep the page's own scan goes when no hub handed it a
    // controller. A page that shows only cues (CuesAtZeroPage) sets
    // CuesOnly, so opened on its own it does not run every audit.
    property int ownScanDepth: LibraryConsistencyController.Full

    LibraryConsistencyController {
        id: ownController
        scanDepth: root.ownScanDepth
    }

    function formatLabel(format) { return FormatLabels.label(format); }
    function pathForFormat(format) {
        return format === "engine" ? root.enginePath : root.rekordboxPath;
    }

    function rescan() {
        consistencyController?.scan(root.rekordboxPath, root.enginePath);
    }

    // The window's line about a stick changed elsewhere (OldRowsLine, #628).
    // With the hub's controller it shows what the hub read, and the hub reads
    // it again for both.
    readonly property bool showsReadBelow: root.sharedController !== null
    readonly property var ownEdits: editHost
    function readAgain() {
        const hub = root.showsReadBelow && root.StackView.view ? root.StackView.view.get(root.StackView.index - 1) : null;
        if (hub && typeof hub.readAgain === "function") {
            EditSessionRegistry.pageReadsAgain(hub);
            hub.readAgain();
        } else {
            root.rescan();
        }
    }

    // Only when there is nothing to show yet: a shared controller arrives
    // already holding this library's results, and re-running the scan
    // would throw them away and make the user wait again.
    Component.onCompleted: {
        if (root.sharedController === null) {
            rescan();
        }
    }

    // Edit mode for this library: session, floating Save, leave guard.
    // One feature name for every check page, the same one the single page
    // they were split out of used: they stage into one session, and a
    // change staged on one and left unsaved is still that session's to
    // save or discard.
    EditSessionHost {
        id: editHost
        objectName: "healthCheckEditHost"
        quietCleanSaves: true
        feature: "library-health"
        anchors.fill: parent
        libraryId: typeof EditSessionRegistry !== "undefined"
            ? EditSessionRegistry.libraryIdForPath(root.rekordboxPath.length > 0 ? root.rekordboxPath : root.enginePath) : ""
        stickLabel: root.stickLabel
        rekordboxPath: root.rekordboxPath
        enginePath: root.enginePath
    }

    Connections {
        target: editHost.session
        ignoreUnknownSignals: true
        function onSaveFinished(summary) {
            // The page may be gone by the time this runs: a save finishing
            // as the user leaves (the storm walks off mid-save), and root
            // is null then.
            Qt.callLater(() => { if (root) { root.sayWholeSave(summary); } });
        }
    }
    function sayWholeSave(summary) {
        if (!editHost.quietCleanSaves || !summary || !(summary.written > 0)) {
            return;
        }
        const whole = !(summary.error && summary.error.length > 0)
            && !(summary.warning && summary.warning.length > 0) && summary.cancelled !== true
            && !(summary.skipped > 0) && summary.written === summary.total;
        if (whole) {
            const unit = summary.written === 1 ? root.singular(summary.unit) : summary.unit;
            // Said on the window's card (#546).
            if (SaveSummary.isUndo(summary)) {
                WindowToast.say(root, SaveSummary.undoneText());
            } else {
                WindowToast.say(root, summary.written + " " + unit + " " + summary.verb, {savedTo: root.rekordboxPath.length > 0 ? root.rekordboxPath : root.enginePath});
            }
        }
    }
    // The summary's unit is plural ("tracks", "libraries"); one of them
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
        // horizontalPadding or leftPadding of their own on top of it.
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
            spacing: Theme.rowSpacing
            // One level up is named by hubLabel: the hub when opened from
            // Library Health, the Sync page when opened from a Sync page's
            // link, so a click on it lands there, not on the stick.
            BackBreadcrumb {
                stack: root.StackView.view
                stickLabel: root.stickLabel
                middleLabel: root.hubLabel
                title: root.checkTitle
                backEnabled: !consistencyController?.writing
                backWhileBackgroundSave: editHost.backgroundSaveRunning && !(consistencyController?.busy ?? false)
                onHomeRequested: editHost.requestLeave(() => root.StackView.view.pop(null))
                onBackRequested: editHost.requestLeave(() => root.StackView.view.pop())
            }
            Item { Layout.fillWidth: true }
            RowLayout {
                visible: consistencyController?.busy ?? false
                spacing: Theme.tightSpacing
                SeabassBusyIndicator {
                    running: true
                    implicitWidth: Theme.iconSizeSmall
                    implicitHeight: Theme.iconSizeSmall
                }
                Label {
                    textFormat: Text.PlainText
                    text: consistencyController?.scanningFormat.length > 0
                        ? "Scanning " + root.formatLabel(consistencyController?.scanningFormat) + "..."
                        : "Scanning..."
                    color: Theme.textMuted
                }
            }
            // The session's undo, so it reverts whatever the last save
            // wrote, from whichever check it was saved on. On every check
            // page for that reason: it used to sit beside the missing-file
            // repairs, which was the only place it could be found when
            // they all shared a page.
            Button {
                objectName: "undoLastSaveButton"
                text: "Undo Last Save"
                visible: consistencyController?.canUndo ?? false
                enabled: !consistencyController?.busy && !consistencyController?.writing
                onClicked: consistencyController?.undoLastOperation()
            }
        }
    }

    ColumnLayout {
        id: body
        objectName: "healthCheckBody"
        anchors.fill: parent
        anchors.margins: Theme.pageMargin
        spacing: Theme.rowSpacing

        Label {
            textFormat: Text.PlainText
            objectName: "healthCheckError"
            visible: consistencyController?.errorMessage.length > 0
            text: consistencyController?.errorMessage ?? ""
            color: Theme.danger
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
        Label {
            textFormat: Text.PlainText
            objectName: "healthCheckStatus"
            visible: consistencyController?.statusMessage.length > 0
            text: consistencyController?.statusMessage ?? ""
            color: Theme.good
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
    }

    // A cancelled scan takes the user back to where they came from --
    // through the leave guard, like Back. A scan can start with changes
    // already staged (closing Resolve... rescans), and popping straight
    // past the guard carried them onto the hub, which has no guard of its
    // own, so nothing was left to save or discard them.
    Connections {
        target: consistencyController
        function onScanCancelled() { editHost.requestLeave(() => root.StackView.view.pop()); }
    }

    BusyOverlay {
        anchors.fill: parent
        busy: consistencyController?.busy ?? false
        current: consistencyController?.scanCurrent ?? 0
        total: consistencyController?.scanTotal ?? 0
        label: (consistencyController?.scanningFormat.length > 0
                ? "Scanning " + root.formatLabel(consistencyController?.scanningFormat) + "..." : "Scanning...")
        // The step the bar is counting: reading a catalog, then each of
        // Library Health's audits in turn, each with its own total.
        currentItem: consistencyController?.scanPhase ?? ""
        cancellable: consistencyController?.scanCancellable ?? false
        onCancelRequested: consistencyController?.cancelScan()
    }
}
