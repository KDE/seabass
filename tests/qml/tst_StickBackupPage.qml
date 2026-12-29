// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "Breadcrumb.js" as Breadcrumb

// StickBackupPage.qml headless, with a plain JS object standing in for
// StickBackupController (same technique as tst_FormatUsbPage.qml): no
// archive, no stick, no background thread -- just the page's own
// decisions about what to enable, show and call.
TestCase {
    id: testCase
    name: "StickBackupPage"
    width: 900
    height: 900
    visible: true
    when: windowShown

    Component {
        id: pageComponent
        StickBackupPage { width: 880; height: 880 }
    }

    function makeFakeController(overrides) {
        var c = {
            stickLabel: "STICK",
            stickRoot: "/media/STICK",
            archivePath: "/home/u/Seabass Backups/STICK.zip",
            busy: false,
            backingUp: false,
            previewing: false,
            activity: "",
            phase: "",
            filesDone: 0,
            filesTotal: 0,
            bytesDone: 0,
            bytesTotal: 0,
            bytesPerSecond: 0,
            etaSeconds: -1,
            waiting: false, progressFraction: -1,
            currentFile: "",
            lastBackup: {exists: true, status: "complete", createdAt: "2026-09-03T21:14:00",
                         archiveBytes: 25 * 1024 * 1024 * 1024, entries: 1161, identifierMismatch: false},
            sinceLastBackup: {added: 12, changed: 3, removed: 1, unchanged: 1145, databaseChanged: true,
                              bytesToRead: 1.3 * 1024 * 1024 * 1024, stickBytes: 25 * 1024 * 1024 * 1024,
                              entriesOnStick: 1161, freeBytes: 400 * 1024 * 1024 * 1024, enoughFreeSpace: true,
                              uniformShiftSeconds: 0, estimatedSeconds: 240},
            deadSpace: {deadBytes: 4.2 * 1024 * 1024 * 1024, archiveBytes: 25 * 1024 * 1024 * 1024, ratio: 0.18, suggested: false},
            blockedBy: "",
            // The page reads both of these; without them every test in
            // this file logged "Cannot read property 'length' of
            // undefined" and "Unable to assign [undefined] to QString"
            // three times over. Noise, not a page defect -- the real
            // controller always has them -- but noise that buries a real
            // warning when one appears.
            nameCollidedWith: "",
            backupName: "",
            pendingCancelDecision: false,
            errorMessage: "",
            statusMessage: "",
            calls: [],
            preflight: {deadBytes: 4.2 * 1024 * 1024 * 1024, reclaimableBytes: 4.2 * 1024 * 1024 * 1024,
                        archiveBytes: 25 * 1024 * 1024 * 1024, ratio: 0.18, requiredFreeBytes: 19 * 1024 * 1024 * 1024,
                        availableFreeBytes: 400 * 1024 * 1024 * 1024, enoughFreeSpace: true},
            configure: function(label, rb, engine, dir) { this.calls.push("configure:" + label + ":" + dir); },
            refresh: function() { this.calls.push("refresh"); },
            backUp: function() { this.calls.push("backUp"); },
            cancel: function() { this.calls.push("cancel"); },
            keepPartial: function() { this.calls.push("keepPartial"); },
            discardPartial: function() { this.calls.push("discardPartial"); },
            deleteBackup: function(path, stamp) { this.calls.push("deleteBackup"); this.deleted = [path, stamp]; },
            deleted: [],
            verify: function() { this.calls.push("verify"); },
            compact: function() { this.calls.push("compact"); },
            compactionPreflight: function() { this.calls.push("compactionPreflight"); return this.preflight; },
            openArchiveFolder: function() { this.calls.push("openArchiveFolder"); },
            backUpToNewFile: function() { this.calls.push("backUpToNewFile"); },
            backUpAnyway: function() { this.calls.push("backUpAnyway"); },
        };
        for (var key in overrides) {
            c[key] = overrides[key];
        }
        return c;
    }

    function makePage(overrides, experimental) {
        return createTemporaryObject(pageComponent, testCase, {
            stickLabel: "STICK",
            rekordboxPath: "/media/STICK/PIONEER",
            enginePath: "/media/STICK/Engine Library",
            appSettingsController: {stickBackupDirectory: "/home/u/Seabass Backups",
                                    experimentalFeaturesEnabled: experimental !== false},
            controller: makeFakeController(overrides),
        });
    }

    // Back Up Now updates the stick's backup in place: where the library in
    // it is newer, or another, that is said before the press (#537).
    function test_backingUpOverAnotherLibraryIsWarned_data() {
        const own = "/home/u/Seabass Backups/STICK.zip";
        const made = "2026-09-03T21:14:00";
        return [
            {tag: "newer", state: "behind-backup", path: own, made: made, says: "holds a newer library than this stick"},
            {tag: "different", state: "different-library", path: own, made: made, says: "holds a different library"},
            {tag: "cannot tell", state: "outdated", unknown: true, path: own, made: made, says: "cannot tell which is newer"},
            {tag: "outdated", state: "outdated", path: own, made: made, says: ""},
            {tag: "current", state: "current", path: own, made: made, says: ""},
            {tag: "another file", state: "behind-backup", path: "/home/u/Seabass Backups/OLD.zip", made: made, says: ""},
            {tag: "backed up since", state: "behind-backup", path: own, made: "2026-09-01T10:00:00", says: ""},
            {tag: "a new name", state: "behind-backup", path: own, made: made, fresh: true, says: ""},
        ];
    }
    function test_backingUpOverAnotherLibraryIsWarned(data) {
        const page = makePage(data.fresh === true ? {lastBackup: {exists: false}, archivePath: "/home/u/Seabass Backups/NEW.zip"} : {});
        page.backupAdvisor = {advice: {"/media/STICK": {state: data.state, newerUnknown: data.unknown === true,
                                                       backupPath: data.path, backupCreatedAt: data.made}}};
        const banner = findChild(page, "replacesLibraryBanner");
        verify(banner !== null);
        compare(banner.visible, data.says.length > 0);
        verify(banner.text.indexOf(data.says) >= 0, banner.text);
        if (data.says.length > 0) {
            verify(banner.text.endsWith("Backing up now replaces the library in the backup. To keep both, give this backup a new name."));
        }
        compare(findChild(page, "backUpButton").enabled, true, "a warning, not a block");
        page.backupAdvisor = null;
        compare(banner.visible, false);
    }

    // Backing up and restoring both graduated from experimental
    // (2026-09-17), so this page offers both with the flag off.
    // While the page is still working out what changed since the last
    // backup, Back Up Now waits, and the wait is said rather than only spun.
    function test_backUpNowWaitsForThePreview() {
        var page = makePage({previewing: true});
        compare(findChild(page, "backUpButton").enabled, false, "no backing up before the plan is known");
        compare(findChild(page, "previewBanner").visible, true);
        var done = makePage({previewing: false});
        compare(findChild(done, "backUpButton").enabled, true);
        compare(findChild(done, "previewBanner").visible, false);
    }

    // A backup that is not updated (write-protected, or a link) says so
    // before the press; what changed, Restore and History stay.
    function test_refusedBackupSaysSoAndOffersNoUpdateOrCompaction() {
        const last = {exists: true, status: "complete", createdAt: "2026-09-03T21:14:00", archiveBytes: 1024, entries: 3,
                      updateRefusal: "This backup is write-protected, so it is not updated.",
                      compactRefusal: "This backup is write-protected, so it is not compacted."};
        const page = makePage({lastBackup: last});
        compare(findChild(page, "backUpButton").enabled, false);
        compare(findChild(page, "compactButton").enabled, false);
        const update = findChild(page, "updateRefusalLabel");
        compare(update.visible, true);
        compare(update.text, last.updateRefusal);
        verify(Qt.colorEqual(update.color, Theme.warnIcon));
        const compact = findChild(page, "compactRefusalLabel");
        compare(compact.visible, true);
        compare(compact.text, last.compactRefusal);
        compare(findChild(page, "sinceLabel").visible, true);
        compare(findChild(page, "restoreButton").enabled, true);
        compare(findChild(page, "historyButton").enabled, true);

        const plain = makePage({});
        compare(findChild(plain, "backUpButton").enabled, true);
        compare(findChild(plain, "compactButton").enabled, true);
        compare(findChild(plain, "updateRefusalLabel").visible, false);
        compare(findChild(plain, "compactRefusalLabel").visible, false);
    }

    function test_backupAndRestoreAreOfferedWithoutTheExperimentalFlag() {
        var page = makePage({}, false);
        compare(findChild(page, "backUpFrame").visible, true);
        compare(findChild(page, "restoreSection").visible, true);
    }

    // No EXPERIMENTAL pill anywhere on the page: the restore section
    // wore one after both halves had graduated.
    function test_carriesNoExperimentalBadge() {
        const page = makePage({}, false);
        compare(findChild(page, "experimentalBadge"), null);
    }

    // The hint beside the name field, word for word: changing the name
    // makes a second backup, it does not rename the first. One line, and
    // the field beside it keeps room to type in.
    function test_backupNameHintSaysANewNameIsANewBackup() {
        const page = makePage({});
        const hint = findChild(page, "backupNameHint");
        compare(hint.text, "A different name starts a new backup; the current one stays.");
        compare(hint.lineCount, 1);
        compare(hint.truncated, false);
        verify(findChild(page, "backupNameField").width >= 120,
               "the field is " + findChild(page, "backupNameField").width + " px wide");
    }

    // A typed name with no backup under it yet while this stick has one:
    // the page says the next run is a new backup and names the one that
    // stays. Without another backup it is this stick's first, as before.
    function test_aNewNameSaysANewBackupIsMadeAndWhichStays() {
        const page = makePage({lastBackup: {exists: false, keptArchiveName: "MYSTICK.zip"},
                               deadSpace: {deadBytes: 0}, backupName: "B",
                               archivePath: "/home/u/Seabass Backups/B.zip"});
        compare(findChild(page, "lastBackupLabel").text, "No backup under this name yet.");
        const notice = findChild(page, "newBackupNotice");
        compare(notice.visible, true);
        compare(notice.text, "Back Up Now creates a new backup under this name. MYSTICK.zip stays as it is.");
        compare(findChild(page, "backUpButton").enabled, true);

        const unsure = makePage({lastBackup: {exists: false, keptArchiveName: "GIG.zip", keptMayBeAnotherSticks: true},
                                 deadSpace: {deadBytes: 0}});
        compare(findChild(unsure, "newBackupNotice").text,
                "Back Up Now makes a new full copy of this stick. GIG.zip may be of another stick with this name, "
                + "so it stays as it is.");

        const first = makePage({lastBackup: {exists: false}, deadSpace: {deadBytes: 0}});
        compare(findChild(first, "lastBackupLabel").text, "No backup of this stick yet.");
        compare(findChild(first, "newBackupNotice").visible, false);

        const existing = makePage({});
        compare(findChild(existing, "newBackupNotice").visible, false);
    }

    function test_anUnfinishedUpdateIsNotIncomplete() {
        const page = makePage({lastBackup: {exists: true, status: "update-unfinished", createdAt: "2026-12-03T21:14:00",
                                            libraryFrom: "", archiveBytes: 1, entries: 1}});
        const badge = page.statusBadge("update-unfinished");
        compare(badge.label, "NOT UP TO DATE");
        compare(badge.tip, "The last update was not finished. This backup holds your library as it was before that.");
        compare(page.statusBadge("partial-cancelled").label, "INCOMPLETE");
    }

    // Somebody with a broken stick has to see that the old library is in it.
    function test_anUnreadLibraryNamesWhatTheBackupHolds() {
        const tip = (status, libraries) => makePage({lastBackup: {exists: true, status: status, createdAt: "2026-12-03T21:14:00",
            libraries: libraries, archiveBytes: 1, entries: 1}}).statusBadge(status).tip;
        const why = "A library could not be read: it was in use, kept changing or gave an error. ";
        compare(tip("partial-conflict", ["Engine DJ library", "DeviceLibrary"]),
                why + "This backup still holds: Engine DJ library and DeviceLibrary. One of them may be from an earlier backup.");
        compare(tip("partial-conflict", ["Engine DJ library"]),
                why + "This backup still holds: Engine DJ library. It may be from an earlier backup.");
        compare(tip("partial-conflict", []), why + "There is no whole library in this backup.");
        compare(tip("partial-db-too-large", ["Engine DJ library", "DeviceLibrary", "OneLibrary"]),
                "A library's database was too large to back up safely; back it up by hand. "
                + "This backup still holds: Engine DJ library, DeviceLibrary and OneLibrary. One of them may be from an earlier backup.");
    }

    function calls(page) {
        return page.controller.calls.join(",");
    }

    function test_configuresControllerFromItsPropertiesOnLoad() {
        var page = makePage({});
        verify(page !== null);
        verify(calls(page).indexOf("configure:STICK:/home/u/Seabass Backups") >= 0);
    }

    function test_idleWithExistingBackupOffersEverything() {
        var page = makePage({});
        var backUp = findChild(page, "backUpButton");
        verify(backUp !== null);
        compare(backUp.visible, true);
        compare(backUp.enabled, true);
        compare(findChild(page, "restoreButton").enabled, true);
        compare(findChild(page, "compactButton").visible, true);
        verify(findChild(page, "sinceLabel").text.indexOf("12 added") >= 0);
        verify(findChild(page, "sinceLabel").text.indexOf("database changed") >= 0);
        backUp.clicked();
        verify(calls(page).indexOf("backUp") >= 0);
    }

    // Where a click on a button does not take the focus, as on macOS, the
    // name field never says it is done: the name typed is the one that
    // counts all the same, and before the backup starts (#536).
    function test_aNameJustTypedIsTheOneBackedUpUnder() {
        const page = makePage({backupName: "STICK", backUp: function() { this.calls.push("backUp as " + this.backupName); }});
        const field = findChild(page, "backupNameField");
        const backUp = findChild(page, "backUpButton");
        waitForPolish(page);
        backUp.focusPolicy = Qt.TabFocus;  // what a button has on macOS
        field.forceActiveFocus();
        field.selectAll();
        keyClick(Qt.Key_N);
        compare(field.text, "n");
        mouseClick(backUp);
        compare(field.activeFocus, true, "the click left the focus where it was");
        verify(calls(page).endsWith("backUp as n"), calls(page));
    }

    // The same for Verify Backup (#649): it reads the backup of that name.
    function test_aNameJustTypedIsTheOneVerified() {
        const page = makePage({backupName: "STICK", verify: function() { this.calls.push("verify " + this.backupName); }});
        const field = findChild(page, "backupNameField");
        const button = findChild(page, "verifyButton");
        waitForPolish(page);
        button.focusPolicy = Qt.TabFocus;
        field.forceActiveFocus();
        field.selectAll();
        keyClick(Qt.Key_N);
        button.clicked();
        compare(field.activeFocus, true, "the field was not left");
        verify(calls(page).endsWith("verify n"), calls(page));
    }

    // The half-restored question hands back the backup it was about.
    function test_backUpAnywayIsForTheBackupAskedAbout() {
        const page = makePage({backUpAnyway: function(archive) { this.calls.push("anyway " + archive); }});
        const dialog = findChild(page, "halfRestoredDialog");
        dialog.info = {sameBackup: false, backupName: "OTHER", archive: "/backups/a.zip"};
        dialog.open();
        tryVerify(() => dialog.visible);
        findChild(page, "halfRestoredBackUpButton").clicked();
        verify(calls(page).endsWith("anyway /backups/a.zip"), calls(page));
    }

    function test_firstBackupWording() {
        var page = makePage({lastBackup: {exists: false}, deadSpace: {deadBytes: 0}});
        verify(findChild(page, "lastBackupLabel").text.indexOf("No backup") >= 0);
        verify(findChild(page, "sinceLabel").text.indexOf("reads everything") >= 0);
        compare(findChild(page, "restoreButton").enabled, false);
        compare(findChild(page, "compactButton").visible, false);
        compare(findChild(page, "backUpButton").enabled, true);
    }

    // The refusal is visible before clicking: a banner plus a disabled
    // button, from whichever source (the guard poller or the controller's
    // own refresh) knows about the running software.
    function test_runningDjSoftwareBlocksBackup() {
        var page = makePage({blockedBy: "Engine DJ"});
        compare(findChild(page, "backUpButton").enabled, false);
        var banner = findChild(page, "blockedBanner");
        verify(banner !== null);
        verify(banner.text.indexOf("Engine DJ") >= 0);

        var viaGuard = makePage({});
        viaGuard.conflictingSoftware = "rekordbox";
        compare(findChild(viaGuard, "backUpButton").enabled, false);
    }

    function test_notEnoughFreeSpaceBlocksBackup() {
        var page = makePage({sinceLastBackup: {added: 1, changed: 0, removed: 0, unchanged: 0, databaseChanged: false,
                                               bytesToRead: 10, stickBytes: 10, entriesOnStick: 1, freeBytes: 1,
                                               enoughFreeSpace: false, uniformShiftSeconds: 0, estimatedSeconds: -1}});
        compare(findChild(page, "backUpButton").enabled, false);
    }

    // While a backup runs, Cancel belongs to the progress it stops: inside
    // the shared ProgressReport, on its bottom line, at the bottom right
    // of the progress display (#355), not up at the top right of the
    // section. A click cancels.
    function test_runningBackupShowsCancelAtTheBottomOfTheProgress() {
        var page = makePage({busy: true, backingUp: true, activity: "backup", phase: "reading",
                             filesDone: 441, filesTotal: 1161, bytesDone: 500, bytesTotal: 1000});
        compare(findChild(page, "backUpButton").visible, false);
        var progress = findChild(page, "backupProgress");
        verify(progress !== null && progress.visible, "the progress display is there while running");
        var cancel = findChild(page, "cancelButton");
        verify(cancel !== null, "the shared ProgressReport's own Cancel");
        compare(cancel.visible, true);
        // Inside the progress display, on its bottom line.
        var cancelRow = findChild(progress, "cancelRow");
        verify(cancelRow !== null, "the report's bottom line");
        compare(cancel.parent, cancelRow, "Cancel is on the progress display's bottom line");
        waitForRendering(page);
        var track = findChild(progress, "progressTrack");
        var rowTop = cancelRow.mapToItem(page, 0, 0).y;
        var trackBottom = track.mapToItem(page, 0, track.height).y;
        verify(rowTop >= trackBottom - 1,
               "the bottom line is under the bar: " + rowTop + " vs " + trackBottom);
        // At the bottom right of the progress display.
        var cancelRight = cancel.mapToItem(page, cancel.width, 0).x;
        var progressRight = progress.mapToItem(page, progress.width, 0).x;
        verify(Math.abs(cancelRight - progressRight) <= 1,
               "Cancel must sit at the progress display's right edge: " + cancelRight + " vs " + progressRight);
        // What Cancel does is on the button's tooltip now, not as text
        // beside it on the same line (#389).
        var hint = findChild(progress, "remainingLabel");
        verify(hint !== null);
        compare(hint.text, "", "no hint text beside Cancel while a backup runs");
        compare(cancel.ToolTip.text, "Stops after the current file.");
        compare(cancel.Accessible.description, "Stops after the current file.");
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(page).save(screenshotDir + "/stick-backup-running.png");
        }
        cancel.clicked();
        verify(calls(page).indexOf("cancel") >= 0);
        compare(findChild(page, "restoreButton").enabled, false);
    }

    // What Cancel does ("Stops after the current file.") is on the button's
    // tooltip, so no width can cut it off: a tooltip never elides (#389).
    // At the page's minimum width the button itself must still fit, and no
    // text the progress display shows may be cut off either.
    // "Play while you wait": the game's job follows the backup the page shows.
    function test_playWhileYouWaitFollowsTheBackup() {
        const page = makePage({busy: true, backingUp: true, activity: "backup", phase: "reading",
                               bytesDone: 500, bytesTotal: 1000});
        const job = findChild(page, "backupWaitingJob");
        compare(job.title, "Backup", "a page opened on a running backup joins it");
        compare(job.state, WaitingJob.Running);
        // Phase two of five, half through it: the whole run, not the phase.
        fuzzyCompare(job.progress, 0.3, 0.001);
        verify(findChild(page, "playWhileYouWaitButton").visible);
        // Cancelled with a decision left: no outcome comes, the wait still ends.
        page.controller = makeFakeController({busy: false, pendingCancelDecision: true});
        tryCompare(job, "state", WaitingJob.Failed);
        compare(findChild(page, "playWhileYouWaitButton").visible, false);
    }

    function test_playWhileYouWaitIsNotOfferedForVerify() {
        const page = makePage({busy: true, activity: "verify", phase: "verifying"});
        compare(findChild(page, "playWhileYouWaitButton").visible, false);
        compare(findChild(page, "backupWaitingJob").title, "");
    }

    function test_runningBackupCancelTooltipIsWholeAtThePagesMinimumWidth() {
        var page = makePage({busy: true, backingUp: true, activity: "backup", phase: "reading",
                             filesDone: 441, filesTotal: 1161, bytesDone: 500, bytesTotal: 1000});
        var progress = findChild(page, "backupProgress");
        verify(progress !== null && progress.visible, "the progress display is there while running");
        var hint = findChild(progress, "remainingLabel");
        var cancel = findChild(progress, "cancelButton");
        verify(hint !== null && cancel !== null);
        compare(hint.text, "");
        compare(cancel.ToolTip.text, "Stops after the current file.");
        waitForRendering(page);
        // The page's minimum width, measured rather than assumed: squeezed
        // below it, the page's own rows keep their minimum widths and
        // overflow, so the widest right edge of a visible item at a very
        // narrow width IS the layout's minimum (461 in the Basic style;
        // the widest row, not this one, sets it).
        function maxRight(item) {
            var r = item.visible ? item.mapToItem(page, item.width, 0).x : 0;
            for (var i = 0; i < item.children.length; ++i) {
                r = Math.max(r, maxRight(item.children[i]));
            }
            return r;
        }
        page.width = 200;
        waitForPolish(page);
        wait(50);
        var pageMin = maxRight(page);
        verify(pageMin > 200, "the page has a minimum width above the probe width: " + pageMin);
        // At the page's minimum width -- the window cannot be narrower than
        // its layout's minimum, and this page's is part of it -- the whole
        // bottom line fits, no text in the progress display is cut off, and
        // the tooltip's line is still whole.
        page.width = pageMin;
        waitForPolish(page);
        wait(50);
        verify(cancel.mapToItem(page, cancel.width, 0).x <= page.width + 1,
               "Cancel still fits at the minimum width: " + cancel.mapToItem(page, cancel.width, 0).x
               + " vs " + page.width);
        // The truncation check the line beside Cancel used to have (#355),
        // now over every text the progress display shows: at the minimum
        // width none of them is elided.
        var cutOff = [];
        (function walk(item) {
            if (item.visible && item.truncated !== undefined && item.truncated) {
                cutOff.push(item.objectName !== undefined && item.objectName.length > 0
                            ? item.objectName : String(item));
            }
            for (var i = 0; i < item.children.length; ++i) {
                walk(item.children[i]);
            }
        })(progress);
        compare(cutOff.length, 0,
                "no text truncated at the minimum width " + pageMin + ": " + cutOff.join(", "));
        compare(cancel.ToolTip.text, "Stops after the current file.",
               "the tooltip keeps its whole text at the minimum width " + pageMin);
    }

    // Keep for later / discard both route to the controller; the dialog
    // cannot be dismissed any other way.
    function test_cancelDecisionDialogRoutesBothChoices() {
        var page = makePage({pendingCancelDecision: true});
        var dialog = findChild(page, "cancelDecisionDialog");
        verify(dialog !== null);
        dialog.open();
        tryVerify(function() { return dialog.visible; });
        compare(dialog.closePolicy, 0);  // Popup.NoAutoClose
        dialog.accept();
        verify(calls(page).indexOf("keepPartial") >= 0);

        var again = makePage({pendingCancelDecision: true});
        var dialog2 = findChild(again, "cancelDecisionDialog");
        dialog2.open();
        tryVerify(function() { return dialog2.visible; });
        findChild(again, "discardPartialButton").clicked();
        verify(calls(again).indexOf("discardPartial") >= 0);
        tryVerify(function() { return !dialog2.visible; });
        compare(findChild(again, "backUpButton").enabled, false);  // still pending until the controller says otherwise
    }

    // A backup that failed verification is a decision, not a message: its
    // files do not match what was written, and a restore would put them
    // back. Keep is the default -- the highlighted button, and what Return
    // does -- and deletes nothing: the backup may be the only copy of
    // everything else in it (#631).
    function test_verifyFailedDialogDefaultsToKeepAndDeletesOnlyWhenAsked() {
        var page = makePage({});
        var dialog = findChild(page, "verifyFailedDialog");
        verify(dialog !== null, "a failed verify must have a dialog, not only a message");
        dialog.detail = "3 files in the backup did not match what was written.";
        dialog.open();
        tryVerify(function() { return dialog.visible; });
        compare(dialog.closePolicy, 0);  // Popup.NoAutoClose: it has to be answered
        verify(dialog.title.indexOf("corrupt") >= 0, "the dialog must say the backup is likely corrupt");
        // Waited for rather than read at once: the highlight is assigned
        // when the dialog opens, not while it is being built.
        tryCompare(findChild(page, "keepFailedBackupButton"), "highlighted", true);
        tryCompare(findChild(page, "deleteFailedBackupButton"), "highlighted", false);
        dialog.backup = {path: "/backups/Before the gig.zip", stamp: "as verified"};
        dialog.accept();
        verify(calls(page).indexOf("deleteBackup") >= 0, "Delete Backup must delete the backup");
        // The one the question was about, not the one the page is on (#649).
        compare(page.controller.deleted, ["/backups/Before the gig.zip", "as verified"]);

        var again = makePage({});
        var dialog2 = findChild(again, "verifyFailedDialog");
        dialog2.open();
        tryVerify(function() { return dialog2.visible; });
        findChild(again, "keepFailedBackupButton").clicked();
        tryVerify(function() { return !dialog2.visible; });
        compare(calls(again).indexOf("deleteBackup"), -1, "keeping the backup must not delete it");
    }

    // A backup that is not deleted: Delete is off, the reason takes the
    // place of the advice, and Return keeps.
    function test_verifyFailedDialogKeepsABackupThatIsNotDeleted() {
        const refusal = "This backup is write-protected, so it is not deleted.";
        // The verified backup's own reason: the page may be on another one.
        const page = makePage({});
        const dialog = findChild(page, "verifyFailedDialog");
        dialog.ask("x", {path: "/backups/a.zip", stamp: "s", deleteRefusal: refusal});
        tryVerify(function() { return dialog.visible; });
        compare(findChild(page, "deleteFailedBackupButton").enabled, false);
        compare(dialog.detailText, refusal);
        tryCompare(findChild(page, "keepFailedBackupButton"), "highlighted", true);
        pressReturnOn(dialog);
        tryVerify(function() { return !dialog.visible; });
        verify(!called(page, "deleteBackup"), "Return deletes nothing");
    }

    // Refused since the page looked: no dialog full of zeros.
    function test_compactRefusedMeanwhileOpensNoDialog() {
        const page = makePage({preflight: {refused: "This backup is write-protected, so it is not compacted."}});
        findChild(page, "compactButton").clicked();
        compare(findChild(page, "compactDialog").visible, false);
        verify(called(page, "refresh"));
    }

    function test_compactDialogShowsPreflightAndOnlyProceedsWithSpace() {
        var page = makePage({});
        findChild(page, "compactButton").clicked();
        var dialog = findChild(page, "compactDialog");
        tryVerify(function() { return dialog.visible; });
        verify(calls(page).indexOf("compactionPreflight") >= 0);
        compare(findChild(page, "compactAcceptButton").enabled, true);
        dialog.accept();
        verify(calls(page).indexOf("compact") >= 0);

        var cramped = makePage({preflight: {deadBytes: 4 * 1024 * 1024 * 1024, reclaimableBytes: 4 * 1024 * 1024 * 1024,
                                            archiveBytes: 25 * 1024 * 1024 * 1024, ratio: 0.18,
                                            requiredFreeBytes: 19 * 1024 * 1024 * 1024,
                                            availableFreeBytes: 8 * 1024 * 1024 * 1024, enoughFreeSpace: false}});
        findChild(cramped, "compactButton").clicked();
        var dialog2 = findChild(cramped, "compactDialog");
        tryVerify(function() { return dialog2.visible; });
        compare(findChild(cramped, "compactAcceptButton").enabled, false);
    }

    // #228: free space that could not be measured is left out of the
    // preflight, and is not shown as none.
    function test_compactDialogDoesNotShowUnmeasuredSpaceAsNone() {
        const page = makePage({preflight: {deadBytes: 4 * 1024 * 1024, reclaimableBytes: 4 * 1024 * 1024,
                                           archiveBytes: 25 * 1024 * 1024, ratio: 0.18,
                                           requiredFreeBytes: 19 * 1024 * 1024, enoughFreeSpace: false}});
        findChild(page, "compactButton").clicked();
        const dialog = findChild(page, "compactDialog");
        tryVerify(function() { return dialog.visible; });
        compare(findChild(page, "compactAcceptButton").enabled, false);
        const space = findChild(page, "compactSpaceLabel").text;
        verify(space.endsWith("free space could not be measured"), space);
    }

    // A preflight that failed has no figures: the dialog gives its reason
    // and says nothing about the free space.
    function test_compactDialogSaysWhyItsPreflightFailed() {
        const page = makePage({preflight: {error: "the backup archive is unreadable: torn", deadBytes: 0, reclaimableBytes: 0,
                                           archiveBytes: 0, ratio: 0, requiredFreeBytes: 0, enoughFreeSpace: false}});
        findChild(page, "compactButton").clicked();
        const dialog = findChild(page, "compactDialog");
        tryVerify(function() { return dialog.visible; });
        compare(findChild(page, "compactAcceptButton").enabled, false);
        compare(findChild(page, "compactSpaceLabel").visible, false);
        const banner = findChild(page, "compactErrorBanner");
        compare(banner.visible, true);
        verify(banner.text.endsWith("the backup archive is unreadable: torn"), banner.text);
    }

    function test_compactDialogPromisesWhatCompactingFrees() {
        // Dead bytes and what compacting frees differ when entries move
        // across 4 GiB. A sliver of dead space that frees nothing does not
        // offer to compact, and the dialog shows what compacting frees --
        // 5 of 25 GiB, 20% -- not the 18% of dead space.
        var nothing = makePage({preflight: {deadBytes: 1000, reclaimableBytes: 0, archiveBytes: 25 * 1024 * 1024 * 1024,
                                            ratio: 0.0, requiredFreeBytes: 20 * 1024 * 1024 * 1024,
                                            availableFreeBytes: 400 * 1024 * 1024 * 1024, enoughFreeSpace: true}});
        findChild(nothing, "compactButton").clicked();
        var dialog = findChild(nothing, "compactDialog");
        tryVerify(function() { return dialog.visible; });
        compare(findChild(nothing, "compactAcceptButton").enabled, false, "nothing to free, nothing to compact");

        var page = makePage({preflight: {deadBytes: 4.5 * 1024 * 1024 * 1024, reclaimableBytes: 5 * 1024 * 1024 * 1024,
                                         archiveBytes: 25 * 1024 * 1024 * 1024, ratio: 0.18,
                                         requiredFreeBytes: 20 * 1024 * 1024 * 1024,
                                         availableFreeBytes: 400 * 1024 * 1024 * 1024, enoughFreeSpace: true}});
        findChild(page, "compactButton").clicked();
        var dialog2 = findChild(page, "compactDialog");
        tryVerify(function() { return dialog2.visible; });
        var reclaims = findChild(page, "compactReclaimsLabel");
        verify(reclaims !== null);
        verify(reclaims.text.endsWith("(20%)"), reclaims.text);
    }

    // Return answers these dialogs, and answers them with the button the
    // dialog is showing as its default.
    //
    // The three dialogs here supply their own footers, and SeabassDialog's
    // key handling lives on the footer buttons, not on the dialog -- a
    // Dialog is a Popup, and Keys cannot attach to one. A footer that
    // forgets it leaves a dialog that looks answerable from the keyboard,
    // highlight and all, and silently is not.
    //
    // Waits for the HIGHLIGHTED button to hold focus, not for any button.
    // The default is focused by a Qt.callLater when the dialog opens, so
    // a test that presses as soon as something has focus presses before
    // that has run, and measures the box's own initial focus instead of
    // the dialog's answer. That version of this test passed while the
    // shipped behaviour was the opposite one.
    function defaultButtonOf(dialog) {
        var list = dialog.footerButtons();
        for (var i = 0; i < list.length; ++i) {
            if (list[i].highlighted) {
                return list[i];
            }
        }
        return list.length > 0 ? list[list.length - 1] : null;
    }

    // Waits until the dialog has finished opening, not merely until it is
    // visible. Under KDE's style a dialog has an enter transition, and
    // `opened` (with the dialog's onOpened, which re-marks the default and
    // puts focus back on it) only comes at its end. A key sent before then
    // lands on the footer's initial focus and is undone a moment later:
    // measured, a Right pressed during the transition had moved focus to
    // Keep Failed Backup, and once the dialog had opened focus and the
    // highlight were back on Delete Backup. Whether a test saw the key or
    // the undo depended on how busy the machine was.
    function waitUntilOpened(dialog) {
        tryVerify(function() { return dialog.opened; }, 5000, "the dialog must finish opening");
    }

    function pressReturnOn(dialog) {
        tryVerify(function() { return dialog.visible; });
        waitUntilOpened(dialog);
        tryVerify(function() {
            var target = defaultButtonOf(dialog);
            return target !== null && target.activeFocus;
        }, 5000, "the dialog must put focus on the button it is showing as the default");
        keyClick(Qt.Key_Return);
    }

    // Exact, not a substring of the joined list: "compactionPreflight"
    // contains "compact", so a substring check on this page passes
    // whether or not the compaction ever started.
    function called(page, name) {
        return page.controller.calls.indexOf(name) >= 0;
    }

    // The one dialog in the app where Return performs a destructive
    // action, deliberately: a backup whose contents do not match what was
    // written is worse than no backup, and nothing records the failed
    // verification, so a kept archive goes on showing VERIFIED and is
    // offered as a good backup later. See the dialog's own comment.
    // A stick a restore did not finish (#232), over the very backup the
    // restore came from: New Backup is the default and takes Return, and
    // Update Anyway, which replaces the good copy, can never take focus.
    function test_halfRestoredStickDefaultsToANewBackup() {
        var page = makePage({});
        var dialog = findChild(page, "halfRestoredDialog");
        dialog.info = { found: true, sameBackup: true, backupName: "MAIN" };
        dialog.open();
        tryVerify(function() { return dialog.visible; });
        waitUntilOpened(dialog);
        compare(dialog.closePolicy, 0);
        var update = findChild(page, "halfRestoredUpdateAnywayButton");
        compare(update.visible, true);
        compare(update.focusPolicy, Qt.NoFocus);
        compare(findChild(page, "halfRestoredBackUpButton").visible, false);
        tryCompare(findChild(page, "halfRestoredNewBackupButton"), "highlighted", true);
        compare(update.highlighted, false);
        pressReturnOn(dialog);
        verify(called(page, "backUpToNewFile"), "Return must make a new backup");
        verify(!called(page, "backUpAnyway"), "and must not update the good copy");
    }

    // Into another backup it is one question, Back Up being the default.
    function test_halfRestoredStickIntoAnotherBackupAsksOnce() {
        var page = makePage({});
        var dialog = findChild(page, "halfRestoredDialog");
        dialog.info = { found: true, sameBackup: false, backupName: "OTHER" };
        dialog.open();
        tryVerify(function() { return dialog.visible; });
        waitUntilOpened(dialog);
        verify(dialog.headline.indexOf("OTHER") >= 0, dialog.headline);
        compare(findChild(page, "halfRestoredUpdateAnywayButton").visible, false);
        compare(findChild(page, "halfRestoredNewBackupButton").visible, false);
        tryCompare(findChild(page, "halfRestoredBackUpButton"), "highlighted", true);
        findChild(page, "halfRestoredCancelButton").clicked();
        tryVerify(function() { return !dialog.visible; });
        verify(!called(page, "backUpAnyway") && !called(page, "backUpToNewFile"), "Cancel must back up nothing");
    }

    function test_returnTakesTheDefaultOnTheVerifyFailedDialog() {
        var page = makePage({});
        var dialog = findChild(page, "verifyFailedDialog");
        dialog.detail = "3 files in the backup did not match what was written.";
        dialog.open();
        pressReturnOn(dialog);
        verify(!called(page, "deleteBackup"), "Return must keep the backup, the marked default");
    }

    // Deleting it is one arrow key away.
    function test_theVerifyFailedDialogCanStillDeleteFromTheKeyboard() {
        var page = makePage({});
        var dialog = findChild(page, "verifyFailedDialog");
        dialog.detail = "x";
        dialog.open();
        tryVerify(function() { return dialog.visible; });
        waitUntilOpened(dialog);
        const del = findChild(page, "deleteFailedBackupButton");
        tryVerify(function() { return defaultButtonOf(dialog) === findChild(page, "keepFailedBackupButton")
                                      && findChild(page, "keepFailedBackupButton").activeFocus; }, 5000);
        keyClick(Qt.Key_Left);
        tryVerify(function() { return del.activeFocus; }, 5000, "Left must reach Delete Backup");
        compare(del.highlighted, true, "and the highlight must follow it");
        keyClick(Qt.Key_Return);
        verify(called(page, "deleteBackup"), "Return on Delete Backup must delete it");
    }

    // The one that matters most: the way out is declared LAST in this
    // footer, and SeabassDialog's fallback marks the last button when a
    // dialog names no default. Here the last button is the destructive
    // answer, so the dialog has to name its default, or Return throws the
    // partial backup away.
    function test_returnKeepsThePartialBackupRatherThanDiscardingIt() {
        var page = makePage({pendingCancelDecision: true});
        var dialog = findChild(page, "cancelDecisionDialog");
        dialog.open();
        tryVerify(function() { return dialog.visible; });
        tryCompare(findChild(page, "keepPartialButton"), "highlighted", true);
        tryCompare(findChild(page, "discardPartialButton"), "highlighted", false);
        pressReturnOn(dialog);
        verify(called(page, "keepPartial"), "Return must keep the partial backup");
        verify(!called(page, "discardPartial"), "Return must never reach the destructive button");
    }

    // Compact is the default here because the button says so with
    // `focus: true`, not because anything highlights it for free --
    // DialogButtonBox never touches `highlighted`. This is also the one
    // of the three with no applyDefaultButton() behind it, so dropping
    // that one line hands Return to Cancel in silence.
    function test_returnOnTheCompactDialogConfirms() {
        var page = makePage({});
        findChild(page, "compactButton").clicked();
        var dialog = findChild(page, "compactDialog");
        tryVerify(function() { return dialog.visible; });
        // Both halves. Highlighting the accept button is the claim; the
        // other button NOT being highlighted is what tells a real default
        // apart from SeabassDialog's take-the-last-button fallback, which
        // is what Windows was getting and which lands on Cancel.
        tryCompare(findChild(page, "compactAcceptButton"), "highlighted", true);
        tryCompare(findChild(page, "compactCancelButton"), "highlighted", false);
        pressReturnOn(dialog);
        verify(called(page, "compact"), "Return must start the compaction it is showing as the default");
    }

    // ...but never when the button itself refuses. footerButtons() skips a
    // disabled button, so the default falls to Cancel and Return cannot
    // start a compaction there is no room for.
    function test_returnCannotCompactWhenTheButtonIsDisabled() {
        var page = makePage({preflight: {deadBytes: 4.2 * 1024 * 1024 * 1024,
                                         reclaimableBytes: 4.2 * 1024 * 1024 * 1024,
                                         archiveBytes: 25 * 1024 * 1024 * 1024, ratio: 0.18,
                                         requiredFreeBytes: 19 * 1024 * 1024 * 1024,
                                         availableFreeBytes: 1 * 1024 * 1024 * 1024, enoughFreeSpace: false}});
        findChild(page, "compactButton").clicked();
        var dialog = findChild(page, "compactDialog");
        tryVerify(function() { return dialog.visible; });
        tryCompare(findChild(page, "compactAcceptButton"), "enabled", false);
        // And the default moves with it, rather than pointing at a button
        // nobody can press.
        tryCompare(findChild(page, "compactCancelButton"), "highlighted", true);
        pressReturnOn(dialog);
        verify(!called(page, "compact"), "Return must not start a compaction the button refuses");
    }

    // The highlight is what the user reads, and focus is what Return
    // acts on, so the two must never disagree. The footer's own contents
    // are a ListView, which will move focus on an arrow key without
    // touching the highlight if it is allowed to see the key first.
    function test_arrowKeysMoveTheHighlightWithTheFocus() {
        var page = makePage({});
        var dialog = findChild(page, "verifyFailedDialog");
        dialog.detail = "x";
        dialog.open();
        tryVerify(function() { return dialog.visible; });
        var del = findChild(page, "deleteFailedBackupButton");
        var keep = findChild(page, "keepFailedBackupButton");
        waitUntilOpened(dialog);
        tryVerify(function() { return keep.highlighted && keep.activeFocus; }, 5000);
        keyClick(Qt.Key_Left);
        tryVerify(function() { return del.activeFocus; }, 5000, "Left must move the focus");
        compare(del.highlighted, true, "and the highlight must come with it");
        compare(keep.highlighted, false, "the old default must stop looking like the default");
    }

    function test_restoreHandsOffWithStickRootAndArchive() {
        var page = makePage({});
        var got = null;
        page.restoreRequested.connect(function(label, root, archive) { got = {label: label, root: root, archive: archive}; });
        findChild(page, "restoreButton").clicked();
        verify(got !== null);
        compare(got.label, "STICK");
        compare(got.root, "/media/STICK");
        compare(got.archive, "/home/u/Seabass Backups/STICK.zip");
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

    // Opened from the stick's Backup group on Home: Home > STICK > Full
    // Stick Backup, with Home the way back. From Library Health's "Back Up
    // First" that page stands between, and is the way back.
    function test_breadcrumb_data() {
        return [
            {tag: "home", below: 1, hubLabel: "", middle: "", link: false},
            {tag: "library-health", below: 2, hubLabel: "Library Health", middle: "Library Health", link: true},
        ];
    }
    function test_breadcrumb(data) {
        const page = pushOnStack(data.below, {
            stickLabel: "STICK",
            rekordboxPath: "/media/STICK/PIONEER",
            enginePath: "/media/STICK/Engine Library",
            appSettingsController: {stickBackupDirectory: "/home/u/Seabass Backups",
                                    experimentalFeaturesEnabled: true},
            controller: makeFakeController({}),
            hubLabel: data.hubLabel,
        });
        waitForRendering(page);
        const crumb = Breadcrumb.read(page);
        compare(crumb.stick, "STICK");
        compare(crumb.middle, data.middle);
        compare(crumb.middleIsLink, data.link);
        compare(crumb.title, "Full Stick Backup");
        saveCrumbShot(page, "stick-backup-" + data.tag);
    }
}
