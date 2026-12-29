// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "Breadcrumb.js" as Breadcrumb

// RestoreStickBackupPage.qml headless with a fake controller: drive
// selection rules, the analyze/restore calls it makes, and the confirm
// dialog's type-to-confirm gating.
TestCase {
    id: testCase
    name: "RestoreStickBackupPage"
    width: 900
    height: 900
    visible: true
    when: windowShown

    Component {
        id: pageComponent
        RestoreStickBackupPage { width: 880; height: 880 }
    }

    // A stand-in whose properties notify, for the tests where the drive
    // list itself changes under the page (a plain JS object's do not).
    Component {
        id: liveDisksControllerComponent
        QtObject {
            property var disks: []
            property var nextDisks: []
            property string archivePath: "/home/u/Seabass Backups/STICK.zip"
            property string defaultBackupDirectory: "/home/u/Seabass Backups"
            property var archiveInfo: ({error: "", label: "STICK", identifier: "uuid", status: "complete",
                                        createdAt: "2026-09-03T21:14:00", entries: 1161, bytes: 25 * 1024 * 1024 * 1024,
                                        rejectedCount: 0})
            property var preview: ({filesToWrite: 14, filesUnchanged: 1147, bytesToWrite: 500 * 1024 * 1024, extras: 0,
                                    targetHasEngineLibrary: false, freeBytes: 60 * 1024 * 1024 * 1024, enoughFreeSpace: true})
            property var result: ({})
            property bool busy: false
            property bool restoring: false
            property bool analyzing: false
            property string phase: ""
            property real filesDone: 0
            property real filesTotal: 0
            property real bytesDone: 0
            property real bytesTotal: 0
            property real bytesPerSecond: 0
            property real etaSeconds: -1
            property bool waiting: false
            property real progressFraction: -1
            property string currentFile: ""
            property string errorMessage: ""
            property string statusMessage: ""
            property string waitingText: ""
            signal actionFeedback(string message, bool isError, string title)
            property var knownBackups: []
            property bool listingBackups: false
            property var analyzeCalls: []
            property var lastRestore: null
            property int refreshCalls: 0
            property int clearCalls: 0
            function refresh() { refreshCalls += 1; disks = nextDisks; }
            function refreshKnownBackups() {}
            function analyze(mountPoint) { analyzeCalls = analyzeCalls.concat([mountPoint]); }
            function restore(mountPoint, exact, checkEveryFile) { lastRestore = {mountPoint: mountPoint, exact: exact, checkEveryFile: checkEveryFile}; }
            function retryLockedAction() {}
            function cancel() { cancelCalls += 1; }
            function clearResult() { result = ({}); errorMessage = ""; statusMessage = ""; clearCalls += 1; }
            property var mountCalls: []
            property bool listing: false
            signal driveMounted(string mountPoint)
            function mount(devicePath) { mountCalls = mountCalls.concat([devicePath]); }
            property bool canCarryOn: false
            property bool waitingForStick: false
            property string carryOnAdvice: ""
            property string carryOnSubject: ""
            property int cancelCalls: 0
            property int carryOnCalls: 0
            property int carryOnAnywayCalls: 0
            signal playerChangedFiles(var files)
            function carryOn() { carryOnCalls += 1; }
            function carryOnAnyway() { carryOnAnywayCalls += 1; }
            function archivePathForLabel(label) { return defaultBackupDirectory + "/" + label + ".zip"; }
            // The record of unfinished restores (#232), keyed here by mount point.
            property int unfinishedRevision: 0
            property var unfinished: ({})
            property var leaveCalls: []
            function unfinishedRestoreFor(mountPoint) { return unfinished[mountPoint] || ({}); }
            function leaveStickAsItIs(mountPoint) {
                leaveCalls = leaveCalls.concat([mountPoint]);
                const rest = Object.assign({}, unfinished);
                delete rest[mountPoint];
                unfinished = rest;
                unfinishedRevision += 1;
            }
        }
    }

    Component {
        id: realControllerComponent
        RestoreStickBackupController {}
    }
    // Holds the controller by a QObject property, which Qt nulls once the
    // object is really gone (destroy() only schedules it).
    QtObject {
        id: holder
        property QtObject controller: null
    }

    function makeDisk(overrides) {
        var disk = {
            label: "STICK",
            mountPoint: "/media/STICK",
            devicePath: "/dev/sdb1",
            wholeDiskPath: "/dev/sdb",
            capacityBytes: 64 * 1024 * 1024 * 1024,
            mounted: true,
            hasNoFilesystem: false,
            hasDjLibrary: false,
            usable: true,
            rootEntries: [],
            rootUnlisted: false,
        };
        for (var key in overrides) {
            disk[key] = overrides[key];
        }
        return disk;
    }

    function makeFakeController(disks, overrides) {
        var c = {
            disks: disks,
            archivePath: "/home/u/Seabass Backups/STICK.zip",
            defaultBackupDirectory: "/home/u/Seabass Backups",
            archiveInfo: {error: "", label: "STICK", identifier: "uuid", status: "complete",
                          createdAt: "2026-09-03T21:14:00", entries: 1161, bytes: 25 * 1024 * 1024 * 1024, rejectedCount: 0},
            preview: {filesToWrite: 14, filesUnchanged: 1147, bytesToWrite: 500 * 1024 * 1024, extras: 0,
                      targetHasEngineLibrary: false, freeBytes: 60 * 1024 * 1024 * 1024, enoughFreeSpace: true},
            result: {},
            busy: false,
            restoring: false,
            analyzing: false,
            phase: "",
            filesDone: 0,
            filesTotal: 0,
            bytesDone: 0,
            bytesTotal: 0,
            bytesPerSecond: 0,
            etaSeconds: -1,
            waiting: false, progressFraction: -1,
            currentFile: "",
            errorMessage: "",
            statusMessage: "",
            waitingText: "",
            knownBackups: [],
            listingBackups: false,
            analyzeCalls: [],
            lastRestore: null,
            mountCalls: [],
            refresh: function() {},
            refreshKnownBackups: function() {},
            analyze: function(mountPoint) { this.analyzeCalls.push(mountPoint); },
            restore: function(mountPoint, exact, checkEveryFile) { this.lastRestore = {mountPoint: mountPoint, exact: exact, checkEveryFile: checkEveryFile}; },
            cancel: function() {},
            clearCalls: 0,
            clearResult: function() { this.result = {}; this.clearCalls += 1; },
            mount: function(devicePath) { this.mountCalls.push(devicePath); },
            archivePathForLabel: function(label) { return this.defaultBackupDirectory + "/" + label + ".zip"; },
        };
        for (var key in overrides) {
            c[key] = overrides[key];
        }
        return c;
    }

    // What the page reads on the real AppSettingsController. Without it
    // the currentFolder binding throws in every test in this file --
    // invisible, because the QML runner has no global failOnWarning.
    function fakeAppSettings() {
        return {
            toLocalFileUrl: function(p) { return "file://" + p; },
            localPathFromUrl: function(u) { return u.replace(/^file:\/\//, ""); },
        };
    }

    function makePage(disks, controllerOverrides, pageProps) {
        var props = {controller: makeFakeController(disks, controllerOverrides || {}),
                     appSettingsController: fakeAppSettings()};
        for (var key in (pageProps || {})) {
            props[key] = pageProps[key];
        }
        return createTemporaryObject(pageComponent, testCase, props);
    }

    // #228: while the preview is still being worked out there are no
    // figures, and the free space line stays away.
    function test_freeSpaceIsShownOnceTheFiguresAreKnown() {
        const analysing = makePage([makeDisk({})], {preview: {}});
        compare(findChild(analysing, "previewLabel").text, "Analyzing…");
        compare(findChild(analysing, "freeSpaceLabel").visible, false);
        const figures = {filesToWrite: 14, filesUnchanged: 0, bytesToWrite: 500 * 1024 * 1024, extras: 0,
                         targetHasEngineLibrary: false, enoughFreeSpace: false};
        const unmeasured = findChild(makePage([makeDisk({})], {preview: figures}), "freeSpaceLabel");
        compare(unmeasured.visible, true);
        verify(unmeasured.text.startsWith("Could not be measured"), unmeasured.text);
        const known = findChild(makePage([makeDisk({})], {}), "freeSpaceLabel");
        compare(known.visible, true);
        verify(known.text.indexOf(" available, ") > 0, known.text);
    }

    // #480: a database that is left as it is, is not "already there".
    function test_previewNamesWhatIsHeldBack() {
        const figures = {filesToWrite: 14, filesUnchanged: 3, bytesToWrite: 500 * 1024 * 1024, extras: 0,
                         targetHasEngineLibrary: false, enoughFreeSpace: true};
        const none = findChild(makePage([makeDisk({})], {preview: figures}), "previewLabel").text;
        verify(none.endsWith("3 already there, checked first"), none);
        const held = Object.assign({filesHeldBack: 1}, figures);
        const text = findChild(makePage([makeDisk({})], {preview: held}), "previewLabel").text;
        verify(text.endsWith("3 already there, checked first, 1 held back"), text);
    }

    // #499: a library left with its last changes unfinished is named before
    // the restore starts, with what the restore does with it. Not a question
    // of its own: the Restore button and its confirmation stay as they are.
    function test_aStickNotEjectedProperlyIsNamed() {
        const figures = {filesToWrite: 14, filesUnchanged: 3, bytesToWrite: 500 * 1024 * 1024, extras: 1,
                         targetHasEngineLibrary: true, freeBytes: 60 * 1024 * 1024 * 1024, enoughFreeSpace: true};
        const plain = makePage([makeDisk({})], {preview: figures});
        const plainNote = findChild(plain, "notEjectedNote");
        verify(plainNote === null || !plainNote.visible, "nothing to say without such a file");
        const replaced = {database: "Engine Library/Database2/m.db", text: "the m.db sentence", textExact: "the m.db sentence"};
        const notInBackup = {database: "PIONEER/rekordbox/exportLibrary.db", text: "the overlay sentence",
                             textExact: "the exact sentence"};
        const withLogs = Object.assign({logNotes: [replaced, notInBackup]}, figures);
        const overlay = makePage([makeDisk({})], {preview: withLogs});
        const note = findChild(overlay, "notEjectedNote");
        verify(note !== null, "the page has the note");
        compare(note.visible, true);
        compare(note.text, "This stick was not ejected properly last time.\nthe m.db sentence\nthe overlay sentence");
        const exact = findChild(makePage([makeDisk({})], {preview: withLogs}, {exact: true}), "notEjectedNote");
        compare(exact.text, "This stick was not ejected properly last time.\nthe m.db sentence\nthe exact sentence");
        // An exact restore that removes nothing says what an overlay does.
        const partial = Object.assign({extrasStay: "the backup could not read the whole stick"}, withLogs);
        const stays = findChild(makePage([makeDisk({})], {preview: partial}, {exact: true}), "notEjectedNote");
        compare(stays.text, "This stick was not ejected properly last time.\nthe m.db sentence\nthe overlay sentence");
        compare(findChild(overlay, "openConfirmButton").enabled, true, "a note, not a block");
        compare(overlay.needsTypedConfirmation, plain.needsTypedConfirmation, "no question of its own");
        const onlyReplaced = makePage([makeDisk({})], {preview: Object.assign({logNotes: [replaced]}, figures)});
        compare(onlyReplaced.needsTypedConfirmation, plain.needsTypedConfirmation, "no question where it is replaced anyway");
    }

    // The first *usable* drive is preselected, not merely the first one:
    // an unmounted or unformatted drive cannot receive a restore.
    function test_screenshots() {
        if (!screenshotDir || screenshotDir.length === 0) return;
        grabImage(makePage([makeDisk({})], {})).save(screenshotDir + "/restore-page.png");
        grabImage(makePage([makeDisk({})], {busy: true, restoring: true, phase: "writing", filesDone: 3, filesTotal: 14,
                                            bytesDone: 1024 * 1024 * 1024, bytesTotal: 4 * 1024 * 1024 * 1024,
                                            bytesPerSecond: 30 * 1024 * 1024, etaSeconds: 95,
                                            currentFile: "Contents/Artist - Title.mp3"})).save(screenshotDir + "/restore-page-progress.png");
        // Run again onto a drive the first run got most of the way through:
        // the bar picks up where that run stopped, against the whole backup.
        grabImage(makePage([makeDisk({})], {busy: true, restoring: true, phase: "writing", filesDone: 1150, filesTotal: 1161,
                                            bytesDone: 24 * 1024 * 1024 * 1024, bytesTotal: 25 * 1024 * 1024 * 1024,
                                            bytesPerSecond: 30 * 1024 * 1024, etaSeconds: 34,
                                            currentFile: "Contents/Artist - Title.mp3"})).save(screenshotDir + "/restore-page-progress-resumed.png");
        grabImage(makePage([makeDisk({})], {
            result: {filesWritten: 14, filesUnchanged: 1147, directoriesCreated: 3, extrasRemoved: 0, rejected: [],
                     writeErrors: [], warnings: [], missingTracks: [], databaseChecked: true},
            statusMessage: "Restored STICK from its backup."})).save(screenshotDir + "/restore-page-result.png");
        // The report with rows pointing at files that are gone, as round
        // 8's TESTRIG_2 restored onto A1 showed it: twelve of them, long
        // paths, one with a control byte in a folder name. What the
        // picture has to show is the note and the repair button, which
        // the unbounded path labels once pushed off the overlay's edge.
        grabImage(makePage([makeDisk({})], {
            result: {filesWritten: 1, filesUnchanged: 760, directoriesCreated: 0, extrasRemoved: 0, rejected: [],
                     writeErrors: [], warnings: [], databaseChecked: true,
                     missingTracks: [
                         "/media/sebas/A1/Contents/Ann Clue/FCKNG SERIOUS - NINE YEARS/Ann Clue - Fräulein Schmidt (Original Mix).mp3",
                         "/media/sebas/A1/Contents/2088/You Can Feel It/2088 - You Can Feel It.m4a.missing",
                         "/media/sebas/A1/Engine Library/Contents",
                         "/media/sebas/A1/Contents/UnknownArtist/UnknownAlbum/A11-flac48.flac.missing",
                         "/media/sebas/A1/Contents/AKKI (DE)/Olympus/Tiësto, Böhmer - Røyksopp Café.mp3",
                         "/media/sebas/A1/Contents/UnknownArtist/UnknownAlbum/A15-untagged.mp3",
                         "/media/sebas/A1/Contents/A\uFFFD/Olympus/A16-control-byte.mp3",
                         "/media/sebas/A1/Engine Library/..\\Contents\\Adrianna, Tao Andra\\Shake the Underground (Tao Andra Remix).mp3",
                         "/media/sebas/A1/Engine Library/..\\Contents\\AKKI (DE)\\Lost In Time\\AKKI (DE) - Lost In Time.mp3",
                         "/media/sebas/A1/Contents/2 Unlimited/Unlimited Hits & Remixes/2 Unlimited - No Limit.mp3.missing",
                         "/media/sebas/A1/Contents/2 Unlimited/Unlimited Hits & Remixes/2 Unlimited - No Limit-1.mp3 ",
                         "/media/sebas/A1/Engine Library/..\\Contents\\AREA ØNE\\Back To The Oldschool\\AREA ØNE - Back To The Oldschool.mp3"]},
            statusMessage: "Backup restored. 1 file written (760 already up to date)."
            })).save(screenshotDir + "/restore-page-result-missing-tracks.png");
    }

    // Restoring graduated from experimental on 2026-09-17; the header
    // still carried the EXPERIMENTAL pill afterwards.
    function test_carriesNoExperimentalBadge() {
        const page = makePage([makeDisk({})], {});
        verify(page !== null);
        compare(findChild(page, "experimentalBadge"), null);
    }

    // While the backup folder is read the page shows the same overlay as
    // Match Duplicate Cues, and takes it away once the list has landed.
    function test_scanningOverlayWhileListingBackups() {
        const page = makePage([makeDisk({})], {listingBackups: true});
        const overlay = findChild(page, "scanOverlay");
        verify(overlay !== null);
        compare(overlay.visible, true);
        compare(overlay.label, "Scanning existing backups...");
        if (screenshotDir && screenshotDir.length > 0) {
            wait(500);  // the sweeping bar starts off to the left of its track
            grabImage(page).save(screenshotDir + "/restore-page-scanning.png");
        }
        page.controller = makeFakeController([makeDisk({})], {listingBackups: false});
        compare(overlay.visible, false);
    }

    // Step 1 must not say the folder is empty before it has been read:
    // while the listing runs it says it is looking, and "No backups found"
    // only once a listing came back with none.
    function test_noBackupsFoundOnlyAfterTheListing() {
        const page = makePage([makeDisk({})], {listingBackups: true, knownBackups: []});
        const label = findChild(page, "knownBackupsLabel");
        verify(label.text.indexOf("No backups found") < 0, label.text);
        page.controller = makeFakeController([makeDisk({})], {listingBackups: false, knownBackups: []});
        compare(label.text.indexOf("No backups found"), 0, label.text);
    }

    // Listing until the result has been handled, not until the worker
    // returns. A missing folder lists in well under a millisecond; the UI
    // thread is held here without turning the event loop, as a busy frame
    // holds it, so the worker is certainly done before its result is
    // taken. "Not listing" in that window lifted the overlay, and offered
    // "no backups", over a list that had not been read yet.
    function test_listingLastsUntilItsResultLands() {
        const controller = createTemporaryObject(realControllerComponent, testCase);
        controller.defaultBackupDirectory = "/nonexistent/seabass-restore-test";
        const until = Date.now() + 200;
        while (Date.now() < until) {
            // Hold the UI thread; the worker finishes meanwhile.
        }
        verify(controller.listingBackups, "still listing: the result has not been handled yet");
        tryVerify(function() { return !controller.listingBackups; }, 10000, "and done once it has");
    }

    // The backup folder changed while the old one was still being listed:
    // the list that ends up on the page is the new folder's. The refresh
    // asked for mid-listing used to be dropped, leaving the old folder's
    // backups offered under the new folder's name.
    function test_aFolderChangedMidListingListsTheNewFolder() {
        const folder = controllerFixture.slowBackupFolder(5);
        verify(folder.length > 0, "could not make the backup folder");
        const controller = createTemporaryObject(realControllerComponent, testCase);
        controller.defaultBackupDirectory = folder;
        verify(controller.listingBackups);
        controller.defaultBackupDirectory = "/nonexistent/seabass-restore-test";
        tryVerify(function() { return !controller.listingBackups; }, 10000);
        compare(controller.knownBackups.length, 0, "the new, empty folder's list, not the old one's");

        // And the other way round: the listing that lands last is the
        // folder asked for last.
        controller.defaultBackupDirectory = "/nonexistent/seabass-restore-test-2";
        verify(controller.listingBackups);
        controller.defaultBackupDirectory = folder;
        tryVerify(function() { return !controller.listingBackups; }, 10000);
        compare(controller.knownBackups.length, 5, "the new folder's five backups");
        controllerFixture.removeSlowBackupFolder();
    }

    // Leaving the page while its backup folder is still being listed
    // destroys the controller mid-listing. That must not hold the window
    // until the listing is done (it did: the destructor waited for it, 0.5
    // s on a warm folder of four 1 GB backups, 5 s and more cold), and the
    // result that lands later must reach nothing.
    function test_leavingMidListingDoesNotWaitForIt() {
        const folder = controllerFixture.slowBackupFolder(20000);
        verify(folder.length > 0, "could not make the slow folder");
        // How long the listing takes here, run to the end.
        const whole = createTemporaryObject(realControllerComponent, testCase);
        const started = Date.now();
        whole.defaultBackupDirectory = folder;
        verify(whole.listingBackups);
        tryVerify(function() { return !whole.listingBackups && whole.knownBackups.length === 20000; }, 30000);
        const listingMs = Date.now() - started;
        verify(listingMs >= 200, "the folder lists in " + listingMs + " ms, too fast to tell a wait from none");

        holder.controller = realControllerComponent.createObject(null);
        holder.controller.defaultBackupDirectory = folder;
        verify(holder.controller.listingBackups);
        const left = Date.now();
        holder.controller.destroy();
        tryVerify(function() { return holder.controller === null; }, 30000);
        const stalledMs = Date.now() - left;
        verify(stalledMs < listingMs / 2, "destroying the controller took " + stalledMs
               + " ms against a " + listingMs + " ms listing: it waited for the listing");
        // Let the orphaned listing run out before its folder goes.
        wait(listingMs);
        controllerFixture.removeSlowBackupFolder();
    }

    function test_preselectsFirstUsableDriveAndAnalyzesIt() {
        var unmounted = makeDisk({label: "OLD", mountPoint: "", mounted: false, usable: false});
        var blank = makeDisk({label: "NEW", mountPoint: "", hasNoFilesystem: true, usable: false});
        var good = makeDisk({label: "STICK"});
        var page = makePage([unmounted, blank, good]);
        verify(page !== null);
        compare(page.selectedIndex, 2);
        compare(page.controller.analyzeCalls.length, 1);
        compare(page.controller.analyzeCalls[0], "/media/STICK");
    }

    // A drive that does not answer is listed and cannot be picked. The one
    // chosen before is still the one chosen, with its preview, and only the
    // restore waits.
    function test_aDriveThatDoesNotAnswerStaysChosen() {
        const other = makeDisk({label: "OTHER", mountPoint: "/media/OTHER", devicePath: "/dev/sdc1"});
        const page = makePage([makeDisk({}), other]);
        compare(page.selectedIndex, 0);
        const fake = page.controller;
        compare(fake.analyzeCalls.length, 1);
        compare(page.canRestore, true);
        page.controller = Object.assign({}, fake, {disks: [makeDisk({silent: true, usable: false}), other]});
        compare(page.selectedIndex, 0);
        compare(page.chosenDriveGone, false);
        compare(page.canRestore, false);
        compare(findChild(page, "driveRadio_0").enabled, false);
        compare(findChild(page, "driveRadio_1").enabled, true);
        verify(findChild(findChild(page, "driveRadio_0"), "driveContentsLabel").text.endsWith("doesn't answer"));
        page.controller = Object.assign({}, fake, {disks: [makeDisk({}), other]});
        compare(page.selectedIndex, 0);
        compare(page.canRestore, true);
        compare(fake.analyzeCalls.length, 1, "nothing changed on it, so it is not compared again");
    }

    // Picking the picked drive again does nothing, so the message brings its
    // own way to try again; it compares, and restores nothing.
    function test_aDriveThatDidNotAnswerCanBeTriedAgain() {
        const fake = {canTryAgain: true, tries: 0, preview: {}, errorMessage: "USB stick STICK doesn't answer.",
                      tryAgain: function() { this.tries += 1; }};
        const page = makePage([makeDisk({})], fake);
        const button = findChild(page, "tryAgainButton");
        compare(button.visible, true);
        compare(button.text, "Try Again");
        compare(page.canRestore, false);
        button.clicked();
        compare(page.controller.tries, 1);
        compare(page.controller.lastRestore, null);
        compare(findChild(makePage([makeDisk({})]), "tryAgainButton").visible, false);
    }

    // The page was opened for this drive: it is looked at once it answers,
    // and no other is picked in its place.
    function test_thePreselectedDriveIsLookedAtOnceItAnswers() {
        const other = makeDisk({label: "OTHER", mountPoint: "/media/OTHER", devicePath: "/dev/sdc1"});
        const page = makePage([other, makeDisk({silent: true, usable: false})], {}, {preselectedMountPoint: "/media/STICK"});
        const calls = page.controller.analyzeCalls;
        compare(page.canRestore, false);
        verify(calls.indexOf("/media/STICK") < 0 && calls.indexOf("/media/OTHER") < 0);
        page.controller = Object.assign({}, page.controller, {disks: [other, makeDisk({})]});
        compare(page.selectedDisk.label, "STICK");
        compare(calls[calls.length - 1], "/media/STICK");

        // As the app does it: the same controller with another list. The
        // backup of a restore that did not finish on it is chosen as well.
        const live = createTemporaryObject(liveDisksControllerComponent, testCase,
                                           {disks: [other, makeDisk({silent: true, usable: false})]});
        live.unfinished = {"/media/STICK": {found: true, backupName: "OLDER", archivePath: "/b/OLDER.zip", archiveFound: true}};
        const opened = createTemporaryObject(pageComponent, testCase,
                                             {controller: live, appSettingsController: fakeAppSettings(),
                                              preselectedMountPoint: "/media/STICK"});
        verify(live.analyzeCalls.indexOf("/media/STICK") < 0 && live.archivePath !== "/b/OLDER.zip");
        live.disks = [other, makeDisk({})];
        compare(opened.selectedDisk.label, "STICK");
        compare(live.analyzeCalls[live.analyzeCalls.length - 1], "/media/STICK");
        compare(live.archivePath, "/b/OLDER.zip");
    }

    function test_preselectedMountPointWinsAndArchiveIsTakenOver() {
        var a = makeDisk({label: "A", mountPoint: "/media/A"});
        var b = makeDisk({label: "B", mountPoint: "/media/B"});
        var page = makePage([a, b], {}, {preselectedMountPoint: "/media/B", preselectedArchivePath: "/x/B.zip"});
        compare(page.selectedIndex, 1);
        compare(page.controller.archivePath, "/x/B.zip");
        compare(page.controller.analyzeCalls[0], "/media/B");
    }

    function test_labelOnlyPreselectionDerivesTheArchivePath() {
        var page = makePage([makeDisk({})], {}, {preselectedLabel: "WHALESHARK2"});
        compare(page.controller.archivePath, "/home/u/Seabass Backups/WHALESHARK2.zip");
    }

    function test_restoreDisabledUntilAnalyzed() {
        var page = makePage([makeDisk({})], {preview: {}});
        compare(findChild(page, "openConfirmButton").enabled, false);
        var analyzed = makePage([makeDisk({})]);
        compare(findChild(analyzed, "openConfirmButton").enabled, true);
    }

    // An exact restore from a backup that did not read the whole stick
    // removes nothing, so its progress shows no removing step.
    function test_removingPhaseOnlyWhenExtrasGo() {
        const figures = {filesToWrite: 14, filesUnchanged: 1147, bytesToWrite: 500 * 1024 * 1024, extras: 3,
                         targetHasEngineLibrary: false, freeBytes: 60 * 1024 * 1024 * 1024, enoughFreeSpace: true};
        const removes = makePage([makeDisk({})], {preview: figures, restoring: true, busy: true, phase: "writing"},
                                 {exact: true});
        verify(findChild(removes, "restoreProgressFrame").phases.indexOf("removing") >= 0);
        const partial = Object.assign({extrasStay: "the backup could not read the whole stick"}, figures);
        const stays = makePage([makeDisk({})], {preview: partial, restoring: true, busy: true, phase: "writing"},
                               {exact: true});
        compare(findChild(stays, "restoreProgressFrame").phases.indexOf("removing"), -1);
        const overlay = makePage([makeDisk({})], {preview: figures, restoring: true, busy: true, phase: "writing"});
        compare(findChild(overlay, "restoreProgressFrame").phases.indexOf("removing"), -1);
    }

    function test_restoreDisabledWithoutFreeSpace() {
        var page = makePage([makeDisk({})], {preview: {filesToWrite: 1, filesUnchanged: 0, bytesToWrite: 10, extras: 0,
                                                        targetHasEngineLibrary: false, freeBytes: 1, enoughFreeSpace: false}});
        compare(findChild(page, "openConfirmButton").enabled, false);
    }

    // An unfinished update is restorable: the restore rolls it back. The page
    // says so, and does not hold the Restore button back for it.
    function test_unfinishedUpdateIsNotedAndStillRestorable() {
        var plain = makePage([makeDisk({})]);
        compare(findChild(plain, "rollbackNote").visible, false);
        var page = makePage([makeDisk({})], {preview: {filesToWrite: 14, filesUnchanged: 1147, bytesToWrite: 500 * 1024 * 1024,
                                                        extras: 0, targetHasEngineLibrary: false, freeBytes: 8 * 1024 * 1024 * 1024,
                                                        enoughFreeSpace: true, rollsBackUnfinishedUpdate: true}});
        compare(findChild(page, "rollbackNote").visible, true);
        compare(findChild(page, "openConfirmButton").enabled, true);
    }

    // The home screen's warning that the stick changed since its last full
    // backup is on the restore page too, for the drive chosen, as the
    // advisor has it; not for a drive it says is backed up.
    function test_changedSinceBackupIsWarned() {
        const preview = {filesToWrite: 14, filesUnchanged: 1147, bytesToWrite: 500 * 1024 * 1024, extras: 0,
                         targetHasEngineLibrary: true, freeBytes: 8 * 1024 * 1024 * 1024, enoughFreeSpace: true};
        const advisor = {advice: {"/media/STICK": {state: "outdated",
                                                   detail: "The library has changed since its last backup."}}};
        const page = makePage([makeDisk({})], {preview: preview}, {backupAdvisor: advisor});
        const banner = findChild(page, "changedSinceBackupBanner");
        verify(banner !== null);
        compare(banner.visible, true);
        compare(banner.text, "Update the full stick backup: The library has changed since its last backup. "
                + "Restoring now replaces those changes. To keep them, first back the stick up under a new name: "
                + "updating its backup would replace the one you may want to restore.");
        compare(findChild(page, "openConfirmButton").enabled, true, "a warning, not a block");

        // Not urged to update a backup that may hold the newer library.
        const unknown = makePage([makeDisk({})], {preview: preview},
                                 {backupAdvisor: {advice: {"/media/STICK": {state: "outdated", newerUnknown: true,
                                                                            detail: "Seabass cannot tell which is newer."}}}});
        const unknownBanner = findChild(unknown, "changedSinceBackupBanner");
        compare(unknownBanner.visible, true);
        compare(unknownBanner.text, "The library on this stick is not the one in its last backup, and Seabass "
                + "cannot tell which is newer. Restoring replaces the library on the stick. To keep both, first back the "
                + "stick up under a new name.");

        const current = makePage([makeDisk({})], {preview: preview},
                                 {backupAdvisor: {advice: {"/media/STICK": {state: "current", detail: "Backup is up to date."}}}});
        compare(findChild(current, "changedSinceBackupBanner").visible, false, "backed up: nothing to warn of");
        const none = makePage([makeDisk({})], {preview: preview});
        compare(findChild(none, "changedSinceBackupBanner").visible, false, "no advisor: nothing said");
    }

    // An advisor that answers as the real one does: asked to read again,
    // the drive is pending until its new word is in.
    Component {
        id: advisorComponent
        QtObject {
            property var advice: ({"/media/STICK": {state: "outdated",
                                                    detail: "The library has changed since its last backup."}})
            property var pending: []
            property int reassessed: 0
            function reassessAll() {
                reassessed += 1;
                pending = ["/media/STICK"];
            }
            function answer(state, detail) {
                advice = {"/media/STICK": {state: state, detail: detail}};
                pending = [];
            }
        }
    }

    // A restore replaces what the warning was about: when it ends the
    // advisor is asked again, and the warning waits for its new word.
    function test_changedSinceBackupIsAskedAgainAfterARestore() {
        const preview = {filesToWrite: 14, filesUnchanged: 1147, bytesToWrite: 500 * 1024 * 1024, extras: 0,
                         targetHasEngineLibrary: true, freeBytes: 8 * 1024 * 1024 * 1024, enoughFreeSpace: true};
        const advisor = createTemporaryObject(advisorComponent, testCase);
        const controller = createTemporaryObject(liveDisksControllerComponent, testCase,
                                                 {disks: [makeDisk({})], nextDisks: [makeDisk({})], preview: preview});
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controller: controller, appSettingsController: fakeAppSettings(),
                                            backupAdvisor: advisor});
        const banner = findChild(page, "changedSinceBackupBanner");
        compare(banner.visible, true, "changed since its backup: warned before the restore");
        compare(advisor.reassessed, 0, "opening the page asks nothing");
        advisor.pending = ["/media/STICK"];
        compare(banner.visible, true, "before a restore the warning stands while the advisor reads again");
        advisor.pending = [];

        controller.restoring = true;
        compare(advisor.reassessed, 0, "nothing is asked while the restore runs");
        controller.restoring = false;
        compare(advisor.reassessed, 1, "the restore ended: the advisor reads the stick again");
        compare(banner.visible, false, "its old word is not shown while it reads");

        advisor.answer("current", "Backup is up to date.");
        compare(banner.visible, false, "the stick now holds its backup: nothing to warn of");
        advisor.answer("outdated", "The library has changed since its last backup.");
        compare(banner.visible, true, "and a stick that differs again is warned of again");
    }

    // A restore cut off by a pull (#232): once the stick is back the page
    // offers Carry On, with the check's advice when it found damage, and a
    // player's change is asked about before anything is written.
    function test_carryOnRowAndPlayerChangedDialog() {
        const controller = createTemporaryObject(liveDisksControllerComponent, testCase,
                                                 {disks: [makeDisk({})], nextDisks: [makeDisk({})]});
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controller: controller, appSettingsController: fakeAppSettings()});
        const row = findChild(page, "carryOnRow");
        compare(row.visible, false, "nothing to carry on: no row");
        controller.canCarryOn = true;
        tryCompare(row, "visible", true);
        verify(findChild(page, "carryOnText").text.indexOf("back and checked") >= 0);
        const replaces = "Files of the backup that were changed on the stick since are replaced by the backup's version.";
        verify(findChild(page, "carryOnText").text.indexOf(replaces) >= 0, "the plain text says what is replaced");
        controller.carryOnAdvice = "It is back, but export.pdb could not be read. Run Check and Repair on it.";
        compare(findChild(page, "carryOnText").text, controller.carryOnAdvice + " " + replaces,
                "the advice replaces the plain text, and still says what is replaced");
        // The row says where Carry On writes and how (review NIT).
        compare(findChild(page, "carryOnSubject").visible, false, "no subject: no line");
        controller.carryOnSubject = "Onto /media/X, Exact restore.";
        tryCompare(findChild(page, "carryOnSubject"), "visible", true);
        compare(findChild(page, "carryOnSubject").text, controller.carryOnSubject);
        // The row just appeared: click where the layout has put it.
        verify(waitForPolish(page.Window.window));
        const button = findChild(page, "carryOnButton");
        tryVerify(() => button.width > 0 && button.height > 0, 2000, "the button is laid out");
        mouseClick(button);
        compare(controller.carryOnCalls, 1, "Carry On asks the controller");
        compare(controller.carryOnAnywayCalls, 0);

        const dialog = findChild(page, "playerChangedDialog");
        controller.playerChangedFiles(["PIONEER/rekordbox/exportExt.pdb"]);
        tryVerify(function() { return dialog.visible; });
        verify(dialog.headline.indexOf("PIONEER/rekordbox/exportExt.pdb") >= 0, "the dialog names the file");
        // Review MUST 3: backing the half-restored stick up would most often
        // update the very backup being restored. No such advice here.
        verify(!/back (the stick|it) up|update the backup/i.test(dialog.detailText),
               "no advice to back the stick up: " + dialog.detailText);
        dialog.reject();
        tryVerify(function() { return !dialog.visible; });
        // Review NIT: hundreds of analysis files make no readable dialog.
        const many = [];
        for (let i = 0; i < 40; ++i)
            many.push("PIONEER/USBANLZ/P0" + i + "/ANLZ0000.DAT");
        controller.playerChangedFiles(many);
        tryVerify(function() { return dialog.visible; });
        verify(dialog.headline.indexOf(many[0]) >= 0, "the first files are named");
        compare(dialog.headline.indexOf(many[39]), -1, "not all forty");
        verify(dialog.headline.indexOf("and 35 more") >= 0, "the rest is counted: " + dialog.headline);
        dialog.reject();
        tryVerify(function() { return !dialog.visible; });
        compare(controller.carryOnAnywayCalls, 0, "cancelled: nothing is written");
        controller.playerChangedFiles(["PIONEER/rekordbox/exportExt.pdb"]);
        tryVerify(function() { return dialog.visible; });
        dialog.accept();
        compare(controller.carryOnAnywayCalls, 1, "accepted: the restore carries on");
        controller.canCarryOn = false;
        tryCompare(row, "visible", false);
    }

    // A restore of the selected stick that did not finish in an earlier run (#232): the page says so,
    // names the backup and chooses it, once, and Leave the Stick as It Is forgets the record.
    function test_unfinishedRestoreNote() {
        const other = "/home/u/Seabass Backups/OTHER.zip";
        const controller = createTemporaryObject(liveDisksControllerComponent, testCase,
                                                 {disks: [makeDisk({})], nextDisks: [makeDisk({})]});
        controller.unfinished = {"/media/STICK": {found: true, backupName: "OTHER", archivePath: other,
                                                  archiveFound: true, archiveChanged: false, exact: false,
                                                  stickLabel: "STICK", startedUtc: "2026-12-20T20:00:00Z",
                                                  stoppedUtc: "2026-12-20T20:05:00Z"}};
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controller: controller, appSettingsController: fakeAppSettings()});
        const note = findChild(page, "unfinishedNote");
        tryCompare(note, "visible", true);
        const text = findChild(page, "unfinishedNoteText").text;
        verify(text.indexOf("OTHER") >= 0 && text.indexOf("did not finish") >= 0, text);
        verify(text.indexOf("Unplug") < 0, text);
        const flushed = {found: true, backupName: "OTHER", archivePath: other, archiveFound: true, notAllTaken: true};
        const asItWas = controller.unfinished;
        controller.unfinished = {"/media/STICK": flushed};
        controller.unfinishedRevision += 1;
        tryVerify(() => findChild(page, "unfinishedNoteText").text.endsWith("Unplug the stick and plug it in again first."));
        controller.unfinished = asItWas;
        controller.unfinishedRevision += 1;
        compare(controller.archivePath, other, "the backup of the unfinished restore is chosen");
        verify(controller.analyzeCalls.indexOf("/media/STICK") >= 0, "and compared with the stick");

        // The user picks another backup: it is not taken back.
        page.chooseArchive("/home/u/Seabass Backups/STICK.zip");
        compare(controller.archivePath, "/home/u/Seabass Backups/STICK.zip");

        // Carry On of this run speaks instead of the note.
        controller.canCarryOn = true;
        tryCompare(note, "visible", false);
        controller.canCarryOn = false;
        tryCompare(note, "visible", true);

        verify(waitForPolish(page.Window.window));
        const leave = findChild(page, "leaveStickAsItIsButton");
        tryVerify(() => leave.width > 0 && leave.height > 0, 2000, "the button is laid out");
        mouseClick(leave);
        compare(controller.leaveCalls, ["/media/STICK"], "the record of this stick is forgotten");
        tryCompare(note, "visible", false);

        // A list that cannot be read: said, and the stick can be left as it
        // is here too, or Back Up and Clone keep asking about it (follow-up
        // review of fef9f452e).
        controller.unfinished = {"/media/STICK": {unknown: true}};
        controller.unfinishedRevision += 1;
        tryCompare(note, "visible", true);
        verify(findChild(page, "unfinishedNoteText").text.indexOf("cannot tell") >= 0);
        tryCompare(leave, "visible", true);
        verify(findChild(page, "leaveStickAsItIsText").text.indexOf("stops asking") >= 0);
        verify(waitForPolish(page.Window.window));
        tryVerify(() => leave.width > 0 && leave.height > 0, 2000, "the button is laid out");
        mouseClick(leave);
        compare(controller.leaveCalls, ["/media/STICK", "/media/STICK"], "the stick is taken as known");
        tryCompare(note, "visible", false);
    }

    // The real order (#232 S6b review MUST 1): a pulled restore ends in a
    // report that covers the form, and the stick comes back while it is on
    // screen. The wait and Carry On are said in the report itself, clicked
    // there like a user would, and Close leaves the offer standing.
    function test_carryOnFromTheReportOfAPulledRestore() {
        const controller = createTemporaryObject(liveDisksControllerComponent, testCase,
                                                 {disks: [makeDisk({})], nextDisks: [makeDisk({})]});
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controller: controller, appSettingsController: fakeAppSettings()});
        findChild(page, "confirmDialog").accepted();
        verify(controller.lastRestore !== null);
        controller.restoring = true;
        controller.busy = true;
        controller.restoring = false;
        controller.busy = false;
        controller.result = {filesWritten: 300, filesUnchanged: 0, directoriesCreated: 40, extrasRemoved: 0, rejected: [],
                             writeErrors: [{path: "Contents/a.mp3", message: "No such device"}], warnings: [],
                             missingTracks: [], databaseChecked: false};
        controller.errorMessage = "The USB Stick was pulled out. The restore stopped after 300 files.";
        controller.waitingForStick = true;
        const overlay = findChild(page, "restoreOverlay");
        tryCompare(overlay, "visible", true);
        const waiting = findChild(overlay, "overlayWaitingLabel");
        verify(waiting !== null, "the report says it waits for the stick");
        tryCompare(waiting, "visible", true);
        const overlayButton = findChild(overlay, "overlayCarryOnButton");
        verify(overlayButton !== null, "Carry On lives in the report");
        compare(overlayButton.visible, false, "not before the stick is back");

        compare(findChild(page, "carryOnWaitingLabel").visible, true, "the form under it says it too");
        controller.waitingForStick = false;
        controller.canCarryOn = true;
        tryCompare(waiting, "visible", false);
        tryCompare(overlayButton, "visible", true);
        verify(waitForPolish(page.Window.window));
        tryVerify(() => overlayButton.width > 0 && overlayButton.height > 0, 2000, "laid out");
        mouseClick(overlayButton);
        compare(controller.carryOnCalls, 1, "a click on the report's Carry On reaches the controller");

        // Close: the report goes, the offer stays and the form shows it.
        const close = findChild(overlay, "closeReportButton");
        mouseClick(close);
        tryCompare(overlay, "visible", false);
        compare(controller.cancelCalls, 0, "Close stops nothing");
        const formButton = findChild(page, "carryOnButton");
        tryCompare(formButton, "visible", true);
        verify(waitForPolish(page.Window.window));
        tryVerify(() => formButton.width > 0 && formButton.height > 0, 2000, "laid out");
        mouseClick(formButton);
        compare(controller.carryOnCalls, 2, "and Carry On is still there under it");
    }

    // A blank target with nothing at stake: no typing required.
    function test_confirmOnBlankTargetNeedsNoTypingAndCallsRestore() {
        var page = makePage([makeDisk({})]);
        var dialog = findChild(page, "confirmDialog");
        dialog.open();
        tryVerify(function() { return dialog.visible; });
        compare(findChild(page, "confirmField").visible, false);
        compare(findChild(page, "restoreAcceptButton").enabled, true);
        dialog.accept();
        verify(page.controller.lastRestore !== null);
        compare(page.controller.lastRestore.mountPoint, "/media/STICK");
        compare(page.controller.lastRestore.exact, false);
    }

    // The drive at the restore target changed between the preview and the
    // confirm. Nothing has been written, and nothing is written from the
    // dialog: it offers only to look at the drive that is there now (#631).
    function test_changedDriveIsLookedAtAgainNeverRestored() {
        const page = makePage([makeDisk({})]);
        const dialog = findChild(page, "targetChangedDialog");
        verify(dialog !== null, "a changed drive must raise a dialog");
        dialog.targetRoot = "/media/STICK";
        dialog.open();
        tryVerify(function() { return dialog.visible; });
        const analyzed = page.controller.analyzeCalls.length;
        findChild(page, "cancelChangedTargetButton").clicked();
        tryVerify(function() { return !dialog.visible; });
        compare(page.controller.analyzeCalls.length, analyzed);

        dialog.open();
        tryVerify(function() { return dialog.visible; });
        findChild(page, "lookAgainButton").clicked();
        compare(page.controller.analyzeCalls.length, analyzed + 1);
        compare(page.controller.analyzeCalls[analyzed], "/media/STICK");
        compare(page.controller.lastRestore, null, "nothing is restored onto a drive nobody looked at");
    }

    // What the dialog says is held as it opens, before it is answered.
    function test_confirmationHoldsWhatItSays() {
        const page = makePage([makeDisk({hasDjLibrary: true})]);
        let held = 0;
        page.controller.confirming = function() { held += 1; };
        const dialog = findChild(page, "confirmDialog");
        dialog.open();
        tryVerify(function() { return dialog.visible; });
        compare(held, 1);
        compare(findChild(page, "confirmField").text, "", "the dialog's own start still runs");
        dialog.close();
    }

    // Files came onto the drive after the number was confirmed: the dialog
    // comes back by itself, says so, and needs the name typed again (#631).
    function test_confirmAgainOpensTheDialogAndSaysWhy() {
        const page = makePage([makeDisk({hasDjLibrary: true})]);
        page.exact = true;
        const dialog = findChild(page, "confirmDialog");
        page.confirmAgain("/media/OTHER");
        compare(dialog.visible, false, "another drive is selected by now");
        page.confirmAgain("/media/STICK");
        tryVerify(function() { return dialog.visible; });
        const note = findChild(page, "askedAgainNote");
        compare(note.visible, true);
        verify(note.text.indexOf("Nothing was restored yet") === 0);
        compare(findChild(page, "restoreAcceptButton").enabled, false);
        dialog.reject();
        tryVerify(function() { return !dialog.visible; });
        dialog.open();
        tryVerify(function() { return dialog.visible; });
        compare(note.visible, false, "an ordinary confirmation says nothing of it");
        dialog.close();
    }

    // A target that already holds a DJ library: the exact label must be
    // typed, like Format USB Stick.
    function test_confirmOnLibraryTargetRequiresTypedLabel() {
        var page = makePage([makeDisk({hasDjLibrary: true})]);
        var dialog = findChild(page, "confirmDialog");
        var accept = findChild(page, "restoreAcceptButton");
        var field = findChild(page, "confirmField");
        dialog.open();
        tryVerify(function() { return dialog.visible; });
        compare(field.visible, true);
        compare(accept.enabled, false);
        field.text = "stick";
        compare(accept.enabled, false);
        field.text = "STICK";
        compare(accept.enabled, true);
    }

    // A drive the computer calls a fixed disk: even with nothing on it
    // that Seabass knows, its name is typed and the user ticks that it is
    // a stick, every time the dialog opens.
    function test_fixedDriveNeedsTheDriveCheckAndTheName() {
        var page = makePage([makeDisk({reportedFixed: true})]);
        var dialog = findChild(page, "confirmDialog");
        var accept = findChild(page, "restoreAcceptButton");
        var field = findChild(page, "confirmField");
        var box = findChild(findChild(page, "driveCheck"), "fixedDriveCheckBox");
        verify(box !== null);
        dialog.open();
        tryVerify(function() { return dialog.visible; });
        compare(field.visible, true);
        compare(findChild(page, "driveCheck").visible, true);
        field.text = "STICK";
        compare(accept.enabled, false, "the name alone does not restore onto a fixed disk");
        box.checked = true;
        compare(accept.enabled, true);
        dialog.close();
        tryVerify(function() { return !dialog.visible; });
        dialog.open();
        tryVerify(function() { return dialog.visible; });
        compare(box.checked, false);
    }

    function test_removableBlankDriveHasNoDriveCheck() {
        var page = makePage([makeDisk({})]);
        var dialog = findChild(page, "confirmDialog");
        dialog.open();
        tryVerify(function() { return dialog.visible; });
        compare(findChild(page, "driveCheck").visible, false);
        compare(findChild(page, "restoreAcceptButton").enabled, true);
    }

    function test_exactRestorePassesTheFlagAndRequiresTyping() {
        var page = makePage([makeDisk({})]);
        var exact = findChild(page, "exactCheckBox");
        exact.toggle();
        compare(page.exact, true);
        var dialog = findChild(page, "confirmDialog");
        dialog.open();
        tryVerify(function() { return dialog.visible; });
        compare(findChild(page, "restoreAcceptButton").enabled, false);
        findChild(page, "confirmField").text = "STICK";
        dialog.accept();
        compare(page.controller.lastRestore.exact, true);
    }

    // #407: files whose size and time match the backup are trusted unless
    // asked; the tick asks, and is off by default.
    function test_checkEveryFilePassesTheFlag() {
        var page = makePage([makeDisk({})]);
        var box = findChild(page, "checkEveryFileCheckBox");
        compare(box.checked, false);
        var dialog = findChild(page, "confirmDialog");
        dialog.open();
        tryVerify(function() { return dialog.visible; });
        dialog.accept();
        compare(page.controller.lastRestore.checkEveryFile, false);

        page = makePage([makeDisk({})]);
        findChild(page, "checkEveryFileCheckBox").toggle();
        compare(page.checkEveryFile, true);
        compare(page.exact, false);
        dialog = findChild(page, "confirmDialog");
        dialog.open();
        tryVerify(function() { return dialog.visible; });
        dialog.accept();
        compare(page.controller.lastRestore.checkEveryFile, true);
        compare(page.controller.lastRestore.exact, false);
    }

    function test_busyControllerDisablesRestore() {
        var page = makePage([makeDisk({})], {busy: true, restoring: true, phase: "writing", filesDone: 3, filesTotal: 14,
                                             bytesDone: 100, bytesTotal: 1000});
        compare(findChild(page, "openConfirmButton").enabled, false);
        compare(findChild(page, "cancelRestoreButton").visible, true);
    }

    // The progress and the report used to sit at the foot of the form,
    // below the fold: Restore was pressed and nothing on screen changed.
    // They are on an overlay now, over the page, from the first moment.
    function test_aRunningRestoreIsShownOverThePage() {
        var page = makePage([makeDisk({})], {busy: true, restoring: true, phase: "writing", filesDone: 3, filesTotal: 14,
                                             bytesDone: 100, bytesTotal: 1000});
        var overlay = findChild(page, "restoreOverlay");
        compare(overlay.visible, true);
        verify(overlay.title.indexOf("Restoring onto STICK") === 0);
        // Inside the overlay, not somewhere down the scrolled page.
        verify(findChild(overlay, "cancelRestoreButton") !== null);
        compare(findChild(overlay, "cancelRestoreButton").visible, true);
        // No way out of the overlay while it writes, other than Cancel.
        compare(findChild(overlay, "closeReportButton").visible, false);
        // The card sits inside the window, whatever the page scrolled to.
        var card = findChild(overlay, "transferOverlayCard");
        var topLeft = card.mapToItem(page, 0, 0);
        verify(topLeft.y >= 0 && topLeft.y + card.height <= page.height);
        const scroller = findChild(overlay, "transferOverlayScroller");
        tryVerify(() => scroller.height > 0 && !scroller.ScrollBar.vertical.visible, 2000,
                  "a short dialog has no scroll bar");
    }

    // Why it reads for so long, only while it does (#604).
    function test_comparingAfterACutSaysWhy() {
        for (const cut of [true, false]) {
            const page = makePage([makeDisk({})], {busy: true, restoring: true, phase: "comparing", filesDone: 3, filesTotal: 14,
                bytesDone: 1024, bytesTotal: 4096, comparesAfterACut: cut});
            const text = findChild(findChild(page, "restoreOverlay"), "restoreStickWarning").text;
            verify(text.startsWith("Do not remove the drive until this finishes."), text);
            compare(text.indexOf("did not finish, so every file already there is compared") > 0, cut);
        }
        // Known by its place alone: it may have been another stick.
        const other = makePage([makeDisk({})], {busy: true, restoring: true, phase: "comparing", comparesAfterACut: true, comparesForThePlace: true});
        const said = findChild(findChild(other, "restoreOverlay"), "restoreStickWarning").text;
        verify(said.indexOf("onto a USB Stick in this place did not finish, so every file") > 0, said);
        compare(said.indexOf("onto it"), -1);
    }

    // Cancel is under the warning not to remove the drive, and both are
    // inside the card, with everything the progress can say.
    function test_cancelIsUnderTheWarning_data() {
        return [{tag: "wide", width: 880}, {tag: "narrow", width: 360}];
    }
    function test_cancelIsUnderTheWarning(row) {
        const page = makePage([makeDisk({})], {busy: true, restoring: true, phase: "writing", filesDone: 1150,
            filesTotal: 1161, bytesDone: 24 * 1024 * 1024 * 1024, bytesTotal: 25 * 1024 * 1024 * 1024,
            bytesPerSecond: 30 * 1024 * 1024, etaSeconds: 3400,
            currentFile: "Contents/" + "A very long artist name/".repeat(8) + "Title.mp3"}, {width: row.width});
        const overlay = findChild(page, "restoreOverlay");
        compare(overlay.visible, true);
        waitForPolish(testCase.Window.window);
        const bottomOf = (item) => item.mapToItem(page, 0, item.height).y;
        const warning = findChild(overlay, "restoreStickWarning");
        const cancel = findChild(overlay, "cancelRestoreButton");
        verify(warning !== null && warning.height > 0);
        verify(cancel.mapToItem(page, 0, 0).y >= bottomOf(warning), "Cancel is under the warning");
        verify(bottomOf(cancel) <= bottomOf(findChild(overlay, "transferOverlayCard")), "and inside the card");
    }

    // A report longer than the card: the scroll bar is docked to the right
    // edge over the full height, and the wheel reaches the last line.
    function test_aLongReportScrollsToItsEnd() {
        const missing = [];
        for (let i = 0; i < 40; ++i) {
            missing.push("/media/dj/TESTSTICK/Contents/Artist/Album/Track " + i + ".mp3");
        }
        const page = makePage([makeDisk({})], {
            result: {filesWritten: 761, filesUnchanged: 0, directoriesCreated: 304, extrasRemoved: 0, rejected: [],
                     writeErrors: [], warnings: [], missingTracks: missing, databaseChecked: true},
            statusMessage: "Restored 761 files.",
        }, {height: 480});
        const overlay = findChild(page, "restoreOverlay");
        compare(overlay.visible, true);
        const scroller = findChild(overlay, "transferOverlayScroller");
        verify(scroller !== null, "the card scrolls");
        waitForRendering(page);
        // The findings start collapsed behind "Show details" (#305);
        // open them, so the report is the long one this test scrolls.
        findChild(page, "findingsToggle").clicked();
        tryVerify(() => scroller.contentHeight > scroller.height + 1, 2000, "the report is longer than the card");
        verify(waitForPolish(page.Window.window));
        const bar = scroller.ScrollBar.vertical;
        tryVerify(() => bar.visible, 2000, "the scroll bar is shown");
        const right = bar.mapToItem(scroller, bar.width, 0).x;
        verify(Math.abs(right - scroller.width) <= 1, "the bar is at the right edge, not at " + right + " of " + scroller.width);
        verify(Math.abs(bar.height - scroller.height) <= 1, "the bar is as tall as the view, not " + bar.height + " of " + scroller.height);
        const close = findChild(overlay, "closeReportButton");
        const bottomOfClose = () => close.mapToItem(page, 0, close.height).y;
        const card = findChild(overlay, "transferOverlayCard");
        const bottomOfCard = () => card.mapToItem(page, 0, card.height).y;
        verify(bottomOfClose() > bottomOfCard(), "the end is out of sight at first");
        // One turn at a time, each with time to move the view.
        for (let i = 0; i < 40 && !scroller.atYEnd; ++i) {
            mouseWheel(scroller, scroller.width / 2, scroller.height / 2, 0, -120);
            wait(200);
        }
        tryVerify(() => bottomOfClose() <= bottomOfCard(), 3000, "the wheel reaches the end of the report");
        tryVerify(() => bar.position + bar.size > 0.99, 3000, "and the bar is at its end");
    }

    function test_noOverlayBeforeARestore() {
        var page = makePage([makeDisk({})], {});
        compare(findChild(page, "restoreOverlay").visible, false);
    }

    function test_theResultStaysOnTheOverlayUntilClosed() {
        var page = makePage([makeDisk({})], {
            result: {filesWritten: 14, filesUnchanged: 1147, directoriesCreated: 0, extrasRemoved: 0, rejected: [],
                     writeErrors: [], warnings: [], missingTracks: [], databaseChecked: true},
            statusMessage: "Restored 14 files.",
        });
        var overlay = findChild(page, "restoreOverlay");
        compare(overlay.visible, true);
        compare(overlay.title, "Restore finished");
        verify(findChild(overlay, "restoreResultFrame") !== null);
        compare(findChild(overlay, "closeReportButton").visible, true);
        findChild(overlay, "closeReportButton").clicked();
        compare(overlay.visible, false);
    }

    // A report over a stick left only partly restored is not headed
    // "Restore finished" (S6b delta NIT).
    function test_aPartlyRestoredReportIsNotHeadedFinished() {
        var page = makePage([makeDisk({})], {
            result: {filesWritten: 3, filesUnchanged: 0, directoriesCreated: 0, extrasRemoved: 0, rejected: [],
                     writeErrors: ["Contents/b.mp3: cut"], warnings: [], missingTracks: [], databaseChecked: true,
                     leftPartly: true},
            statusMessage: "Restored 3 files. 1 file could not be written, so the USB Stick is only partly restored.",
        });
        var overlay = findChild(page, "restoreOverlay");
        compare(overlay.visible, true);
        compare(overlay.title, "Restore stopped");
    }

    // Refused or failed before any report: the reason is on the overlay,
    // since the form's own error line is scrolled out of sight by then.
    function test_aRestoreThatStopsWithoutAReportSaysWhyOnTheOverlay() {
        var page = makePage([makeDisk({})], {busy: true, restoring: true, phase: "analyzing"});
        compare(findChild(page, "restoreOverlay").visible, true);
        page.controller = makeFakeController([makeDisk({})], {errorMessage: "The drive was removed."});
        var overlay = findChild(page, "restoreOverlay");
        compare(overlay.visible, true);
        compare(overlay.title, "Restore stopped");
        compare(findChild(overlay, "restoreFailedLabel").text, "The drive was removed.");
        findChild(overlay, "closeReportButton").clicked();
        compare(overlay.visible, false);
    }

    // A restore refused before it starts (the write hold, a lock) never
    // sets the controller's restoring flag, so it used to miss the overlay
    // and its reason sat on the form's own error line, out of view. The
    // overlay counts from the press instead.
    function test_aRestoreRefusedBeforeItStartsSaysWhyOnTheOverlay() {
        var page = makePage([makeDisk({})], {});
        compare(findChild(page, "restoreOverlay").visible, false);
        findChild(page, "confirmDialog").accepted();
        compare(page.controller.lastRestore.mountPoint, "/media/STICK", "the restore was asked for");
        // The controller answers with a refusal and never starts.
        page.controller = makeFakeController([makeDisk({})], {errorMessage: "Another Seabass instance is writing to this stick."});
        var overlay = findChild(page, "restoreOverlay");
        compare(overlay.visible, true);
        compare(overlay.title, "Restore stopped");
        compare(findChild(overlay, "restoreFailedLabel").text, "Another Seabass instance is writing to this stick.");
        // Closed, then refused again on a second press: shown again.
        findChild(overlay, "closeReportButton").clicked();
        compare(overlay.visible, false);
        findChild(page, "confirmDialog").accepted();
        page.controller = makeFakeController([makeDisk({})], {errorMessage: "Still refused."});
        compare(findChild(page, "restoreOverlay").visible, true);
    }

    function makeBackup(overrides) {
        var backup = {
            archivePath: "/home/u/Seabass Backups/WHALESHARK2.zip",
            fileName: "WHALESHARK2.zip",
            error: "",
            label: "WHALESHARK2",
            identifier: "uuid-2",
            status: "complete",
            createdAt: "2026-09-05T20:00:00",
            entries: 1161,
            bytes: 25 * 1024 * 1024 * 1024,
        };
        for (var key in overrides) {
            backup[key] = overrides[key];
        }
        return backup;
    }

    function findChildren(item, objectName, found) {
        found = found || [];
        for (var i = 0; i < item.children.length; ++i) {
            var child = item.children[i];
            if (child.objectName === objectName) {
                found.push(child);
            }
            findChildren(child, objectName, found);
        }
        return found;
    }

    // With nothing preselected, the newest readable backup is chosen by
    // itself and analyzed against the default drive; picking another one
    // takes over as the archive and re-analyzes.
    // The restore page lists backups by file too: that is what is picked.
    function test_backupsAreListedByFileName() {
        var page = makePage([makeDisk({})], {knownBackups: [
            makeBackup({archivePath: "/b/SHAKEDOWN_8.zip", fileName: "SHAKEDOWN_8.zip", label: "TESTRIG_2"}),
            makeBackup({archivePath: "/b/TESTRIG_2.zip", fileName: "TESTRIG_2.zip", label: "TESTRIG_2"})]});
        var titles = findChildren(page, "backupRadioTitle").map(function(l) { return l.text; }).sort();
        compare(titles.join(","), "SHAKEDOWN_8,TESTRIG_2");
    }

    function test_newestKnownBackupIsPickedAndAnotherCanBeChosen() {
        var older = makeBackup({archivePath: "/home/u/Seabass Backups/OLD.zip", fileName: "OLD.zip", label: "OLD",
                                createdAt: "2026-08-01T10:00:00"});
        var broken = makeBackup({archivePath: "/home/u/Seabass Backups/BAD.zip", fileName: "BAD.zip", label: "",
                                 error: "the backup is unreadable"});
        var page = makePage([makeDisk({})], {archivePath: "", knownBackups: [broken, makeBackup({}), older]});
        compare(page.controller.archivePath, "/home/u/Seabass Backups/WHALESHARK2.zip");
        compare(page.archiveIsCustom, false);
        // The drive settles before the backup list does, so the last
        // analyze (the one with the archive known) is what matters.
        var calls = page.controller.analyzeCalls.length;
        verify(calls >= 1);
        compare(page.controller.analyzeCalls[calls - 1], "/media/STICK");
        var radios = findChildren(page, "backupRadio");
        compare(radios.length, 3);
        compare(radios[0].enabled, false);
        // toggled() only fires for user interaction, so a real click, not toggle().
        mouseClick(radios[2]);
        compare(page.controller.archivePath, "/home/u/Seabass Backups/OLD.zip");
        compare(page.controller.analyzeCalls.length, calls + 1);
        compare(page.controller.analyzeCalls[calls], "/media/STICK");
    }

    // One that is merely not complete is still the newest.
    function test_aBackupWithoutItsCatalogIsNotPickedFirst() {
        const newest = {archivePath: "/home/u/Seabass Backups/NEW.zip", fileName: "NEW.zip", status: "partial-skipped"};
        const noCatalog = makeBackup(Object.assign({lacksCatalog: true}, newest));
        const page = makePage([makeDisk({})], {archivePath: "", knownBackups: [noCatalog, makeBackup({})]});
        compare(page.controller.archivePath, "/home/u/Seabass Backups/WHALESHARK2.zip");
        const incomplete = makePage([makeDisk({})], {archivePath: "", knownBackups: [makeBackup(newest), makeBackup({})]});
        compare(incomplete.controller.archivePath, "/home/u/Seabass Backups/NEW.zip");
        const only = makePage([makeDisk({})], {archivePath: "", knownBackups: [noCatalog]});
        compare(only.controller.archivePath, "/home/u/Seabass Backups/NEW.zip", "better than none");
    }

    function infoWith(overrides) {
        return {archiveInfo: Object.assign({error: "", label: "STICK", identifier: "uuid", status: "complete",
                                            createdAt: "2026-12-08T21:14:00", entries: 1, bytes: 1, rejectedCount: 0}, overrides)};
    }

    // On every drive, an empty one too: the red block with the typed name is
    // only there when something can be overwritten.
    function test_theConfirmationSaysWhenTheBackupIsNotComplete_data() {
        const rows = [];
        for (const drive of [{name: "empty drive", disk: {}}, {name: "drive with a library", disk: {hasDjLibrary: true}}]) {
            rows.push({tag: "complete, " + drive.name, disk: drive.disk, info: {}, said: ""});
            rows.push({tag: "unfinished update, " + drive.name, disk: drive.disk, info: {status: "update-unfinished"}, said: ""});
            rows.push({tag: "incomplete, " + drive.name, disk: drive.disk, info: {status: "partial-skipped"},
                       said: "This backup is not complete, so some files may be missing."});
            rows.push({tag: "emergency copy, " + drive.name, disk: drive.disk,
                       info: {status: "partial-skipped", sourceReadOnly: true}, said: "This is an EMERGENCY COPY, "});
        }
        return rows;
    }
    function test_theConfirmationSaysWhenTheBackupIsNotComplete(data) {
        const page = makePage([makeDisk(data.disk)], infoWith(data.info));
        const dialog = findChild(page, "confirmDialog");
        dialog.open();
        tryVerify(function() { return dialog.opened; });
        compare(findChild(page, "confirmField").visible, data.disk.hasDjLibrary === true);
        const line = findChild(page, "confirmBackupWarning");
        verify(line !== null, "the line is there");
        compare(line.visible, data.said.length > 0);
        if (data.said.length > 0) {
            verify(line.height > 0);
            compare(line.text.indexOf(data.said), 0, line.text);
        }
        verify(dialog.warningText.indexOf("not complete") < 0 && dialog.warningText.indexOf("EMERGENCY") < 0, "said once");
        dialog.close();
        tryVerify(function() { return !dialog.visible; });
    }

    // Read off a real backup by the real controller.
    function test_aCutFirstBackupIsListedWithoutItsCatalog() {
        const folder = controllerFixture.cutFirstBackupFolder();
        verify(folder.length > 0, "could not make the backup");
        const controller = createTemporaryObject(realControllerComponent, testCase);
        controller.defaultBackupDirectory = folder;
        tryVerify(function() { return !controller.listingBackups; }, 10000);
        compare(controller.knownBackups.length, 1);
        compare(controller.knownBackups[0].error, "");
        compare(controller.knownBackups[0].lacksCatalog, true);
    }

    // The date is the library's, not that of the attempt.
    function test_anUnfinishedUpdateShowsItsLibrarysDate() {
        const page = makePage([makeDisk({})], infoWith({status: "update-unfinished", libraryFrom: "2026-11-30T20:00:00"}));
        const date = page.friendlyTimestamp("2026-11-30T20:00:00");
        for (const name of ["previewArchiveLabel", "confirmArchiveLabel"]) {
            compare(findChild(page, name).text, "STICK.zip  ·  " + date, name);
        }
        const listed = makePage([makeDisk({})], {knownBackups: [
            makeBackup({status: "update-unfinished", libraryFrom: "2026-11-30T20:00:00"}),
            makeBackup({status: "update-unfinished", libraryFrom: "", archivePath: "/b/B.zip"}), makeBackup({})]});
        const details = findChildren(listed, "backupRadioDetails").map((label) => label.text);
        compare(details.join("|"), date + " · 1161 entries|1161 entries|" + page.friendlyTimestamp("2026-09-05T20:00:00")
                + " · 1161 entries");
        const unknown = makePage([makeDisk({})], infoWith({status: "update-unfinished", libraryFrom: ""}));
        compare(findChild(unknown, "previewArchiveLabel").text, "STICK.zip");
        const complete = makePage([makeDisk({})], infoWith({}));
        compare(findChild(complete, "previewArchiveLabel").text, "STICK.zip  ·  " + page.friendlyTimestamp("2026-12-08T21:14:00"));
    }

    // In the list and for a file chosen by hand.
    function test_anUnreadLibraryNamesWhatTheBackupHolds() {
        const said = "A library could not be read: it was in use, kept changing or gave an error. "
            + "This backup still holds: Engine DJ library and DeviceLibrary. One of them may be from an earlier backup.";
        const status = {status: "partial-conflict", libraries: ["Engine DJ library", "DeviceLibrary"]};
        const listed = makePage([makeDisk({})], {knownBackups: [makeBackup(status), makeBackup({status: "partial-skipped", archivePath: "/b/B.zip"})]});
        const tips = findChildren(listed, "backupStatusBadge").map((badge) => badge.tooltipText);
        compare(tips.length, 2);
        verify(tips.indexOf(said) >= 0, tips.join("|"));
        verify(tips.indexOf("This backup is not complete; restoring gives you what it holds.") >= 0, tips.join("|"));
        const chosen = makePage([makeDisk({})], Object.assign({archivePath: "/elsewhere/OLD.zip"}, infoWith(status)));
        compare(findChild(chosen, "customBackupStatusBadge").tooltipText, said);
    }

    // A file from outside the backup folder (chosen by hand, or handed
    // over by the per-stick page) is shown as its own selected row.
    function test_archiveOutsideTheFolderShowsAsCustomRow() {
        var page = makePage([makeDisk({})], {archivePath: "/elsewhere/OLD.zip", knownBackups: [makeBackup({})]});
        compare(page.archiveIsCustom, true);
        compare(findChild(page, "customBackupRadio").visible, true);
        var inFolder = makePage([makeDisk({})], {knownBackups: [makeBackup({archivePath: "/home/u/Seabass Backups/STICK.zip", fileName: "STICK.zip", label: "STICK"})]});
        compare(inFolder.archiveIsCustom, false);
        compare(findChild(inFolder, "customBackupRadio").visible, false);
    }

    // The list titles a backup by its file already; the places that say
    // what a restore is made from name the file in full, .zip and all,
    // since the list can be scrolled away by then: the What will happen
    // block, and the overlay the restore runs on.
    function test_backupFileNameIsShownForAKnownBackup() {
        const backups = [makeBackup({}),
                         makeBackup({archivePath: "/home/u/Seabass Backups/WHALESHARK2 (before Berlin).zip",
                                     fileName: "WHALESHARK2 (before Berlin).zip", createdAt: "2026-08-01T10:00:00"})];
        const page = makePage([makeDisk({})], {archivePath: "/home/u/Seabass Backups/WHALESHARK2 (before Berlin).zip",
                                               knownBackups: backups});
        compare(page.archiveIsCustom, false);
        const summary = findChild(page, "previewArchiveLabel");
        verify(summary !== null, "the What will happen block must name the file");
        verify(summary.visible);
        verify(summary.text.indexOf("WHALESHARK2 (before Berlin).zip") === 0, summary.text);
        compare(summary.font.family, Theme.dataFamily);

        const running = makePage([makeDisk({})], {archivePath: "/home/u/Seabass Backups/WHALESHARK2 (before Berlin).zip",
                                                  knownBackups: backups, busy: true, restoring: true, phase: "writing"});
        const onOverlay = findChild(findChild(running, "restoreOverlay"), "overlayArchiveLabel");
        verify(onOverlay !== null && onOverlay.visible);
        compare(onOverlay.text, "From WHALESHARK2 (before Berlin).zip");
    }

    function test_backupFileNameIsShownForACustomFile() {
        const page = makePage([makeDisk({})], {archivePath: "/elsewhere/Old Stick 2025.zip", knownBackups: [makeBackup({})]});
        compare(page.archiveIsCustom, true);
        const summary = findChild(page, "previewArchiveLabel");
        verify(summary !== null && summary.visible);
        verify(summary.text.indexOf("Old Stick 2025.zip") === 0, summary.text);
        compare(summary.font.family, Theme.dataFamily);
    }

    // A finished restore has one way off its overlay, not two that read as
    // synonyms ("Close" beside "Done", or beside the report's own "Start
    // Over"). Counted over every visible button on the overlay, the
    // report's included; a clean report has nothing to show details of
    // and no missing tracks to repair, so any other button is an exit.
    // Close then does what Start Over did: clears the report and looks at
    // the drives again, so the form under it is not the stale preview.
    function test_aFinishedRestoreOffersOneWayOut() {
        const page = makePage([makeDisk({})], {
            result: {filesWritten: 14, filesUnchanged: 1147, directoriesCreated: 0, extrasRemoved: 0, rejected: [],
                     writeErrors: [], warnings: [], missingTracks: [], databaseChecked: true},
            statusMessage: "Restored 14 files.",
        });
        const overlay = findChild(page, "restoreOverlay");
        compare(overlay.visible, true);
        verify(findChild(overlay, "restoreResultFrame").visible);
        const buttons = [];
        function collect(item) {
            for (let i = 0; i < item.children.length; ++i) {
                const child = item.children[i];
                if (child instanceof Button && child.visible) {
                    buttons.push(child);
                }
                collect(child);
            }
        }
        collect(overlay);
        compare(buttons.length, 1, buttons.map(function(b) { return b.text; }).join(", "));
        compare(buttons[0].objectName, "closeReportButton");
        const analyzed = page.controller.analyzeCalls.length;
        buttons[0].clicked();
        compare(overlay.visible, false);
        compare(page.controller.clearCalls, 1, "Close must clear the report");
        compare(page.controller.analyzeCalls.length, analyzed + 1, "and look at the drive again");
        compare(page.controller.analyzeCalls[analyzed], "/media/STICK");
    }

    // Close refreshes the drive list and must keep the drive the user
    // chose, found again by what it is (mount point and device), not by
    // its row. It used to fall back to the first usable drive: pick B,
    // restore, Close, and the form had quietly moved to A and analysed
    // it, and a blank A asks for no typed confirmation, so the next
    // Restore wrote onto a drive nobody picked. Checked after each way a
    // restore ends, with B moved to another row by the refresh.
    function closeAfter(outcome) {
        const a = makeDisk({label: "A", mountPoint: "/media/A", devicePath: "/dev/sdb1"});
        const b = makeDisk({label: "B", mountPoint: "/media/B", devicePath: "/dev/sdc1"});
        const c = makeDisk({label: "C", mountPoint: "/media/C", devicePath: "/dev/sdd1"});
        const controller = createTemporaryObject(liveDisksControllerComponent, testCase, {disks: [a, b]});
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controller: controller, appSettingsController: fakeAppSettings()});
        compare(page.selectedDisk.label, "A", "A is the default");
        const radioB = findChild(page, "driveRadio_1");
        radioB.checked = true;
        radioB.toggled();
        compare(page.selectedDisk.label, "B", "the user picks B");
        findChild(page, "confirmDialog").accepted();
        compare(controller.lastRestore.mountPoint, "/media/B");
        controller.restoring = true;
        controller.busy = true;
        controller.restoring = false;
        controller.busy = false;
        if (outcome === "finished") {
            controller.result = {filesWritten: 14, filesUnchanged: 1147, directoriesCreated: 0, extrasRemoved: 0, rejected: [],
                                 writeErrors: [], warnings: [], missingTracks: [], databaseChecked: true};
            controller.statusMessage = "Restored 14 files (1147 already up to date).";
        } else if (outcome === "cancelled") {
            controller.result = {filesWritten: 3, filesUnchanged: 0, directoriesCreated: 0, extrasRemoved: 0, rejected: [],
                                 writeErrors: [], warnings: [], missingTracks: [], databaseChecked: false};
            controller.statusMessage = "Restore cancelled after 3 files.";
        } else {
            controller.errorMessage = "The drive was removed.";
        }
        const overlay = findChild(page, "restoreOverlay");
        compare(overlay.visible, true, outcome + ": the overlay shows how it ended");
        // The refresh finds the drives in another order: B is row 2 now.
        controller.nextDisks = outcome === "gone" ? [c, a] : [c, a, b];
        const analyzed = controller.analyzeCalls.length;
        findChild(overlay, "closeReportButton").clicked();
        compare(overlay.visible, false);
        compare(controller.refreshCalls, 1, "Close looks at the drives again");
        return {page: page, controller: controller, analyzed: analyzed};
    }

    function test_closeKeepsTheChosenDrive_data() {
        return [{tag: "finished"}, {tag: "failed"}, {tag: "cancelled"}];
    }

    function test_closeKeepsTheChosenDrive(data) {
        const run = closeAfter(data.tag);
        compare(run.page.selectedDisk !== null, true, "a drive is still selected");
        compare(run.page.selectedDisk.label, "B", "still the drive the user chose");
        compare(run.page.selectedIndex, 2, "found at its new row");
        compare(run.controller.analyzeCalls.length, run.analyzed + 1, "and analysed afresh");
        compare(run.controller.analyzeCalls[run.analyzed], "/media/B");
        compare(findChild(run.page, "driveRadio_2").checked, true);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(run.page).save(screenshotDir + "/restore-page-closed-after-" + data.tag + ".png");
        }
    }

    // The chosen drive is gone: nothing is selected and nothing can be
    // restored until the user picks, never another drive in its place.
    function test_closeWithTheChosenDriveGoneSelectsNothing() {
        const run = closeAfter("gone");
        compare(run.page.selectedIndex, -1);
        compare(run.page.selectedDisk, null);
        compare(run.controller.analyzeCalls.length, run.analyzed + 1);
        compare(run.controller.analyzeCalls[run.analyzed], "", "the stale preview is dropped");
        compare(findChild(run.page, "openConfirmButton").enabled, false);
        compare(findChild(run.page, "driveRadio_0").checked, false);
        compare(findChild(run.page, "driveRadio_1").checked, false);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(run.page).save(screenshotDir + "/restore-page-closed-drive-gone.png");
        }
    }

    // Any refresh of the drive list, not only Close's: mounting or
    // unplugging a drive while the form is open lists the drives again,
    // possibly in another order. The selection used to be a row number,
    // so a reorder quietly moved it (and the preview, and the Restore
    // button's target) onto another drive.
    function pageWithBChosen(controllerProps) {
        const a = makeDisk({label: "A", mountPoint: "/media/A", devicePath: "/dev/sdb1"});
        const b = makeDisk({label: "B", mountPoint: "/media/B", devicePath: "/dev/sdc1"});
        const props = {disks: [a, b]};
        for (const key in (controllerProps || {})) {
            props[key] = controllerProps[key];
        }
        const controller = createTemporaryObject(liveDisksControllerComponent, testCase, props);
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controller: controller, appSettingsController: fakeAppSettings()});
        const radioB = findChild(page, "driveRadio_1");
        radioB.checked = true;
        radioB.toggled();
        compare(page.selectedDisk.label, "B", "the user picks B");
        return {page: page, controller: controller, a: a, b: b,
                c: makeDisk({label: "C", mountPoint: "/media/C", devicePath: "/dev/sdd1"})};
    }

    function test_aReorderingRefreshKeepsTheChosenDrive() {
        const run = pageWithBChosen();
        const analyzed = run.controller.analyzeCalls.length;
        run.controller.disks = [run.c, run.a, run.b];
        compare(run.page.selectedDisk.label, "B", "still the drive the user chose");
        compare(run.page.selectedIndex, 2, "at its new row");
        compare(findChild(run.page, "driveRadio_2").checked, true);
        compare(findChild(run.page, "driveRadio_1").checked, false);
        compare(run.controller.analyzeCalls.length, analyzed, "B itself did not change: its preview stands");
        compare(findChild(run.page, "chosenDriveGoneLabel").visible, false);
        // The restore goes to B, looked up when it is confirmed.
        findChild(run.page, "confirmDialog").accepted();
        compare(run.controller.lastRestore.mountPoint, "/media/B");
    }

    // B changed under the same identity (a refresh found it with a
    // library it did not have): kept, and its preview taken again.
    function test_aRefreshThatChangesTheChosenDriveAnalysesItAgain() {
        const run = pageWithBChosen();
        const analyzed = run.controller.analyzeCalls.length;
        const changed = makeDisk({label: "B", mountPoint: "/media/B", devicePath: "/dev/sdc1", hasDjLibrary: true});
        run.controller.disks = [run.a, changed];
        compare(run.page.selectedDisk.label, "B");
        compare(run.controller.analyzeCalls.length, analyzed + 1);
        compare(run.controller.analyzeCalls[analyzed], "/media/B");
    }

    function test_aRefreshThatDropsTheChosenDriveSelectsNothing() {
        const run = pageWithBChosen();
        const analyzed = run.controller.analyzeCalls.length;
        run.controller.disks = [run.c, run.a];
        compare(run.page.selectedIndex, -1, "no drive in B's place");
        compare(run.page.selectedDisk, null);
        compare(run.controller.analyzeCalls[analyzed], "", "the stale preview is dropped");
        compare(findChild(run.page, "openConfirmButton").enabled, false);
        const note = findChild(run.page, "chosenDriveGoneLabel");
        compare(note.visible, true);
        compare(note.text, "The drive you chose is no longer where it was (unplugged or mounted again). Choose a drive.");
        // A later refresh does not pick one either; only the user does.
        run.controller.disks = [run.c, run.a, makeDisk({label: "D", mountPoint: "/media/D", devicePath: "/dev/sde1"})];
        compare(run.page.selectedIndex, -1);
        compare(note.visible, true);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(run.page).save(screenshotDir + "/restore-page-chosen-drive-unplugged.png");
        }
        const radioA = findChild(run.page, "driveRadio_1");
        radioA.checked = true;
        radioA.toggled();
        compare(run.page.selectedDisk.label, "A");
        compare(note.visible, false, "picking a drive answers the note");
    }

    // Picking another backup is not picking a drive. It used to go
    // through the drive selection with no drive selected, which cleared
    // "the chosen drive is gone", and the next refresh then picked a
    // default drive (possibly a blank one) in its place.
    function test_pickingAnotherBackupAfterTheChosenDriveWentPicksNoDrive_data() {
        return [{tag: "from the list"}, {tag: "from a file"}];
    }

    function test_pickingAnotherBackupAfterTheChosenDriveWentPicksNoDrive(data) {
        const other = makeBackup({archivePath: "/home/u/Seabass Backups/OTHER.zip", fileName: "OTHER.zip", label: "OTHER"});
        const run = pageWithBChosen({knownBackups: [makeBackup({archivePath: "/home/u/Seabass Backups/STICK.zip",
                                                                fileName: "STICK.zip", label: "STICK"}), other]});
        run.controller.disks = [run.c, run.a];
        const note = findChild(run.page, "chosenDriveGoneLabel");
        compare(note.visible, true);
        const analyzed = run.controller.analyzeCalls.length;
        let expectedPath = other.archivePath;
        if (data.tag === "from the list") {
            const radio = findChildren(run.page, "backupRadio").filter(function(r) { return r.text === "OTHER"; })[0];
            verify(radio !== undefined);
            mouseClick(radio);
        } else {
            // The dialog only takes a file that exists: this test's own.
            const dialog = findChild(run.page, "archiveDialog");
            expectedPath = String(Qt.resolvedUrl("tst_RestoreStickBackupPage.qml"));
            dialog.selectedFile = expectedPath;
            dialog.accepted();
        }
        compare(run.controller.archivePath, expectedPath);
        compare(run.page.selectedIndex, -1, "no drive picked with the backup");
        compare(note.visible, true, "the note stays until the user picks a drive");
        compare(run.controller.analyzeCalls.length, analyzed, "nothing to compare the backup with");
        // The next refresh (Close, Mount, a drive plugged in) picks none either.
        run.controller.disks = [run.a, run.c];
        compare(run.page.selectedIndex, -1, "a refresh picks no drive for the user");
        compare(run.page.selectedDisk, null);
        compare(note.visible, true);
        compare(findChild(run.page, "openConfirmButton").enabled, false);
    }

    // With a drive chosen, another backup is compared with that drive.
    function test_pickingAnotherBackupAnalysesTheChosenDrive() {
        const run = pageWithBChosen();
        const analyzed = run.controller.analyzeCalls.length;
        run.page.chooseArchive("/home/u/Seabass Backups/OTHER.zip");
        compare(run.page.selectedDisk.label, "B");
        compare(run.controller.analyzeCalls.length, analyzed + 1);
        compare(run.controller.analyzeCalls[analyzed], "/media/B");
    }

    // The drive is unplugged while the confirmation is open: nothing is
    // written, and the page says so out loud. The typed confirmation used
    // to just vanish, with only the note down in the drive section.
    function test_confirmingAfterTheChosenDriveWentRestoresNothing() {
        const run = pageWithBChosen();
        const popup = findChild(run.page, "messagePopup");
        compare(popup.visible, false);
        // C now sits in B's old row.
        run.controller.disks = [run.a, run.c];
        findChild(run.page, "confirmDialog").accepted();
        compare(run.controller.lastRestore, null, "no restore onto any drive");
        compare(findChild(run.page, "restoreOverlay").visible, false);
        compare(findChild(run.page, "chosenDriveGoneLabel").visible, true);
        compare(run.page.selectedIndex, -1);
        tryCompare(popup, "opened", true);
        compare(popup.headline, "The drive you chose was unplugged or mounted again before the restore started. Nothing was written. Choose a drive.");
        if (screenshotDir && screenshotDir.length > 0) {
            // The window, not the page: the popup sits in its overlay.
            grabImage(run.page.Window.window.contentItem).save(screenshotDir + "/restore-page-confirmed-drive-gone.png");
        }
        popup.close();
        tryCompare(popup, "opened", false);
    }

    // The target is the chosen drive, found by what it is: the row it
    // sits in when the confirmation is accepted does not matter. Every
    // refresh already moves the selection with the drive, so the row is
    // made stale by hand here; the confirmation used to drop the restore
    // silently whenever the two disagreed.
    function test_confirmingRestoresOntoTheChosenDriveWhateverItsRow() {
        const run = pageWithBChosen();
        run.controller.disks = [run.c, run.a, run.b];
        compare(run.page.selectedIndex, 2);
        run.page.selectedIndex = 1;
        findChild(run.page, "confirmDialog").accepted();
        verify(run.controller.lastRestore !== null, "the confirmed restore goes ahead");
        compare(run.controller.lastRestore.mountPoint, "/media/B");
        compare(run.page.selectedIndex, 2, "and the selection is back on B");
        compare(findChild(run.page, "messagePopup").visible, false);
    }

    // The stick list hands over a device path for a stick it could not
    // preselect by mount point: mounted on open, or selected if it turns
    // out to be mounted already.
    function test_preselectedDevicePathMountsOrSelects() {
        var unmounted = makeDisk({label: "NEW", mountPoint: "", devicePath: "/dev/sdc1", mounted: false, usable: false});
        var page = makePage([makeDisk({}), unmounted], {}, {preselectedDevicePath: "/dev/sdc1"});
        compare(page.controller.mountCalls.length, 1);
        compare(page.controller.mountCalls[0], "/dev/sdc1");
        var mounted = makeDisk({label: "NEW", mountPoint: "/media/NEW", devicePath: "/dev/sdc1"});
        var selected = makePage([makeDisk({}), mounted], {}, {preselectedDevicePath: "/dev/sdc1"});
        compare(selected.controller.mountCalls.length, 0);
        compare(selected.selectedIndex, 1);
    }

    // The drive list comes from a thread of its own, so it is empty when the page opens (#285). The stick
    // handed over by its device path is then mounted when the list arrives, no other stick is selected in
    // its place meanwhile (a blank one would take a restore without a typed confirmation), and the
    // selection follows it once the list after the mount names it.
    function test_preselectedDeviceIsMountedAndSelectedWhenTheListComesLate() {
        var other = makeDisk({});
        var unmounted = makeDisk({label: "NEW", mountPoint: "", devicePath: "/dev/sdc1", mounted: false, usable: false});
        var controller = createTemporaryObject(liveDisksControllerComponent, testCase, {listing: true});
        var page = createTemporaryObject(pageComponent, testCase,
                                         {controller: controller, appSettingsController: fakeAppSettings(),
                                          preselectedDevicePath: "/dev/sdc1"});
        compare(page.selectedIndex, -1, "nothing is selected before the list is there");
        controller.disks = [other, unmounted];
        controller.listing = false;
        compare(controller.mountCalls.length, 1, "the stick handed over is mounted once its row is known");
        compare(controller.mountCalls[0], "/dev/sdc1");
        compare(page.selectedIndex, -1, "no other stick is selected while the one asked for mounts");
        var mounted = makeDisk({label: "NEW", mountPoint: "/media/NEW", devicePath: "/dev/sdc1"});
        controller.disks = [other, mounted];
        compare(page.selectedIndex, -1, "nor when the list after the mount comes");
        controller.driveMounted("/media/NEW");
        compare(page.selectedIndex, 1, "the stick that was mounted is the one selected");
    }

    // The page was opened for one stick. If that stick cannot receive a restore (mounted without a usable
    // filesystem, or a mount that came back without a mount point), no other stick is picked in its place,
    // not by that list and not by any later one: only the user picks.
    function test_aHandedOverStickThatCannotBeUsedIsNotReplacedByAnother() {
        var other = makeDisk({});
        var unusable = makeDisk({label: "NEW", mountPoint: "/media/NEW", devicePath: "/dev/sdc1", mounted: true, usable: false});
        var controller = createTemporaryObject(liveDisksControllerComponent, testCase, {listing: true});
        var page = createTemporaryObject(pageComponent, testCase,
                                         {controller: controller, appSettingsController: fakeAppSettings(),
                                          preselectedDevicePath: "/dev/sdc1"});
        controller.disks = [other, unusable];
        controller.listing = false;
        compare(page.selectedIndex, -1, "the stick that cannot be used is not replaced by another");
        controller.disks = [other, makeDisk({label: "NEW", mountPoint: "/media/NEW", devicePath: "/dev/sdc1", mounted: true, usable: false}),
                            makeDisk({label: "THIRD", mountPoint: "/media/THIRD", devicePath: "/dev/sdd1"})];
        compare(page.selectedIndex, -1, "nor by a later list");
        // A mount that ends on a row that is not usable: the same.
        var again = createTemporaryObject(liveDisksControllerComponent, testCase, {listing: true});
        var second = createTemporaryObject(pageComponent, testCase,
                                           {controller: again, appSettingsController: fakeAppSettings(),
                                            preselectedDevicePath: "/dev/sde1"});
        again.disks = [other, makeDisk({label: "NEWER", mountPoint: "", devicePath: "/dev/sde1", mounted: false, usable: false})];
        again.listing = false;
        compare(again.mountCalls.length, 1);
        again.disks = [other, makeDisk({label: "NEWER", mountPoint: "", devicePath: "/dev/sde1", mounted: true, usable: false})];
        again.driveMounted("");
        again.disks = [other, makeDisk({label: "NEWER", mountPoint: "", devicePath: "/dev/sde1", mounted: true, usable: false}),
                       makeDisk({label: "THIRD", mountPoint: "/media/THIRD", devicePath: "/dev/sdd1"})];
        compare(second.selectedIndex, -1, "a mount that gave no usable row does not hand the choice to another stick");
    }

    // A mounted drive whose top level could not be listed is not called
    // empty: the restore may overwrite what is on it.
    function test_unlistedDriveIsNotCalledEmpty() {
        const page = makePage([makeDisk({rootUnlisted: true})]);
        compare(findChild(findChild(page, "driveRadio_0"), "driveContentsLabel").text, "/media/STICK · contents unknown");
        const empty = makePage([makeDisk({})]);
        compare(findChild(findChild(empty, "driveRadio_0"), "driveContentsLabel").text, "/media/STICK · empty");
    }

    // A formatted stick that is not mounted (fresh from Format USB Stick)
    // offers to be mounted right here; a blank one offers formatting.
    function test_unmountedFormattedDriveOffersMount() {
        var unmounted = makeDisk({label: "NEW", mountPoint: "", devicePath: "/dev/sdc1", mounted: false, usable: false});
        var page = makePage([unmounted, makeDisk({})]);
        var button = findChild(page, "mountDriveButton");
        compare(button.visible, true);
        button.clicked();
        compare(page.controller.mountCalls.length, 1);
        compare(page.controller.mountCalls[0], "/dev/sdc1");
        var blank = makePage([makeDisk({label: "BLANK", mountPoint: "", devicePath: "", mounted: false, hasNoFilesystem: true, usable: false})]);
        compare(findChild(blank, "mountDriveButton").visible, false);
    }

    // A stick yanked mid-restore: the problems are counted, listed only on
    // request (and capped), and Close clears the report.
    function test_manyProblemsAreCountedNotListedAndCloseClears() {
        var errors = [];
        for (var i = 0; i < 500; ++i) {
            errors.push("track" + i + ".mp3: write failed");
        }
        var page = makePage([makeDisk({})], {
            result: {filesWritten: 12, filesUnchanged: 0, directoriesCreated: 1, extrasRemoved: 0, rejected: [],
                     writeErrors: errors, warnings: [], missingTracks: [], databaseChecked: false},
            errorMessage: "12 files were restored before the drive went",
        });
        compare(findChild(page, "problemCountLabel").text, "500 problems");
        compare(findChild(page, "problemList").count, 0);
        findChild(page, "toggleProblemsButton").clicked();
        compare(findChild(page, "problemList").count, 200);
        findChild(page, "closeReportButton").clicked();
        compare(page.controller.clearCalls, 1);
    }

    // Missing referenced tracks can predate the backup entirely (a
    // re-numbered or re-imported track leaving its database row
    // dangling) rather than meaning this restore did something wrong --
    // the result report hands that question to Library Health for the
    // disk actually just restored onto.
    function test_missingTracksOffersLibraryHealthForTheRestoredDisk() {
        var disk = makeDisk({label: "STICK", mountPoint: "/media/STICK",
                             rekordboxPath: "/media/STICK/PIONEER", enginePath: "/media/STICK/Engine Library"});
        var page = makePage([disk], {
            result: {filesWritten: 14, filesUnchanged: 1147, directoriesCreated: 0, extrasRemoved: 0, rejected: [],
                     writeErrors: [], warnings: [], missingTracks: ["Contents/Artist/track.mp3"], databaseChecked: true},
        });
        // The findings start collapsed behind "Show details" (#305).
        findChild(page, "findingsToggle").clicked();
        var button = findChild(page, "repairLibraryButton");
        compare(button.visible, true);

        var spy = createTemporaryObject(spyComponent, testCase, {target: page, signalName: "libraryHealthRequested"});
        button.clicked();
        compare(spy.count, 1);
        compare(spy.signalArguments[0][0], "STICK");
        compare(spy.signalArguments[0][1], "/media/STICK/PIONEER");
        compare(spy.signalArguments[0][2], "/media/STICK/Engine Library");
    }

    // A restore that wrote every file, whose only finding is rows the
    // backed-up library already had pointing at files that are gone, did
    // not fail: no "That did not work", and the headline reads as the
    // success it was (#305). With a file that could not be written it did,
    // and the red popup stays (#81).
    function test_aLibraryIssueAloneIsNotAFailedRestore_data() {
        return [
            {tag: "missing-tracks-only", kind: "missingTracksOnly", popups: 0,
             status: "Backup restored. 15402 files written."},
            {tag: "write-error-too", kind: "writeErrorAndMissingTracks", popups: 1,
             status: "Restored 15402 files, but with problems. 1 file could not be written, so the USB Stick "
                     + "is only partly restored. Restoring again may finish it."},
        ];
    }
    function test_oneFileWrittenIsNotOneFiles() {
        const controller = createTemporaryObject(realControllerComponent, testCase);
        controller.defaultBackupDirectory = "/nonexistent/seabass-restore-test";
        verify(controllerFixture.finishRestoreWith(controller, "oneFileMissingTracksOnly"));
        compare(controller.statusMessage, "Backup restored. 1 file written.");
    }
    // #373: a file that had the backup's size and date but not its content
    // is said, in the line and in the counts.
    function test_aDamagedFileWrittenOverIsSaid() {
        const controller = createTemporaryObject(realControllerComponent, testCase);
        controller.defaultBackupDirectory = "/nonexistent/seabass-restore-test";
        verify(controllerFixture.finishRestoreWith(controller, "repaired"));
        compare(controller.statusMessage, "Restored 3 files (7 already up to date). 2 files already on the drive "
                + "did not match the backup and were replaced. 1 file on the drive could not be read and was "
                + "written again. The drive may be failing.");
        compare(controller.result.filesRepaired, 2);
        compare(controller.result.filesUnreadable, 1);
        verify(controllerFixture.finishRestoreWith(controller, "partialAndRepaired"));
        verify(controller.statusMessage.indexOf("could only be read in part") >= 0, controller.statusMessage);
        verify(controller.statusMessage.indexOf("The drive may be failing.") >= 0, controller.statusMessage);
    }
    // "(0 already up to date)" is a count of nothing: the bracket is said
    // only when something was, and the line has no exclamation mark.
    function test_theBracketIsSaidOnlyWhenSomethingWasUpToDate() {
        const controller = createTemporaryObject(realControllerComponent, testCase);
        controller.defaultBackupDirectory = "/nonexistent/seabass-restore-test";
        verify(controllerFixture.finishRestoreWith(controller, "someUpToDateMissingTracksOnly"));
        compare(controller.statusMessage, "Backup restored. 12 files written (7 already up to date).");
        verify(controller.statusMessage.indexOf("!") < 0);
    }
    // The quiet line counts the tracks it is about, in the right number.
    function test_theFindingsNoteCountsTheTracks() {
        const frame = findChild(makePage([makeDisk({})], {
            result: {filesWritten: 5, filesUnchanged: 0, directoriesCreated: 0, extrasRemoved: 0,
                     rejected: [], writeErrors: [], warnings: [], partial: [], databaseChecked: true,
                     missingTracks: ["a.mp3"]},
            statusMessage: "Backup restored. 5 files written.",
        }), "restoreResultFrame");
        compare(frame.findingsNote(1),
                "1 track in the backup points at a file that is not there. Library Health can tidy it up.");
        compare(frame.findingsNote(3),
                "3 tracks in the backup point at files that are not there. Library Health can tidy them up.");
        compare(findChild(frame, "findingsNote").text, frame.findingsNote(1));
    }
    function test_aLibraryIssueAloneIsNotAFailedRestore(data) {
        const controller = createTemporaryObject(realControllerComponent, testCase);
        controller.defaultBackupDirectory = "/nonexistent/seabass-restore-test";
        const spy = createTemporaryObject(spyComponent, testCase, {target: controller, signalName: "actionFeedback"});
        verify(controllerFixture.finishRestoreWith(controller, data.kind));
        compare(spy.count, data.popups);
        if (data.popups > 0) {
            compare(spy.signalArguments[0][1], true, "a failed write is still said as a failure");
        }
        compare(controller.errorMessage, "");
        compare(controller.statusMessage, data.status);
        compare(controller.result.missingTracks.length, 1);
    }

    // A stick pulled mid-restore is a known situation, not a failure of
    // the app: the controller names it for the popup's title, and keeps
    // the message saying how to go on (#84).
    function test_aPulledStickIsNamedInThePopupTitle() {
        const controller = createTemporaryObject(realControllerComponent, testCase);
        controller.defaultBackupDirectory = "/nonexistent/seabass-restore-test";
        const spy = createTemporaryObject(spyComponent, testCase, {target: controller, signalName: "actionFeedback"});
        verify(controllerFixture.finishRestoreWith(controller, "driveRemoved"));
        compare(spy.count, 1);
        compare(spy.signalArguments[0][1], true);
        compare(spy.signalArguments[0][2], "The drive was removed");
        verify(spy.signalArguments[0][0].indexOf("12 files were restored before the drive went") === 0);
        // Any other failure keeps the generic title.
        verify(controllerFixture.finishRestoreWith(controller, "writeErrorAndMissingTracks"));
        compare(spy.count, 2);
        compare(spy.signalArguments[1][2], "");
    }

    // The page puts the controller's title on the popup, and falls back to
    // the generic one when there is none.
    function test_thePopupTakesTheTitleTheControllerGives_data() {
        return [
            {tag: "drive-removed", title: "The drive was removed", shown: "The drive was removed"},
            {tag: "generic", title: "", shown: "That did not work"},
        ];
    }
    function test_thePopupTakesTheTitleTheControllerGives(data) {
        const controller = createTemporaryObject(liveDisksControllerComponent, testCase, {disks: [makeDisk({})]});
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controller: controller, appSettingsController: fakeAppSettings()});
        const popup = findChild(page, "messagePopup");
        controller.actionFeedback("12 files were restored before the drive went", true, data.title);
        tryVerify(() => popup.opened, 2000);
        compare(popup.title, data.shown);
        compare(popup.headline, "12 files were restored before the drive went");
        popup.close();
    }

    // The report on the overlay after a restore that succeeded while the
    // backup itself already carried the library's rows: the headline in
    // the success colour, the findings collapsed behind one quiet line
    // that opens them on click, and no warning colour anywhere (#305).
    // Red, and the findings at once, stay for a restore that did fail to
    // write something.
    function test_aLibraryIssueAloneIsCalmInfoBehindADetailsLine_data() {
        return [
            {tag: "missing-tracks-only", writeErrors: [], rejected: [], warnings: [],
             statusColour: Theme.good, detailColour: Theme.text, collapsed: true, close: "Ignore"},
            {tag: "write-error-too", writeErrors: ["Contents/a.mp3: write failed"], rejected: [], warnings: [],
             statusColour: Theme.danger, detailColour: Theme.danger, collapsed: false, close: "Close"},
            {tag: "checksum-rejected-too", writeErrors: [], rejected: ["Contents/b.mp3: checksum mismatch"],
             warnings: [], statusColour: Theme.danger, detailColour: Theme.danger, collapsed: false, close: "Close"},
            {tag: "warning-too", writeErrors: [], rejected: [], warnings: ["a database set was held back"],
             statusColour: Theme.conflictText, detailColour: Theme.danger, collapsed: false, close: "Close"},
        ];
    }
    function test_aLibraryIssueAloneIsCalmInfoBehindADetailsLine(data) {
        const page = makePage([makeDisk({})], {
            result: {filesWritten: 15402, filesUnchanged: 0, directoriesCreated: 0, extrasRemoved: 0,
                     rejected: data.rejected, writeErrors: data.writeErrors, warnings: data.warnings, partial: [],
                     databaseChecked: true,
                     missingTracks: ["Engine Library/Music/10_Too Little Too Late.mp3"]},
            statusMessage: "Backup restored. 15402 files written.",
        });
        const frame = findChild(page, "restoreResultFrame");
        compare(frame.libraryIssueOnly, data.tag === "missing-tracks-only");
        verify(Qt.colorEqual(findChild(page, "resultStatusLabel").color, data.statusColour),
               "status line " + findChild(page, "resultStatusLabel").color);
        const toggle = findChild(page, "findingsToggle");
        compare(toggle.visible, data.collapsed);
        const paths = findChild(page, "missingTrackList");
        compare(paths.count, data.collapsed ? 0 : 1);
        if (data.collapsed) {
            compare(findChild(page, "closeReportButton").text, "Close", "nothing is on view to ignore yet");
            compare(toggle.text, "Show details");
            verify(findChild(page, "findingsNote").text.indexOf("Library Health") >= 0, "the note says what can be done");
            // Collapsed means the findings open on click, and then in
            // plain ink, not the warning colour.
            mouseClick(toggle);
            tryVerify(() => paths.count === 1);
        }
        verify(Qt.colorEqual(findChild(page, "databaseCheckLabel").color, data.detailColour),
               "database check heading " + findChild(page, "databaseCheckLabel").color);
        verify(Qt.colorEqual(paths.itemAt(0).color, data.detailColour), "missing path " + paths.itemAt(0).color);
        compare(findChild(page, "repairLibraryButton").visible, true);
        compare(findChild(page, "closeReportButton").text, data.close);
    }

    // Nothing missing: no reason to offer a repair for a database that
    // opened clean.
    function test_noMissingTracksHidesTheRepairButton() {
        var page = makePage([makeDisk({})], {
            result: {filesWritten: 14, filesUnchanged: 1147, directoriesCreated: 0, extrasRemoved: 0, rejected: [],
                     writeErrors: [], warnings: [], missingTracks: [], databaseChecked: true},
        });
        compare(findChild(page, "repairLibraryButton").visible, false);
    }

    Component {
        id: spyComponent
        SignalSpy {}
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

    // Reached four ways, and the crumb must be right each time.
    function test_breadcrumb_data() {
        return [
            // Home's general card: no stick, nothing between.
            {tag: "home-card", below: 1, stickLabel: "", hubLabel: "",
             stick: "", middle: "", link: false},
            // A stick's own row on Home: the stick, as context.
            {tag: "home-row", below: 1, stickLabel: "STICK", hubLabel: "",
             stick: "STICK", middle: "", link: false},
            // Manage Backups, opened for the stick.
            {tag: "manage-backups", below: 2, stickLabel: "STICK", hubLabel: "Manage Backups",
             stick: "STICK", middle: "Manage Backups", link: true},
            // Full Stick Backup, itself under Library Health.
            {tag: "full-backup", below: 3, stickLabel: "STICK", hubLabel: "Full Stick Backup",
             stick: "STICK", middle: "Full Stick Backup", link: true},
        ];
    }

    function test_breadcrumb(data) {
        const page = pushOnStack(data.below, {
            controller: makeFakeController([makeDisk({})], {}),
            appSettingsController: fakeAppSettings(),
            stickLabel: data.stickLabel,
            hubLabel: data.hubLabel,
        });
        waitForRendering(page);
        const crumb = Breadcrumb.read(page);
        compare(crumb.stick, data.stick);
        compare(crumb.middle, data.middle);
        compare(crumb.middleIsLink, data.link);
        compare(crumb.title, "Restore a Stick Backup");
        saveCrumbShot(page, "restore-" + data.tag);
    }

    // A restore that leaves something to read after its counts stays a
    // dialog (titled); a plain one is a toast (#316).
    function test_aRestoreWithSomethingToReadIsTitled() {
        const controller = createTemporaryObject(liveDisksControllerComponent, testCase, {disks: [makeDisk({})]});
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controller: controller, appSettingsController: fakeAppSettings()});
        controller.result = {};
        compare(page.feedbackTitle(false, ""), "");
        controller.result = {coverLinks: "2 covers now name another drive."};
        compare(page.feedbackTitle(false, ""), "Restored");
        controller.result = {filesHeldBack: 1};
        compare(page.feedbackTitle(false, ""), "Restored");
        compare(page.feedbackTitle(true, ""), "", "an error has its own title");
        compare(page.feedbackTitle(true, "The drive was removed"), "The drive was removed");
        const popup = findChild(page, "messagePopup");
        controller.actionFeedback("Restored 3 files (0 already up to date, 1 held back).", false, "");
        tryVerify(() => popup.opened, 2000);
        compare(popup.title, "Restored");
        compare(popup.severity, SeabassDialog.Info);
        popup.close();
        // A drive that may be failing is a warning, in the dialog and in
        // the result's line, never a plain "done" (#373).
        controller.result = {filesUnreadable: 1};
        controller.actionFeedback("Restored 3 files. The drive may be failing.", false, "");
        tryVerify(() => popup.opened, 2000);
        compare(popup.title, "Restored");
        compare(popup.severity, SeabassDialog.Warning);
        popup.close();
        controller.actionFeedback("It failed.", true, "");
        tryVerify(() => popup.opened, 2000);
        compare(popup.severity, SeabassDialog.Error, "an error stays one");
        popup.close();
    }
    function test_anUnreadableFileColoursTheResultLine() {
        const line = result => findChild(findChild(makePage([makeDisk({})], {result: result, statusMessage: "Restored."}),
                                                   "restoreResultFrame"), "resultStatusLabel");
        verify(Qt.colorEqual(line({filesWritten: 1}).color, Theme.good));
        verify(Qt.colorEqual(line({filesWritten: 1, filesUnreadable: 1}).color, Theme.conflictText));
    }
}
