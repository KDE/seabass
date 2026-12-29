// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui
import "SaveSummary.js" as SaveSummary

// Everything an edit page needs from edit mode, in one item placed over
// the page's content: the floating Save button, the leave guard, write
// progress, the summary, and the lock refusal. The page keeps its own
// layout and only routes its Back/Home through requestLeave().
//
//   EditSessionHost {
//       id: editHost
//       anchors.fill: parent
//       libraryId: EditSessionRegistry.libraryIdForPath(root.rekordboxPath || root.enginePath)
//       stickLabel: root.stickLabel
//       rekordboxPath: root.rekordboxPath; enginePath: root.enginePath
//   }
//   BackBreadcrumb { onBackRequested: editHost.requestLeave(() => root.StackView.view.pop()) ... }
//
// Opens the session for the page's lifetime (no lock is taken by that;
// the first staged change takes it) and closes it on destruction.
// `registry` and the session are untyped so tests can pass fakes.
Item {
    id: host
    // The C++ singleton in the app; tests (whose QML module has no C++
    // types) pass a fake, hence the typeof guard.
    property var registry: typeof EditSessionRegistry !== "undefined" ? EditSessionRegistry : null
    required property string libraryId
    property string stickLabel: ""
    property string rekordboxPath: ""
    property string enginePath: ""
    // Which editing page this is, matching PendingChange::owner(). One
    // library is edited by one page at a time; while another page holds
    // unsaved changes this one is read-only, and its own staging attempts
    // are refused in C++ regardless of what the UI does.
    property string feature: ""
    // What the floating save button says. Defaults to "Save"; a page
    // whose save means something more specific than "write my edits"
    // overrides it.
    property string saveLabel: "Save"
    // What the button says: saveLabel, except that a page keeping the
    // plain "Save" says "Save Playlist" or "Save Playlists" while every
    // staged change is a playlist edit (LibraryEditSession::
    // playlistsEdited). Browse stages cues and playlist edits alike, and a
    // user who only moved tracks between playlists is told that Save
    // writes playlists and nothing else. A page with a label of its own
    // keeps it: its Save means what it says there.
    readonly property int playlistsEdited: internal.session !== null && internal.session.playlistsEdited !== undefined
        ? internal.session.playlistsEdited : 0
    readonly property string shownSaveLabel: host.saveLabel !== "Save" || host.playlistsEdited === 0 ? host.saveLabel
        : host.playlistsEdited === 1 ? "Save Playlist" : "Save Playlists"
    // What the page still has to ask before anything can be saved ("1
    // question left"), said on the button; a click on it then says
    // saveBlockedClicked().
    property string saveBlockedText: ""
    // The button's tooltip while it is blocked.
    property string saveBlockedToolTip: "Show what is still to answer"
    // No save for the moment: see SaveOverlayButton.held.
    property bool saveHeld: false
    // A backup or a restore has this stick (#342): Save shows a padlock,
    // and this is why (EditSessionRegistry.jobRefusal, the sentence a save
    // is refused with). Empty otherwise. What is staged stays staged, and
    // nothing saves by itself once the job is done.
    readonly property string saveLockedText: {
        const reg = host.registry;
        if (!reg || typeof reg.jobRefusal !== "function" || internal.session === null
                || internal.session.libraryId === undefined) {
            return "";
        }
        // Read again whenever a job's hold comes or goes.
        const holds = reg.writesRunning + (reg.stickJobRunning ? 1 : 0);
        return holds >= 0 ? reg.jobRefusal(String(internal.session.libraryId), "save") : "";
    }
    // "backup", "backup-archive" (a backup writes its archive onto this
    // stick, #371), "restore", "restore-source" or "clone"
    // (a library is copied onto this stick) while saveLockedText says so.
    readonly property string saveLockedKind: {
        const reg = host.registry;
        if (host.saveLockedText.length === 0 || typeof reg.stickJobKind !== "function") {
            return "";
        }
        return reg.stickJobKind(String(internal.session.libraryId));
    }
    // A page whose Save removes something for good says what, in a few
    // sentences ("3 files, 1.2 GB, removed for good."). While it is set
    // and the page owns what is staged, every Save from here asks first,
    // naming it: the button, Ctrl+S and the unsaved-changes dialog's Save.
    // Nothing is written unless the question is accepted. The window's
    // quit question names it too (Main.qml).
    property string saveConfirmText: ""
    // More about it, under the sentences, and the question's own words.
    property string saveConfirmDetail: ""
    property string saveConfirmTitle: "Save?"
    property string saveConfirmAccept: "Save"
    // The last save was cut off and part of it is on the stick: Save first
    // puts that back from its backup, checks the stick, then saves what is
    // staged (#232). Asked first, every time, with the same question.
    readonly property bool saveFinishesInterruptedFirst: !!host.session
        && host.session.saveFinishesInterruptedFirst === true && host.ownsStagedChanges
    // The files that save had no reading of when it was cut off: Seabass
    // cannot tell whether something else changed them since.
    readonly property var carryOnUnknownFiles: host.session && host.session.carryOnUnknownFiles !== undefined
        ? host.session.carryOnUnknownFiles : []
    readonly property string interruptedFirstText: "The last save to this stick did not finish. Seabass first checks "
        + "that nothing else changed the stick since, puts back what that save had written, from the backup it made, "
        + "checks the stick, and then saves your changes."
        + (host.carryOnUnknownFiles.length > 0
           ? " Seabass cannot tell whether something else changed " + host.carryOnUnknownFiles.join(", ") + " since then. "
             + (host.carryOnUnknownFiles.length === 1 ? "It is put back as it was before that save too: changes a player made to it "
                : "They are put back as they were before that save too: changes a player made to them ")
             + "since then are lost."
           : "")
    readonly property bool asksBeforeSave: (host.saveConfirmText.length > 0 || host.saveFinishesInterruptedFirst)
        && host.ownsStagedChanges
    signal saveBlockedClicked()
    // How much room the floating Save button takes out of the bottom of
    // the page, gap included. A list gives itself this much bottomMargin so
    // its last row can always scroll clear of the button. Measured whether
    // or not the button is showing, so staging the first change does not
    // make the list jump.
    readonly property real saveClearance: saveOverlayButton.implicitHeight + 2 * saveOverlayButton.anchors.margins
    readonly property var session: internal.session
    readonly property string editorOwner: internal.session !== null && internal.session.editorOwner !== undefined
        ? internal.session.editorOwner : ""
    // Free Up Space's ticks stage beside another page's changes, and that
    // page's beside them (#471): each saves and discards its own part.
    readonly property string freeUpSpaceFeature: "free-up-space"
    readonly property bool blockedByOtherPage: host.feature.length > 0 && host.editorOwner.length > 0
        && host.editorOwner !== host.feature && host.feature !== host.freeUpSpaceFeature
        && host.editorOwner !== host.freeUpSpaceFeature
    readonly property var stagedOwners: internal.session !== null && internal.session.stagedOwners !== undefined
        ? internal.session.stagedOwners : []
    // This page's own part of what is staged: all of it but beside Free Up
    // Space (LibraryEditSession::pendingCountOf).
    readonly property int ownPendingCount: internal.session === null ? 0
        : typeof internal.session.pendingCountOf === "function" && host.feature.length > 0
          ? (internal.session.pendingCount, internal.session.pendingCountOf(host.feature))
          : internal.session.pendingCount
    readonly property bool dirty: internal.session !== null && internal.session.dirty === true
    // Staged changes this page may discard. The session is one per library,
    // shared by every page that opens it, so "dirty" can be another page's
    // work -- a stick-pulled flow returns to Home past requestLeave(), and a
    // dirty session outlives its page. Those are not this page's to save or
    // discard; the app's own rule is "Save or discard them there".
    readonly property bool ownsStagedChanges: host.dirty && (host.editorOwner === host.feature
        || (host.feature.length > 0 && host.stagedOwners.indexOf(host.feature) >= 0))
    readonly property bool writing: internal.session !== null && internal.session.writing === true

    // --- Room for the backups ----------------------------------------------
    // The backup of a save is written to the stick before anything else, and
    // never anywhere else. A stick with less room than the largest one could
    // need is told of on entering edit mode, before the work is done: only
    // told, as most saves need far less. A save that does not fit is refused
    // when it is made, with nothing written (noRoomDialog).
    //
    // The session measures and decides (infrastructure/backup/
    // stick_space.hpp). One that has not measured, or none, reports zeros and
    // false, which keeps every page silent.
    readonly property real stickBytesFree: internal.session && internal.session.stickBytesFree !== undefined
        ? internal.session.stickBytesFree : 0
    readonly property real backupBytesWorstCase: internal.session
        && internal.session.backupBytesWorstCase !== undefined ? internal.session.backupBytesWorstCase : 0
    readonly property bool backupMayNotFit: internal.session
        && internal.session.backupMayNotFit === true
    readonly property string stickInWords: host.stickLabel.length > 0 ? host.stickLabel : "the stick"
    // Free Up Space for this stick, opened over this page by the window.
    readonly property bool canOpenFreeUpSpace: host.feature !== "free-up-space"
        && (host.rekordboxPath.length > 0 || host.enginePath.length > 0)
        && typeof host.Window.window?.openFreeUpSpace === "function"
    function openFreeUpSpace() {
        if (host.canOpenFreeUpSpace) {
            host.Window.window.openFreeUpSpace(host.stickLabel, host.rekordboxPath, host.enginePath);
        }
    }

    // A page that shows a finished save itself (Sync Cue Points: the list
    // is empty and says how many cues were synced) sets this, and a save
    // that landed whole then opens no summary. Anything short of that, an
    // error, a warning, a skip, a cancel or a part left pending, still
    // gets the dialog: that is news the page does not carry. So does a
    // save with notes (summary.notes, SaveContext::addSummaryNote: what
    // copying rekordbox's analysis along with a sync did), which a toast
    // has no room for. Informational sentences (summary.info,
    // SaveContext::addSummaryInfo: the unused cover rows a Cover Art repair
    // removed) are not notes: they keep a save quiet, and the toast says
    // them (SaveSummary.wholeSaveText). landsQuietly(summary) says which it
    // is, for a page that shows its own toast only when the dialog stays shut.
    property bool quietCleanSaves: false
    // The page's Save copies in the background: what is staged is only
    // an import or new analyses, whose progress the page shows itself
    // (ScanPage's import panel). Save and Ctrl+S then call
    // saveInBackground(), and no modal dialog covers the page while the
    // tracks are copied. Anything else staged with them, and the
    // unsaved-changes dialog's Save, keep the modal one.
    property bool savesInBackground: false
    // The name that save goes by on the bar ("sync", "dedup"): given to the
    // session at the press of Save only, never left on it (#371).
    property string backgroundTag: ""
    // A background save of the window's own (Clean Up Duplicates, #387) is
    // writing this stick: it stages nothing of anyone's but its own groups,
    // so any page of the stick can be left at once, and the window says how
    // it ended (Main.qml).
    readonly property bool backgroundSaveRunning: internal.session !== null && internal.session.writing === true
        && internal.session.writingPassively === true && (internal.session.backgroundSaveTag || "").length > 0
    // A count with its noun in English, singular or plural.
    function plural(n, one, many) {
        return n === 1 ? "1 " + one : n + " " + many;
    }
    function landsQuietly(summary) {
        return host.quietCleanSaves && internal.landedWhole(summary)
            && !(summary.notes && summary.notes.length > 0);
    }
    // The save summary has been read and dismissed. For a page that wants
    // to step back once its one job is done -- after the save the user
    // asked for, never instead of it.
    signal summaryDismissed()
    // The page is left once the running save is done and nothing is staged.
    readonly property bool leavingAfterSave: internal.leaveAfterSave
    // Says something newer in place of one line of the summary's notes
    // (#425: an edit left alone has been staged again since), or after
    // them when it has no such line: a toast would be behind the summary.
    // False when the summary is not open: the page then says it.
    function replaceSummaryNote(note, said) {
        if (!summaryDialog.visible) {
            return false;
        }
        const lines = String(summaryDialog.summary.notes || "").split("\n").filter(line => line.length > 0);
        const at = note.length > 0 ? lines.indexOf(note) : -1;
        lines.splice(at < 0 ? lines.length : at, at < 0 ? 0 : 1, said);
        summaryDialog.summary = Object.assign({}, summaryDialog.summary, {notes: lines.join("\n")});
        return true;
    }

    z: 900  // above page content, below BusyOverlay (1000): a scan's scrim covers the Save button

    QtObject {
        id: internal
        property var session: null
        property var pendingLeave: null
        property bool leaveAfterSave: false
        property bool lowSpaceTold: false
        // What the user asked to discard the changes for; see discardThen().
        property var afterDiscard: null

        function tellOfLowSpace() {
            // Not while this page is under another one. The measurement
            // arrives from a worker thread, so it can land after the user has
            // pushed a page on top -- a track's details over Browse Library.
            // StackView hides every page below the top, so host.visible says
            // exactly that: it waits until the page is showing again
            // (onVisibleChanged below). Never on Free Up Space, which is
            // where the user makes the room.
            if (!host.backupMayNotFit || internal.lowSpaceTold || !host.visible || host.feature === "free-up-space") {
                return;
            }
            internal.lowSpaceTold = true;
            lowSpaceDialog.open();
        }

        function runAfterDiscard() {
            const fn = internal.afterDiscard;
            internal.afterDiscard = null;
            if (fn) {
                fn();
            }
        }

        // What follows a summary, shown or skipped.
        function afterSummary() {
            // Leaving was the goal and everything landed: go. Otherwise
            // (a plain Save, or a cancelled/failed one) stay on the page
            // with whatever is still staged.
            if (internal.leaveAfterSave && host.session && host.session.dirty !== true) {
                internal.runPendingLeave();
            } else {
                internal.pendingLeave = null;
                internal.leaveAfterSave = false;
            }
            host.summaryDismissed();
        }

        function landedWhole(summary) {
            return summary !== undefined && summary !== null
                && !(summary.error && summary.error.length > 0)
                && !(summary.warning && summary.warning.length > 0)
                && summary.cancelled !== true
                && !(summary.skipped > 0)
                && summary.written !== undefined && summary.written === summary.total;
        }

        // Every page on the stack may host the same session, and each hears
        // its refusals and saves. A page the StackView hides leaves them to
        // the page in front when that one hosts the session too; otherwise
        // (a track's details in front) it says them itself, or nobody would.
        function anotherPageSaysIt() {
            if (host.visible) {
                return false;
            }
            const view = internal.stackViewOf(host);
            const top = view ? view.currentItem : null;
            if (!top) {
                return false;
            }
            for (let it = host; it; it = it.parent) {
                if (it === top) {
                    return false;
                }
            }
            return internal.hostsSession(top);
        }

        // A host of this session anywhere in the page, not only among its
        // own children: a Page moves its children into its contentItem, and
        // a host may sit in a layout. A few levels deep is enough, and it
        // keeps a page full of list rows from being walked through.
        function hostsSession(item, depth) {
            const level = depth === undefined ? 0 : depth;
            if (level > 6) {
                return false;
            }
            const children = item.children ? item.children : [];
            for (let i = 0; i < children.length; ++i) {
                const child = children[i];
                if (child === host) {
                    continue;
                }
                if (child.quietCleanSaves !== undefined && child.session === host.session) {
                    return true;
                }
                if (internal.hostsSession(child, level + 1)) {
                    return true;
                }
            }
            return false;
        }

        // The StackView the page this host sits on was pushed onto, or null.
        function stackViewOf(item) {
            for (let it = item; it; it = it.parent) {
                if (it.StackView.view) {
                    return it.StackView.view;
                }
            }
            return null;
        }

        // A save that landed whole on the way out (Save in the unsaved-
        // changes dialog) is said where the user now is, since the page and
        // its own toast are gone: by the page on top if it can show one
        // (sayDone), else by the window.
        // With where it went, so the card names the stick (#546).
        function sayElsewhere(view, win, text) {
            const options = {savedTo: host.rekordboxPath.length > 0 ? host.rekordboxPath : host.enginePath};
            const top = view ? view.currentItem : null;
            if (top && typeof top.sayDone === "function") {
                top.sayDone(text, options);
            } else if (win && typeof win.sayDone === "function") {
                win.sayDone(text, options);
            }
        }

        function dropPendingLeave() {
            internal.pendingLeave = null;
            internal.leaveAfterSave = false;
        }

        function runPendingLeave() {
            var fn = internal.pendingLeave;
            internal.pendingLeave = null;
            internal.leaveAfterSave = false;
            if (fn) {
                fn();
            }
        }
    }

    Component.onCompleted: {
        if (host.libraryId.length > 0 && host.registry) {
            internal.session = host.registry.openSession(host.libraryId, host.stickLabel, host.rekordboxPath,
                                                         host.enginePath);
        }
        // Usually false at this instant now: the measurement behind it
        // runs on a worker thread (see LibraryEditSession::
        // setLibraryPaths for why) and lands a moment later, which is
        // what onBackupMayNotFitChanged below is for. Still checked
        // here because a remembered measurement answers immediately.
        internal.tellOfLowSpace();
    }

    // The measurement landing is what usually raises this dialog. Said
    // once: the property can settle more than once (a re-measure on the
    // same session).
    onBackupMayNotFitChanged: internal.tellOfLowSpace()
    onVisibleChanged: {
        // Hidden while the notice is up. tellOfLowSpace() will not open
        // it over a hidden page, but a page that is still sliding out under
        // a push is visible until the transition ends -- an answer landing
        // in that window opens the dialog, then the page is hidden, and a
        // Popup does not close with its parent. It would sit over the new
        // top page. So it is put away and said when this page is showing.
        if (!host.visible && lowSpaceDialog.visible) {
            lowSpaceDialog.close();
            internal.lowSpaceTold = false;
        }
        internal.tellOfLowSpace();
    }

    // Bytes as the user reads them, for the one place that needs it.
    function humanSize(bytes) {
        if (bytes >= 1073741824) {
            return (bytes / 1073741824).toFixed(1) + " GB";
        }
        return Math.round(bytes / 1048576) + " MB";
    }
    Component.onDestruction: {
        if (internal.session !== null && host.registry) {
            host.registry.closeSession(host.libraryId);
        }
    }

    // Leave the page via leaveFn unless there is something to decide
    // first. While writing (the breadcrumb is disabled then, but the
    // player bar's details button is not) the leave waits for the save:
    // it goes once nothing is left staged. A save that leaves changes
    // staged (cancelled, or failed part way) keeps the page, its summary
    // saying why; one that leaves nothing staged (a failed Undo Last
    // Save, say) still goes, as nothing would be lost.
    function requestLeave(leaveFn) {
        // Text still open in a comment or genre field is staged first, so
        // that the question below knows of it (#538). Refused, the page
        // stays and says why.
        if (!OpenEdits.commitAll()) {
            openEditsRefusedDialog.open();
            return;
        }
        if (host.backgroundSaveRunning) {
            leaveFn();
            return;
        }
        if (host.writing) {
            internal.pendingLeave = leaveFn;
            internal.leaveAfterSave = true;
            return;
        }
        if (host.dirty) {
            internal.pendingLeave = leaveFn;
            unsavedDialog.open();
            return;
        }
        leaveFn();
    }

    // The last save to this stick never finished: the stick was pulled
    // mid-save, or Seabass stopped (#48). Said on every editing page, with
    // the undo that repairs it, because the page that made the save is
    // not necessarily the one open when the stick comes back -- and the
    // half-written stick is exactly when an undo is wanted.
    Rectangle {
        id: interruptedBanner
        objectName: "interruptedSaveBanner"
        visible: !!host.session && host.session.interruptedSave === true && host.session.writing !== true
        anchors.left: parent.left
        anchors.bottom: parent.bottom
        anchors.margins: 24
        width: Math.min(parent.width - 48, Theme.scaled(560))
        height: bannerRow.implicitHeight + 2 * Theme.rowSpacing
        color: Theme.surface
        border.color: Theme.warnIcon
        radius: Theme.cornerRadius
        RowLayout {
            id: bannerRow
            anchors.fill: parent
            anchors.margins: Theme.rowSpacing
            spacing: Theme.rowSpacing
            Label {
                textFormat: Text.PlainText
                objectName: "interruptedSaveText"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                // Also after one that finished, or an undo, where the stick
                // did not take everything (#542).
                text: "The last save may not be complete on this stick. Undo Last Save puts back everything it had "
                    + "written, from the backup it made first."
                    // Only a save this session saw cut off has its changes
                    // still staged; after one found on the stick, what is
                    // staged is the user's own, newer work.
                    + (host.saveFinishesInterruptedFirst
                       ? " The " + host.plural(host.session.pendingCount, "change still staged includes", "changes still staged include")
                         + " that save's; undoing discards them. Carry On puts back what that save had written, "
                         + "checks the stick, and then saves all of them."
                       : (host.dirty ? " Undoing first discards the "
                         + host.plural(host.session.pendingCount, "change", "changes") + " still staged." : "")
                         + " The next save that finishes ends this offer and keeps the stick as it is.")
            }
            // Save after the interrupted one, offered where it is explained:
            // the same question as the Save button asks.
            Button {
                objectName: "carryOnSaveButton"
                visible: host.saveFinishesInterruptedFirst
                text: "Carry On"
                onClicked: {
                    saveConfirmDialog.leaving = false;
                    saveConfirmDialog.open();
                }
            }
            // What is pending after an interrupted save is the rest of that
            // save. The undo needs it gone, and says so on the button rather
            // than dropping it quietly: an undo throws nothing away unasked.
            Button {
                objectName: "undoInterruptedSaveButton"
                text: host.dirty ? "Discard and Undo Last Save" : "Undo Last Save"
                highlighted: true
                onClicked: {
                    if (host.dirty) {
                        host.session.discard();
                    }
                    host.session.undoLastSave();
                }
            }
        }
    }

    // Save, and Cancel beside it, in the page's corner. While the zoomed
    // waveform is open over the page they are in that (#498), in the window's
    // corner and so off its pads: one button and one Ctrl+S, wherever they are.
    Item {
        id: saveCorner
        objectName: "saveCorner"
        readonly property bool raised: OpenWaveform.popup !== null && host.visible
            && OpenWaveform.popup.parent === host.Overlay.overlay
        readonly property real pageX: {
            // Read again when the window or the page changes its width.
            const widths = saveCorner.raised ? [host.width, OpenWaveform.popup.savePlace.width] : [];
            return widths.length > 0 ? host.mapToItem(null, 0, 0).x : 0;
        }
        // Where it is now; null for a moment as the page goes.
        readonly property Item place: saveCorner.raised ? OpenWaveform.savePlace : host
        readonly property size room: {
            const place = saveCorner.place;
            return place ? Qt.size(saveCorner.raised ? host.width : place.width, place.height) : Qt.size(0, 0);
        }
        parent: saveCorner.place
        x: saveCorner.pageX
        width: saveCorner.room.width
        height: saveCorner.room.height
        enabled: !saveCorner.raised || host.enabled

        // Save takes no click while it is held or while it saves, and both
        // buttons are gone after the first click of two on Cancel. Over the
        // waveform that would be a click beside it, which closes it.
        MouseArea {
            objectName: "saveCornerGuard"
            anchors.fill: saveOverlayButton
            anchors.leftMargin: -(cancelOverlayButton.width + Theme.rowSpacing)
            visible: saveCorner.raised && (saveOverlayButton.visible || guardStays.running)
        }
        Timer {
            id: guardStays
            interval: Qt.styleHints.mouseDoubleClickInterval
        }

        SaveOverlayButton {
            id: saveOverlayButton
            objectName: "saveOverlay"
            session: host.session
            label: host.shownSaveLabel
            savesInBackground: host.savesInBackground
            backgroundTag: host.backgroundTag
            part: host.feature
            blockedText: host.saveBlockedText
            blockedToolTip: host.saveBlockedToolTip
            held: host.saveHeld
            lockedText: host.saveLockedText
            lockedLabel: host.saveLockedKind.startsWith("backup") ? "Waits for the backup"
                : host.saveLockedKind === "clone" ? "Waits for the copy" : "Waits for the restore"
            asksFirst: host.asksBeforeSave
            onBlockedClicked: host.saveBlockedClicked()
            onSaveAsked: {
                saveConfirmDialog.leaving = false;
                saveConfirmDialog.open();
            }
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.margins: 24
        }

        // Beside Save, the way back out of edit mode without leaving the page:
        // the staged changes thrown away. One change goes at once, as one
        // click staged it; several are asked about first. Only while this
        // page owns what is staged (another page's work is not this page's to
        // throw away) and nothing is being written. Nothing is said after it:
        // the toast and the summary are for saves.
        IconToolButton {
            id: cancelOverlayButton
            objectName: "cancelOverlayButton"
            visible: saveOverlayButton.visible && host.ownsStagedChanges && !host.writing
            anchors.right: saveOverlayButton.left
            anchors.rightMargin: Theme.rowSpacing
            anchors.verticalCenter: saveOverlayButton.verticalCenter
            implicitWidth: Theme.iconSizeNormal
            implicitHeight: Theme.iconSizeNormal
            text: "Cancel"
            iconName: "edit-undo"
            ToolTip.visible: hovered
            ToolTip.delay: 400
            ToolTip.text: "Discard the staged changes"
            // Round, on the page's own ground: the Save button beside it is the
            // prominent one.
            background: Rectangle {
                radius: height / 2
                color: cancelOverlayButton.down ? Theme.rowPressed
                    : cancelOverlayButton.hovered ? Theme.rowHover : Theme.surface
                border.color: Theme.border
                border.width: 1
            }
            onClicked: {
                // A name being typed is one of the changes.
                if (OpenWaveform.finishTyping()) {
                    guardStays.restart();
                    host.requestDiscard();
                }
            }
        }
    }

    // The Cancel button's click: one staged change is discarded at once,
    // several only once the dialog is answered.
    function requestDiscard() {
        host.discardThen(null);
    }
    // `after` runs once they are discarded, not when the user keeps them.
    function discardThen(after) {
        if (!host.ownsStagedChanges || host.writing) {
            return;
        }
        internal.afterDiscard = after;
        if (host.ownPendingCount > 1) {
            discardDialog.open();
            return;
        }
        host.discardOwn();
        internal.runAfterDiscard();
    }
    // This page's part of what is staged, the other page's staying (#471).
    // False when the session could not discard it: a save is writing it.
    function discardOwn() {
        if (host.feature.length > 0 && typeof host.session.discardPart === "function") {
            return host.session.discardPart(host.feature) !== false;
        }
        host.session.discard();
        return true;
    }
    // This page's part saved, as its Save button saves it.
    function saveOwn() {
        host.session.save(host.feature);
    }

    MessageDialog {
        id: discardDialog
        objectName: "discardDialog"
        readonly property int count: host.ownPendingCount
        severity: SeabassDialog.Warning
        destructive: true
        title: "Discard changes"
        headline: "Discard " + discardDialog.count + " staged changes?"
        // What they are, as the Save button's tooltip lists them: the
        // first three, then how many more.
        detailText: {
            if (!host.session || discardDialog.count === 0) {
                return "";
            }
            const shown = 3;
            // This page's part only, as its Discard discards (#471).
            const descriptions = host.feature.length > 0 && typeof host.session.pendingDescriptionsOf === "function"
                ? (host.session.pendingDescriptions, host.session.pendingDescriptionsOf(host.feature))
                : host.session.pendingDescriptions;
            const lines = descriptions.slice(0, shown).map(line => "- " + line);
            if (discardDialog.count > shown) {
                lines.push("- and " + (discardDialog.count - shown) + " more");
            }
            return lines.join("\n") + "\n\nNothing has been written to the stick.";
        }
        acceptText: "Discard"
        acceptObjectName: "confirmDiscardButton"
        rejectText: "Keep editing"
        rejectObjectName: "keepEditingButton"
        onAccepted: {
            if (host.session && host.ownsStagedChanges && !host.writing) {
                host.discardOwn();
                internal.runAfterDiscard();
            }
        }
        onRejected: internal.afterDiscard = null
    }

    UnsavedChangesDialog {
        id: unsavedDialog
        objectName: "unsavedDialog"
        pendingCount: host.ownPendingCount
        saveHeld: host.saveHeld
        // The wait can end with nothing staged: a question is open again.
        saveOffered: host.dirty || host.saveHeld || host.writing
        onSaveRequested: {
            if (host.saveHeld) {
                return;
            }
            internal.leaveAfterSave = true;
            if (host.asksBeforeSave) {
                saveConfirmDialog.leaving = true;
                saveConfirmDialog.open();
                return;
            }
            host.saveOwn();
        }
        onDiscardRequested: {
            // Refused while a save writes this page's part: the page stays,
            // its changes neither gone nor said to be (#471).
            if (host.discardOwn()) {
                internal.runPendingLeave();
            } else {
                internal.dropPendingLeave();
            }
        }
    }

    MessageDialog {
        id: openEditsRefusedDialog
        objectName: "openEditsRefusedDialog"
        severity: SeabassDialog.Warning
        title: "Text not kept"
        headline: OpenEdits.refusal
        showReject: false
        acceptText: "OK"
    }
    // Undo Last Save after a cut-off run, over files it cannot match
    // (#413). No writes nothing, and the offer stays.
    MessageDialog {
        id: undoQuestionDialog
        objectName: "undoQuestionDialog"
        severity: SeabassDialog.Warning
        destructive: true
        // The stick in the title: the question names no stick (#413).
        title: host.session && host.session.stickLabel ? "Undo Last Save on USB Stick " + host.session.stickLabel : "Undo Last Save"
        acceptText: "Put back"
        acceptObjectName: "undoOverAskedButton"
        rejectText: "Leave as it is"
        rejectObjectName: "undoQuestionDeclineButton"
        onAccepted: {
            if (host.session && !host.writing) {
                host.session.undoLastSaveOverAsked();
            }
        }
        onRejected: {
            if (host.session) {
                host.session.declineUndoQuestion();
            }
        }
    }

    // What the page's Save removes for good, asked before it writes
    // (saveConfirmText). Declined, nothing is written and the changes stay
    // staged; a leave that waited for the save stays where it is.
    MessageDialog {
        id: saveConfirmDialog
        objectName: "saveConfirmDialog"
        property bool leaving: false
        severity: SeabassDialog.Warning
        destructive: true
        title: host.saveConfirmTitle
        headline: host.saveFinishesInterruptedFirst
            ? host.interruptedFirstText + (host.saveConfirmText.length > 0 ? " " + host.saveConfirmText : "")
            : host.saveConfirmText
        detailText: host.saveConfirmDetail
        acceptText: host.saveConfirmAccept
        acceptObjectName: "confirmSaveButton"
        rejectText: "Keep editing"
        rejectObjectName: "keepEditingBeforeSaveButton"
        // Every way it opens: saveConfirmDetail may say what this finds.
        onAboutToShow: {
            if (host.session && typeof host.session.lookAtRoomForUndoCopy === "function") {
                host.session.lookAtRoomForUndoCopy();
            }
        }
        onAccepted: {
            if (!host.session || host.writing) {
                return;
            }
            // The yes to putting back the cut-off save, used up by the
            // save that follows (and by no other).
            if (host.saveFinishesInterruptedFirst) {
                host.session.confirmCarryOn();
            }
            if (saveConfirmDialog.leaving) {
                host.saveOwn();
            } else {
                saveOverlayButton.saveNow();
            }
        }
        onRejected: {
            if (saveConfirmDialog.leaving) {
                internal.dropPendingLeave();
            }
        }
    }

    WriteProgressDialog {
        objectName: "writeProgressDialog"
        session: host.session
    }

    OperationSummaryDialog {
        id: summaryDialog
        objectName: "summaryDialog"
        onAccepted: internal.afterSummary()
    }

    LockedLibraryDialog {
        id: lockedDialog
        objectName: "lockedDialog"
        onRemoveLockRequested: host.registry.removeLock(host.libraryId)
    }

    // Said at page open rather than at save time, while nothing is staged and
    // Free Up Space can still be used. It stops nothing.
    MessageDialog {
        id: lowSpaceDialog
        objectName: "lowSpaceDialog"
        // Free Up Space takes its ticks beside changes staged here (#471).
        readonly property bool offersFreeUp: host.canOpenFreeUpSpace && !host.writing
        severity: SeabassDialog.Info
        title: "Little room on " + host.stickInWords
        headline: "Large changes may not fit on " + host.stickInWords + "."
        detailText: "Before it saves, Seabass writes a backup to the stick, so that Undo works wherever the stick is. "
            + "If you change every track, that can take up to " + host.humanSize(host.backupBytesWorstCase) + ". There is "
            + host.humanSize(host.stickBytesFree) + " free.\n\n"
            + "You can edit as usual, and most changes need far less. If a save does not fit, Seabass says so before "
            + "it changes anything, and your changes stay staged."
            + (lowSpaceDialog.offersFreeUp ? " Free Up Space shows what can go from the stick to make room." : "")
        acceptText: "Continue"
        alternateText: lowSpaceDialog.offersFreeUp ? "Free up space" : ""
        alternateObjectName: "lowSpaceFreeUpButton"
        showReject: false
        onAlternateRequested: host.openFreeUpSpace()
    }

    // A save that was refused before it wrote anything, as it does not fit.
    // Free Up Space takes its ticks beside the changes staged here and saves
    // them as a part of their own (#471): the way there keeps these.
    MessageDialog {
        id: noRoomDialog
        objectName: "noRoomDialog"
        // The save's own words, with the room it needs and the room there is.
        property string why: ""
        readonly property int count: host.ownPendingCount
        readonly property bool offersFreeUp: host.canOpenFreeUpSpace && host.ownsStagedChanges
        severity: SeabassDialog.Warning
        closePolicy: Popup.NoAutoClose
        title: "Not enough room on " + host.stickInWords
        headline: noRoomDialog.count === 0 ? "Nothing was saved."
            : noRoomDialog.count === 1 ? "Your change is not saved yet. It is still staged."
            : "Your " + noRoomDialog.count + " changes are not saved yet. They are still staged."
        detailText: noRoomDialog.why
            + (noRoomDialog.offersFreeUp
               ? "\n\nFree Up Space shows what can go from the stick and saves that on its own. "
                 + (noRoomDialog.count === 1 ? "Your change will stay staged here"
                                             : "Your " + noRoomDialog.count + " changes will stay staged here")
                 + ": once there is room, save again."
               : "")
        acceptText: "Keep editing"
        acceptObjectName: "noRoomKeepButton"
        alternateText: noRoomDialog.offersFreeUp ? "Free up space" : ""
        alternateObjectName: "noRoomFreeUpButton"
        showReject: false
        onAccepted: internal.afterSummary()
        onAlternateRequested: {
            internal.dropPendingLeave();
            host.openFreeUpSpace();
        }
    }

    // A second page tried to stage into a library another page is already
    // editing. Not a lock dialog: the other page is in this same window,
    // and the way out is to finish or discard there.
    MessageDialog {
        id: otherPageDialog
        objectName: "otherPageDialog"
        property string ownerName: ""
        severity: SeabassDialog.Warning
        closePolicy: Popup.NoAutoClose
        title: "Another page is editing this library"
        headline: "You have unsaved changes on " + otherPageDialog.ownerName + " for this stick. Save or "
            + "discard them there before editing the same library from here."
        detailText: "Nothing was changed."
        showReject: false
        acceptText: "Understood"
        acceptObjectName: "understoodButton"
    }

    // An edit asked for while a save writes: the session writes one
    // change at a time and took nothing. Said, not dropped.
    MessageDialog {
        id: writingRefusedDialog
        objectName: "writingRefusedDialog"
        severity: SeabassDialog.Warning
        title: "Not changed"
        headline: ""
        showReject: false
        acceptText: "Understood"
    }

    Connections {
        target: host.session
        ignoreUnknownSignals: true
        function onAboutToSave() { OpenWaveform.finishTyping(); }
        function onWriteRefused(message) {
            if (internal.anotherPageSaysIt()) {
                return;
            }
            writingRefusedDialog.headline = message;
            writingRefusedDialog.open();
        }
        function onSaveFinished(summary) {
            // A background save the window reports itself (Main.qml): the
            // page may be gone by then, so it is the window's, always.
            if (summary.backgroundTag && summary.backgroundTag.length > 0) {
                internal.dropPendingLeave();
                return;
            }
            // On quit the window shows its own summary (see Main.qml).
            if (host.registry && host.registry.quitAfterSave === true) {
                internal.dropPendingLeave();
                return;
            }
            if (internal.anotherPageSaysIt()) {
                // A page was pushed over this one meanwhile (a background
                // save does not block that): the leave asked for is stale,
                // and must not walk the stack on a later save.
                internal.dropPendingLeave();
                return;
            }
            // Undo Last Save after a cut-off run found files it cannot
            // match with anything Seabass wrote (#413): it asks, and puts
            // them back only after a yes.
            if (summary.undoQuestion && summary.undoQuestion.length > 0) {
                internal.dropPendingLeave();
                undoQuestionDialog.headline = summary.undoQuestion;
                undoQuestionDialog.open();
                return;
            }
            if (host.landsQuietly(summary)) {
                // Taken before the leave: afterwards the page is off the stack.
                const leaving = internal.leaveAfterSave && host.session && host.session.dirty !== true;
                const view = internal.stackViewOf(host);
                const win = host.Window.window;
                internal.afterSummary();
                if (leaving && (summary.written > 0 || summary.alreadyDone > 0 || summary.reordered > 0)) {
                    internal.sayElsewhere(view, win, SaveSummary.wholeSaveText(summary));
                }
                return;
            }
            if (summary.noRoom === true) {
                noRoomDialog.why = summary.error || "";
                noRoomDialog.open();
                return;
            }
            summaryDialog.show(summary);
        }
        function onLockRefused(holder) {
            lockedDialog.openFor(host.libraryId, holder);
        }
        function onEditorConflict(owner, attempted) {
            otherPageDialog.ownerName = host.pageNameFor(owner);
            otherPageDialog.open();
        }
    }

    // PendingChange::owner() values, as the user knows the pages.
    function pageNameFor(owner) {
        switch (owner) {
        case "settings": return "Device Profile";
        case "sync": return "Sync Cue Points";
        case "rekordbox-export-sync": return qsTr("Sync after %1 Export").arg(FormatLabels.rekordbox);
        case "beat-grids": return "Beat Grids & Waveforms";
        case "library-health": return "Library Health";
        case "cleanup": return "Clean Up Duplicates";
        case "dup": return "Cues on Duplicate Copies";
        case "localcue": return "Local Cue Backup";
        case "addcue": return "Browse Library";
        case "align-cues": return "Align Cue Points";
        case "cue-origins": return "Cue Points Seabass Moved";
        case "free-up-space": return "Free Up Space";
        default: return "another page";
        }
    }
}
