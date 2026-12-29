// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Effects
import QtQuick.Layouts
import SeabassGui
import "common/StackLeave.js" as StackLeave
import "common/SaveSummary.js" as SaveSummary
import "common/HomeModel.js" as HomeModel

ApplicationWindow {
    id: window
    width: 1100
    height: 720
    // The pages' controls fit from here on (#616); 640 is less than half of a
    // 1366 px screen. Never wider than the screen.
    minimumWidth: Math.min(Theme.scaled(640), Screen.width, Screen.desktopAvailableWidth)
    visible: true
    title: "Seabass"

    // "seabass" palette (see the app icon/watermark's source artifact):
    // Current is the accent, Abyss is the app-bar primary, both fixed
    // brand colors, deliberately not theme-dependent (see Theme.qml).
    Material.theme: appSettingsCtrl.useSystemTheme ? Material.System : Material.Dark
    Material.accent: Theme.accent
    Material.primary: Theme.primary
    color: Theme.background

    MediaController {
        id: mediaCtrl
    }

    PlaybackController {
        id: playbackCtrl
        // The app's one player is the one the desktop's media keys reach.
        desktopMediaControls: true
        // Nothing moves through the queue, and no waveform is read, from a
        // library while it is being written; a write on one stick leaves
        // the others alone (a restore, #342).
        writePlaces: EditSessionRegistry.writePlaces
        // A track from a stick a restore begins on stops, saying why (#342).
        readRefusedPlaces: EditSessionRegistry.readRefusedPlaces
        onStoppedByRestore: (place) => window.sayDone("The track stopped. "
                                                      + EditSessionRegistry.readRefusal(place, "play"),
                                                      {kind: "warning"})
        onLoadRefusedByRestore: (place) => window.sayDone("Not played. "
                                                          + EditSessionRegistry.readRefusal(place, "play"),
                                                          {kind: "warning"})
    }
    // The hot cue pads of the zoomed waveform (#102). One for the app: Browse
    // Library says which stick's cues can be set, and the player bar's popup
    // sets them while that page is in front.
    CuePadController {
        id: cuePadCtrl
        player: playbackCtrl
    }
    // A stick plugged in or taken out: what the player kept about tracks
    // under a mount path may now be about another stick's.
    Connections {
        target: mediaCtrl.sticks
        function onRowsInserted() { playbackCtrl.forgetAnalyses(); }
        function onRowsRemoved() { playbackCtrl.forgetAnalyses(); }
        function onModelReset() { playbackCtrl.forgetAnalyses(); }
    }

    // Space toggles play/pause for whatever's loaded in the player bar --
    // disabled while a text-entry control has focus (any search field,
    // etc.), since typing a literal space character there has to win.
    // Checked via cursorPosition rather than a type name: TextField/
    // TextArea (and a ComboBox's own editable TextInput) all expose it,
    // and nothing else focusable in this app does, so this is a reliable
    // "is this a text-entry control" test without needing to enumerate
    // every control type that might gain focus.
    // The keyboard's media keys, for when they arrive as keys: on Windows
    // and macOS, and on a Linux desktop that does not take them for
    // itself. Plasma and GNOME do take them, and hand them to the player
    // over MPRIS instead -- see playbackCtrl.desktopMediaControls.
    Shortcut { sequences: ["Media Play", "Toggle Media Play/Pause"]; context: Qt.ApplicationShortcut; onActivated: playbackCtrl.togglePlay() }
    Shortcut { sequence: "Media Pause"; context: Qt.ApplicationShortcut; onActivated: playbackCtrl.pause() }
    Shortcut { sequence: "Media Stop"; context: Qt.ApplicationShortcut; onActivated: playbackCtrl.stop() }
    Shortcut { sequence: "Media Next"; context: Qt.ApplicationShortcut; onActivated: playbackCtrl.next() }
    Shortcut { sequence: "Media Previous"; context: Qt.ApplicationShortcut; onActivated: playbackCtrl.previous() }

    // Space, with the same text-field rule as the hot cue keys below;
    // it works over a dialog too, see common/PlayPauseShortcut.qml.
    PlayPauseShortcut {
        playbackController: playbackCtrl
        active: !(window.activeFocusItem && window.activeFocusItem.hasOwnProperty("cursorPosition"))
    }

    // 1 to 8 jump to that hot cue of the playing track, with the same
    // text-field rule as Space: see common/HotCueShortcuts.qml.
    HotCueShortcuts {
        playbackController: playbackCtrl
        active: !(window.activeFocusItem && window.activeFocusItem.hasOwnProperty("cursorPosition"))
    }

    AppSettingsController {
        id: appSettingsCtrl
    }

    // The only thing in Seabass that talks to the network, and it stays
    // quiet until somebody turns it on: see gui/update_checker.hpp.
    UpdateChecker {
        id: updateCtrl
    }

    // One process guard for the whole app: polls for rekordbox / Engine DJ
    // only while a library is in edit or write mode (see
    // dj_software_guard_controller.hpp) and raises the modal below.
    DjSoftwareGuardController {
        id: djGuardCtrl
    }

    DjSoftwareRunningDialog {
        guard: djGuardCtrl
    }

    // An eject a program refused: which one to close (MediaController).
    EjectHeldDialog {
        objectName: "ejectHeldDialog"
        mediaController: mediaCtrl
        openPagePaths: () => {
            const paths = [];
            for (let i = 0; i < stackView.depth; ++i) {
                paths.push(...window.pageStickPaths(stackView.get(i, StackView.DontLoad)));
            }
            return paths;
        }
    }

    // ---- Edit mode, window-level pieces (see docs/edit-mode-and-cancel.md) ----

    // Quitting with staged changes: save them or throw them away first.
    // While a save runs the window never closes. A save that fails, is
    // refused or cancelled keeps the window open with its changes staged
    // (decideQuitSaves): only Discard Changes throws changes away.
    property bool quitting: false
    onClosing: (close) => {
        if (window.quitting) {
            return;
        }
        // Save on quit's results are still being read: they are shown to
        // the end, and then the window closes by itself.
        if (window.quitAfterSummaries) {
            close.accepted = false;
            return;
        }
        // A full stick backup or a restore goes on without its page
        // (#342), and so does a long save in the background (Sync, Sync
        // after rekordbox export, beat grids, #371): asked whether to close
        // when it is done, stop it, or keep working. Before the writes
        // below, where a restore and those saves count.
        if (StickJobs.running || stickJobCloseGuard.savesRunning) {
            close.accepted = false;
            stickJobCloseGuard.ask();
            return;
        }
        // A save that only waits for another program, to put the stick
        // back, may be left: Undo Last Save is offered next time (#271).
        if (EditSessionRegistry.anyWriting && EditSessionRegistry.onlyWaitingToPutBack()) {
            return;
        }
        if (EditSessionRegistry.anyWriting) {
            close.accepted = false;
            // Matching listening to a stick asks whether to stop. Tracks
            // copied in the background (an import's Save, which leaves the
            // window free) say why the window stays open: nothing else on
            // screen does. Every other write has its modal dialog up.
            if (!listenCloseGuard.askIfListening()) {
                const copying = EditSessionRegistry.passiveWriteCloseText();
                if (copying.length > 0) {
                    copyCloseDialog.headline = copying;
                    copyCloseDialog.title = copying.indexOf("duplicates") >= 0 ? "Still cleaning up" : "Still copying";
                    copyCloseDialog.open();
                }
            }
            return;
        }
        // A hot cue's name still being typed is a change not saved too.
        // Refused, it is still there with the reason.
        // Text typed in a comment or genre field, which a click on the
        // close button leaves open, is staged first (#538). Refused, it is
        // still in its field, with the reason.
        if (!OpenEdits.commitAll()) {
            close.accepted = false;
            openEditsRefusedDialog.open();
            return;
        }
        if (EditSessionRegistry.anyDirty) {
            close.accepted = false;
            quitDialog.open();
            return;
        }
        // Imports waiting their turn in a queue are dropped by a close:
        // asked first, as unsaved changes are.
        if (queueCloseGuard.askIfQueued()) {
            close.accepted = false;
            return;
        }
        // The close goes through (Close anyway among them): nothing new
        // starts on the way out.
        EditSessionRegistry.quitting = true;
    }
    function queuedImportsText() {
        return queueCloseGuard.textFor(EditSessionRegistry.queuedImports);
    }

    // What a page did, or did not do, said on the window's one card in its
    // lower right corner (#546, common/ToastHost.qml): every page says it
    // here (WindowToast.say), so a save that landed as its page was left
    // still confirms. options: {kind, title, line, savedTo} (ToastHost.say).
    function sayDone(text, options) {
        toastHost.say(text, options);
    }
    // The stick a library path is on, named only where that is certain: one
    // mounted stick holds it, and not a folder or a stick backup being
    // browsed (the nearest of those that holds the path decides).
    function stickNameFor(path) {
        const sticks = mediaCtrl.sticks;
        const wanted = String(path || "").replace(/\\/g, "/");
        if (wanted.length === 0 || !sticks || typeof sticks.get !== "function") {
            return "";
        }
        let best = null;
        let tie = false;
        for (let i = 0; i < sticks.count; ++i) {
            const row = sticks.get(i);
            const mount = String(row.mountPoint || "").replace(/\\/g, "/").replace(/\/+$/, "");
            if (mount.length === 0 || row.mounted !== true || (wanted !== mount && !wanted.startsWith(mount + "/"))) { // path-ok: a file path, matched to the stick that holds it
                continue;
            }
            if (best === null || mount.length > best.mount.length) {
                best = {mount: mount, row: row};
                tie = false;
            } else if (mount.length === best.mount.length) {
                tie = true;
            }
        }
        if (best === null || tie || best.row.isFolder === true || best.row.isBrowsedBackup === true) {
            return "";
        }
        return String(best.row.label || "");
    }
    // Free Up Space for a stick, over the page that asks for it
    // (EditSessionHost, when a save may not or does not fit).
    function openFreeUpSpace(stickLabel, rekordboxPath, enginePath) {
        stackView.push(pendingDeletionsPageComponent, {
            stickLabel: stickLabel,
            rekordboxPath: rekordboxPath,
            enginePath: enginePath,
        });
    }

    // The player bar's details button: Browse's details pane on the track
    // that is loaded, going back to the Browse page that has it when
    // another page is over it, but only when that page can show it.
    function showPlayingTrackDetails() {
        const page = stackView.find(item => item && typeof item.canShowPlayingTrackDetails === "function");
        if (!page || !page.canShowPlayingTrackDetails()) {
            window.sayDone(page ? page.whyNoPlayingTrackDetails()
                                : qsTr("Open the library this track is from in Browse to see its details."),
                           {kind: "warning"});
            return;
        }
        // Every page over it may hold changes that wait for Save, or be
        // writing: each asks, or waits for its save, in turn as its own
        // Back does. A leave that comes late (after a save) may find
        // another track loaded by then, which Browse cannot show: said
        // as above, not left at nothing.
        StackLeave.leaveDownTo(stackView, page, () => {
            if (!page.showPlayingTrackDetails()) {
                window.sayDone(page.whyNoPlayingTrackDetails(), {kind: "warning"});
            }
        });
    }

    // Save on quit: how each session's save ended, by library id, while
    // the saves the quit question started run. The window closes only when
    // every one of them saved and nothing is left unsaved, after showing
    // each result with something to read; otherwise it stays open and says
    // which stick was not saved, why, and what next. Nothing is discarded
    // unless Discard Changes is chosen.
    property var quitResults: ({})
    // Set while saveAll() starts the saves: a save refused at once ends
    // before the others have begun, and is no reason to decide yet.
    property bool quitSavesStarting: false
    // Results still to show, one after the other, and whether the window
    // closes once they are shown.
    property var quitSummaryQueue: []
    property bool quitAfterSummaries: false
    // A message or result of Save on quit is up: its end (OK, Escape, a
    // clean result said as a toast) shows the next, once.
    property bool quitResultUp: false
    // Said once, after the last result, when Cancel on Save on quit came
    // too late: one line for all sticks, as a toast replaces the one before.
    property string quitStaysOpenLine: ""
    function quitResultEnded() {
        if (!window.quitResultUp) {
            return;
        }
        window.quitResultUp = false;
        Qt.callLater(window.showNextQuitSummary);
    }
    // Decided once the event that ended a save is over: a page's own
    // handler of that end still sees Save on quit (and leaves the result
    // to the window), a session that discards after its end has done so,
    // and a save started meanwhile is waited for.
    function quitSavesEnded() {
        Qt.callLater(window.decideQuitSaves);
    }
    function quitStickName(label, capital) {
        return label.length > 0 ? "USB Stick " + label : (capital ? "The stick" : "the stick");
    }
    // A long background save that ended during Save on quit and is told
    // in its message: not told a second time by the bar's line behind it.
    function dropBarLineOf(libraryId) {
        for (const line of EditSessionRegistry.backgroundResults) {
            if (line.libraryId === libraryId) {
                EditSessionRegistry.dismissBackgroundResult(line.id);
            }
        }
    }
    function decideQuitSaves() {
        // Save All starts its saves one after the other (#371): between
        // two of them nothing writes, and that is no end.
        if (!EditSessionRegistry.quitAfterSave || window.quitSavesStarting || EditSessionRegistry.anyWriting
                || EditSessionRegistry.anySaveOwed || EditSessionRegistry.savingAll) {
            return;
        }
        const results = window.quitResults;
        window.quitResults = ({});
        window.quitStaysOpenLine = "";
        const unsaved = EditSessionRegistry.dirtySessions();
        const unsavedIds = unsaved.map(one => one.libraryId);
        let last = null;
        let cancelled = false;
        const discarded = [];
        // Sticks whose one page's part was discarded while the save waited
        // (#471): the other page's changes are still staged.
        const partDiscarded = [];
        const toRead = [];
        for (const id in results) {
            const summary = results[id];
            last = summary;
            const session = EditSessionRegistry.sessionFor(id);
            const label = session ? session.stickLabel : "";
            if (summary.discarded === true) {
                discarded.push(label);
                continue;
            }
            if (summary.discardedPart === true) {
                partDiscarded.push(id);
                continue;
            }
            // Whoever pressed Cancel wants to stay, also when it came too
            // late to stop anything.
            const cancelAsked = summary.cancelled === true || summary.cancelRequested === true;
            cancelled = cancelled || (cancelAsked && summary.stoppedToClose !== true);
            // What a stick's save has to say, named: skipped changes leave
            // the pending list, so only their summary tells of them. A
            // stick not saved has its line; its result follows only for
            // what that line does not say (changes it skipped, a warning).
            const notSaved = unsavedIds.indexOf(id) >= 0;
            if ((cancelAsked || !quitSummaryDialog.isClean(summary))
                    && (!notSaved || (summary.skipped ?? 0) > 0 || (summary.warning ?? "").length > 0)) {
                const named = Object.assign({}, summary);
                named.headline = window.quitStickName(label, true) + ": "
                    + ((summary.headline ?? "").length > 0 ? summary.headline : SaveSummary.wholeSaveText(summary));
                toRead.push(named);
                window.dropBarLineOf(id);
            }
            if (notSaved) {
                window.dropBarLineOf(id);
            }
        }
        if (unsaved.length === 0 && !cancelled && discarded.length === 0) {
            // Decided: only the results are left to read. Nothing decides
            // again meanwhile; what is staged or written by then is asked
            // about by the window's own close after the last one.
            EditSessionRegistry.quitAfterSave = false;
            // Holds back new work meanwhile (an import's queue), as a
            // window on its way out does; cleared if the window stays.
            EditSessionRegistry.quitting = true;
            window.quitAfterSummaries = true;
            if (toRead.length === 0 && last !== null) {
                toRead.push(last);  // said as a toast when clean
            }
            window.quitSummaryQueue = toRead;
            window.showNextQuitSummary();
            return;
        }
        // Stays open: a later save of a page must not close it.
        EditSessionRegistry.quitAfterSave = false;
        window.quitAfterSummaries = false;
        window.quitSummaryQueue = toRead;
        if (unsaved.length === 0 && discarded.length === 0) {
            // Cancelled, and nothing left to save: the window stays. A
            // Cancel that came too late stopped nothing: only results with
            // something to read are shown, then the one line.
            const all = Object.values(results);
            if (all.every(s => s.cancelled !== true)) {
                window.quitSummaryQueue = toRead.filter(s => !quitSummaryDialog.isClean(s));
                window.quitStaysOpenLine = all.every(s => (s.skipped ?? 0) === 0 && (s.error ?? "").length === 0)
                    ? "Everything was already saved when you pressed Cancel. Seabass stays open."
                    : "Seabass stays open.";
            }
            window.showNextQuitSummary();
            return;
        }
        const lines = [];
        // The sticks a Save can be tried again for: not one whose reason
        // says to discard.
        const retry = [];
        let saysStaged = false;
        for (const one of unsaved) {
            const summary = results[one.libraryId];
            let why = "it was not saved";
            const partGone = partDiscarded.indexOf(one.libraryId) >= 0;
            if (partGone) {
                why = "some of its changes were discarded, as you chose while the save waited for the stick. "
                    + "The rest are still staged.";
            } else if (summary !== undefined && (summary.error ?? "").length > 0) {
                why = summary.error.trim();
            } else if (summary !== undefined && summary.cancelled === true) {
                why = "the save was cancelled";
            } else if ((one.owedSaveDropped ?? "").length > 0) {
                why = "it was not saved: " + one.owedSaveDropped;
            }
            if (partGone || !/\bdiscard/i.test(why)) {
                retry.push(window.quitStickName(one.stickLabel, false));
            }
            saysStaged = saysStaged || /still staged/i.test(why);
            lines.push(window.quitStickName(one.stickLabel, true) + ": " + why + (/[.!?]$/.test(why) ? "" : "."));
        }
        for (const label of discarded) {
            lines.push(window.quitStickName(label, true) + ": its changes were discarded, as you chose while the save "
                       + "waited for the stick. Nothing of them was saved.");
        }
        const named = unsaved.length === 1 ? window.quitStickName(unsaved[0].stickLabel, false)
                                           : unsaved.length + " sticks";
        let next;
        if (unsaved.length === 0) {
            quitNotSavedDialog.headline = "Seabass is still open: the changes to "
                + (discarded.length === 1 ? window.quitStickName(discarded[0], false) : discarded.length + " sticks")
                + " were discarded.";
            next = "To close Seabass, close the window again.";
        } else {
            quitNotSavedDialog.headline = "Seabass is still open: the changes to " + named + " were not saved.";
            next = (saysStaged ? "" : (unsaved.length === 1 ? "They are still staged. " : "They are all still staged. "))
                + (retry.length === 0 ? ""
                   : retry.length === unsaved.length ? "To try again, close the window and choose Save. "
                   : "To try again for " + retry.join(" and ") + ", close the window and choose Save. ")
                + "To close Seabass without them, close the window and choose Discard Changes.";
        }
        quitNotSavedDialog.detailText = lines.join("\n") + "\n\n" + next;
        window.quitResultUp = true;
        quitNotSavedDialog.open();
    }
    // The next result to show, or, once all are shown, the close that
    // Save on quit was for. Through the window's own close: anything
    // staged since is asked about, nothing is thrown away here.
    function showNextQuitSummary() {
        if (window.quitSummaryQueue.length > 0) {
            const next = window.quitSummaryQueue[0];
            window.quitSummaryQueue = window.quitSummaryQueue.slice(1);
            window.quitResultUp = true;
            quitSummaryDialog.show(next);
            return;
        }
        if (window.quitStaysOpenLine.length > 0) {
            // Nothing was lost and nothing is asked of anyone: a notice.
            window.sayDone(window.quitStaysOpenLine, {kind: "info"});
            window.quitStaysOpenLine = "";
        }
        if (window.quitAfterSummaries) {
            window.quitAfterSummaries = false;
            // Changes staged, a save or another write started, while the
            // results were read: the close asks, or waits, as any close,
            // and new work may start again if the window stays.
            if (EditSessionRegistry.anyDirty || EditSessionRegistry.anyWriting || EditSessionRegistry.anySaveOwed) {
                EditSessionRegistry.quitting = false;
                window.close();
            } else {
                window.quitNow();
            }
        }
    }

    function quitNow() {
        // Before anything posted meanwhile runs: nothing new starts.
        EditSessionRegistry.quitting = true;
        window.quitting = true;
        window.close();
    }

    // Full Stick Backup and Restore a Stick Backup with their controller
    // from StickJobs, which keeps a running job when the page is left and
    // hands the same one to the page opened on it again (#342). A test
    // opens them the same way.
    function openStickBackup(props) {
        props.controller = StickJobs.openBackup(props.rekordboxPath || "", props.enginePath || "");
        return stackView.push(stickBackupPageComponent, props);
    }
    function openRestoreStickBackup(props) {
        props.controller = StickJobs.openRestore(appSettingsCtrl.stickBackupDirectory);
        return stackView.push(restoreStickBackupPageComponent, props);
    }
    // A job's page from the bar at the foot of the window: the backup's
    // with its live controller (StickJobs hands the same one to the page
    // opened on its stick), or the restore page, which gets the running
    // restore. Opening it never starts anything.
    function openStickJobPage(job) {
        if (job.kind === "backup") {
            return window.openStickBackup({stickLabel: job.controller.stickLabel, rekordboxPath: job.rekordboxPath,
                                           enginePath: job.enginePath});
        }
        // A restore that has ended: the page starts afresh, so its line
        // leaves the bar.
        if (job.controller.restoring !== true) {
            job.dismiss();
        }
        return window.openRestoreStickBackup({});
    }
    // A restore rewrites the stick's whole library. The controller
    // invalidates the catalog cache, but that only stops the stale answer
    // being handed out again: Home reads on detect(), so without this it
    // went on showing the track counts the stick had before the restore.
    Connections {
        target: StickJobs
        function onStickContentsChanged() { mediaCtrl.detect(); }
    }

    // The page components the Sync pages' signals push, reachable from
    // outside the window (ids are not): a test drives the same pushes the
    // pages' links make.
    readonly property Component syncPageComp: syncPageComponent
    readonly property Component rekordboxExportSyncPageComp: rekordboxExportSyncPageComponent

    UnsavedChangesDialog {
        id: quitDialog
        objectName: "quitDialog"
        // Save All puts back a cut-off save first (#232), and only when
        // this dialog said so.
        readonly property bool carryOnFirst: EditSessionRegistry.carryOnBeforeSave
        readonly property var carryOnUnknown: EditSessionRegistry.carryOnUnknownFiles
        title: "Unsaved changes"
        message: "You have made changes to your library that are not saved to the USB stick yet."
                 + (EditSessionRegistry.queuedImports > 0 ? " " + window.queuedImportsText() : "")
                 // A page whose Save removes something for good says what
                 // here too: this Save does not ask again.
                 + ((StackLeave.hostOf(stackView.currentItem)?.saveConfirmText ?? "").length > 0
                    ? " Save means: " + StackLeave.hostOf(stackView.currentItem).saveConfirmText : "")
                 // Save All puts back a cut-off save first (#232): said
                 // here, as this Save does not ask again.
                 + (quitDialog.carryOnFirst
                    ? " The last save to the stick did not finish: Save first puts back what it had written, "
                      + "checks the stick, and then saves your changes." : "")
                 + (quitDialog.carryOnFirst && quitDialog.carryOnUnknown.length > 0
                    ? " Seabass cannot tell whether something else changed " + quitDialog.carryOnUnknown.join(", ") + " since then. "
                      + (quitDialog.carryOnUnknown.length === 1 ? "It is put back as it was before that save too: changes a player made to it "
                         : "They are put back as they were before that save too: changes a player made to them ")
                      + "since then are lost." : "")
        saveText: "Save"
        discardText: "Discard Changes"
        goOnText: "Close Seabass"
        // As in the page's own question about leaving: not while the page
        // works out anew what is staged. That can end with nothing to save.
        saveHeld: StackLeave.hostOf(stackView.currentItem)?.saveHeld ?? false
        saveOffered: EditSessionRegistry.anyDirty || !quitDialog.waited || quitDialog.saveHeld
        onSaveRequested: {
            if (quitDialog.saveHeld) {
                return;
            }
            // Asked again while Save on quit still waits (a Save owed):
            // the results already in stay, and the Save owed is not run
            // twice (its handler only notes it again).
            if (!EditSessionRegistry.quitAfterSave) {
                window.quitResults = ({});
            }
            EditSessionRegistry.quitAfterSave = true;
            window.quitSavesStarting = true;
            EditSessionRegistry.saveAll(quitDialog.carryOnFirst);
            window.quitSavesStarting = false;
            window.quitSavesEnded();
        }
        onDiscardRequested: {
            EditSessionRegistry.discardAll();
            window.quitNow();
        }
        // Stay replaces an earlier Save on quit: Seabass stays open, and a
        // Save still owed runs as an ordinary save, said where it was
        // pressed (the import's panel).
        onRejected: {
            if (EditSessionRegistry.quitAfterSave) {
                EditSessionRegistry.quitAfterSave = false;
                window.quitResults = ({});
            }
        }
    }

    // Closing while Matching listens: Cancel listening, then the window
    // closes once the pass has ended (and asks about unsaved changes as
    // ever).
    ListenCloseGuard {
        id: listenCloseGuard
        onCloseRequested: window.close()
    }

    // Closing while a full stick backup or a restore runs (#342), or a long
    // save in the background (#371).
    StickJobCloseGuard {
        id: stickJobCloseGuard
        onCloseRequested: window.close()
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
    // Closing while an import's tracks are copied in the background.
    MessageDialog {
        id: copyCloseDialog
        objectName: "copyCloseDialog"
        severity: SeabassDialog.Warning
        title: "Still copying"
        headline: ""
        showReject: false
        acceptText: "Understood"
    }

    // Closing while imports wait their turn (TrackImportController's
    // queue): they would go without a word. Close anyway closes again, so
    // unsaved changes and running writes are still asked about.
    QueueCloseGuard {
        id: queueCloseGuard
        onCloseRequested: window.close()
    }

    // Clean Up Duplicates saves in the background (#387): the window says
    // how it ended, whether or not its page is still there.
    DedupSaveReport {
        id: dedupReport
        objectName: "dedupReport"
        registry: EditSessionRegistry
        onOpenCleanUpRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(pendingDeletionsPageComponent, {
            stickLabel: stickLabel,
            rekordboxPath: rekordboxPath,
            enginePath: enginePath,
        })
    }

    // "Show details" on the bar's line of a long save that ended (#371).
    OperationSummaryDialog {
        id: backgroundSummaryDialog
        objectName: "backgroundSummaryDialog"
    }

    // "Open <page>" on the bar's line of a long save (#371): that page on
    // the stick it saved, found by its library id and the strong id taken
    // when the save started, so a look-alike is not opened. A stick that
    // is gone says so instead.
    function openBackgroundSavePage(result) {
        const stick = EditSessionRegistry.mountedStickFor(result.libraryId, result.strongId || "");
        if (stick.stickLabel === undefined) {
            // Gone, or another stick in its place (a look-alike).
            window.sayDone((result.stickName && result.stickName.length > 0 ? result.stickName : "The stick")
                           + " is not connected, or another stick is in its place. Plug it in, then press Open "
                           + result.page + " again.", {kind: "warning"});
            return null;
        }
        const props = {stickLabel: stick.stickLabel, rekordboxPath: stick.rekordboxPath, enginePath: stick.enginePath};
        switch (result.tag) {
        case "sync": return stackView.push(syncPageComponent, props);
        case "rekordbox-export-sync": return stackView.push(rekordboxExportSyncPageComponent, props);
        case "beat-grids":
        case "beat-grids-restore":
        case "beat-grids-reanalyse": return stackView.push(beatGridsWaveformsPageComponent, props);
        default: return null;
        }
    }

    MessageDialog {
        id: quitNotSavedDialog
        objectName: "quitNotSavedDialog"
        severity: SeabassDialog.Warning
        title: "Not everything was saved"
        showReject: false
        acceptText: "OK"
        // Then what the sticks that did save have to say: after OK or
        // Escape alike.
        onClosed: window.quitResultEnded()
    }

    OperationSummaryDialog {
        id: quitSummaryDialog
        objectName: "quitSummaryDialog"
        // Once this one has closed: the next opens the same dialog. A clean
        // result said as a toast never opens, and ends as accepted.
        onAccepted: if (!quitSummaryDialog.visible) window.quitResultEnded()
        onClosed: window.quitResultEnded()
    }

    // A direct writer (backup, clone, restore, format, ...) was refused,
    // because the library is a stick backup being browsed or another
    // task of this window is using it. Shown here, registry-level,
    // because the refusal can come from any page.
    DirectWriteRefusedDialog {}
    Connections {
        target: EditSessionRegistry
        // A write that is no session's save (a stick job, a direct write)
        // may still run when the last save ends: decided once it is over.
        function onStateChanged() {
            if (EditSessionRegistry.quitAfterSave && !window.quitSavesStarting) {
                window.quitSavesEnded();
            }
            // A save that was owed starts behind the quit question: its
            // answers no longer hold (Discard Changes cannot take back what
            // is being written), so it goes, and the window says why.
            if (quitDialog.opened && EditSessionRegistry.anyWriting) {
                quitDialog.close();
                // What then happens: Save on quit, asked for before, still
                // closes Seabass once it is done; otherwise it stays open.
                // The first is a notice; the second says the close did
                // not happen and asks for it again.
                // The question's own Save starts it too: nothing to say then.
                if (window.quitSavesStarting) {
                    return;
                }
                if (EditSessionRegistry.quitAfterSave) {
                    window.sayDone("A save has started. Seabass closes once it is done.", {kind: "info"});
                } else {
                    window.sayDone("A save started, so Seabass stays open. Close the window again once it is done.",
                                   {kind: "warning"});
                }
            }
        }
        // The last of Save All's saves ended, or Save All stopped early.
        function onSavingAllChanged() {
            window.quitSavesEnded();
        }
        function onSaveFinished(libraryId, summary) {
            // The save may have rewritten the stick's analysis ledger: the
            // damaged-audio patches on the rows open now are asked again.
            DamagedAudioMarks.refresh();
            // The save may have rewritten analysis files (Analyse again,
            // Restore original analysis): the Damaged badges on the waveforms
            // open now are asked again.
            DamagedAnalysisMarks.refresh();
            if (summary.backgroundTag === "dedup" && !EditSessionRegistry.quitAfterSave) {
                dedupReport.saveEnded(libraryId, summary);
            }
            if (EditSessionRegistry.quitAfterSave) {
                const results = window.quitResults;
                // Stopped by Stop and close: no wish to stay.
                const stopped = stickJobCloseGuard.stoppedSaves.includes(EditSessionRegistry.sessionFor(libraryId));
                results[libraryId] = stopped ? Object.assign({stoppedToClose: true}, summary) : summary;
                window.quitResults = results;
                window.quitSavesEnded();
            }
        }
    }

    // The stick a library is being edited on was pulled: global, so it
    // shows whatever page is up.
    StickRemovedDialog {
        objectName: "stickRemovedDialog"
        session: EditSessionRegistry.stickRemovedSession
        onDiscardRequested: {
            var removed = EditSessionRegistry.stickRemovedSession;
            if (removed) {
                removed.discard();
            }
            EditSessionRegistry.acknowledgeStickReturned();
            stackView.pop(null);
        }
        onUnderstood: EditSessionRegistry.acknowledgeStickReturned()
        // "Your staged changes are still there" is no longer certain.
        onAboutToShow: toastHost.forget("stickBack")
    }

    // The same stick came back, verified by its hardware identity: the
    // notice above closed by itself (#232); this says so, briefly.
    Connections {
        target: EditSessionRegistry
        function onStickReturnedQuietly(stickLabel, staged) {
            window.sayDone((stickLabel.length > 0 ? "USB Stick " + stickLabel : "The USB Stick")
                           + " is back." + (staged ? " Your staged changes are still there." : ""),
                           {kind: "info", tag: "stickBack"});
        }
        // A task pulled before it wrote anything runs again on its own.
        // It runs again by itself and nothing is asked of anyone: a notice.
        function onTaskRunsAgain(message) {
            window.sayDone(message, {kind: "info"});
        }
    }

    // ---- a stick pulled out from under a page that was reading it ----
    //
    // StickRemovedDialog above covers the page that was EDITING one: it
    // hangs off an edit session, and a session only exists once
    // something has been staged. Every other page that was opened
    // against a stick -- Browse Library, Library Health, Statistics,
    // Sync, the metadata pages -- had no session and so said nothing at
    // all. The stick went, the page stayed up showing a library that was
    // no longer there, and every button on it failed one at a time.
    //
    // Done here, once, rather than on each of the nineteen pages that
    // carry a catalog path: the window is the only thing that knows
    // which page is in front, and a rule each page implemented for
    // itself is a rule some page would be missing.
    property string stickGoneLabel: ""

    // The catalog path the page in front was opened against, or "" for
    // a page that is not about one stick. Read off whichever property
    // the page happens to carry -- the names below are the only
    // spellings in use, and a page with none of them is not referencing
    // a stick.
    function currentPageStickPath() {
        var page = stackView.currentItem;
        if (!page) {
            return "";
        }
        // The last two are the stick a playlist is exported to.
        var candidates = [page.rekordboxPath, page.enginePath, page.pioneerRoot,
                          page.targetRekordboxPath, page.targetEnginePath];
        for (var i = 0; i < candidates.length; ++i) {
            if (typeof candidates[i] === "string" && candidates[i].length > 0) {
                return candidates[i];
            }
        }
        return "";
    }

    // Every stick path a page names, the sticks it reads from included:
    // an export's or a copy's source as well as its target (#342), and the
    // second stick picked on a page.
    function pageStickPaths(page) {
        if (!page) {
            return [];
        }
        const candidates = [page.rekordboxPath, page.enginePath, page.pioneerRoot,
                            page.targetRekordboxPath, page.targetEnginePath, page.targetMountPoint,
                            page.sourceRekordboxPath, page.sourceEnginePath,
                            page.folderPath, ...(page.droppedPaths ?? []), ...(page.alsoReads ?? [])];
        return candidates.filter(path => typeof path === "string" && path.length > 0);
    }
    // Tells the registry which sticks the open pages read, every page in the
    // stack: going back shows the rows of the one underneath (#626). A page
    // that reads a stick under another name than these lists it in alsoReads.
    function noteOpenPages() {
        const pages = [];
        for (let i = 0; i < stackView.depth; ++i) {
            const page = stackView.get(i, StackView.DontLoad);
            if (!page) {
                continue;
            }
            for (const path of [page.rekordboxPath, page.enginePath, page.pioneerRoot, page.targetRekordboxPath,
                                page.targetEnginePath, page.targetMountPoint, page.sourceRekordboxPath,
                                page.sourceEnginePath, page.libraryPath, ...(page.alsoReads ?? [])]) {
                if (typeof path === "string" && path.length > 0) {
                    pages.push({page: page, path: path, label: mediaCtrl.stickLabelForPath(path),
                                showsReadBelow: page.showsReadBelow === true});
                }
            }
        }
        EditSessionRegistry.setOpenPages(pages);
    }
    // Why the pages open in the window have to go: a restore is replacing
    // a stick one of them reads (#342), any page in the stack, not only
    // the one in front, since going back would show it again. Empty when
    // none does.
    function openPagesRestoreRefusal() {
        for (let i = 0; i < stackView.depth; ++i) {
            for (const path of window.pageStickPaths(stackView.get(i, StackView.DontLoad))) {
                const refusal = EditSessionRegistry.readRefusal(path, "leave");
                if (refusal.length > 0) {
                    return refusal;
                }
            }
        }
        return "";
    }

    // A page that is itself the reason the stick went away: the
    // filesystem repair unmounts, checks and remounts it, so the row
    // disappears for a few seconds by design. "USB stick removed" is the
    // wrong thing to say to someone who just pressed Check and Repair --
    // it reads as a failure, and it is the expected middle of a job they
    // asked for.
    function currentPageExpectsStickAway() {
        var page = stackView.currentItem;
        return page !== null && page.stickAwayExpected === true;
    }

    function checkCurrentPageStick() {
        if (window.currentPageExpectsStickAway()) {
            stickGoneDialog.close();
            return;
        }
        // One dialog at a time. A page mid-edit gets StickRemovedDialog,
        // which offers to discard the staged changes and waits for the
        // same stick to come back; this one would be a second modal over
        // it saying less.
        if (EditSessionRegistry.stickRemovedSession) {
            stickGoneDialog.close();
            return;
        }
        var path = window.currentPageStickPath();
        // A restore onto a stick an open page reads began (#342): nothing on it is
        // read until it is done, so the page goes as for a pulled stick,
        // in the restore's words. Once said, it stays until pressed, also
        // when the restore ends meanwhile: the page shows the library the
        // restore replaced.
        if (stickGoneDialog.opened && stickGoneDialog.restoreSentence.length > 0) {
            return;
        }
        const restoring = window.openPagesRestoreRefusal();
        if (restoring.length > 0) {
            stickGoneDialog.pulledWrite = "";
            stickGoneDialog.restoreSentence = restoring;
            stickGoneDialog.open();
            return;
        }
        if (stickGoneDialog.restoreSentence.length > 0) {
            stickGoneDialog.close();
            stickGoneDialog.restoreSentence = "";
        }
        // Something is there, but not the stick a page was opened for: the
        // notice stays, or comes up if nobody saw the first one go (#626).
        const swapped = EditSessionRegistry.swappedStick();
        const anotherStick = swapped.libraryId !== undefined;
        if (!anotherStick && (path.length === 0 || mediaCtrl.pathIsPresent(path))) {
            // Also the way out: plugging the stick back in closes this
            // by itself, rather than leaving a stale warning to dismiss.
            stickGoneDialog.close();
            return;
        }
        stickGoneDialog.anotherStick = anotherStick;
        if (anotherStick) {
            window.stickGoneLabel = swapped.label;
            window.stickGoneLibraryId = swapped.libraryId;
        }
        if (!stickGoneDialog.opened) {
            // Asked now, per stick: the registry latched it at the pull.
            stickGoneDialog.pulledWrite = EditSessionRegistry.writeWhenPulled(window.stickGoneLibraryId);
            stickGoneDialog.open();
        }
    }

    Connections {
        target: mediaCtrl.sticks
        function onCountsChanged() {
            window.noteOpenPages();
            // The label has to be read while the stick is still listed,
            // so it is captured on every change rather than looked up
            // after the row has gone. Not another stick's.
            var path = window.currentPageStickPath();
            var label = mediaCtrl.stickLabelForPath(path);
            if (label.length > 0 && !EditSessionRegistry.anotherStickAt(path)) {
                window.stickGoneLabel = label;
                window.stickGoneLibraryId = EditSessionRegistry.libraryIdForPath(path);
            }
            window.checkCurrentPageStick();
            const page = stackView.currentItem;
            const stickPath = window.currentPageStickPath();
            if (page && stickPath.length > 0) {
                if (mediaCtrl.pathIsPresent(stickPath) && !EditSessionRegistry.anotherStickAt(stickPath)) {
                    if (typeof page.stickReturned === "function") {
                        page.stickReturned();
                    }
                } else if (window.stickGoneLibraryId.length > 0 && typeof page.stickWentAway === "function") {
                    page.stickWentAway();
                }
            }
        }
    }
    // A session save pulled out from under it raises StickRemovedDialog;
    // this window's own dialog must not stack on it.
    Connections {
        target: EditSessionRegistry
        function onStickRemovedSessionChanged() {
            window.checkCurrentPageStick();
        }
    }
    // A restore began or ended somewhere (#342): the page in front may be
    // on its stick. A string, so only a change of the sticks asks.
    readonly property string restoreTargets: EditSessionRegistry.readRefusedPlaces.join("\n")
    onRestoreTargetsChanged: window.checkCurrentPageStick()
    Connections {
        target: stackView.currentItem
        ignoreUnknownSignals: true
        function onAlsoReadsChanged() {
            window.noteOpenPages();
            // The stick picked may be one a restore is replacing.
            window.checkCurrentPageStick();
        }
    }
    Connections {
        target: stackView
        function onDepthChanged() { window.noteOpenPages(); }
        function onCurrentItemChanged() {
            window.noteOpenPages();
            var path = window.currentPageStickPath();
            var label = mediaCtrl.stickLabelForPath(path);
            if (label.length > 0) {
                window.stickGoneLabel = label;
                window.stickGoneLibraryId = EditSessionRegistry.libraryIdForPath(path);
            } else {
                // Another page, not a stick going (a gone stick has an
                // empty label too, but it does not change the page): never
                // the last page's id. A path with no listed stick gets
                // whatever the lookup says of it, which is nothing for a
                // plain folder.
                window.stickGoneLibraryId = path.length > 0 ? EditSessionRegistry.libraryIdForPath(path) : "";
            }
            window.checkCurrentPageStick();
        }
    }

    StickGoneDialog {
        id: stickGoneDialog
        stickLabel: window.stickGoneLabel
        onAccepted: window.dismissStickGone()
        onRejected: window.dismissStickGone()
    }
    // The library id of the stick the page in front reads, taken while it
    // is still listed: once it is gone the mount point may be another
    // stick's (a drive letter is reused), so it is not looked up later.
    property string stickGoneLibraryId: ""
    function dismissStickGone() {
        EditSessionRegistry.dismissPulledWrite(window.stickGoneLibraryId);
        stickGoneDialog.pulledWrite = "";
        stickGoneDialog.restoreSentence = "";
        stackView.pop(null);
    }

    // Pushes the resolved Material colors + the theme toggle into the
    // Theme singleton. A pure-QML singleton has no place in the visual
    // tree of its own, so it can't read the Material attached properties
    // itself (they're resolved relative to an Item's ancestors); `window`
    // here is the one Item that actually has Material.theme set, so its
    // resolved values are correct and just get copied across as data.
    Binding { target: Theme; property: "useSystemTheme"; value: appSettingsCtrl.useSystemTheme }
    Binding { target: Theme; property: "materialBackground"; value: window.Material.background }
    Binding { target: Theme; property: "materialForeground"; value: window.Material.foreground }
    Binding { target: Theme; property: "materialDivider"; value: window.Material.dividerColor }

    // And Theme's colours back out as the window's palette, which is the
    // ink of every Label nobody gave a colour under Basic or Fusion (the
    // styles this app gets on any Linux desktop but Plasma). See
    // common/ThemePalette.qml.
    ThemePalette { target: window }

    // Same one-way push for the screen's device pixel ratio, which
    // Theme.snap() needs to round a length to a whole *device* pixel.
    // Screen is an attached property of an Item or Window, so a QtObject
    // singleton cannot read it either. Follows the window: dragging
    // Seabass from the laptop panel to an unscaled external screen
    // changes the ratio under it, and every snapped length re-rounds.
    Binding { target: Theme; property: "devicePixelRatio"; value: window.Screen.devicePixelRatio }

    // Explicit, guaranteed background fill. The Material style's own
    // window-background handling doesn't reliably respect a plain
    // `color:` on ApplicationWindow (observed: it kept rendering the
    // Qt default white regardless), so paint it ourselves instead of
    // depending on that interaction.
    Rectangle {
        anchors.fill: parent
        color: Theme.background
    }

    // Music dropped on the window plays (#458), on the pages that say so: a
    // folder opens, files become a list of their own. Browse's own drops
    // import, so it is not one of them.
    function localPathsOf(urls) {
        return Array.from(urls).map(url => url.toString()).filter(url => url.startsWith("file:"))
            .map(url => appSettingsCtrl.localPathFromUrl(url)).filter(path => path.length > 0);
    }
    // The last music dropped that was listed, to come back to until it is
    // closed, other music is dropped or Seabass is closed (#545).
    property var droppedMusic: ({paths: [], addresses: 0})
    // The open music (HomeModel.musicEntries' key) that what plays was
    // started from. Not told from the file: a playlist of a folder may name
    // songs from elsewhere.
    property string musicPlaysFrom: ""
    // Off the home's list; nothing is deleted. Its music stops with it, as a
    // stick's does when it is ejected; any other music plays on.
    function closeMusic(key) {
        const folder = HomeModel.folderOfKey(key);
        const from = HomeModel.folderOfKey(window.musicPlaysFrom);
        const playsIt = folder.length > 0 ? mediaCtrl.sameMusicFolder(folder, from) : window.musicPlaysFrom === key;
        if (playsIt && playbackCtrl.hasTrack && playbackCtrl.currentFormat === "folder") {
            playbackCtrl.stop();
        }
        if (folder.length > 0) {
            mediaCtrl.closeMusicFolder(folder);
        } else {
            window.droppedMusic = {paths: [], addresses: 0};
        }
    }
    function playDropped(urls) {
        const paths = window.localPathsOf(urls);
        const addresses = urls.length - paths.length;
        const page = stackView.currentItem;
        if (typeof page?.openDropped === "function") {
            page.openDropped(paths, addresses);
        } else {
            stackView.push(folderPlayerPageComponent, {folderPath: "", droppedPaths: paths, droppedAddresses: addresses});
        }
    }
    // A modal dialog is up: what dims the window is as large as it is. A
    // drag is not kept from what is behind it, as the mouse and the keys are.
    readonly property bool dialogInFront: Array.from(window.Overlay.overlay.visibleChildren).some(
        item => item && item.width >= window.Overlay.overlay.width && item.height >= window.Overlay.overlay.height)
    DropArea {
        id: musicDropArea
        objectName: "musicDropArea"
        anchors.fill: parent
        enabled: !stackView.busy && !window.dialogInFront && stackView.currentItem !== null
            && stackView.currentItem.takesDroppedMusic === true
        keys: ["text/uri-list"]
        // Not what is dragged about within Seabass, nor web addresses alone.
        function takes(drag) {
            return drag.source === null && drag.hasUrls && window.localPathsOf(drag.urls).length > 0;
        }
        onEntered: drag => drag.accepted = musicDropArea.takes(drag)
        onDropped: drop => {
            if (musicDropArea.takes(drop)) {
                drop.accept(Qt.CopyAction);
                window.playDropped(drop.urls);
            }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        // The stick in front was changed elsewhere since its page read it.
        OldRowsLine {
            objectName: "oldRowsLine"
            page: stackView.currentItem
            Layout.margins: visible ? Theme.pageMargin : 0
            Layout.bottomMargin: 0
        }

        // Pages cross-fade as one tool gives way to the next.
        FadeStackView {
            id: stackView
            // Named so a test can find the stack and the page components
            // below and drive the same pushes the pages' signals make.
            objectName: "stackView"
            Layout.fillWidth: true
            Layout.fillHeight: true
            initialItem: stickListPageComponent
        }

        // A save in the background (Clean Up Duplicates, Sync, Sync after
        // rekordbox export, beat grids) with how the long ones ended (#371),
        // and the full stick backups and restores (#342), on every page.
        BackgroundSaveBar {
            objectName: "backgroundSaveBar"
            Layout.fillWidth: true
            saves: EditSessionRegistry.backgroundSaves
            jobs: StickJobs.items
            // The backup or restore page in front shows its job itself.
            frontController: stackView.currentItem !== null && stackView.currentItem.showsStickJob === true
                ? stackView.currentItem.controller : null
            onOpenJobRequested: job => window.openStickJobPage(job)
            onShowFolderRequested: job => job.controller.openArchiveFolder()
            // How a long save ended (#371), until Close.
            results: EditSessionRegistry.backgroundResults
            onOpenSaveRequested: result => window.openBackgroundSavePage(result)
            onDiscardRestRequested: result => EditSessionRegistry.discardBackgroundRest(result.id)
            onDetailsRequested: result => backgroundSummaryDialog.show(result.summary)
            onDismissResultRequested: result => EditSessionRegistry.dismissBackgroundResult(result.id)
        }
        PlayerBar {
            id: playerBar
            objectName: "playerBar"
            Layout.fillWidth: true
            visible: playbackCtrl.hasTrack
            controller: playbackCtrl
            settings: appSettingsCtrl
            cuePads: stackView.currentItem && stackView.currentItem.editsHotCues === true ? cuePadCtrl : null
            onTrackDetailsRequested: window.showPlayingTrackDetails()
        }
    }

    // The window's one message card (#546), over the pages and above the
    // bars at their foot, which it moves with; below every dialog.
    ToastHost {
        id: toastHost
        objectName: "toastHost"
        anchors.fill: parent
        // The bottom of the pages is the top of whichever bar is up.
        bottomEdge: stackView.y + stackView.height
        stickNameFor: path => window.stickNameFor(path)
    }

    Rectangle {
        objectName: "musicDropHint"
        anchors.fill: parent
        visible: musicDropArea.containsDrag
        color: "transparent"
        border.width: 2
        border.color: Theme.accent
        Rectangle {
            anchors.centerIn: parent
            width: dropHintLabel.implicitWidth + 2 * Theme.pageMargin
            height: dropHintLabel.implicitHeight + 2 * Theme.pageMargin
            radius: Theme.cornerRadius
            color: Theme.surface
            Label {
                textFormat: Text.PlainText
                id: dropHintLabel
                anchors.centerIn: parent
                text: "Drop to open or play"
                color: Theme.text
            }
        }
    }

    // Large background watermark, normally the "Sound Bass" app mark,
    // anchored to the bottom-right corner, swapped for the playing
    // track's own cover art whenever there is one (falls back to the
    // brand mark the instant playback stops or the current track just
    // has no art, playbackCtrl.artworkPath is already a proper
    // file:// URL, same one PlayerBar.qml's own cover art uses directly).
    // Sits on top of the content (so it's visible regardless of which
    // page's opaque background is underneath) but at low opacity and
    // with no mouse handling of its own, so it never competes with or
    // blocks the real UI. Two identically-positioned layers alternate
    // which is "front" so a source change crossfades; see
    // common/WatermarkLayer.qml for why that needs two of them.
    WatermarkLayer { id: watermarkLayerA }
    WatermarkLayer { id: watermarkLayerB }
    property bool watermarkFrontIsA: true
    // While a track is loaded the watermark is that track's ring, moving
    // to the music, wherever in the app one is. Where the ring cannot be
    // drawn it never shows, and the cover art layers above carry on as
    // they always did.
    WatermarkRing {
        id: watermarkRing
        playbackController: playbackCtrl
        onShowsChanged: window.updateWatermark()
    }
    // What the two image layers were last asked to show, the cover and
    // its fallback; an empty cover for nothing, which is what they show
    // while the ring has the corner.
    property string watermarkSource: "unset"

    function updateWatermark() {
        // Read straight off playbackCtrl rather than through an
        // intermediate readonly property bound to it. That property's
        // own binding refreshes off the very same trackChanged signal
        // this function is called from, and QML doesn't guarantee this
        // Connections handler runs after that binding's re-evaluation.
        // When it ran first, this read back the *previous* value, one
        // track behind. A direct property read here always gets the
        // live current value regardless of connection order.
        // A cover that does not load (named by the catalog, not on the
        // stick) is the layer's to find out: it tries the fallback and
        // then shows the brand mark, as for a track with no art.
        const isArt = playbackCtrl.hasTrack && playbackCtrl.artworkPath.length > 0;
        const fallback = isArt ? playbackCtrl.fallbackArtworkPath || "" : "";
        const src = watermarkRing.shows ? ""
            : isArt ? playbackCtrl.artworkPath
            : "qrc:/qt/qml/SeabassGui/qml/icons/seabass_mascot.png";
        const front = watermarkFrontIsA ? watermarkLayerA : watermarkLayerB;
        const back = watermarkFrontIsA ? watermarkLayerB : watermarkLayerA;
        if (window.watermarkSource === src + "\n" + fallback) {
            return;
        }
        window.watermarkSource = src + "\n" + fallback;
        if (src === "") {
            // The ring fades in over this corner by itself.
            front.opacity = 0;
            return;
        }
        back.isArtwork = isArt;
        back.fallbackSource = fallback;
        back.source = src;
        // Asked afresh even when the layer held this same cover before.
        back.artworkFailures = 0;
        back.opacity = 0.18;
        front.opacity = 0;
        watermarkFrontIsA = !watermarkFrontIsA;
    }

    // hasTrack/artworkPath both share NOTIFY trackChanged (see
    // playback_controller.hpp). There's no separate hasTrackChanged/
    // artworkPathChanged signal to listen for; an earlier version of
    // this Connections block named those two anyway, which QML just
    // silently never fires, so this never re-ran on an actual track
    // change (the crossfade wasn't skipping frames, it just never
    // started. Whatever visual change was visible came from something
    // else jumping straight to the new state).
    Connections {
        target: playbackCtrl
        function onTrackChanged() { window.updateWatermark(); }
    }

    // A pulled stick's advice goes with it: otherwise it stays a peer the
    // advisor can offer as a clone or update source, and its queued cue
    // pass runs against a path that is gone.
    Connections {
        target: mediaCtrl
        function onStickGone(mountPoint) { backupAdvisorCtrl.forget(mountPoint); }
    }

    Component.onCompleted: {
        EditSessionRegistry.mediaController = mediaCtrl;
        window.updateWatermark();
        // Does nothing unless the user has switched it on and the last
        // check was over a day ago.
        updateCtrl.checkIfDue();
    }

    // Keep this recording (Clean Up Recordings): with the window, not the
    // page, so that a keep of minutes goes on when the page is left, and
    // the page shows its strip again when it is opened again. One for
    // every stick: each page asks it about its own stick.
    KeepRecordingController {
        id: recordingsKeepCtrl
    }
    // A stick taken out while a recording on it is kept, or waits to be:
    // that stick's work is stopped and its strip says so; when that very
    // stick comes back, what it stopped runs again (#232). Another stick's
    // work goes on.
    Connections {
        target: mediaCtrl.sticks
        function onCountsChanged() {
            const keep = recordingsKeepCtrl;
            const jobs = (keep.busy ? [{stickRoot: keep.currentStickRoot, wavPath: keep.currentWavPath}] : [])
                .concat(keep.queued ?? []);
            const gone = new Set(jobs.filter(job => !mediaCtrl.pathIsPresent(job.wavPath)).map(job => job.stickRoot));
            for (const stickRoot of gone) {
                keep.stickPulledFor(stickRoot);
            }
        }
    }

    // Shared by the stick list and every stick's Backups page: what each
    // mounted stick's backup situation is, gathered once per stick.
    BackupAdvisorController {
        id: backupAdvisorCtrl
        backupDirectory: appSettingsCtrl.stickBackupDirectory
    }

    // What a plugged-in stick has to be said about while its tools are hidden.
    StickOffers {
        id: stickOffersItem
        objectName: "stickOffers"
        sticks: mediaCtrl.sticks
        appSettingsController: appSettingsCtrl
        editRegistry: EditSessionRegistry
        // On the start page, where the tools are. The song goes on, as with
        // Back. What to do there comes first: the strip that said it is gone.
        onToolsShown: (next, mountPoint) => {
            if (stackView.depth > 1) {
                stackView.pop(null);
            }
            stackView.get(0).showStick(mountPoint);
            // What still needs a hand there is a warning; with nothing
            // to do, the tools being shown is what it did.
            if (next.length > 0) {
                window.sayDone(next, {kind: "warning"});
            } else {
                window.sayDone("You can hide them again in Preferences, Display.");
            }
        }
    }

    // It plays nothing by itself, and Back leads to the start page.
    StartWithMusic {
        appSettingsController: appSettingsCtrl
        mediaController: mediaCtrl
        atHome: stackView.depth <= 1 && !stackView.busy && !window.dialogInFront
        sticksKnown: !mediaCtrl.listing && stickOffersItem.settled
        stickComesFirst: stickOffersItem.urgent
        onOpenRequested: (folderPath) => stackView.push(folderPlayerPageComponent, {folderPath: folderPath}, StackView.Immediate)
    }

    // The window's own header row: the home's menu, About, Preferences
    // and Support, laid over the page stack so it stays still while pages
    // slide. From the home a button pushes its page; from one of those
    // pages it replaces it, so Back still leads home.
    AppHeaderOverlay {
        id: appHeader
        objectName: "appHeader"
        offersBackupsMenu: HomeModel.homeShows(appSettingsCtrl.justPlayer).backupsMenu
        stackView: stackView
        // The stack is inside the column, so not a sibling to anchor to;
        // it is the column's first item and the column fills the window,
        // so the window's top right corner is the stack's.
        anchors.top: parent.top
        anchors.right: parent.right
        anchors.topMargin: Theme.pageMargin + (Theme.headerBackButtonSize - height) / 2
        anchors.rightMargin: Theme.pageMargin
        function go(component) {
            if (appHeader.place === "home") {
                stackView.push(component);
            } else {
                stackView.replace(component);
            }
        }
        onAboutRequested: appHeader.go(aboutPageComponent)
        onPreferencesRequested: appHeader.go(appSettingsPageComponent)
        onSupportRequested: appHeader.go(donationPageComponent)
        onBrowseFullBackupRequested: stackView.get(0).browseFullBackup()
        onOpenFolderRequested: stackView.get(0).openFolder()
    }

    Component {
        id: stickListPageComponent
        StickListPage {
            mediaController: mediaCtrl
            updateChecker: updateCtrl
            playbackController: playbackCtrl
            appSettingsController: appSettingsCtrl
            backupAdvisor: backupAdvisorCtrl
            stickOffers: stickOffersItem
            onBrowseRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(scanPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
            })
            onPlayFolderRequested: (folderPath) => stackView.push(folderPlayerPageComponent, {folderPath: folderPath})
            onCloseMusicRequested: (key) => window.closeMusic(key)
            hasDroppedMusic: window.droppedMusic.paths.length > 0
            onDroppedMusicRequested: stackView.push(folderPlayerPageComponent, {folderPath: "",
                droppedPaths: window.droppedMusic.paths, droppedAddresses: window.droppedMusic.addresses, droppedAgain: true})
            onPlaylistDiffRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(playlistDiffPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
            })
            // Maintain's clean-up cards, straight from the home: they had a
            // Housekeeping page of their own in between.
            onDuplicatesStatsRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(duplicatesPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
            })
            onCleanupRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(cleanupPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
            })
            onPendingDeletionsRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(pendingDeletionsPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
            })
            onJunkCueCleanupRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(junkCuePageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
            })
            onAlignCuePointsRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(alignCuePointsPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
            })
            onRecordingsRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(recordingsPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
            })
            onLibraryHealthRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(libraryHealthHubPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
            })
            onStickStatisticsRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(stickStatisticsPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
            })
            onStickPerformanceRequested: (stickLabel, rekordboxPath, enginePath, mountPoint) => stackView.push(stickPerformancePageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
                mountPoint: mountPoint,
            })
            onMetadataBackupRequested: (stickLabel, rekordboxPath, enginePath, libraryId) => stackView.push(metadataBackupPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
                libraryId: libraryId,
            })
            onMetadataRestoreRequested: (stickLabel, rekordboxPath, enginePath, libraryId) => stackView.push(metadataRestorePageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
                libraryId: libraryId,
            })
            onEngineLibraryCreatorRequested: (stickLabel, rekordboxPath) => stackView.push(engineLibraryCreatorPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                mediaController: mediaCtrl,
            })
            onUpdateBackupStickRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(updateBackupStickPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
                mediaController: mediaCtrl,
            })
            onLibrariesCreatorRequested: (stickLabel, mountPoint) => stackView.push(librariesCreatorPageComponent, {
                stickLabel: stickLabel,
                mountPoint: mountPoint,
                mediaController: mediaCtrl,
            })
            onSettingsRequested: (stickLabel, pioneerRoot) => stackView.push(settingsPageComponent, {
                stickLabel: stickLabel,
                pioneerRoot: pioneerRoot,
            })
            onSyncRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(syncPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
            })
            // From the Sync group's card and from the stick header's \"Engine needs syncing\" badge.
            onRekordboxExportSyncRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(rekordboxExportSyncPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
            })
            onBeatGridsWaveformsRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(beatGridsWaveformsPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
            })
            onAppSettingsRequested: stackView.push(appSettingsPageComponent)
            onFullStickBackupRequested: (stickLabel, rekordboxPath, enginePath) => window.openStickBackup({
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
            })
            onManageBackupsRequested: (stickLabel, currentArchivePath) => stackView.push(backupsPageComponent, {
                stickLabel: stickLabel,
                currentArchivePath: currentArchivePath,
            })
            onAboutRequested: stackView.push(aboutPageComponent)
            onDonationRequested: stackView.push(donationPageComponent)
            onFormatUsbRequested: stackView.push(formatUsbPageComponent)
            onRestoreStickBackupRequested: (mountPoint, devicePath, archivePath, stickLabel) => window.openRestoreStickBackup({
                preselectedMountPoint: mountPoint,
                preselectedDevicePath: devicePath,
                preselectedArchivePath: archivePath,
                stickLabel: stickLabel,
            })
            onCloneStickRequested: (sourceLabel, sourceRekordboxPath, sourceEnginePath, targetMountPoint, targetLabel, targetHasLibrary) => stackView.push(cloneStickPageComponent, {
                sourceLabel: sourceLabel,
                sourceRekordboxPath: sourceRekordboxPath,
                sourceEnginePath: sourceEnginePath,
                targetMountPoint: targetMountPoint,
                targetLabel: targetLabel,
                targetHasLibrary: targetHasLibrary,
                targetReportedFixed: mediaCtrl.reportedFixedForMountPoint(targetMountPoint),
            })
        }
    }

    Component {
        id: formatUsbPageComponent
        FormatUsbPage {
            controller: FormatUsbController {}
        }
    }

    Component {
        id: folderPlayerPageComponent
        FolderPlayerPage {
            // Another folder on the same page: it may be on a stick a
            // restore is replacing.
            onFolderPathChanged: window.checkCurrentPageStick()
            onDroppedPathsChanged: window.checkCurrentPageStick()
            onDroppedMusicListed: (paths, addresses) => window.droppedMusic = {paths: paths, addresses: addresses}
            onPlaysFrom: (key) => window.musicPlaysFrom = key
            onCloseRequested: (key) => {
                stackView.pop(null);
                window.closeMusic(key);
            }
            mediaController: mediaCtrl
            stickOffers: stickOffersItem
            playbackController: playbackCtrl
            appSettingsController: appSettingsCtrl
        }
    }

    Component {
        id: playlistDiffPageComponent
        PlaylistDiffPage {
            appSettingsController: appSettingsCtrl
        }
    }

    Component {
        id: scanPageComponent
        ScanPage {
            id: scanPage
            playbackController: playbackCtrl
            cuePadController: cuePadCtrl
            appSettingsController: appSettingsCtrl
            updateChecker: updateCtrl
            // Save as FLAC on Own Recordings: the Recordings page's.
            keepController: recordingsKeepCtrl
            // The sticks a playlist can be exported to (#347).
            mediaController: mediaCtrl
            // "Compare to..." in a playlist's menu (#396).
            onPlaylistCompareRequested: (format, playlistA, playlistB) => stackView.push(playlistDiffPageComponent, {
                stickLabel: scanPage.stickLabel,
                rekordboxPath: scanPage.rekordboxPath,
                enginePath: scanPage.enginePath,
                initialFormat: format,
                initialPlaylistA: playlistA,
                initialPlaylistB: playlistB,
            })
            onExportPlaylistRequested: (playlist, targetLabel, targetRekordboxPath, targetEnginePath, targetName,
                                       targetLibraryId) =>
                stackView.push(exportPlaylistPageComponent, {
                    sourceLabel: scanPage.stickLabel,
                    sourceRekordboxPath: scanPage.rekordboxPath,
                    sourceEnginePath: scanPage.enginePath,
                    playlist: playlist,
                    // The library on show: what is seen is what goes.
                    sourceFormat: scanPage.format,
                    targetLabel: targetLabel,
                    targetName: targetName,
                    targetLibraryId: targetLibraryId,
                    targetRekordboxPath: targetRekordboxPath,
                    targetEnginePath: targetEnginePath,
                })
            // Not every track of an import fits: the Free Up Space page of
            // this stick, over this page.
            onFreeUpSpaceRequested: stackView.push(pendingDeletionsPageComponent, {
                stickLabel: scanPage.stickLabel,
                rekordboxPath: scanPage.rekordboxPath,
                enginePath: scanPage.enginePath,
            })
            onRecordingsPageRequested: path => stackView.push(recordingsPageComponent, {
                stickLabel: scanPage.stickLabel,
                rekordboxPath: scanPage.rekordboxPath,
                enginePath: scanPage.enginePath,
                markedPath: path,
            })
            // The dialog about a track Engine does not have yet: Sync after
            // Rekordbox Export for this stick, as Home opens it.
            onOpenRekordboxExportSyncRequested: stackView.push(rekordboxExportSyncPageComponent, {
                stickLabel: scanPage.stickLabel,
                rekordboxPath: scanPage.rekordboxPath,
                enginePath: scanPage.enginePath,
            })
            onTrackDetailRequested: (scanController, trackIndex, format, libraryPath) => stackView.push(trackDetailPageComponent, {
                scanController: scanController,
                trackIndex: trackIndex,
                format: format,
                libraryPath: libraryPath,
            })
        }
    }

    Component {
        id: exportPlaylistPageComponent
        ExportPlaylistPage {}
    }

    Component {
        id: trackDetailPageComponent
        TrackDetailPage {
            playbackController: playbackCtrl
            appSettingsController: appSettingsCtrl
        }
    }

    Component {
        id: alignCuePointsPageComponent
        AlignCuePointsPage {
            playbackController: playbackCtrl
            appSettingsController: appSettingsCtrl
        }
    }

    Component {
        id: analysisFilesPageComponent
        AnalysisFilesPage {
            experimentalFeaturesEnabled: appSettingsCtrl.experimentalFeaturesEnabled
        }
    }

    Component {
        id: cueOriginsPageComponent
        CueOriginsPage {
            playbackController: playbackCtrl
            appSettingsController: appSettingsCtrl
        }
    }

    Component {
        id: junkCuePageComponent
        JunkCuePage {
            playbackController: playbackCtrl
            appSettingsController: appSettingsCtrl
        }
    }

    Component {
        id: duplicatesPageComponent
        DuplicatesPage {
            playbackController: playbackCtrl
            appSettingsController: appSettingsCtrl
            // This page's own suggestion; its breadcrumb leads back here.
            onCleanupRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(cleanupPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
                hubLabel: "Cues on Duplicate Copies",
            })
        }
    }

    Component {
        id: cleanupPageComponent
        CleanupPage {
            appSettingsController: appSettingsCtrl
            playbackController: playbackCtrl
        }
    }

    Component {
        id: recordingsPageComponent
        RecordingsPage {
            // The two are wired in C++: nothing is deleted while a
            // recording is kept, and none is kept onto the stick. Without
            // Experimental the listing reads no WAV header.
            controller: RecordingsController {
                keepController: recordingsKeepCtrl
                keepEnabled: appSettingsCtrl.experimentalFeaturesEnabled === true
            }
            playbackController: playbackCtrl
            keepController: recordingsKeepCtrl
            keepEnabled: appSettingsCtrl.experimentalFeaturesEnabled === true
        }
    }

    Component {
        id: pendingDeletionsPageComponent
        PendingDeletionsPage {}
    }

    Component {
        id: libraryConsistencyPageComponent
        LibraryConsistencyPage {
            playbackController: playbackCtrl
        }
    }

    Component {
        id: coverArtPageComponent
        CoverArtPage {}
    }

    Component {
        id: cuesAtZeroPageComponent
        CuesAtZeroPage {
            playbackController: playbackCtrl
        }
    }

    Component {
        id: importPromptPageComponent
        ImportPromptPage {}
    }

    Component {
        id: sampleRatesPageComponent
        SampleRatesPage {}
    }

    Component {
        id: playlistSyncPageComponent
        PlaylistSyncPage {}
    }

    Component {
        id: noPlaylistTracksPageComponent
        NoPlaylistTracksPage {}
    }

    Component {
        id: cueTablePageComponent
        CueTablePage {}
    }

    Component {
        id: accentNamesPageComponent
        AccentNamesPage {}
    }

    Component {
        id: analysisFolderPageComponent
        AnalysisFolderPage {}
    }

    Component {
        id: movedFilesPageComponent
        MovedFilesPage {
            experimentalFeaturesEnabled: appSettingsCtrl.experimentalFeaturesEnabled
        }
    }

    // Library Health opens on its hub: every check run once, each
    // reporting in a sentence. Each card's check has a page of its own,
    // pushed from there and handed the hub's own controller so it shows
    // the scan that just ran rather than repeating it.
    //
    // One page per check, never one for all of them: they used to share
    // LibraryConsistencyPage, so "Review sample rates" opened a page whose
    // first thing was a list of missing files.
    function healthCheckPage(section) {
        switch (section) {
        case "broken": return libraryConsistencyPageComponent;
        case "junkcues": return cuesAtZeroPageComponent;
        case "import": return importPromptPageComponent;
        case "samplerates": return sampleRatesPageComponent;
        case "artwork": return coverArtPageComponent;
        case "playlists": return playlistSyncPageComponent;
        case "noplaylist": return noPlaylistTracksPageComponent;
        case "cuetables": return cueTablePageComponent;
        case "movedfiles": return movedFilesPageComponent;
        case "accentnames": return accentNamesPageComponent;
        case "analysisfolder": return analysisFolderPageComponent;
        }
        console.warn("Library Health: no page for the check \"" + section + "\"");
        return null;
    }

    Component {
        id: libraryHealthHubPageComponent
        LibraryHealthHubPage {
            id: healthHub
            playbackController: playbackCtrl
            onDetailRequested: (section) => {
                // Align Cue Points is a Maintain page of its own, with its
                // own measure and tolerance: opened as from there, under
                // this page's crumb.
                if (section === "aligncues") {
                    stackView.push(alignCuePointsPageComponent, {
                        stickLabel: healthHub.stickLabel,
                        hubLabel: "Library Health",
                        rekordboxPath: healthHub.rekordboxPath,
                        enginePath: healthHub.enginePath,
                    });
                    return;
                }
                // Its own controller and editor, as Align Cue Points.
                if (section === "cueorigins") {
                    stackView.push(cueOriginsPageComponent, {
                        stickLabel: healthHub.stickLabel,
                        hubLabel: "Library Health",
                        rekordboxPath: healthHub.rekordboxPath,
                        enginePath: healthHub.enginePath,
                    });
                    return;
                }
                // Its scan is the hub's, started by hand there.
                if (section === "analysisfiles") {
                    stackView.push(analysisFilesPageComponent, {
                        stickLabel: healthHub.stickLabel,
                        rekordboxPath: healthHub.rekordboxPath,
                        enginePath: healthHub.enginePath,
                        sharedController: healthHub.analysisFilesController,
                    });
                    return;
                }
                const page = window.healthCheckPage(section);
                if (page === null) {
                    return;
                }
                stackView.push(page, {
                    stickLabel: healthHub.stickLabel,
                    rekordboxPath: healthHub.rekordboxPath,
                    enginePath: healthHub.enginePath,
                    sharedController: healthHub.consistencyController,
                });
            }
            // "Back up before repairing": straight to this stick's full
            // backup, the one copy that holds everything the check could
            // move or drop.
            onBackupRequested: (mountPoint) => window.openStickBackup({
                stickLabel: healthHub.stickLabel,
                rekordboxPath: healthHub.rekordboxPath,
                enginePath: healthHub.enginePath,
                hubLabel: "Library Health",
            })
        }
    }

    Component {
        id: stickStatisticsPageComponent
        StickStatisticsPage {
            playbackController: playbackCtrl
            appSettingsController: appSettingsCtrl
            onSyncRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(syncPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
                hubLabel: "Library Statistics",
            })
        }
    }

    Component {
        id: stickPerformancePageComponent
        StickPerformancePage {}
    }

    Component {
        id: engineLibraryCreatorPageComponent
        EngineLibraryCreatorPage {}
    }

    Component {
        id: librariesCreatorPageComponent
        LibrariesCreatorPage {}
    }

    Component {
        id: updateBackupStickPageComponent
        UpdateBackupStickPage {
            playbackController: playbackCtrl
        }
    }

    Component {
        id: settingsPageComponent
        SettingsPage {}
    }

    Component {
        id: syncPageComponent
        SyncPage {
            playbackController: playbackCtrl
            appSettingsController: appSettingsCtrl
            onJunkCueCleanupRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(junkCuePageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
                hubLabel: "Sync Cue Points",
            })
            onCuesAtZeroRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(cuesAtZeroPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
                hubLabel: "Sync Cue Points",
            })
        }
    }

    Component {
        id: rekordboxExportSyncPageComponent
        RekordboxExportSyncPage {
            appSettingsController: appSettingsCtrl
            playbackController: playbackCtrl
            onSyncCuePointsRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(syncPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
                hubLabel: qsTr("Sync after %1 Export").arg(FormatLabels.rekordbox),
            })
            onCuesAtZeroRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(cuesAtZeroPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
                hubLabel: qsTr("Sync after %1 Export").arg(FormatLabels.rekordbox),
            })
        }
    }

    Component {
        id: beatGridsWaveformsPageComponent
        BeatGridsWaveformsPage {
            playbackController: playbackCtrl
            appSettingsController: appSettingsCtrl
            onRekordboxExportSyncRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(
                rekordboxExportSyncPageComponent, {
                    stickLabel: stickLabel,
                    rekordboxPath: rekordboxPath,
                    enginePath: enginePath,
                })
        }
    }

    Component {
        id: appSettingsPageComponent
        AppSettingsPage {
            updateChecker: updateCtrl
            appSettingsController: appSettingsCtrl
            onAnonymizeLibraryRequested: stackView.push(anonymizeLibraryPageComponent)
        }
    }

    Component {
        id: anonymizeLibraryPageComponent
        AnonymizeLibraryPage {
            mediaController: mediaCtrl
            appSettingsController: appSettingsCtrl
        }
    }

    Component {
        id: stickBackupPageComponent
        StickBackupPage {
            appSettingsController: appSettingsCtrl
            backupAdvisor: backupAdvisorCtrl
            // `controller` comes from StickJobs (openStickBackup()), so a
            // backup goes on when this page is left, and is given back
            // when the page goes (#342).
            // This page shows the live "X is running" status itself, so
            // it keeps the guard polling while it is open.
            conflictingSoftware: djGuardCtrl.conflictingSoftware
            Component.onCompleted: djGuardCtrl.addWatcher()
            Component.onDestruction: {
                djGuardCtrl.removeWatcher();
                StickJobs.close(controller);
            }
            onRestoreRequested: (stickLabel, stickRoot, archivePath) => window.openRestoreStickBackup({
                preselectedMountPoint: stickRoot,
                preselectedArchivePath: archivePath,
                preselectedLabel: stickLabel,
                stickLabel: stickLabel,
                hubLabel: "Full Stick Backup",
            })
        }
    }

    Component {
        id: cloneStickPageComponent
        CloneStickPage {
            appSettingsController: appSettingsCtrl
            controller: CloneStickController {
                onStickContentsChanged: mediaCtrl.detect()
            }
            conflictingSoftware: djGuardCtrl.conflictingSoftware
            Component.onCompleted: djGuardCtrl.addWatcher()
            Component.onDestruction: djGuardCtrl.removeWatcher()
        }
    }

    Component {
        id: restoreStickBackupPageComponent
        RestoreStickBackupPage {
            appSettingsController: appSettingsCtrl
            backupAdvisor: backupAdvisorCtrl
            // `controller` comes from StickJobs (openRestoreStickBackup()),
            // as the backup page's does (#342); its stickContentsChanged
            // reaches mediaCtrl through StickJobs, page or none.
            Component.onDestruction: StickJobs.close(controller)
            onFormatUsbRequested: stackView.push(formatUsbPageComponent)
            onLibraryHealthRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(libraryHealthHubPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
                hubLabel: "Restore a Stick Backup",
            })
        }
    }

    Component {
        id: backupsPageComponent
        BackupsPage {
            id: backupsPage
            // The folder goes through the page, which hands it on after this
            // stick's archive -- see BackupsPage.backupDirectory.
            controller: FullBackupsController {}
            backupDirectory: appSettingsCtrl.stickBackupDirectory
            mediaController: mediaCtrl
            // Opened from Home, where the backup becomes a row, and on
            // from there into Browse Library.
            onBrowseRequested: (archivePath) => {
                stackView.pop(null);
                stackView.get(0).openBackupArchive(archivePath);
            }
            // Straight to the restore page with this archive chosen, and
            // the drive it came from if that drive is plugged in. Nothing
            // is written until that page's own preview and confirmation.
            onRestoreRequested: (archivePath, mountPoint, label) => window.openRestoreStickBackup({
                preselectedArchivePath: archivePath,
                preselectedMountPoint: mountPoint,
                preselectedLabel: label,
                // The stick this list was opened for, if any; `label` is
                // only the stick the archive came from.
                stickLabel: backupsPage.stickLabel,
                hubLabel: "Manage Backups",
            })
        }
    }

    Component {
        id: metadataBackupPageComponent
        MetadataBackupPage {
            appSettingsController: appSettingsCtrl
            // For the source picker: every stick with a library on it,
            // plus the store itself.
            mediaController: mediaCtrl
            // For the opened row's waveform, read from the stick.
            playbackController: playbackCtrl
            // The link in the page's first line. Pushed with this same
            // stick, because "restore to any stick" starts with the one
            // you are already looking at.
            onMetadataRestoreRequested: stackView.push(metadataRestorePageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
                libraryId: libraryId,
                hubLabel: "Metadata Backup",
            })
        }
    }

    Component {
        id: metadataRestorePageComponent
        MetadataRestorePage {
            // For the opened row's waveform, read from the stick: the
            // backup holds none.
            playbackController: playbackCtrl
            // So the playlist picker opens on the last playlist picked.
            appSettingsController: appSettingsCtrl
        }
    }

    Component {
        id: aboutPageComponent
        AboutPage {
            updateChecker: updateCtrl
            onDonationRequested: stackView.push(donationPageComponent)
        }
    }

    Component {
        id: donationPageComponent
        DonationPage {}
    }
}
