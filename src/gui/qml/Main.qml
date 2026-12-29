// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Effects
import QtQuick.Layouts
import SeabassGui

ApplicationWindow {
    id: window
    width: 1100
    height: 720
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
        // Nothing moves through the queue while a library is being written.
        libraryBusy: EditSessionRegistry.anyWriting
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
        mediaController: mediaCtrl
    }

    // ---- Edit mode, window-level pieces (see docs/edit-mode-and-cancel.md) ----

    // Quitting with staged changes: save them or throw them away first.
    // While a save runs the window never closes, and it closes after Save
    // only when every change was saved (quitSavesEnded).
    property bool quitting: false
    onClosing: (close) => {
        if (window.quitting) {
            return;
        }
        if (EditSessionRegistry.anyWriting) {
            close.accepted = false;
            return;
        }
        if (EditSessionRegistry.anyDirty) {
            close.accepted = false;
            quitDialog.open();
        }
    }
    // Save on quit: how each stick's save ended, by library id, while the
    // saves the quit question started run. Then their results are shown one
    // after the other, and the window closes only when nothing is left
    // unsaved; otherwise it stays open and says which stick was not saved,
    // why, and what next. Nothing is discarded but by Discard Changes.
    property var quitResults: ({})
    property var quitToRead: []
    // Set while saveAll() starts the saves: a save refused at once ends
    // before the others have begun, and is no reason to decide yet.
    property bool quitSavesStarting: false
    // Decided once the event that ended a save is over: a page's own
    // handler of that end still sees Save on quit, and leaves the result to
    // the window.
    function quitSavesEnded() {
        Qt.callLater(window.decideQuitSaves);
    }
    function decideQuitSaves() {
        if (!EditSessionRegistry.quitAfterSave || window.quitSavesStarting || EditSessionRegistry.anyWriting) {
            return;
        }
        // Over: a later save of a page must not close the window.
        EditSessionRegistry.quitAfterSave = false;
        const unsaved = EditSessionRegistry.dirtySessions().map((one) => one.libraryId);
        const results = Object.entries(window.quitResults);
        // A stick not saved has its line in quitNotSavedDialog.
        let toRead = results.filter(([id, summary]) => (summary.skipped ?? 0) > 0 || (summary.warning ?? "").length > 0
                                    || ((summary.error ?? "").length > 0 && unsaved.indexOf(id) < 0));
        if (toRead.length === 0 && unsaved.length === 0) {
            toRead = results.slice(-1);
        }
        window.quitToRead = toRead.map(([id, summary]) => results.length < 2 ? summary
            : Object.assign({}, summary, {stick: window.quitStickName(EditSessionRegistry.sessionFor(id)?.stickLabel ?? "")}));
        window.showNextQuitSummary();
    }
    function quitStickName(label) {
        return label.length > 0 ? "USB stick " + label : "The USB stick";
    }
    function showNextQuitSummary() {
        if (window.quitToRead.length > 0) {
            const next = window.quitToRead[0];
            window.quitToRead = window.quitToRead.slice(1);
            quitSummaryDialog.show(next);
            return;
        }
        const results = window.quitResults;
        window.quitResults = ({});
        const unsaved = EditSessionRegistry.dirtySessions();
        if (unsaved.length === 0) {
            window.quitNow();
            return;
        }
        quitNotSavedDialog.headline = "Seabass is still open: "
            + (unsaved.length === 1 ? "one USB stick was not saved." : unsaved.length + " USB sticks were not saved.");
        quitNotSavedDialog.detailText = unsaved.map((one) => {
            const summary = results[one.libraryId] ?? {};
            const why = (summary.error ?? "").length > 0 ? summary.error.replace(/[.\s]+$/, "")
                : summary.cancelled === true ? "the save was cancelled" : "it was not saved";
            return window.quitStickName(one.stickLabel) + ": " + why + ".";
        }).join("\n") + "\n\nThe changes are still staged. To try again, close the window and choose Save. "
            + "To close Seabass without them, close the window and choose Discard Changes.";
        quitNotSavedDialog.open();
    }
    function quitNow() {
        window.quitting = true;
        window.close();
    }

    UnsavedChangesDialog {
        id: quitDialog
        objectName: "quitDialog"
        title: "Unsaved changes"
        message: "You have made changes to your library that are not saved to the USB stick yet."
        saveText: "Save"
        discardText: "Discard Changes"
        onSaveRequested: {
            window.quitResults = ({});
            EditSessionRegistry.quitAfterSave = true;
            window.quitSavesStarting = true;
            EditSessionRegistry.saveAll();
            window.quitSavesStarting = false;
            window.quitSavesEnded();
        }
        onDiscardRequested: {
            EditSessionRegistry.discardAll();
            window.quitNow();
        }
    }

    OperationSummaryDialog {
        id: quitSummaryDialog
        objectName: "quitSummaryDialog"
        // Once this one has closed: the next opens the same dialog.
        onAccepted: Qt.callLater(window.showNextQuitSummary)
    }

    MessageDialog {
        id: quitNotSavedDialog
        objectName: "quitNotSavedDialog"
        severity: SeabassDialog.Warning
        title: "Not everything was saved"
        showReject: false
        acceptText: "OK"
    }

    // A direct writer (backup, clone, restore, format, ...) was refused
    // because the library is a stick backup being browsed. Shown here,
    // registry-level, because the refusal can come from any page.
    MessageDialog {
        id: directWriteRefusedDialog
        objectName: "directWriteRefusedDialog"
        property string reason: ""
        severity: SeabassDialog.Warning
        closePolicy: Popup.NoAutoClose
        title: "This library is read-only"
        headline: directWriteRefusedDialog.reason
        detailText: "Nothing was changed."
        showReject: false
        acceptText: "Understood"
    }
    Connections {
        target: EditSessionRegistry
        function onDirectWriteRefused(libraryId, reason) {
            directWriteRefusedDialog.reason = reason;
            directWriteRefusedDialog.open();
        }
        function onSaveFinished(libraryId, summary) {
            if (EditSessionRegistry.quitAfterSave) {
                window.quitResults[libraryId] = summary;
                window.quitSavesEnded();
            }
        }
    }

    // The stick a library is being edited on was pulled: global, so it
    // shows whatever page is up.
    StickRemovedDialog {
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
    // the page happens to carry -- the three names below are the only
    // spellings in use, and a page with none of them is not referencing
    // a stick.
    function currentPageStickPath() {
        var page = stackView.currentItem;
        if (!page) {
            return "";
        }
        var candidates = [page.rekordboxPath, page.enginePath, page.pioneerRoot];
        for (var i = 0; i < candidates.length; ++i) {
            if (typeof candidates[i] === "string" && candidates[i].length > 0) {
                return candidates[i];
            }
        }
        return "";
    }

    // Tells the registry which sticks the open pages read, every page in the
    // stack: going back shows the rows of the one underneath (#626).
    function noteOpenPages() {
        const pages = [];
        for (let i = 0; i < stackView.depth; ++i) {
            const page = stackView.get(i, StackView.DontLoad);
            if (!page) {
                continue;
            }
            for (const path of [page.rekordboxPath, page.enginePath, page.pioneerRoot, page.sourceRekordboxPath,
                                page.sourceEnginePath, page.targetMountPoint]) {
                if (typeof path === "string" && path.length > 0) {
                    pages.push({page: page, path: path, label: mediaCtrl.stickLabelForPath(path)});
                }
            }
        }
        EditSessionRegistry.setOpenPages(pages);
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
        // Something is there, but not the stick a page was opened for: the
        // notice stays, or comes up if nobody saw the first one go (#626).
        const swapped = EditSessionRegistry.swappedStick();
        const anotherStick = swapped.label !== undefined;
        if (!anotherStick && (path.length === 0 || mediaCtrl.pathIsPresent(path))) {
            // Also the way out: plugging the stick back in closes this
            // by itself, rather than leaving a stale warning to dismiss.
            stickGoneDialog.close();
            return;
        }
        stickGoneDialog.anotherStick = anotherStick;
        if (anotherStick) {
            window.stickGoneLabel = swapped.label;
        }
        if (!stickGoneDialog.opened) {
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
            }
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
            }
            window.checkCurrentPageStick();
        }
    }

    MessageDialog {
        id: stickGoneDialog
        objectName: "stickGoneDialog"
        severity: SeabassDialog.Warning
        closePolicy: Popup.NoAutoClose
        // Another stick is where this page's was (#626): what the page shows
        // is not on it, and the only way on is the stick list.
        property bool anotherStick: false
        title: stickGoneDialog.anotherStick ? "Another USB stick" : "USB stick removed"
        headline: (window.stickGoneLabel.length > 0
                    ? "USB stick " + window.stickGoneLabel : "The USB stick")
            + (stickGoneDialog.anotherStick
               ? " this page is reading has been removed, and another stick is in its place."
               : " this page is reading has been removed.")
        detailText: stickGoneDialog.anotherStick
            ? "What this page shows is not on the stick that is there now, so nothing can be changed from here. Go "
                + "back to the stick list and open that stick from there. Or plug the first one back in to carry on."
            : "Nothing was being written, so nothing is damaged. Plug the stick back in to carry "
                + "on, or go back to the stick list."
        acceptText: "Back to the stick list"
        showReject: false
        onAccepted: stackView.pop(null)
    }

    // The stick is there, but a player or rekordbox wrote to it since the
    // pages read it (#627).
    StickChangedDialog {
        pages: stackView
        stickAwayExpected: window.currentPageExpectsStickAway()
    }
    Binding {
        target: EditSessionRegistry
        property: "stickAwayExpected"
        value: window.currentPageExpectsStickAway()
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

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        // Pages cross-fade as one tool gives way to the next.
        FadeStackView {
            id: stackView
            Layout.fillWidth: true
            Layout.fillHeight: true
            initialItem: stickListPageComponent
        }

        PlayerBar {
            Layout.fillWidth: true
            visible: playbackCtrl.hasTrack
            controller: playbackCtrl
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

    // Shared by the stick list and every stick's Backups page: what each
    // mounted stick's backup situation is, gathered once per stick.
    BackupAdvisorController {
        id: backupAdvisorCtrl
        backupDirectory: appSettingsCtrl.stickBackupDirectory
    }

    // The window's own header row: the home's menu, About, Preferences
    // and Support, laid over the page stack so it stays still while pages
    // slide. From the home a button pushes its page; from one of those
    // pages it replaces it, so Back still leads home.
    AppHeaderOverlay {
        id: appHeader
        objectName: "appHeader"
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
            onBrowseRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(scanPageComponent, {
                stickLabel: stickLabel,
                rekordboxPath: rekordboxPath,
                enginePath: enginePath,
            })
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
            onAppSettingsRequested: stackView.push(appSettingsPageComponent)
            onFullStickBackupRequested: (stickLabel, rekordboxPath, enginePath) => stackView.push(stickBackupPageComponent, {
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
            onRestoreStickBackupRequested: (mountPoint, devicePath, archivePath, stickLabel) => stackView.push(restoreStickBackupPageComponent, {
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
            appSettingsController: appSettingsCtrl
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
        id: trackDetailPageComponent
        TrackDetailPage {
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
            controller: RecordingsController {}
            playbackController: playbackCtrl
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
            onBackupRequested: (mountPoint) => stackView.push(stickBackupPageComponent, {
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
                hubLabel: "Sync after Rekordbox Export",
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
            controller: StickBackupController {}
            // This page shows the live "X is running" status itself, so
            // it keeps the guard polling while it is open.
            conflictingSoftware: djGuardCtrl.conflictingSoftware
            Component.onCompleted: djGuardCtrl.addWatcher()
            Component.onDestruction: djGuardCtrl.removeWatcher()
            onRestoreRequested: (stickLabel, stickRoot, archivePath) => stackView.push(restoreStickBackupPageComponent, {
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
            controller: RestoreStickBackupController {
                defaultBackupDirectory: appSettingsCtrl.stickBackupDirectory
                // A restore rewrites the stick's whole library. The
                // controller invalidates the catalog cache, but that only
                // stops the stale answer being handed out again -- Home
                // reads on detect(), so without this it went on showing
                // the track counts the stick had before the restore.
                onStickContentsChanged: mediaCtrl.detect()
            }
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
            onRestoreRequested: (archivePath, mountPoint, label) => stackView.push(restoreStickBackupPageComponent, {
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
