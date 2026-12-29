// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "Breadcrumb.js" as Breadcrumb
import "NarrowWindow.js" as NarrowWindow

// BackupsPage.qml (Manage Backups) headless, with a plain object standing
// in for FullBackupsController: what each backup row says, that delete
// asks first and is off for a backup open for browsing, and that Browse
// hands the archive on.
TestCase {
    id: testCase
    name: "BackupsPage"
    width: 1000
    height: 700
    visible: true
    when: windowShown

    Component {
        id: pageComponent
        BackupsPage { width: 980; height: 680 }
    }
    Component {
        id: spyComponent
        SignalSpy {}
    }
    Component {
        id: realControllerComponent
        FullBackupsController {}
    }

    function daysAgo(days) {
        var d = new Date();
        d.setDate(d.getDate() - days);
        return d.toISOString();
    }

    function backups() {
        return [
            {archivePath: "/home/u/Backups/MAIN.zip", listedPath: "/home/u/Backups/MAIN.zip",
             fileName: "MAIN.zip", error: "", label: "MAIN", identifier: "uuid-main",
             status: "complete", createdAt: daysAgo(3), bytes: 25 * 1024 * 1024 * 1024, entries: 1500,
             trackCount: 1161, playlistCount: 24, isCurrentStick: true},
            {archivePath: "/home/u/Backups/SPARE.zip", listedPath: "/home/u/Backups/SPARE.zip",
             fileName: "SPARE.zip", error: "", label: "SPARE", identifier: "uuid-spare",
             stamp: "as listed",
             status: "partial-cancelled", createdAt: daysAgo(40), bytes: 3 * 1024 * 1024 * 1024, entries: 200,
             trackCount: -1, playlistCount: -1, isCurrentStick: false},
            {archivePath: "/home/u/Backups/BROKEN.zip", listedPath: "/home/u/Backups/BROKEN.zip",
             fileName: "BROKEN.zip", error: "no manifest", label: "", identifier: "",
             status: "complete", createdAt: "", bytes: 1024, entries: 0, trackCount: -1, playlistCount: -1, isCurrentStick: false},
        ];
    }

    function makeController(overrides) {
        var c = {
            backupDirectory: "/home/u/Backups",
            currentArchivePath: "",
            openArchivePaths: [],
            backups: backups(),
            totalBytes: 28 * 1024 * 1024 * 1024,
            listing: false,
            deleting: false,
            vacuuming: false,
            errorMessage: "",
            statusMessage: "",
            calls: [],
            refresh: function() { this.calls.push("refresh"); },
            deleteBackup: function(path, stamp) { this.calls.push("delete:" + path); this.deletedStamp = stamp; },
            deletedStamp: "",
            vacuumBackup: function(path) { this.calls.push("vacuum:" + path); },
            browsedArchiveFor: function(root) { return root === "/cache/main" ? "/home/u/Backups/MAIN.zip" : ""; },
            isOpen: function(path) { return this.openArchivePaths.indexOf(path) >= 0; },
        };
        for (var key in (overrides || {})) {
            c[key] = overrides[key];
        }
        return c;
    }

    function makePage(controller, props) {
        var all = {controller: controller};
        for (var key in (props || {})) {
            all[key] = props[key];
        }
        var page = createTemporaryObject(pageComponent, testCase, all);
        verify(page !== null);
        waitForRendering(page);
        return page;
    }

    function row(page, index) {
        var list = findChild(page, "backupsList");
        list.positionViewAtIndex(index, 0);
        return findChild(list, "backupRow" + index);
    }

    function saveScreenshot(page, name) {
        if (!screenshotDir || screenshotDir.length === 0) return;
        grabImage(page).save(screenshotDir + "/" + name + ".png");
    }

    // Its library is whole, so it is not called incomplete.
    function test_anUnfinishedUpdateNamesItsLibrary() {
        const controller = makeController();
        const backups = controller.backups;
        backups[1].status = "update-unfinished";
        backups[1].libraryFrom = "2026-11-30T21:14:00";
        controller.backups = backups;
        const status = findChild(row(makePage(controller, {}), 1), "backupStatus");
        compare(status.visible, true);
        verify(status.text.indexOf("The last update was not finished. This backup holds your library from 30 ") === 0, status.text);
    }

    function test_anUnreadLibraryNamesWhatTheBackupHolds() {
        const controller = makeController();
        const backups = controller.backups;
        backups[1].status = "partial-conflict";
        backups[1].libraries = ["Engine DJ library", "DeviceLibrary"];
        controller.backups = backups;
        compare(findChild(row(makePage(controller, {}), 1), "backupStatus").text,
                "Incomplete. A library could not be read: it was in use, kept changing or gave an error. "
                + "This backup still holds: Engine DJ library and DeviceLibrary. One of them may be from an earlier backup.");
    }

    function test_rowsSayWhatEachBackupIs() {
        // The page holds its own copy of a plain-object controller, so
        // what it did is read back from page.controller.
        var page = makePage(makeController(), {stickLabel: "MAIN", currentArchivePath: "/home/u/Backups/MAIN.zip"});
        compare(page.controller.currentArchivePath, "/home/u/Backups/MAIN.zip", "the page hands this stick's backup on");
        compare(findChild(page, "backupsList").count, 3);

        var main = row(page, 0);
        compare(findChild(main, "backupTitle").text, "MAIN");
        // Named like its stick: nothing to add beside the title.
        compare(findChild(main, "backupStickLabel").visible, false);
        compare(findChild(main, "currentStickBadge").visible, true);
        var details = findChild(main, "backupDetails").text;
        verify(details.indexOf("Backed up 3 days ago") === 0, details);
        verify(details.indexOf("25.0 GiB") > 0, details);
        // Grouping follows the locale ("1,161" or "1.161"), so only the tail is fixed.
        verify(details.indexOf("161 tracks") > 0, details);
        verify(details.indexOf("24 playlists") > 0, details);
        compare(findChild(main, "backupStatus").visible, false);

        var spare = row(page, 1);
        compare(findChild(spare, "currentStickBadge").visible, false);
        verify(findChild(spare, "backupDetails").text.indexOf("tracks") < 0, "no fingerprint: no track count, not zero");
        compare(findChild(spare, "backupStatus").visible, true);
        verify(findChild(spare, "backupStatus").text.indexOf("Incomplete") === 0);

        var broken = row(page, 2);
        compare(findChild(broken, "backupTitle").text, "BROKEN");
        compare(findChild(broken, "backupError").visible, true);
        compare(findChild(broken, "browseButton").enabled, false, "an unreadable backup cannot be browsed");
        compare(findChild(broken, "deleteButton").enabled, true, "but it can be deleted");
        saveScreenshot(page, "manage-backups");
    }

    // A backup a newer Seabass wrote is whole: the row says so in its own
    // words, not "Cannot be read", and not in the colour of damage.
    function test_newerSeabassBackupIsNotCalledDamaged() {
        const list = backups();
        list[2].error = "This backup was made by a newer Seabass. Update Seabass to use it.";
        list[2].newerVersion = true;
        const page = makePage(makeController({backups: list}));
        const newer = findChild(row(page, 2), "backupError");
        compare(newer.visible, true);
        verify(newer.text.indexOf("This backup was made by a newer Seabass.") === 0, newer.text);
        verify(newer.text.indexOf("Cannot be read") < 0, newer.text);
        verify(!Qt.colorEqual(newer.color, Theme.danger), "not shown as damage");
        const broken = findChild(row(makePage(makeController()), 2), "backupError");
        verify(broken.text.indexOf("Cannot be read: no manifest") === 0, broken.text);
        verify(Qt.colorEqual(broken.color, Theme.danger), "damage is still shown as damage");
    }

    // A backup copied under a new name keeps its old stick's label inside:
    // SHAKEDOWN_8.zip is TESTRIG_2's backup, renamed for round 8. The file
    // is what is picked, so it is the title; two such rows used to read
    // "TESTRIG_2" twice, with the file name only in a tooltip.
    function test_theFileNameIsTheTitle() {
        var list = backups();
        list.push({archivePath: "/home/u/Backups/SHAKEDOWN_8.zip", listedPath: "/home/u/Backups/SHAKEDOWN_8.zip",
             fileName: "SHAKEDOWN_8.zip", error: "",
                   label: "TESTRIG_2", identifier: "uuid-rig", status: "complete", createdAt: daysAgo(3),
                   bytes: 1300917097, entries: 1200, trackCount: 156, playlistCount: 4, isCurrentStick: false});
        var page = makePage(makeController({backups: list}), {});
        var copy = row(page, 3);
        compare(findChild(copy, "backupTitle").text, "SHAKEDOWN_8");
        compare(findChild(copy, "backupStickLabel").visible, true);
        compare(findChild(copy, "backupStickLabel").text, "from TESTRIG_2");
        saveScreenshot(page, "manage-backups-renamed");
        // And deleting it names the file that goes.
        var dialog = findChild(page, "confirmDeleteDialog");
        dialog.backup = list[3];
        verify(dialog.headline.indexOf("This permanently deletes SHAKEDOWN_8 (") === 0, dialog.headline);
        verify(dialog.headline.indexOf("a full backup of TESTRIG_2") > 0, dialog.headline);
    }

    // The folder reaches the controller from the page, after this stick's
    // archive: set the other way round, the controller listed once without
    // knowing it and again with it.
    function test_handsTheFolderOnAfterTheCurrentArchive() {
        var page = makePage(makeController({backupDirectory: ""}),
                            {backupDirectory: "/home/u/Other Backups", currentArchivePath: "/home/u/Other Backups/MAIN.zip"});
        compare(page.controller.currentArchivePath, "/home/u/Other Backups/MAIN.zip");
        compare(page.controller.backupDirectory, "/home/u/Other Backups");
        page.backupDirectory = "/mnt/backups";
        compare(page.controller.backupDirectory, "/mnt/backups", "a changed folder is handed on too");
    }

    // The real controller: handing over this stick's archive before the
    // folder starts no listing (there is nothing to list yet), and the
    // folder then starts exactly one.
    function test_realControllerListsOnceTheFolderIsKnown() {
        var controller = createTemporaryObject(realControllerComponent, testCase);
        var spy = createTemporaryObject(spyComponent, testCase, {target: controller, signalName: "busyChanged"});
        controller.currentArchivePath = "/nonexistent/Backups/MAIN.zip";
        compare(controller.listing, false, "no folder yet: nothing to list");
        compare(spy.count, 0);
        controller.backupDirectory = "/nonexistent/Backups";
        // Started and finished: one busyChanged each. A missing folder lists
        // in no time, so `listing` itself may already be false here.
        tryCompare(spy, "count", 2, 5000);
        compare(controller.listing, false);
        wait(50);
        compare(spy.count, 2, "one listing, not a second one queued behind it");
        compare(controller.backups.length, 0);
    }

    function test_deleteAsksFirst() {
        var page = makePage(makeController());
        mouseClick(findChild(row(page, 1), "deleteButton"));
        var dialog = findChild(page, "confirmDeleteDialog");
        tryCompare(dialog, "opened", true);
        verify(dialog.headline.indexOf("SPARE") > 0, dialog.headline);
        compare(page.controller.calls.filter(function(c) { return c.indexOf("delete:") === 0; }).length, 0,
                "nothing is deleted before the confirmation");
        saveScreenshot(page, "manage-backups-delete-confirm");
        dialog.accept();
        verify(page.controller.calls.indexOf("delete:/home/u/Backups/SPARE.zip") >= 0, page.controller.calls.join(","));
        compare(page.controller.deletedStamp, "as listed", "the backup as the question showed it");
    }

    // A backup finished under the name while the question was open is not
    // the one agreed to (#659): it stays, that is said, and the list shows it.
    function test_realControllerKeepsABackupWrittenSinceItWasListed() {
        const folder = controllerFixture.slowBackupFolder(1);
        const file = folder + "/backup-0.zip";
        const controller = createTemporaryObject(realControllerComponent, testCase, {backupDirectory: folder});
        tryVerify(() => !controller.listing && controller.backups.length === 1, 10000, "the listing lands");
        // By value: a row held in a const follows the next listing.
        const path = controller.backups[0].listedPath;
        const stamp = controller.backups[0].stamp;
        verify(stickFixture.writeText(file, "a newer backup"));
        controller.deleteBackup(path, stamp);
        tryVerify(() => !controller.deleting && !controller.listing, 10000);
        verify(stickFixture.fileExists(file), "the newer backup stays");
        verify(controller.errorMessage.indexOf("backup-0.zip was written again meanwhile, so it was not deleted.") === 0,
               controller.errorMessage);
        verify(controller.backups[0].stamp !== stamp, "and the list was read again");
        controller.deleteBackup(controller.backups[0].listedPath, controller.backups[0].stamp);
        tryVerify(() => !controller.deleting, 10000);
        verify(!stickFixture.fileExists(file), "asked about that one, it goes");
    }

    function test_aBackupOpenForBrowsingCannotBeDeleted() {
        var media = {sticks: [{isBrowsedBackup: true, isFolder: false, mounted: true, mountPoint: "/cache/main",
                               label: "MAIN", libraryId: "uuid-main"},
                              {isBrowsedBackup: false, isFolder: false, mounted: true, mountPoint: "/media/SPARE",
                               label: "SPARE", libraryId: "uuid-spare"}]};
        var page = makePage(makeController(), {mediaController: media});
        compare(page.controller.openArchivePaths, ["/home/u/Backups/MAIN.zip"]);
        compare(findChild(row(page, 0), "deleteButton").enabled, false);
        compare(findChild(row(page, 1), "deleteButton").enabled, true);
    }

    // Restore is offered per backup, and aims at the drive that backup
    // came from when it is plugged in -- matched by identifier, not by
    // name, so two sticks called MAIN cannot be confused for each other.
    function test_restoreAimsAtTheStickTheBackupCameFrom() {
        var media = {sticks: [{isBrowsedBackup: false, isFolder: false, mounted: true,
                               mountPoint: "/media/SPARE", label: "SPARE", libraryId: "uuid-spare"},
                              {isBrowsedBackup: false, isFolder: false, mounted: true,
                               mountPoint: "/media/MAIN", label: "MAIN", libraryId: "uuid-main"}]};
        var page = makePage(makeController(), {mediaController: media, stickLabel: "MAIN"});
        var spy = createTemporaryObject(spyComponent, testCase, {target: page, signalName: "restoreRequested"});

        mouseClick(findChild(row(page, 1), "restoreButton"));
        compare(spy.count, 1);
        compare(spy.signalArguments[0][0], "/home/u/Backups/SPARE.zip");
        compare(spy.signalArguments[0][1], "/media/SPARE", "SPARE's backup aims at SPARE, not at the open stick");
        compare(spy.signalArguments[0][2], "SPARE");
    }

    // A backup whose stick is not plugged in falls back to the stick this
    // page was opened for, and to nothing at all when there is none: a
    // whole-drive write is not something to aim at a guess.
    function test_restoreFallsBackAndThenGivesUp() {
        var media = {sticks: [{isBrowsedBackup: false, isFolder: false, mounted: true,
                               mountPoint: "/media/MAIN", label: "MAIN", libraryId: "uuid-main"}]};
        var page = makePage(makeController(), {mediaController: media, stickLabel: "MAIN"});
        var spy = createTemporaryObject(spyComponent, testCase, {target: page, signalName: "restoreRequested"});

        // SPARE is not plugged in, so the open stick is the fallback.
        mouseClick(findChild(row(page, 1), "restoreButton"));
        compare(spy.signalArguments[0][1], "/media/MAIN");

        var alone = makePage(makeController(), {mediaController: {sticks: []}});
        var spyAlone = createTemporaryObject(spyComponent, testCase, {target: alone, signalName: "restoreRequested"});
        mouseClick(findChild(row(alone, 1), "restoreButton"));
        compare(spyAlone.signalArguments[0][1], "", "no drive plugged in: let the restore page ask");
    }

    // An unreadable backup has nothing to restore from, the same reason
    // it cannot be browsed.
    function test_anUnreadableBackupCannotBeRestored() {
        var page = makePage(makeController());
        compare(findChild(row(page, 2), "restoreButton").enabled, false);
        compare(findChild(row(page, 0), "restoreButton").enabled, true);
    }

    function test_browseHandsTheArchiveOn() {
        var page = makePage(makeController());
        var spy = createTemporaryObject(spyComponent, testCase, {target: page, signalName: "browseRequested"});
        mouseClick(findChild(row(page, 0), "browseButton"));
        compare(spy.count, 1);
        compare(spy.signalArguments[0][0], "/home/u/Backups/MAIN.zip");
    }

    // Vacuuming is offered only where it gains something: the row names
    // the reclaimable space next to the size, and the action appears
    // exactly there, not on a backup with nothing to reclaim. The action
    // asks first, naming the backup and the size it should reclaim.
    // A backup that is never vacuumed (write-protected, as the release
    // rig keeps its references, or a link) offers no Vacuum, and says why
    // in the warning colour.
    function test_refusedBackupOffersNoVacuum() {
        const list = backups();
        list[0].vacuumReclaimableBytes = 2 * 1024 * 1024 * 1024;
        list[0].vacuumRefusal = "This backup is write-protected, so it is not vacuumed.";
        list[1].vacuumReclaimableBytes = 1024 * 1024;
        list[1].vacuumRefusal = "";
        const page = makePage(makeController({backups: list}));
        const refused = row(page, 0);
        compare(findChild(refused, "vacuumButton").visible, false, "never vacuumed: no action offered");
        const reason = findChild(refused, "backupVacuumRefusal");
        verify(reason !== null, "the reason is on the row");
        compare(reason.visible, true);
        compare(reason.text, "This backup is write-protected, so it is not vacuumed.");
        verify(Qt.colorEqual(reason.color, Theme.warnIcon), "in the warning colour");
        compare(findChild(row(page, 1), "vacuumButton").visible, true, "a writable backup still offers it");
        compare(findChild(row(page, 1), "backupVacuumRefusal").visible, false);
        // Delete's sentence names both, so there is one.
        list[0].deleteRefusal = "This backup is write-protected, so it is not vacuumed or deleted.";
        const both = row(makePage(makeController({backups: list})), 0);
        compare(findChild(both, "backupVacuumRefusal").visible, false);
        compare(findChild(both, "backupDeleteRefusal").visible, true);
    }

    // The real controller lists a linked backup under the file it points
    // to; a vacuum asked for that row still sees the link, and is refused.
    // The link is a file symlink, or the junction Windows makes when it
    // refuses one; the second row forces that fallback through the test
    // seam, so it runs everywhere (a folder symlink off Windows).
    function test_realControllerRefusesALinkedBackup_data() {
        return [{tag: "link", refuseFileLink: false}, {tag: "file link refused", refuseFileLink: true}];
    }
    function test_realControllerRefusesALinkedBackup(data) {
        if (controllerFixture.diskHoldsNoLinks()) {
            skip("NOT CHECKED here: this disk holds no links");
        }
        const made = controllerFixture.linkedBackupFolder(data.refuseFileLink);
        compare(made.error, "", "could not make the linked folder");
        console.log("linked backup: a " + made.kind
                    + (made.fileLinkRefused.length > 0 ? " (file link refused: " + made.fileLinkRefused + ")" : ""));
        if (data.refuseFileLink) {
            verify(made.kind !== "file symlink", made.kind);
        }
        const link = made.folder + "/LINKED.zip";
        const controller = createTemporaryObject(realControllerComponent, testCase);
        let announced = 0;
        controller.busyChanged.connect(function() { announced += 1; });
        controller.backupDirectory = made.folder;
        tryVerify(function() { return announced >= 2 && !controller.listing; }, 10000, "the listing lands");
        if (made.kind === "file symlink") {
            compare(controller.backups.length, 1);
            compare(controller.backups[0].listedPath, link);
            verify(controller.backups[0].archivePath !== link, "listed under the file it points to as well");
            compare(controller.backups[0].deleteRefusal, "This backup is a link to another file, so it is not deleted.");
        }
        controller.deleteBackup(link, "");
        tryVerify(function() { return !controller.deleting && !controller.listing; }, 10000);
        compare(controller.errorMessage, "This backup is a link to another file, so it is not deleted.");
        verify(controllerFixture.isLink(link), "Delete leaves the link a link");
        compare(controllerFixture.fileText(made.target), "x", "and what it points to as it was");
        controller.vacuumBackup(link);
        tryVerify(function() { return !controller.vacuuming; }, 10000);
        compare(controller.statusMessage, "This backup is a link to another file, so it is not vacuumed.",
                controller.errorMessage);
        verify(controllerFixture.isLink(link), "the link is still a link");
        compare(controllerFixture.fileText(made.target), "x", "what it points to is as it was");
        compare(controllerFixture.removeLink(link), "", "the link is taken away");
        verify(!controllerFixture.isLink(link));
        compare(controllerFixture.fileText(made.target), "x", "and not what it points to");
    }

    // A backup and a link to it in one folder are two rows with one
    // resolved path: what is asked of either is done to that row.
    function test_realControllerTellsABackupFromALinkToIt() {
        if (controllerFixture.diskHoldsNoLinks()) {
            skip("NOT CHECKED here: this disk holds no links");
        }
        const made = controllerFixture.backupBesideALinkToIt();
        compare(made.error, "");
        const controller = createTemporaryObject(realControllerComponent, testCase);
        let announced = 0;
        controller.busyChanged.connect(function() { announced += 1; });
        controller.backupDirectory = made.folder;
        tryVerify(function() { return announced >= 2 && !controller.listing; }, 10000, "the listing lands");
        console.log("link beside the backup: a " + made.kind);
        if (made.kind === "file symlink") {
            compare(controller.backups.length, 2);
            compare(controller.backups[0].archivePath, controller.backups[1].archivePath, "one resolved path");
        } else {
            compare(controller.backups.length, 1, "a link to a folder is not listed");
        }
        const linkMessage = "This backup is a link to another file, so it is not vacuumed.";
        for (const asked of [made.link, made.real]) {
            controller.vacuumBackup(asked);
            tryVerify(function() { return !controller.vacuuming && !controller.listing; }, 10000);
            if (asked === made.link) {
                compare(controller.statusMessage, linkMessage, controller.errorMessage);
            } else {
                verify(controller.statusMessage.indexOf("Vacuumed REAL.zip.") === 0,
                       controller.statusMessage + controller.errorMessage);
            }
        }
        verify(controllerFixture.isLink(made.link), "the link is still a link");
        const real = controller.backups.find(backup => backup.listedPath === made.real);
        controller.deleteBackup(made.real, real.stamp);
        tryVerify(function() { return !controller.deleting && !controller.listing; }, 10000);
        compare(controller.statusMessage, "Deleted REAL.zip.", controller.errorMessage);
        verify(controllerFixture.isLink(made.link), "only the row asked for goes");
        compare(controllerFixture.removeLink(made.link), "");
    }

    // A backup that is not deleted says why on its row, unreadable or not.
    function test_refusedBackupOffersNoDelete() {
        const list = backups();
        const refusal = "This backup is write-protected, so it is not deleted. Remove the write protection first if you want to delete it.";
        list[0].deleteRefusal = refusal;
        list[2].deleteRefusal = refusal;
        const page = makePage(makeController({backups: list}));
        for (const index of [0, 2]) {
            const refused = row(page, index);
            compare(findChild(refused, "deleteButton").enabled, false);
            compare(findChild(refused, "backupDeleteRefusal").visible, true);
            compare(findChild(refused, "backupDeleteRefusal").text, refusal);
            verify(Qt.colorEqual(findChild(refused, "backupDeleteRefusal").color, Theme.warnIcon));
        }
        compare(findChild(row(page, 1), "deleteButton").enabled, true);
        compare(findChild(row(page, 1), "backupDeleteRefusal").visible, false);
    }

    // Every action on a row names it by the path as listed.
    function test_actionsHandOnTheListedPath() {
        const list = backups();
        list[0].listedPath = "/home/u/Backups/LINK.zip";
        list[0].vacuumReclaimableBytes = 1024;
        const page = makePage(makeController({backups: list}));
        const spy = createTemporaryObject(spyComponent, testCase, {target: page, signalName: "browseRequested"});
        mouseClick(findChild(row(page, 0), "browseButton"));
        compare(spy.signalArguments[0][0], "/home/u/Backups/LINK.zip");
        for (const which of ["Vacuum", "Delete"]) {
            const dialog = findChild(page, "confirm" + which + "Dialog");
            dialog.backup = list[0];
            dialog.accept();
            verify(page.controller.calls.indexOf(which.toLowerCase() + ":/home/u/Backups/LINK.zip") >= 0,
                   page.controller.calls.join(","));
        }
    }

    function test_vacuumOfferedOnlyWhereItGains() {
        const list = backups();
        list[0].vacuumReclaimableBytes = 2 * 1024 * 1024 * 1024;
        list[1].vacuumReclaimableBytes = 0;
        const page = makePage(makeController({backups: list}));
        const main = row(page, 0);
        const spare = row(page, 1);
        const broken = row(page, 2);
        verify(findChild(main, "backupDetails").text.indexOf("2.0 GiB free by vacuuming") > 0,
               findChild(main, "backupDetails").text);
        verify(findChild(spare, "backupDetails").text.indexOf("vacuuming") < 0,
               findChild(spare, "backupDetails").text);
        compare(findChild(main, "vacuumButton").visible, true);
        compare(findChild(spare, "vacuumButton").visible, false, "nothing to reclaim: no action offered");
        compare(findChild(broken, "vacuumButton").visible, false, "unreadable: no action offered");
        // While one vacuum runs, the action is off. (A fresh page: the
        // plain-object controller cannot notify a binding of the change.)
        const busy = makePage(makeController({backups: list, vacuuming: true}));
        compare(findChild(row(busy, 0), "vacuumButton").enabled, false);
    }

    // "Vacuum..." asks first: the dialog names the backup and what it
    // should reclaim, and only its accept starts the vacuum.
    function test_vacuumAsksFirst() {
        const list = backups();
        list[0].vacuumReclaimableBytes = 2 * 1024 * 1024 * 1024;
        const page = makePage(makeController({backups: list}));
        mouseClick(findChild(row(page, 0), "vacuumButton"));
        const dialog = findChild(page, "confirmVacuumDialog");
        tryCompare(dialog, "opened", true);
        verify(dialog.headline.indexOf("MAIN") >= 0, dialog.headline);
        verify(dialog.headline.indexOf("2.0 GiB") > 0, "the expected reclaim is named: " + dialog.headline);
        compare(page.controller.calls.filter(c => c.indexOf("vacuum:") === 0).length, 0,
                "nothing is vacuumed before the confirmation");
        saveScreenshot(page, "manage-backups-vacuum-confirm");
        dialog.accept();
        verify(page.controller.calls.indexOf("vacuum:/home/u/Backups/MAIN.zip") >= 0,
               page.controller.calls.join(","));
    }

    // While a vacuum runs, every action on every row is off, exactly like
    // a delete: Browse included, which pops the page and would leave the
    // vacuum running against a browsed library the controller is tearing
    // down.
    function test_actionsDisabledWhileVacuuming() {
        const list = backups();
        list[0].vacuumReclaimableBytes = 2 * 1024 * 1024 * 1024;
        const busy = makePage(makeController({backups: list, vacuuming: true}));
        const main = row(busy, 0);
        compare(findChild(main, "browseButton").enabled, false, "Browse off while vacuuming");
        compare(findChild(main, "historyButton").enabled, false, "History off while vacuuming");
        compare(findChild(main, "restoreButton").enabled, false, "Restore off while vacuuming");
        compare(findChild(main, "vacuumButton").enabled, false, "a second Vacuum off while one runs");
        compare(findChild(main, "deleteButton").enabled, false, "Delete off while vacuuming");

        const calm = makePage(makeController({backups: list, vacuuming: false}));
        const free = row(calm, 0);
        compare(findChild(free, "browseButton").enabled, true);
        compare(findChild(free, "historyButton").enabled, true);
        compare(findChild(free, "restoreButton").enabled, true);
        compare(findChild(free, "vacuumButton").enabled, true);
        compare(findChild(free, "deleteButton").enabled, true);
    }

    // While the folder is being read the page shows the same overlay as
    // Match Duplicate Cues, and takes it away once the list has landed.
    function test_scanningOverlayWhileListing() {
        const page = makePage(makeController({backups: [], totalBytes: 0, listing: true}));
        const overlay = findChild(page, "scanOverlay");
        verify(overlay !== null);
        compare(overlay.visible, true);
        compare(overlay.label, "Scanning existing backups...");
        compare(findChild(page, "emptyLabel").visible, false, "not \"no backups\" before the folder was read");
        wait(500);  // the sweeping bar starts off to the left of its track
        saveScreenshot(page, "manage-backups-scanning");
        page.controller = makeController({listing: false});
        compare(overlay.visible, false);
        compare(findChild(page, "backupsList").count, 3);
    }

    // Before the first listing has finished nothing has been counted, so
    // the summary names the folder and no number: "0 backups, 0 B" under
    // the scanning overlay was a confident zero that nobody had counted.
    // Once a listing has landed the count shows, and stays shown (the
    // last real one) while a later listing runs.
    function test_summaryStatesNoCountBeforeTheFirstListing() {
        const page = makePage(makeController({backups: [], totalBytes: 0, listing: true}));
        const summary = findChild(page, "summaryLabel");
        verify(!/[0-9]/.test(summary.text.replace("/home/u/Backups", "")),
               "a number before anything was counted: " + summary.text);
        verify(summary.text.indexOf("/home/u/Backups") >= 0, "the folder is still named: " + summary.text);
        page.controller = makeController({listing: false});
        compare(summary.text.indexOf("3 backups"), 0, summary.text);
        page.controller = makeController({listing: true});
        compare(summary.text.indexOf("3 backups"), 0, "a relisting keeps the last real count: " + summary.text);
    }

    // A folder that simply has no backups still says 0, once it is known.
    function test_summarySaysZeroOnceAnEmptyFolderWasListed() {
        const page = makePage(makeController({backups: [], totalBytes: 0, listing: true}));
        page.controller = makeController({backups: [], totalBytes: 0, listing: false});
        compare(findChild(page, "summaryLabel").text.indexOf("0 backups"), 0);
    }

    // The real controller drives it: on while its listing runs, off after.
    //
    // Recorded, not sampled: every change of the overlay's visibility is
    // pushed as it happens, so the test sees "shown" however briefly it
    // was shown. And the folder is one that takes a while to list (20000
    // unreadable *.zip files, about half a second here), so the listing is
    // still running when the controller announces it: a missing folder
    // lists in no time, and under load it was sometimes already over by
    // then, so the overlay was never shown at all and the test failed for
    // the machine rather than the page.
    function test_scanningOverlayFollowsTheRealController() {
        const folder = controllerFixture.slowBackupFolder(20000);
        verify(folder.length > 0, "could not make the slow folder");
        const controller = createTemporaryObject(realControllerComponent, testCase);
        const page = makePage(controller, {backupDirectory: folder});
        const overlay = findChild(page, "scanOverlay");
        // The page's own first listing, to the end: `backups` is only
        // replaced once the result has been taken, unlike `listing`, which
        // reads false as soon as the worker is done. Set-up, not the check,
        // so its limit is generous: it is the first read of 20000 new
        // files, which Defender scans one by one on Windows (past 30 s in
        // a Debug build); the refresh below reads them again, scanned.
        tryVerify(function() { return controller.backups.length === 20000 && !controller.listing; }, 600000);
        compare(overlay.visible, false);

        const shown = [];
        let announced = 0;
        overlay.visibleChanged.connect(function() { shown.push(overlay.visible); });
        controller.busyChanged.connect(function() { announced += 1; });
        const started = Date.now();
        controller.refresh();
        // How long the listing takes is not the check, so this limit is
        // generous too: a slow Windows laptop needed more than 30 s.
        tryVerify(function() { return announced === 2; }, 600000);
        const listingMs = Date.now() - started;
        compare(JSON.stringify(shown), JSON.stringify([true, false]),
                "shown while listing and hidden after (listing took " + listingMs + " ms)");
        controllerFixture.removeSlowBackupFolder();
    }

    // A listing is in progress until its result has reached the page, not
    // until the worker thread is done. A missing folder lists in far less
    // than a millisecond, so the worker is done long before its result is
    // handled; the UI thread is held here without turning the event loop,
    // the way a busy frame holds it, to make that window certain rather
    // than lucky. "Not listing" in it hid the overlay while the old list
    // was still on screen, and said the listing had ended in the very
    // busyChanged that announced it (the flake the test above caught).
    function test_listingLastsUntilItsResultLands() {
        const controller = createTemporaryObject(realControllerComponent, testCase);
        controller.backupDirectory = "/nonexistent/Backups";
        tryVerify(function() { return !controller.listing; }, 5000, "the first listing lands");
        let changes = 0;
        controller.backupsChanged.connect(function() { changes++; });
        controller.refresh();
        const until = Date.now() + 200;
        while (Date.now() < until) {
            // Hold the UI thread; the worker finishes meanwhile.
        }
        verify(controller.listing, "still listing: the result has not been handled yet");
        compare(changes, 0);
        tryVerify(function() { return !controller.listing; }, 5000, "and done once it has");
        compare(changes, 1);
    }

    function test_emptyFolder() {
        var page = makePage(makeController({backups: [], totalBytes: 0}));
        compare(findChild(page, "emptyLabel").visible, true);
        verify(findChild(page, "summaryLabel").text.indexOf("0 backups") === 0);
        saveScreenshot(page, "manage-backups-empty");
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

    // From a stick's Backup group on Home it names the stick and nothing
    // between; from Home's menu, no stick, since it is then about every
    // stick's backups.
    function test_breadcrumbFromAStickNamesTheStick() {
        const page = pushOnStack(1, {controller: makeController(), stickLabel: "MAIN",
                                     currentArchivePath: "/home/u/Backups/MAIN.zip"});
        waitForRendering(page);
        const crumb = Breadcrumb.read(page);
        compare(crumb.stick, "MAIN");
        compare(crumb.middle, "");
        compare(crumb.middleIsLink, false);
        compare(crumb.title, "Manage Backups");
        saveCrumbShot(page, "manage-backups-from-stick");
    }

    function test_breadcrumbFromHomeNamesNoStick() {
        const page = pushOnStack(1, {controller: makeController()});
        waitForRendering(page);
        const crumb = Breadcrumb.read(page);
        compare(crumb.stick, "");
        compare(crumb.middle, "");
        compare(crumb.title, "Manage Backups");
    }

    function cleanup() {
        SystemFontMetrics.generalPointSizeOverride = 0;
    }

    // #616: a row's buttons go below its text where the text would have no room
    // beside them.
    function test_theRowsFitTheLeastWidth_data() {
        return NarrowWindow.mainWindows();
    }
    function test_theRowsFitTheLeastWidth(data) {
        const list = backups();
        list[0].vacuumReclaimableBytes = 300 * 1024 * 1024;
        const page = makePage(makeController({backups: list}));
        NarrowWindow.show(testCase, page, SystemFontMetrics, data);
        const first = row(page, 0);
        compare(NarrowWindow.settledProblems(testCase, first,
                    ["backupTitle", "currentStickBadge", "backupDetails", "browseButton", "historyButton", "restoreButton",
                     "vacuumButton", "deleteButton"], 0), "");
        verify(findChild(first, "backupDetails").width >= 250, "the text has room: " + findChild(first, "backupDetails").width);
        verify(first.height >= findChild(first, "backupRowContent").implicitHeight, "and the row is as tall as it needs");
    }

    // The buttons go below the text and back without a word from the layout: a
    // cell taken for a moment may be a warning in the log.
    function test_aRowWrapsAndComesBackQuietly() {
        failOnWarning(/already taken/);
        const page = makePage(makeController({backups: backups()}));
        const content = findChild(row(page, 0), "backupRowContent");
        const text = findChild(content, "backupDetails");
        const actions = findChild(content, "backupActions");
        for (const width of [1100, 500, 1100, 500, 1100]) {
            NarrowWindow.show(testCase, page, SystemFontMetrics, {width: width, points: 0});
            tryCompare(content, "fits", width === 1100);
            verify(waitForPolish(testCase.Window.window));
            const at = actions.mapToItem(content, 0, 0);
            const textAt = text.mapToItem(content, 0, 0);
            if (content.fits) {
                verify(at.x >= textAt.x + text.width, width + ": beside the text");
            } else {
                compare(at.x, textAt.x, width + ": on the text's left line");
                verify(at.y >= textAt.y + text.height, width + ": below the text");
            }
        }
    }
}
