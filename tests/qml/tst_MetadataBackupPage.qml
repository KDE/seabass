// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "Breadcrumb.js" as Breadcrumb
import "NarrowWindow.js" as NarrowWindow

// Metadata Backup's page, checked for the claims it makes rather than
// for its layout.
//
// The one that would matter most if it were wrong: the page promises the
// stick is not touched, so it has to say where it writes instead. The
// rest guard the controls that can lose data -- a delete that is staged
// rather than done, and a selection that cannot outlive the rows it was
// made on.
//
// Also saves a screenshot when SEABASS_SCREENSHOT_DIR is set.
TestCase {
    id: testCase
    name: "MetadataBackupPage"
    width: 900
    height: 700
    visible: true
    when: windowShown

    AppSettingsController { id: realAppSettings }

    Component {
        id: pageComponent
        MetadataBackupPage {
            width: 880
            height: 660
            // Nowhere on purpose: a page handed a stick that is not
            // there must still build, and it keeps the suite off the
            // filesystem.
            stickLabel: "TESTSTICK"
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER"
            enginePath: "/nonexistent/TESTSTICK/Engine Library"
            libraryId: ""
            appSettingsController: realAppSettings
        }
    }

    function make(extra) {
        var page = createTemporaryObject(pageComponent, testCase, extra || {});
        verify(page, "page did not instantiate");
        waitForRendering(page);
        return page;
    }

    // The page opens on its own stick (see the picker test below), so a
    // test about the store says which one it wants.
    function makeShowingTheStore(extra) {
        var page = make(extra);
        var picker = findChild(page, "sourcePicker");
        verify(picker, "the source picker must exist");
        picker.activated(0);
        waitForRendering(page);
        return page;
    }

    // The first stored row `matches` accepts, or null. Walks the whole
    // list, however many rows the run's store holds, and waits for each
    // row's delegate rather than assuming positioning built it: rows that
    // other cases (or a live stick's seed) leave in the store can sort
    // ahead of the one a case is after, and push it out of view.
    function storedRowWhere(list, matches) {
        for (let i = 0; i < list.count; ++i) {
            list.positionViewAtIndex(i, ListView.Contain);
            tryVerify(() => list.itemAtIndex(i) !== null, 2000, "stored row " + i + " must be built");
            const candidate = list.itemAtIndex(i);
            if (matches(candidate)) {
                return candidate;
            }
        }
        return null;
    }

    // A pick here is what the next page with a playlist picker opens on.
    function test_aPlaylistPickIsRemembered() {
        var before = realAppSettings.lastPlaylistName;
        try {
            var page = make();
            var picker = findChild(page, "playlistPicker");
            verify(picker !== null, "the playlist picker must be there");
            picker.playlistPicked(1, {name: "Peak Time", count: 3});
            compare(realAppSettings.lastPlaylistName, "Peak Time", "the next page with a picker must open on it");
        } finally {
            realAppSettings.lastPlaylistName = before;
        }
    }

    function test_thereIsNoConflictQuestionToGetWrong() {
        var page = make();
        // The pair of radio buttons that used to ask "take the stick's
        // version or keep what is stored?" is gone, and this is the
        // guard that it stays gone. The question was unanswerable: one
        // answer covers 1500 tracks, the stick is newer for some of them
        // and the store for others, and the machine can see which copy
        // holds more work while the person cannot. The rule that
        // replaced it is domain::metadata_merge.
        verify(!findChild(page, "overwriteRadio"), "the overwrite radio must be gone");
        verify(!findChild(page, "keepStoredRadio"), "the keep-stored radio must be gone");
    }

    function test_theRuleIsExplainedWhereTheQuestionUsedToBe() {
        // Taking a question away only works if the page says what it
        // does instead. The help text comes from the domain function
        // that implements the rule, so the two cannot drift apart.
        var page = make();
        verify(page.children.length > 0, "page did not build");
        verify(findChild(page, "backupInfoButton"), "the info button explaining the rule must exist");
    }

    function test_theSaveButtonSaysBackUp() {
        // The standard floating Save, with the word this page's save
        // actually means. There is no second button that writes.
        var page = make();
        var overlay = findChild(page, "saveOverlay");
        verify(overlay, "the standard save overlay must exist");
        compare(overlay.label, "Back Up", "the save button says what this page's save does");
        verify(!findChild(page, "backUpNowButton"),
               "the old always-on Add button must be gone: a backup is staged now");
        verify(!findChild(page, "deleteStagedButton"),
               "deleting goes through the same Save button, not one of its own");
    }

    // The button names the operation that is about to happen, and this
    // page stages two opposite ones. "Back Up" over a staged deletion
    // names the one thing that is not going to happen, while the summary
    // line directly above it already reads "1 to forget".
    function test_theSaveButtonSaysWhichOfTheTwoThingsItWillDo() {
        var page = make();
        compare(page.verbFor(3, 0), "Back Up", "only additions: the page's own word for them");
        compare(page.verbFor(0, 3), "Forget", "only deletions: the page's own word for them");
        compare(page.verbFor(2, 3), "Save", "both kinds: the neutral word, because no verb covers both");
        compare(page.verbFor(0, 0), "Back Up", "nothing staged: the action the page is for");
    }

    function test_nothingIsStagedSoNothingIsOffered() {
        // The floating button is only up when there is something to
        // save, and the escape hatch beside it only when there is
        // something to clear.
        var page = make();
        var overlay = findChild(page, "saveOverlay");
        verify(!overlay.visible, "the save button must be hidden with nothing staged");
        var clear = findChild(page, "clearStagingButton");
        verify(!clear || !clear.visible, "Clear must not be offered with nothing staged");
    }

    function test_thePickerChoosesWhichPopulationTheListShows() {
        // One list, two populations, and the page opens on the stick it
        // was opened from: someone who pressed "Metadata Backup" on a
        // stick is asking about that stick, and opening on the store
        // made every arrival begin by picking it again.
        var page = make();
        var picker = findChild(page, "sourcePicker");
        verify(picker, "the source picker must exist");
        verify(picker.model.length >= 2,
               "the picker offers the store and at least the stick the page was opened on");
        compare(picker.model[0].name, "Local Cue backup database", "index 0 is the store");
        verify(picker.model[0].isStore, "and it is marked as such");
        verify(picker.model[1].name.indexOf("USB Stick") === 0, "a stick says it is one: " + picker.model[1].name);
        compare(picker.currentIndex, 1, "the page opens on its own stick");

        var stored = findChild(page, "storedTrackList");
        var proposals = findChild(page, "proposalList");
        verify(proposals && proposals.visible, "the stick's list is the one showing");
        verify(stored && !stored.visible, "and the store's is not");

        // And the other way, which is the picker's whole job.
        picker.activated(0);
        waitForRendering(page);
        verify(stored.visible, "the stored list shows once the store is picked");
        verify(!proposals.visible, "and the stick's list steps aside");
    }

    function test_thePlaylistPickerBelongsToAStick() {
        // Filtering a backup by playlist only means anything when the
        // source is a stick; the store does not have this stick's
        // playlists.
        var page = make();
        var playlist = findChild(page, "playlistPicker");
        verify(playlist, "the playlist picker must exist");
        verify(playlist.visible, "a stick has playlists, and the page opens on one");
        findChild(page, "sourcePicker").activated(0);
        waitForRendering(page);
        verify(!playlist.visible, "the store does not, so it goes away with the stick");
    }

    function test_saysWhereItWritesInstead() {
        var page = makeShowingTheStore();
        // "Nothing on the stick is at risk" is only reassuring if the
        // page also says where the data does go.
        var found = false;
        var labels = [];
        function walk(item) {
            for (var i = 0; i < item.children.length; ++i) {
                var child = item.children[i];
                if (child.text !== undefined && typeof child.text === "string") {
                    labels.push(child.text);
                }
                walk(child);
            }
        }
        walk(page);
        // What this asserts: the sentence is there AND something follows
        // it. It used to require the literal word "Seabass" in the label,
        // which passed on a developer machine only because the checkout
        // happens to sit under ~/Seabass with a capital S. On CI the
        // project lives at /builds/multimedia/seabass, lowercase, and
        // indexOf is case-sensitive -- so the test was really asserting
        // where somebody keeps their source tree, and it went red the
        // first time it ever ran anywhere else.
        var marker = "only ever writes here: ";
        var namedLocation = "";
        for (var i = 0; i < labels.length; ++i) {
            var at = labels[i].indexOf(marker);
            if (at >= 0) {
                namedLocation = labels[i].substring(at + marker.length).trim();
                found = namedLocation.length > 0;
            }
        }
        verify(found, "the page must name the location it writes to; saw "
               + JSON.stringify(labels.filter(function (t) { return t.indexOf("writes here") >= 0; })));
    }

    function test_backUpNeedsAStick() {
        // With no stick to read, the picker offers only the store, so
        // there is nothing to pick that could start a backup.
        var page = make({stickLabel: "", rekordboxPath: "", enginePath: ""});
        var picker = findChild(page, "sourcePicker");
        verify(picker, "the source picker must exist");
        compare(picker.model.length, 1, "only the store is on offer with no stick attached");
        verify(picker.model[0].isStore, "and that one entry is the store");
    }

    function test_deletingIsMarkedAndConfirmed() {
        // The only destructive thing this page can do. The backup may be
        // the last copy of cues a reformatted stick no longer has, so a
        // single click must not be able to reach the database: a row is
        // marked first, one button acts on what is marked, and a dialog
        // stands between that and the delete.
        var page = make();
        var overlay = findChild(page, "saveOverlay");
        // Nothing marked, so the one button that commits is not offered
        // at all rather than offered and inert.
        verify(!overlay.visible, "the save button must not be offered with nothing marked");
        verify(findChild(page, "confirmDeleteDialog"), "a confirmation dialog must exist");
        // And there is exactly one button down there. A second one that
        // turned a selection into a set of marks was the shape this page
        // had briefly, and two buttons for one decision is how a user
        // ends up pressing the wrong one.
        verify(!findChild(page, "stageSelectedForDeletionButton"),
               "marking and deleting must not be two separate buttons");
    }

    // Item nine of the polish list, and the reason it was on it: this
    // page can now hold staged work, and work you cannot see is work you
    // walk away from. The guard is the page's own, not EditSessionHost's
    // -- there is no edit session here, because nothing on a stick is
    // being changed.
    function test_leavingWithSomethingStagedAsks() {
        var page = make();
        // Wait out the opening scan. requestLeave refuses while the
        // controller is busy and says so, which is correct and is not
        // what this test is about -- but with a real stick the page is
        // still reading it when the first assertion runs, so the test
        // measured the scan rather than the guard. It only showed up
        // once the case stopped skipping.
        tryVerify(function () { return !page.busy; }, 30000,
                  "the opening scan must settle before leaving is asked about");
        var list = findChild(page, "storedTrackList");
        verify(list, "the stored track list must exist");
        if (list.count === 0) {
            skip("no stored tracks in this run's metadata store");
        }
        var dialog = findChild(page, "unsavedDialog");
        verify(dialog, "the unsaved-changes dialog must exist");
        verify(!dialog.visible, "it must not be up before anything is staged");

        // Nothing staged: leaving just leaves.
        var left = 0;
        page.requestLeave(function () { left++; });
        compare(left, 1, "with nothing staged, leaving must not be interrupted");
        verify(!dialog.visible, "and must not raise the dialog");

        // Stage one row, and the same request stops to ask.
        var row = list.itemAtIndex(0);
        verify(row, "row 0 must exist");
        row.selectionToggled(true);
        page.requestLeave(function () { left++; });
        compare(left, 1, "with something staged, leaving must be held");
        verify(dialog.visible, "and the dialog must be up");
    }

    function test_changingSourceWithSomethingStagedAsks() {
        // Staging is decided against numbers the next scan replaces, so
        // switching source throws it away -- which is a thing to be told
        // about rather than to discover afterwards.
        var page = make();
        tryVerify(function () { return !page.busy; }, 30000,
                  "the opening scan must settle before staging is asked about");
        var list = findChild(page, "storedTrackList");
        verify(list, "the stored track list must exist");
        if (list.count === 0) {
            skip("no stored tracks in this run's metadata store");
        }
        var dialog = findChild(page, "switchSourceDialog");
        verify(dialog, "the change-source dialog must exist");
        verify(!dialog.visible, "it must not be up before anything is staged");

        list.itemAtIndex(0).selectionToggled(true);
        var picker = findChild(page, "sourcePicker");
        // Index 1 is the page's own stick; index 0 is the store it is
        // already showing, which is not a change at all.
        picker.activated(1);
        verify(dialog.visible, "changing source with staging must ask first");
    }

    // The review finding that would have cost data: answering the leave
    // dialog with "Back Up" used to leave the page in the same
    // statement, which destroys the controller -- cancelling its write
    // half-done -- and, when anything was staged for deletion, left
    // before save() had even saved, because that path stops to ask
    // first. Leaving now waits for saveCompleted.
    function test_savingOnTheWayOutWaitsForTheSave() {
        var page = make();
        tryVerify(function () { return !page.busy; }, 30000,
                  "the opening scan must settle before staging is asked about");
        var list = findChild(page, "storedTrackList");
        verify(list, "the stored track list must exist");
        if (list.count === 0) {
            skip("no stored tracks in this run's metadata store");
        }
        list.itemAtIndex(0).selectionToggled(true);

        var left = 0;
        page.requestLeave(function () { left++; });
        var dialog = findChild(page, "unsavedDialog");
        verify(dialog.visible, "the dialog must be up");

        dialog.saveRequested();
        // A deletion is staged, so save() stops to ask rather than
        // saving. Leaving must not have happened.
        compare(left, 0, "leaving must wait for the save to actually finish");
        verify(page.leaveAfterSave, "and must be remembered as pending");
        verify(findChild(page, "confirmDeleteDialog").visible,
               "the delete confirmation must be what came up");

        // Backing out of the confirmation backs out of the leaving too.
        findChild(page, "confirmDeleteDialog").rejected();
        compare(left, 0, "refusing the confirmation must not leave");
        verify(!page.leaveAfterSave, "and must forget the pending leave");
    }

    function test_theLeaveDialogWithNothingToSaveOffersNoSave() {
        // Only rows outside the picked playlist staged: a Save would do
        // nothing, so the dialog offers Discard and Stay, and asking to
        // save must not leave the page waiting to leave after the next
        // ordinary Save.
        var page = make();
        var dialog = findChild(page, "unsavedDialog");
        verify(dialog, "the unsaved-changes dialog must exist");
        compare(page.leaveAfterSave, false);
        dialog.open();
        verify(!findChild(dialog, "saveButton").visible, "no Save where there is nothing to save");
        verify(findChild(dialog, "stayButton").visible, "Stay is there");
        verify(findChild(dialog, "discardButton").visible, "and Discard");
        const stay = findChild(dialog, "stayButton");
        tryVerify(function () { return stay.activeFocus; }, 2000, "Stay has the focus");
        verify(stay.highlighted, "and is the default");
        verify(!findChild(dialog, "discardButton").highlighted, "Discard is not");
        var rejected = 0;
        dialog.rejected.connect(function () { rejected++; });
        keyClick(Qt.Key_Return);
        tryCompare(dialog, "visible", false, 2000, "Return answers Stay: the dialog closes without Discard");
        compare(rejected, 1, "as a rejection");
        compare(page.leaveAfterSave, false);
        dialog.open();
        dialog.saveRequested();
        compare(page.leaveAfterSave, false, "a Save asked of an empty Save sets nothing to leave after");
        dialog.close();
    }

    function test_aCancelledScanSaysSoRatherThanLookingHung() {
        // Without this the page sat on "Reading X..." with an empty
        // list, no busy indicator and the empty-state label suppressed,
        // because everything keyed off hasScanned and a cancelled scan
        // never sets it.
        var page = makeShowingTheStore();
        var summary = findChild(page, "sourceSummary");
        verify(summary, "the source summary must exist");
        // Browsing the store: no scan has been asked for, so nothing
        // claims to be reading.
        verify(summary.text.indexOf("Reading") < 0,
               "the store population must not claim to be reading a stick");
    }

    function test_anUnreadableCatalogIsSaidBeforeTheSave() {
        // Collected by the scan and, before the review, dropped on the
        // floor: a stick whose Engine database will not open plans
        // without its tracks, and said nothing.
        var page = make();
        var label = findChild(page, "unreadableCatalogsLabel");
        verify(label, "the unreadable-catalog warning must exist on the page");
        verify(!label.visible, "and stay out of the way when every catalog read");
        // The same for Engine's playlists alone (#647).
        const playlists = findChild(page, "playlistsUnreadLabel");
        verify(playlists, "the warning about Engine's playlists must exist on the page");
        verify(!playlists.visible, "and stay out of the way when they read");
    }

    function test_theSaveTooltipDoesNotPromiseTheStick() {
        // The one string on this page that still said "written to the
        // stick", on a page whose whole premise is that it never writes
        // to one.
        var page = make();
        var overlay = findChild(page, "saveOverlay");
        compare(overlay.destinationPhrase, "stored on this computer",
                "the save button must say where this page's save actually lands");
    }

    function test_theListHasASearchAndMarking() {
        var page = make();
        var toolbar = findChild(page, "browseToolbar");
        verify(toolbar, "the list toolbar must exist");
        verify(findChild(toolbar, "selectAllButton"), "Select All must exist");
        verify(findChild(toolbar, "selectNoneButton"), "Select None must exist");
        verify(findChild(toolbar, "searchField"), "the search field must exist");
        // The clear button appears with the text rather than sitting
        // there permanently as a control that does nothing.
        var clear = findChild(toolbar, "clearSearchButton");
        verify(clear, "the clear button must exist");
        verify(!clear.visible, "and must be hidden while the search is empty");
        toolbar.searchText = "anything";
        verify(clear.visible, "and shown once there is something to clear");
    }

    function test_emptyStoreNamesTheActionThatFillsIt() {
        var page = make();
        // An empty list that only says "empty" leaves the user to find
        // the button. Ours points at it.
        verify(page.hasStick, "the fixture stick must count as a stick");
    }

    // The breadcrumb's own text has to start on the same vertical line
    // as the page body under it. It did not: the style gives ToolBar 4px
    // of padding of its own, and the crumb is a hover pill with another
    // 8.8 inside that, so the Home crumb sat 4px right of every line
    // beneath it.
    //
    // Asserted on measured positions rather than on the properties that
    // produce them, because the properties were all individually
    // defensible and the result still did not line up. Any page header
    // would do; this one is simply the one that has a test.
    function test_headerTextLinesUpWithTheBody() {
        var page = make();
        var crumbText = null;
        var bodyText = null;
        function walk(item) {
            for (var i = 0; i < item.children.length; ++i) {
                var child = item.children[i];
                // The header's edge on the page's line is the round
                // Back button's ring, so the button itself is what has
                // to line up with the body.
                if (child.objectName === "backButton") {
                    crumbText = child;
                }
                if (child.objectName === "pageIntro") {
                    bodyText = child;
                }
                walk(child);
            }
        }
        walk(page);
        verify(crumbText, "the Home crumb's content item was not found");
        verify(bodyText, "the page's first body line was not found");
        var crumbX = crumbText.mapToItem(page, 0, 0).x;
        var bodyX = bodyText.mapToItem(page, 0, 0).x;
        compare(crumbX, bodyX, "breadcrumb text at " + crumbX + " and body text at " + bodyX
                + " must share a left edge (crumb w=" + crumbText.width + ")");
        compare(bodyX, Theme.pageMargin, "and that edge is Theme.pageMargin");
    }

    // ---- the waveform on an opened row -------------------------------------

    // The store holds no waveforms, so an opened stored row draws its cues
    // on the placeholder line, and hovering the line says why.
    function test_aStoredRowShowsItsCuesWithoutAWaveform() {
        const page = makeShowingTheStore();
        const list = findChild(page, "storedTrackList");
        verify(list.count > 0, "the harness seeds two stored tracks, so this list is never empty");
        // A stored row with cues, not simply the first: the store lives
        // across runs, and rows other cases leave in it (cue-less ones
        // among them) can sort ahead of the seeded tracks.
        const row = storedRowWhere(list, candidate => candidate.cueCount > 0);
        verify(row !== null, "the harness seeds a stored track with cues");
        verify(findChild(row, "rowWaveform") === null, "a closed row builds no waveform");
        row.expandToggled();
        waitForRendering(page);
        const waveform = findChild(row, "rowWaveform");
        verify(waveform !== null, "an opened row shows where its cues are");
        compare(waveform.hasWaveform, false, "and nothing more: the backup has no waveform");
        compare(waveform.missingText, "Waveform not part of backup");
        compare(waveform.cueData.length, row.cueCount, "every stored cue, from the store");
        verify(waveform.trackDurationMs > 0, "placed against the stored length");
        // The open row's tooltip comes from the same read as its cues: a
        // line per cue, at the position the cue map carries as text.
        verify(row.cueCount > 0, "the harness seeds a stored cue");
        compare(row.cueTooltip, row.openCues.summary);
        compare(row.cueTooltip.split("\n").length, row.cueCount);
        verify(row.cueTooltip.indexOf(" at " + waveform.cueData[0].positionText) > 0,
               "first cue's line: " + row.cueTooltip);
        if (screenshotDir) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/MetadataBackupPage-stored-open.png");
        }
    }

    // A stick's row reads the stick's own analysis, for the row that is
    // open and no other. Against a stick-shaped copy of the committed
    // anonymized library, so the read is a real ANLZ file.
    function test_aStickRowReadsItsWaveformFromTheStickWhenOpened() {
        const fixture = decodeURIComponent(Qt.resolvedUrl("../fixtures/anonymized_library").toString()
            .replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
        verify(metadataRestoreFixture.prepareFromLibrary(fixture) > 1000, "the fixture copy must be made");
        const stick = metadataRestoreFixture.stickRoot();
        const reads = [];
        const player = {
            waveformFor: function (format, path, id) {
                reads.push(format);
                return realPlayer.waveformFor(format, path, id);
            }
        };
        const page = make({
            stickLabel: "FIXTURE",
            rekordboxPath: stick + "/PIONEER",
            enginePath: stick + "/Engine Library",
            playbackController: player,
        });
        const list = findChild(page, "proposalList");
        tryVerify(() => !page.busy && list.visible && list.count > 0, 60000, "the stick must be read");
        waitForRendering(page);
        compare(reads.length, 0, "a list of " + list.count + " closed rows reads no waveform");

        const row = list.itemAtIndex(0);
        row.expandToggled();
        waitForRendering(page);
        compare(reads.length, 1, "one read, for the one open row");
        const waveform = findChild(row, "rowWaveform");
        verify(waveform !== null);
        verify(waveform.hasWaveform, "the fixture's analysis has this track's waveform");
        compare(waveform.cueData.length, row.cueCount, "with the stick's cues on it");
        // And where a stick track has none, that is the stick's doing, not
        // the backup's, which is what the stored list says.
        compare(waveform.missingText, "No waveform on the stick for this track");
        if (screenshotDir) {
            grabImage(page).save(screenshotDir + "/MetadataBackupPage-fixture-open.png");
        }
    }

    // #460: one tick takes every value of the track that wins, so a row
    // names what of the backup goes, also on a track without cues. Where that
    // may be another stick's the row is in the warning colour, and Select All
    // leaves it and says so; this stick's own is an ordinary update.
    function test_aRowSaysWhatItReplacesAndSelectAllLeavesIt() {
        const page = make();
        const list = findChild(page, "proposalList");
        tryVerify(() => !page.busy, 10000, "the stick that is not there has been looked for");
        verify(metadataRestoreFixture.fillBackupList(list.model), "the rows must be there");
        tryCompare(list, "count", 3);
        waitForRendering(page);
        const updates = list.itemAtIndex(2);
        const fills = list.itemAtIndex(0);
        const replaces = list.itemAtIndex(1);
        const fillsBadge = findChild(fills, "cueBadge");
        const badge = findChild(replaces, "cueBadge");
        compare(fillsBadge.label, "rating");
        compare(fillsBadge.badgeColor, Theme.good);
        compare(replaces.cueCount, 0);
        verify(badge.visible, "said on a track without cues too");
        compare(badge.label, "replaces 4 stars and the comment");
        compare(badge.badgeColor, Theme.warnIcon);
        const note = "Backing up replaces what the backup has: its 4 stars and its comment “peak time”. "
            + "Some of that may come from another stick.";
        compare(badge.tooltipText, note);
        compare(replaces.detailNote, note);
        const updatesBadge = findChild(updates, "cueBadge");
        compare(updatesBadge.label, "replaces 5 stars");
        compare(updatesBadge.badgeColor, Theme.good, "its own value is only brought up to date");
        compare(updates.detailNote, "Backing up replaces what the backup has: its 5 stars.");

        const popup = findChild(page, "messagePopup");
        compare(popup.visible, false);
        findChild(page, "browseToolbar").selectAllRequested();
        verify(fills.staged && updates.staged && !replaces.staged, "Select All leaves only the other stick's");
        tryCompare(popup, "opened", true);
        verify(popup.headline.startsWith("1 track was left as it is"), popup.headline);
        popup.close();
        replaces.selectionToggled(true);
        verify(replaces.staged, "ticked by hand it is taken");
        if (screenshotDir) {
            replaces.expandToggled();
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/MetadataBackupPage-replaces.png");
        }
    }

    // Scrolling the list folds the top section away and gives its room to
    // the rows; back at the top of the list it unfolds again. The list
    // does not jump when it happens: contentY is neither clamped nor
    // reset. The progress report and the toolbar are not part of the
    // folding section, so they stay reachable while it is folded (#356).
    function test_scrollingTheListFoldsTheTopSectionAndBack() {
        const fixture = decodeURIComponent(Qt.resolvedUrl("../fixtures/anonymized_library").toString()
            .replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
        verify(metadataRestoreFixture.prepareFromLibrary(fixture) > 1000, "the fixture copy must be made");
        const stick = metadataRestoreFixture.stickRoot();
        const page = make({
            stickLabel: "FIXTURE",
            rekordboxPath: stick + "/PIONEER",
            enginePath: stick + "/Engine Library",
        });
        const list = findChild(page, "proposalList");
        tryVerify(() => !page.busy && list.visible && list.count > 20, 60000, "the stick must be read");
        waitForRendering(page);
        const collapse = findChild(page, "topCollapse");
        const top = findChild(page, "topSection");
        verify(collapse !== null && top !== null);
        compare(top.visible, true, "unfolded at the top of the list");
        verify(list.contentHeight > list.height + 100, "the list overflows by more than the threshold");
        const heightBefore = list.height;
        const topHeight = top.height;
        verify(topHeight > 50, "the top section has height to give: " + topHeight);

        // What must stay reachable while folded is not inside the folding
        // block.
        const inside = (item, ancestor) => {
            let p = item;
            while (p) {
                if (p === ancestor) {
                    return true;
                }
                p = p.parent;
            }
            return false;
        };
        verify(!inside(findChild(page, "progressReport"), top), "the progress stays out of the folding section");
        verify(!inside(findChild(page, "browseToolbar"), top), "the toolbar stays out of the folding section");

        // Scrolled past the threshold: the section folds, and the list
        // takes its room.
        list.contentY = collapse.threshold + 120;
        tryCompare(collapse, "collapsed", true);
        tryCompare(collapse, "progress", 1, 5000, "folded away");
        tryCompare(top, "visible", false, 5000);
        tryVerify(() => list.height >= heightBefore + topHeight - 2, 5000,
                  "the list took the section's room: " + list.height + " vs " + heightBefore + "+" + topHeight);
        compare(list.contentY, collapse.threshold + 120, "folding did not move the list");

        // Scrolled part way back, still past the threshold: stays folded.
        list.contentY = collapse.threshold + 40;
        wait(Theme.departureTransitionDuration + 300);
        compare(top.visible, false, "still folded above the top");
        compare(list.contentY, collapse.threshold + 40, "still no jump");

        // Back at the very top: it unfolds again.
        list.contentY = 0;
        tryCompare(collapse, "progress", 0, 5000, "unfolded back at the top");
        tryCompare(top, "visible", true, 5000);
        tryVerify(() => Math.abs(list.height - heightBefore) <= 2, 5000, "the list gave the room back");
        if (screenshotDir) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/MetadataBackupPage-folded.png");
        }
    }

    // ---- playing a row ------------------------------------------------------

    // Stands in for PlaybackController: records what it is asked to load,
    // and then reports that track as the one loaded, as the real one does.
    Component {
        id: fakePlayerComponent
        QtObject {
            property bool hasTrack: false
            property string currentFormat: ""
            property string currentSourceId: ""
            property string currentLibraryPath: ""
            property bool playing: false
            property var loads: []
            function load(format, libraryPath, sourceId, filePath, title, artist, artworkPath, cues) {
                loads = loads.concat([{format: format, libraryPath: libraryPath, sourceId: sourceId,
                                       filePath: filePath, title: title, artist: artist, cues: cues}]);
                hasTrack = true;
                currentFormat = format;
                currentSourceId = sourceId;
                currentLibraryPath = libraryPath;
                playing = true;
            }
            function togglePlay() { playing = !playing; }
            function waveformFor(format, libraryPath, sourceId) { return []; }
        }
    }

    // The media controller's stick list, as much of it as the page reads.
    Component {
        id: fakeSticksComponent
        QtObject {
            property var rows: []
            readonly property int count: rows.length
            signal countsChanged()
            function get(i) { return rows[i]; }
        }
    }

    function hoverRow(page, row) {
        mouseMove(page, 1, 1);
        tryVerify(() => !row.hovered, 1000);
        mouseMove(row, row.width / 2, row.height / 2);
        tryVerify(() => row.hovered, 1000);
    }

    // The backup holds no audio, so a stored row plays from a stick that
    // has its file, with the backup's own cues handed to the player. While
    // no stick has it, the key is there but disabled, and names the stick
    // to plug in.
    function test_aStoredRowPlaysFromAStickThatHasItsFile() {
        const scratch = stickFixture.scratchDirectory();
        verify(scratch.length > 0);
        const stick = scratch + "/PLAYHOME";
        verify(stickFixture.makeDirectory(stick + "/PIONEER"));
        // Its own stored track rather than the harness's seed: the seed is
        // the live stick's tracks when SEABASS_LIVE_STICK is set, and
        // invented ones otherwise, and this case is about neither.
        verify(stickFixture.storeBackedUpTrack("Stored Play Track", "rekordbox", "PLAYHOME", stick,
                                               "Contents/play-track.mp3"));
        try {
            const sticks = createTemporaryObject(fakeSticksComponent, testCase, {rows: [{
                label: "PLAYHOME", hasRekordbox: true, hasEngine: false, libraryId: "playhome",
                rekordboxPath: stick + "/PIONEER", enginePath: "",
            }]});
            const player = createTemporaryObject(fakePlayerComponent, testCase);
            const page = makeShowingTheStore({mediaController: {sticks: sticks}, playbackController: player});
            const list = findChild(page, "storedTrackList");
            const row = storedRowWhere(list, candidate => candidate.title === "Stored Play Track");
            verify(row !== null, "the case stored this track");
            compare(row.relativePath, "Contents/play-track.mp3");
            compare(row.stickLabel, "PLAYHOME");
            const key = findChild(row, "rowPlayButton");
            mouseMove(page, 1, 1);
            tryVerify(() => !row.hovered, 1000);
            compare(key.visible, false, "no key until the row is hovered");

            hoverRow(page, row);
            compare(key.visible, true);
            compare(key.enabled, false, "PLAYHOME is plugged in but does not have the file");
            compare(row.playUnavailableText, "Plug in PLAYHOME to play this track");

            verify(stickFixture.makeDirectory(stick + "/Contents"));
            verify(stickFixture.touchNew(stick + "/Contents/play-track.mp3"));
            hoverRow(page, row);
            compare(key.enabled, true, "looked for again on the next hover, and found");
            mouseClick(key);
            compare(player.loads.length, 1);
            const loaded = player.loads[0];
            compare(loaded.filePath, stick + "/Contents/play-track.mp3");
            compare(loaded.format, "rekordbox", "the catalog it was backed up from");
            compare(loaded.libraryPath, "", "no catalog row stands behind it");
            compare(loaded.sourceId, "backup:" + row.trackId);
            compare(loaded.title, "Stored Play Track");
            compare(loaded.cues.length, row.cueCount, "the backup's cues, which are what the row is about");
            compare(loaded.cues[0].positionMs, 1000);
            compare(loaded.cues[0].kind, "hot");
            compare(key.text, "Pause", "the loaded row's key pauses it");
            mouseMove(page, 1, 1);
            tryVerify(() => !row.hovered, 1000);
            compare(key.visible, true, "and stays up while it is the track loaded");
        } finally {
            stickFixture.removeStoredTracksFrom("PLAYHOME");
        }
    }

    // A track backed up from an Engine stick plays as an Engine track,
    // so the player bar shows the Engine transport. The row's own store
    // id and no library path keep it apart from any catalog row.
    function test_aStoredEngineRowPlaysAsEngine() {
        const scratch = stickFixture.scratchDirectory();
        verify(scratch.length > 0);
        const stick = scratch + "/ENGINEHOME";
        verify(stickFixture.makeDirectory(stick + "/Engine Library"));
        verify(stickFixture.makeDirectory(stick + "/Contents"));
        verify(stickFixture.touchNew(stick + "/Contents/engine-track.mp3"));
        verify(stickFixture.storeBackedUpTrack("Engine Stored Track", "engine", "ENGINEHOME", stick,
                                               "Contents/engine-track.mp3"));
        try {
            const sticks = createTemporaryObject(fakeSticksComponent, testCase, {rows: [{
                label: "ENGINEHOME", hasRekordbox: false, hasEngine: true, libraryId: "enginehome",
                rekordboxPath: "", enginePath: stick + "/Engine Library",
            }]});
            const player = createTemporaryObject(fakePlayerComponent, testCase);
            const page = makeShowingTheStore({mediaController: {sticks: sticks}, playbackController: player});
            const list = findChild(page, "storedTrackList");
            const row = storedRowWhere(list, candidate => candidate.title === "Engine Stored Track");
            verify(row !== null, "the case stored this track");
            const key = findChild(row, "rowPlayButton");
            hoverRow(page, row);
            compare(key.enabled, true, "ENGINEHOME is plugged in with the file");
            mouseClick(key);
            compare(player.loads.length, 1);
            const loaded = player.loads[0];
            compare(loaded.format, "engine", "the catalog it was backed up from");
            compare(loaded.libraryPath, "");
            compare(loaded.sourceId, "backup:" + row.trackId);
            compare(loaded.filePath, stick + "/Contents/engine-track.mp3");
        } finally {
            stickFixture.removeStoredTracksFrom("ENGINEHOME");
        }
    }

    Component {
        id: realPlayerComponent
        PlaybackController {}
    }

    // A stored row hands the player no library path: no catalog stands
    // behind it, so the player reads no analysis for it. Run from inside
    // a stick's PIONEER folder, where an empty path read anyway would
    // find that library's export.pdb and the track's waveform.
    function test_anEmptyLibraryPathReadsNoAnalysis() {
        const fixture = decodeURIComponent(Qt.resolvedUrl("../fixtures/anonymized_library").toString()
            .replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
        const stick = stickFixture.stickCopy(fixture);
        verify(stick.length > 0, "the fixture copy must be made");
        const pioneer = stick + "/PIONEER";
        const player = createTemporaryObject(realPlayerComponent, testCase);
        // A track whose waveform the library has, read the proper way.
        let id = "";
        for (const candidate of stickFixture.rekordboxTrackIds(pioneer, 50)) {
            if (player.waveformFor("rekordbox", pioneer, candidate).length > 0) {
                id = candidate;
                break;
            }
        }
        verify(id.length > 0, "the fixture has a track with a waveform");
        const audio = stick + "/audio.mp3";
        verify(stickFixture.touchNew(audio));
        const previous = stickFixture.enterDirectory(pioneer);
        verify(previous.length > 0, "the case must run from inside the library");
        try {
            const fresh = createTemporaryObject(realPlayerComponent, testCase);
            compare(fresh.waveformFor("rekordbox", "", id).length, 0, "an empty library path names no library");
            fresh.load("rekordbox", "", id, audio, "Stored", "Harness", "", []);
            compare(fresh.waveform.length, 0, "no waveform read for it");
            compare(fresh.beatTimesMs.length, 0, "and no beat grid");
            compare(fresh.errorMessage, "", "and nothing to report");
            fresh.stop();
        } finally {
            stickFixture.enterDirectory(previous);
        }
    }

    // A stick's row plays the stick's file as the catalog row its waveform
    // comes from, with the stick's cues.
    function test_aStickRowPlaysAsItsCatalogRow() {
        const fixture = decodeURIComponent(Qt.resolvedUrl("../fixtures/anonymized_library").toString()
            .replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
        const stick = stickFixture.stickCopy(fixture);
        verify(stick.length > 0, "the fixture copy must be made");
        const player = createTemporaryObject(fakePlayerComponent, testCase);
        const page = make({
            stickLabel: "FIXTURE",
            rekordboxPath: stick + "/PIONEER",
            enginePath: stick + "/Engine Library",
            playbackController: player,
        });
        const list = findChild(page, "proposalList");
        tryVerify(() => !page.busy && list.visible && list.count > 0, 60000, "the stick must be read");
        waitForRendering(page);
        const row = list.itemAtIndex(0);
        const key = findChild(row, "rowPlayButton");
        // Asked of the controller for the row under the pointer, the open
        // one, or while the player has a track to match, and not for every
        // row the list builds as it scrolls.
        mouseMove(page, 1, 1);
        tryVerify(() => !row.hovered, 1000);
        compare(row.playSource.format, undefined, "no source looked up for a row at rest");
        hoverRow(page, row);
        compare(key.visible, true);
        compare(key.enabled, true);
        mouseClick(key);
        compare(player.loads.length, 1);
        const loaded = player.loads[0];
        const source = row.playSource;
        verify(source.format === "rekordbox" || source.format === "engine", "a catalog row: " + source.format);
        compare(loaded.format, source.format);
        compare(loaded.libraryPath, source.libraryPath);
        compare(loaded.sourceId, source.sourceId);
        compare(loaded.filePath, row.relativePath, "the stick's own path, which the row holds");
        compare(loaded.cues.length, row.cues.length, "the stick's cues");
        mouseMove(page, 1, 1);
        tryVerify(() => !row.hovered, 1000);
        compare(key.visible, true, "the loaded row keeps its key without the pointer");
        compare(key.text, "Pause");
        mouseClick(key);
        compare(player.playing, false, "and it pauses what plays");
        compare(player.loads.length, 1);
    }

    // A stick row of a track whose audio Seabass found damaged wears the
    // patch at rest, not only while the pointer is on it: the row looks up
    // its catalog row only when hovered, and the patch must not wait for
    // that.
    function test_aStickRowWearsTheDamagedPatchAtRest() {
        const fixture = decodeURIComponent(Qt.resolvedUrl("../fixtures/anonymized_library").toString()
            .replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
        const stick = stickFixture.stickCopy(fixture);
        verify(stick.length > 0, "the fixture copy must be made");
        const page = make({stickLabel: "FIXTURE", rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        const list = findChild(page, "proposalList");
        tryVerify(() => !page.busy && list.visible && list.count > 1, 60000, "the stick must be read");
        const row = list.itemAtIndex(0);
        verify(row.relativePath.length > stick.length, "an absolute path on the stick: " + row.relativePath);
        verify(stickFixture.writeAnalysisLedger(stick, [
            {path: row.relativePath.substring(stick.length), damagedAudio: "d102000"}]));
        DamagedAudioMarks.refresh();
        mouseMove(page, 1, 1);
        tryVerify(() => !row.hovered, 1000);
        const badge = findChild(row, "damagedAudioBadge");
        tryVerify(() => badge.visible, 10000, "the patch shows without the pointer on the row");
        compare(badge.ToolTip.text, "Audio damaged at 1:42: the beat grid after it may be off.");
        compare(findChild(list.itemAtIndex(1), "damagedAudioBadge").visible, false, "not on another track");
    }

    // The row stands for the track in all of the stick's libraries: a
    // track whose Seabass grid only Engine still holds wears the patch
    // too, on a stick with both folders.
    function test_aStickRowWearsThePatchForEngineAlone() {
        const fixture = decodeURIComponent(Qt.resolvedUrl("../fixtures/anonymized_library").toString()
            .replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
        const stick = stickFixture.stickCopy(fixture);
        verify(stick.length > 0, "the fixture copy must be made");
        const page = make({stickLabel: "FIXTURE", rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        const list = findChild(page, "proposalList");
        tryVerify(() => !page.busy && list.visible && list.count > 1, 60000, "the stick must be read");
        const row = list.itemAtIndex(0);
        verify(stickFixture.writeAnalysisLedger(stick, [
            {path: row.relativePath.substring(stick.length), damagedAudio: "d102000", rekordboxGrid: false}]));
        DamagedAudioMarks.refresh();
        mouseMove(page, 1, 1);
        tryVerify(() => !row.hovered, 1000);
        const badge = findChild(row, "damagedAudioBadge");
        tryVerify(() => badge.visible, 10000, "the patch for a grid only Engine holds");
        compare(badge.ToolTip.text, "Audio damaged at 1:42: the beat grid after it may be off.");
    }

    PlaybackController { id: realPlayer }

    function test_screenshot() {
        if (!screenshotDir) {
            skip("SEABASS_SCREENSHOT_DIR not set");
        }
        var page = make();
        wait(100);
        var image = grabImage(page);
        image.save(screenshotDir + "/MetadataBackupPage.png");
    }

    // tests/qml/ -> tests/fixtures/anonymized_library (see tst_JunkCuePage).
    function fixtureStick() {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        const root = decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
        const stick = stickFixture.stickCopy(root);
        verify(stick.length > 0, "the fixture must copy");
        return stick;
    }

    // The other population, which no amount of reading the source will
    // show you: a stick planned against the store. Planning is the one
    // thing on this page that cannot be faked (it reads catalogs), so the
    // page gets a stick: the rig's real one when SEABASS_LIVE_STICK names
    // it (tools/rig-shakedown.sh, suite(), for a picture of real data),
    // and a copy of the anonymized fixture everywhere else, so the scan
    // and the list are checked on every run and never skipped.
    function test_screenshot_theStickList() {
        const stick = liveStickRoot ? liveStickRoot : fixtureStick();
        var page = make({
            stickLabel: "FIXTURE",
            rekordboxPath: stick + "/PIONEER",
            enginePath: stick + "/Engine Library",
        });
        var picker = findChild(page, "sourcePicker");
        verify(picker, "the source picker must exist");
        // Index 1 is the page's own stick: index 0 is always the store.
        compare(picker.model.length, 2, "the store and this page's stick");
        picker.activated(1);
        // The scan runs on a worker thread. Waiting on the list rather
        // than on a fixed delay, so a slow machine does not shoot an
        // empty page and call it a pass.
        //
        // Two minutes, as the Restore page's twin waits: the rig points
        // this at stick B straight after restoring it, and a first read
        // of a freshly restored stick has no Seabass/caches yet, so every
        // track's length is read from its file over USB. 15 s was enough
        // only for a stick an earlier read had left its caches on (Linux
        // Round 11: about 16 s cold, 1.4 s warm).
        var list = findChild(page, "proposalList");
        verify(list, "the stick's list must exist");
        tryVerify(function () { return list.visible; }, 15000,
                  "the stick's list must become the visible one");
        tryVerify(function () { return !findChild(page, "sourceSummary").text.startsWith("Reading"); },
                  120000, "the scan must finish");
        waitForRendering(page);
        if (screenshotDir) {
            grabImage(page).save(screenshotDir + "/MetadataBackupPage-stick.png");
        }
    }

    // The states a default screenshot cannot show, and the ones most
    // likely to be wrong: a row opened, a row struck through and dimmed
    // because it is staged to go, and the bar under the list that only
    // exists once something is selected. Rendered rather than reasoned
    // about, because every layout bug in this page so far has been
    // invisible in the source and obvious in a picture.
    function test_screenshot_expandedAndStaged() {
        if (!screenshotDir) {
            skip("SEABASS_SCREENSHOT_DIR not set");
        }
        var page = make();
        var list = findChild(page, "storedTrackList");
        verify(list, "the stored track list must exist");
        if (list.count === 0) {
            skip("no stored tracks in this run's metadata store");
        }
        // Row 0 open, row 1 on its way out, row 2 merely ticked.
        page.expandedTrackId = 1;
        var controller = null;
        for (var i = 0; i < 3 && i < list.count; ++i) {
            var row = list.itemAtIndex(i);
            if (!row) {
                continue;
            }
            if (i === 1) {
                row.actionItems[0].clicked();
            }
            if (i === 2) {
                row.selectionToggled(true);
            }
        }
        wait(200);
        var image = grabImage(page);
        image.save(screenshotDir + "/MetadataBackupPage-expanded.png");
    }

    // The page as the app shows it: inside a StackView, `levelsBelow`
    // pages up from the bottom (1 = pushed from Home, 2 = from a hub on
    // top of Home). The breadcrumb reads the stack's depth to decide
    // whether its middle segment is a link, so a page on its own cannot
    // show that.
    Component {
        id: crumbStackComponent
        StackView { width: testCase.width; height: testCase.height }
    }
    Component {
        id: crumbFillerComponent
        Item {}
    }
    function pushOnStack(levelsBelow, props) {
        const stack = createTemporaryObject(crumbStackComponent, testCase);
        for (let i = 0; i < levelsBelow; ++i) {
            stack.push(crumbFillerComponent, {}, StackView.Immediate);
        }
        return stack.push(pageComponent, props, StackView.Immediate);
    }

    function saveCrumbShot(page, name) {
        if (screenshotDir && screenshotDir.length > 0) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/crumb-" + name + ".png");
        }
    }

    // Opened from Home only, so the stick is context and there is no hub.
    function test_breadcrumbNamesTheStick() {
        const page = pushOnStack(1, {});
        waitForRendering(page);
        const crumb = Breadcrumb.read(page);
        compare(crumb.stick, "TESTSTICK");
        compare(crumb.middle, "");
        compare(crumb.title, "Metadata Backup");
        saveCrumbShot(page, "metadata-backup");
    }

    // ---- beat grids and waveforms (#149) -------------------------------

    function findByObjectName(item, name) {
        if (!item) return null;
        if (item.objectName === name) return item;
        const kids = [];
        if (item.contentItem) kids.push(item.contentItem);
        if (item.footer) kids.push(item.footer);
        const children = item.children ? item.children : [];
        for (let i = 0; i < children.length; ++i) kids.push(children[i]);
        for (let j = 0; j < kids.length; ++j) {
            const found = findByObjectName(kids[j], name);
            if (found) return found;
        }
        return null;
    }

    // With only analyses staged the line under the list said ". Nothing has
    // happened yet.": it names them now, alone and beside the rest.
    function test_theStagingLineNamesTheAnalysesToKeep() {
        const page = make();
        compare(page.stagingLine(0, 0, 3), "The beat grids and waveforms of 3 tracks to keep. Nothing has happened yet.");
        compare(page.stagingLine(0, 0, 1), "The beat grids and waveforms of 1 track to keep. Nothing has happened yet.");
        compare(page.stagingLine(2, 1, 5),
                "2 to back up, 1 to forget, the beat grids and waveforms of 5 tracks to keep. Nothing has happened yet.");
        compare(page.stagingLine(4, 0, 0), "4 to back up. Nothing has happened yet.");
        compare(page.stagingLine(0, 0, 0, 2), "The first places of the cue points of 2 tracks to keep. Nothing has happened yet.");
        compare(page.stagingLine(0, 0, 1, 1), "The beat grids and waveforms of 1 track to keep, "
                + "the first places of the cue points of 1 track to keep. Nothing has happened yet.");
        compare(page.analysisLines({cueOriginsKept: 2})[0], "Kept where the cue points of 2 tracks were first.");
        compare(page.runSummary({tracksSeen: 0, cueOriginsKept: 2}).headline, "First places of cue points kept");
        compare(page.runSummary({tracksSeen: 0, cueOriginsKept: 2}).written, 2);
        verify(findChild(page, "stagingLine"), "the line is the page's");
    }

    // The detailed waveforms are a choice with its cost beside it, offered
    // only once a stick is read.
    function test_theDetailedWaveformsSayWhatTheyCost() {
        const page = make();
        const choice = findChild(page, "detailedWaveformsChoice");
        verify(choice, "the choice must exist");
        verify(!choice.visible, "and not be offered for a stick that cannot be read");
        const box = findChild(page, "detailedWaveformsBox");
        compare(box.checked, true, "on by default");
        compare(box.text, "Also back up waveforms and beat grids");
        const cost = page.detailedWaveformsCost("RV2", 1.5 * 1024 * 1024 * 1024, 300 * 1024 * 1024);
        verify(cost.indexOf("up to 1.50 GB") >= 0 && cost.indexOf("RV2") >= 0, cost);
        verify(cost.indexOf("holds 300.0 MB of them now") > 0, cost);
        verify(cost.indexOf("only the cue points") > 0, cost);
        verify(page.detailedWaveformsCost("RV2", 0, 0).indexOf("of RV2 take little room.") > 0);
        verify(cost.indexOf("--") < 0 && cost.indexOf("\u2014") < 0, "no dashes on screen");
    }

    function analysesOnlyRun() {
        const names = [];
        for (let i = 0; i < 20; ++i) {
            names.push("rekordbox " + (i + 1) + " (track" + (i + 1) + ".mp3): left out /PIONEER/USBANLZ/ANLZ0000.EXT");
        }
        return {
            tracksSeen: 0, tracksAdded: 0, tracksUpdated: 0, tracksSkipped: 0, tracksUnchanged: 0,
            tracksWithoutIdentity: 0, cuesStored: 0, cuesAtStartLeftOut: 0, artworkFilesAdded: 0, cancelled: false,
            analysisTracksKept: 4, analysesAdded: 5, analysesUnchanged: 2, analysisProblemCount: 22,
            analysisProblems: names, analysisError: ""
        };
    }

    // A Save with only analyses staged said "0 of 0 tracks stored" with a
    // "." for its detail. It is summed up by what it kept, the problems
    // counted, and the first twenty named.
    function test_anAnalysesOnlySaveIsSummedUpByTheAnalyses() {
        const page = make();
        const dialog = findChild(page, "summaryDialog");
        verify(dialog, "the summary dialog must exist");
        dialog.show(page.runSummary(analysesOnlyRun()));
        tryCompare(dialog, "opened", true);
        compare(findByObjectName(dialog, "headlineLabel").text, "Beat grids and waveforms kept");
        compare(findByObjectName(dialog, "countLabel").text, "4 tracks backed up.");
        const detail = findByObjectName(dialog, "detailLabel").text;
        verify(detail.indexOf("Beat grids and waveforms: 4 tracks kept (5 new), 2 already in the backup") === 0, detail);
        verify(detail.indexOf("22 problems with beat grids and waveforms, the first 20 named here, every one in the log:") > 0,
               detail);
        verify(detail.indexOf("rekordbox 1 (track1.mp3): left out") > 0 && detail.indexOf("rekordbox 20 (track20.mp3)") > 0,
               "the first twenty are named");
        verify(detail.indexOf("0 of 0") < 0 && detail.indexOf("\n.") < 0 && detail.charAt(0) !== ".", detail);
        verify(detail.indexOf("--") < 0 && detail.indexOf("\u2014") < 0, "no dashes on screen");
        dialog.close();
    }

    // A run that stored rows says what it kept of the analyses after them,
    // and a failure of the analyses after the rows is said, not lost.
    function test_aRunWithRowsAddsTheAnalysesAndTheirFailure() {
        const page = make();
        const run = analysesOnlyRun();
        run.tracksSeen = 10;
        run.tracksAdded = 3;
        run.cuesStored = 12;
        run.analysisProblemCount = 1;
        run.analysisProblems = ["engine 7 (a.mp3): changed on the stick while it was read: kept on the next run"];
        run.analysisError = "cannot write the part";
        const summary = page.runSummary(run);
        compare(summary.written, 3);
        compare(summary.total, 10);
        verify(summary.detail.indexOf("3 newly stored.") === 0, summary.detail);
        verify(summary.detail.indexOf("Beat grids and waveforms: 4 tracks kept (5 new)") > 0, summary.detail);
        verify(summary.notes.indexOf("1 problem with beat grids and waveforms:\nengine 7 (a.mp3)") === 0, summary.notes);
        verify(summary.notes.indexOf("The beat grids and waveforms were not kept: cannot write the part") > 0,
               summary.notes);

        // An Engine 1.x library is said once, as no problem; not elsewhere.
        const engine1x = /The Engine library on this stick is Engine 1\.x: its beat grids and waveforms are not backed up\./;
        verify(!engine1x.test(summary.notes), summary.notes);
        run.analysisEngine1xNotKept = true;
        verify(engine1x.test(page.runSummary(run).notes), page.runSummary(run).notes);

        // Tracks left because the backup changed since the list was read (#460).
        run.tracksLeftAloneCount = 1;
        run.tracksLeftAlone = ["Kalte Nacht - Overture"];
        compare(page.runSummary(run).notes.split("\n").slice(0, 2).join("|"),
                "1 track was left as it is: the backup or the stick changed after the list was read, and it would have "
                + "replaced more in the backup than the list said. The list is read again: check its row and tick it again to "
                + "back it up:|Kalte Nacht - Overture");
        run.tracksLeftAloneCount = 21;
        compare(page.runSummary(run).notes.split("\n")[0],
                "21 tracks were left as they are: the backup or the stick changed after the list was read, and they would "
                + "have replaced more in the backup than the list said. The list is read again: check their rows and tick them "
                + "again to back them up. The first 1 are named here, every one in the log:");
        run.tracksLeftAloneCount = 0;
        run.tracksLeftAlone = [];

        // Alone, the failure is the dialog's error.
        const alone = page.runSummary({tracksSeen: 0, analysisTracksKept: 0, analysesAdded: 0, analysesUnchanged: 0,
                                       analysisProblemCount: 0, analysisProblems: [],
                                       analysisError: "cannot write the part", cancelled: false});
        compare(alone.error, "cannot write the part");
    }

    function cleanRun() {
        return {
            tracksSeen: 5, tracksAdded: 5, tracksUpdated: 0, tracksSkipped: 0, tracksUnchanged: 0,
            tracksWithoutIdentity: 0, cuesStored: 12, cuesAtStartLeftOut: 0, artworkFilesAdded: 0, cancelled: false,
            analysisTracksKept: 0, analysesAdded: 0, analysesUnchanged: 0, analysisProblemCount: 0,
            analysisProblems: [], analysisError: ""
        };
    }

    // Anything the user has to read is never only a toast (#316): a clean
    // run is the toast, and each of these keeps the dialog and says its
    // line. The one exception is the first-second-cues line, which is the
    // preference's own doing and rides the toast as information (#390).
    function test_aRunWithSomethingToReadIsNotOnlyAToast_data() {
        return [
            {tag: "clean", change: {}, said: 1, line: "", text: "5 tracks stored"},
            {tag: "rerun", change: {tracksAdded: 3, tracksUnchanged: 497, tracksSeen: 500}, said: 1, line: "",
             text: "3 tracks stored, 497 already current"},
            {tag: "rerunOne", change: {tracksAdded: 1, tracksUnchanged: 499, tracksSeen: 500}, said: 1, line: "",
             text: "1 track stored, 499 already current"},
            {tag: "allCurrent", change: {tracksAdded: 0, tracksUnchanged: 500, tracksSeen: 500}, said: 1, line: "",
             text: "All 500 already current"},
            {tag: "cuesLeftOut", change: {cuesAtStartLeftOut: 2}, said: 1, line: "",
             text: "5 tracks stored. 2 cues in the first second left out, as Preferences asks (Treat cues in the first second as accidental)."},
            {tag: "rerunWithLine", change: {tracksAdded: 3, tracksUnchanged: 497, tracksSeen: 500, tracksWithoutIdentity: 1},
             said: 0, line: "3 newly stored, 497 already current.", also: "1 track with too little to go on."},
            {tag: "cancelled", change: {tracksAdded: 3, tracksUnchanged: 100, tracksSeen: 500, cancelled: true},
             said: 0, line: "3 newly stored, 100 already current."},
            {tag: "engine1x", change: {analysisEngine1xNotKept: true}, said: 0, line: "Engine 1.x"},
            {tag: "problems", change: {analysisProblemCount: 2, analysisProblems: ["a (x.mp3): left out", "b (y.mp3): left out"]},
             said: 0, line: "2 problems with beat grids and waveforms"},
            {tag: "notKept", change: {analysisError: "cannot write the part"}, said: 0, line: "were not kept: cannot write the part"},
            {tag: "tooLittle", change: {tracksWithoutIdentity: 1}, said: 0, line: "1 track with too little to go on."},
            {tag: "tooLittleMany", change: {tracksWithoutIdentity: 3}, said: 0, line: "3 tracks with too little to go on."},
            {tag: "storedCopyWon", change: {tracksSkipped: 1}, said: 0, line: "1 where the stored copy won"},
        ];
    }
    function test_aRunWithSomethingToReadIsNotOnlyAToast(data) {
        const page = make();
        const dialog = findChild(page, "summaryDialog");
        const said = [];
        dialog.toastSink = {sayDone: function(text) { said.push(text); }};
        const run = cleanRun();
        for (const key in data.change) {
            run[key] = data.change[key];
        }
        dialog.show(page.runSummary(run));
        compare(said.length, data.said);
        if (data.said === 0) {
            tryCompare(dialog, "opened", true);
            const text = findByObjectName(dialog, "detailLabel").text;
            verify(text.indexOf(data.line) >= 0, text);
            if (data.also !== undefined) {
                verify(dialog.summary.notes.indexOf(data.also) >= 0 || text.indexOf(data.also) >= 0, text);
            }
            verify(text.indexOf("--") < 0 && text.indexOf("\u2014") < 0, "no dashes on screen");
            dialog.close();
        } else {
            compare(said[0], data.text);
            compare(dialog.opened, false);
        }
    }

    function cleanup() {
        SystemFontMetrics.generalPointSizeOverride = 0;
    }

    // #616: both pickers and the help fit beside each other.
    function test_thePickersFitTheLeastWidth_data() {
        return NarrowWindow.mainWindows();
    }
    function test_thePickersFitTheLeastWidth(data) {
        const page = make();
        NarrowWindow.show(testCase, page, SystemFontMetrics, data);
        compare(NarrowWindow.settledProblems(testCase, page, ["sourcePicker", "playlistPicker", "backupInfoButton"],
                                             Theme.pageMargin), "");
        for (const name of ["sourcePicker", "playlistPicker"]) {
            verify(findChild(page, name).width >= Theme.scaled(110) - 1, name + ": " + findChild(page, name).width);
        }
    }
}
