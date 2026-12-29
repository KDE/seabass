// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// The pages whose background work is a write or a preview, under
// docs/async-requests.md: a write ends once and gives its lock back
// however its page goes away; a request made while another runs is
// answered, not dropped; a preview's answer belongs to the request that
// asked for it.
TestCase {
    id: testCase
    name: "WriteAndPreviewRequests"
    when: windowShown

    Component {
        id: creatorComponent
        EngineLibraryCreatorController {}
    }
    Component {
        id: fullBackupsComponent
        FullBackupsController {}
    }
    Component {
        id: restoreComponent
        RestoreStickBackupController {}
    }
    Component {
        id: stickBackupComponent
        StickBackupController {}
    }
    Component {
        id: spyComponent
        SignalSpy {}
    }

    function fixture() {
        return decodeURIComponent(Qt.resolvedUrl("../fixtures/anonymized_library").toString()
            .replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    function cleanup() {
        browseFixture.restoreKeeps();
        catalogGate.restore();
        browseFixture.waitForScans();
    }

    // Create Engine Library takes the library's lock for its write. A page
    // destroyed mid-create (the stick-gone dialog pops past the disabled
    // Back button) never ran the write's ending, so the lock and
    // EditSessionRegistry.anyWriting stayed on until the app quit, and the
    // player stopped advancing its queue. The write now runs to its end
    // and gives the lock back then; leaving neither waits for it nor lets
    // go of the lock while it runs.
    function test_aCreatorGoneMidWriteGivesTheLockBackWhenTheWriteEnds() {
        const root = stickFixture.stickCopy(fixture());
        verify(root.length > 0, "the fixture copy must be made");
        catalogGate.hold(3, true);
        verify(!EditSessionRegistry.anyWriting, "nothing is writing before");
        const creator = creatorComponent.createObject(testCase);
        creator.create(root + "/PIONEER", 2, "GATED");
        tryVerify(() => catalogGate.waiting() === 1, 5000, "the create must reach its catalog read");
        verify(EditSessionRegistry.anyWriting, "the create holds the library's lock");
        const started = Date.now();
        creator.destroy();
        wait(0);
        const took = Date.now() - started;
        verify(took < 1000, "leaving does not wait for the write, took " + took + " ms");
        verify(EditSessionRegistry.anyWriting, "the write still runs, so its lock is still held");
        catalogGate.release();
        const announced = catalogGate.contentsChangedCount();
        tryVerify(() => !EditSessionRegistry.anyWriting, 10000, "the write is over, so its lock is given back");
        tryVerify(() => catalogGate.contentsChangedCount() > announced, 5000,
                  "and the stick list is told to look again, as the page would have");
        verify(browseFixture.waitForScans(), "and its worker has returned");
    }

    Component {
        id: keepComponent
        KeepRecordingController {}
    }
    // Bound, and closed, as Main.qml has them.
    Component {
        id: playerComponent
        PlaybackController { writePlaces: EditSessionRegistry.writePlaces }
    }
    Component {
        id: windowComponent
        Window {
            width: 100
            height: 100
            visible: true
            onClosing: (close) => {
                if (EditSessionRegistry.anyWriting) {
                    close.accepted = false;
                }
            }
        }
    }
    Component {
        id: queueComponent
        ListModel {}
    }

    // A recording being saved as FLAC holds its stick, shared (#231), and
    // is no write: the player goes to the next track and the window closes
    // while it runs.
    function test_aRecordingBeingSavedHoldsUpNeitherThePlayerNorTheWindow() {
        const stick = stickFixture.scratchDirectory();
        const wav = stick + "/Sessions/Session-0001.wav";
        verify(browseFixture.writeRecording(wav, 1, false, 1795255200), "a recording");
        browseFixture.holdKeeps();
        const keep = createTemporaryObject(keepComponent, testCase);
        keep.stickRoot = stick;
        verify(keep.keep({wavPath: wav, title: "Held", folder: stickFixture.scratchDirectory() + "/Kept"}),
               keep.errorMessage);
        tryVerify(() => browseFixture.keepsWaiting() === 1, 5000, "the save runs, held");
        compare(EditSessionRegistry.writesRunning, 0);

        const player = createTemporaryObject(playerComponent, testCase);
        const queue = createTemporaryObject(queueComponent, testCase);
        for (const id of ["a", "b"]) {
            queue.append({sourceId: id, filePath: wav, streamingSource: "", title: id, artist: "", artworkPath: ""});
        }
        player.setQueue(queue, "rekordbox", "/lib");
        player.load("rekordbox", "/lib", "a", wav, "a", "", "", []);
        player.next();
        compare(player.currentSourceId, "b", "the player goes to the next track");
        player.stop();

        const window = createTemporaryObject(windowComponent, testCase);
        tryCompare(window, "visible", true);
        window.close();
        tryCompare(window, "visible", false, 5000, "the window closes");
        verify(keep.busy && browseFixture.keepsWaiting() === 1, "all while the save still runs");
        browseFixture.releaseKeeps();
        tryCompare(keep, "busy", false, 10000);
    }

    // Asks for the listed backup `name` as its row stands in `rows`.
    function deleteListed(backups, rows, name) {
        const row = rows.find(backup => backup.fileName === name);
        backups.deleteBackup(row.listedPath, row.stamp);
    }

    // A second delete asked for while one runs is done too, and both say
    // so. Deleting was isRunning(), which goes false before the first
    // delete's result is handled: a second delete in that window replaced
    // the first one's future, and the first result (and backupDeleted) was
    // lost. Asked while it was still running, the second was dropped.
    function test_twoDeletesAreBothDone() {
        const folder = controllerFixture.slowBackupFolder(2);
        verify(folder.length > 0, "the backup folder must be made");
        const backups = createTemporaryObject(fullBackupsComponent, testCase, {backupDirectory: folder});
        const deleted = spyComponent.createObject(testCase, {target: backups, signalName: "backupDeleted"});
        tryVerify(() => !backups.listing && backups.backups.length === 2, 5000, "the listing lands");
        const rows = backups.backups;
        deleteListed(backups, rows, "backup-0.zip");
        deleteListed(backups, rows, "backup-1.zip");
        tryVerify(() => deleted.count === 2, 5000, "both deletes must be done and said, got " + deleted.count);
        tryVerify(() => !backups.deleting, 2000, "and nothing is deleting after");
    }

    // Deletes asked for and still waiting their turn when the page goes
    // are done all the same. They were accepted; the page going used to
    // make them vanish without a word.
    function test_queuedDeletesOutliveThePage() {
        const folder = controllerFixture.slowBackupFolder(3);
        verify(folder.length > 0, "the backup folder must be made");
        const backups = fullBackupsComponent.createObject(testCase, {backupDirectory: folder});
        tryVerify(() => !backups.listing && backups.backups.length === 3, 5000, "the listing lands");
        const rows = backups.backups;
        deleteListed(backups, rows, "backup-0.zip");
        deleteListed(backups, rows, "backup-1.zip");
        deleteListed(backups, rows, "backup-2.zip");
        backups.destroy();
        wait(0);
        tryVerify(() => !stickFixture.exists(folder + "/backup-0.zip")
                  && !stickFixture.exists(folder + "/backup-1.zip")
                  && !stickFixture.exists(folder + "/backup-2.zip"), 5000,
                  "every delete asked for is done");
    }

    // A backup finished under the name while its delete waited is another
    // one than the person agreed to delete (#659): it stays, with the page
    // open and with the page gone.
    function test_aQueuedDeleteKeepsABackupWrittenSince_data() {
        return [{tag: "page open", leaves: false}, {tag: "page gone", leaves: true}];
    }
    function test_aQueuedDeleteKeepsABackupWrittenSince(data) {
        const folder = controllerFixture.slowBackupFolder(3);
        const backups = fullBackupsComponent.createObject(testCase, {backupDirectory: folder});
        tryVerify(() => !backups.listing && backups.backups.length === 3, 5000, "the listing lands");
        const rows = backups.backups;
        deleteListed(backups, rows, "backup-0.zip");
        deleteListed(backups, rows, "backup-1.zip");
        deleteListed(backups, rows, "backup-2.zip");
        verify(stickFixture.writeText(folder + "/backup-1.zip", "a newer backup"));
        if (data.leaves) {
            backups.destroy();
            wait(0);
        }
        tryVerify(() => !stickFixture.exists(folder + "/backup-0.zip")
                  && !stickFixture.exists(folder + "/backup-2.zip"), 5000, "the others go");
        verify(stickFixture.exists(folder + "/backup-1.zip"), "the newer backup stays");
        if (!data.leaves) {
            tryVerify(() => !backups.deleting, 5000);
            backups.destroy();
        }
    }

    // An analysis of the archive being left does not land under the one
    // chosen next. It used to: the answer was not tied to its archive, so
    // A's label and status showed as B's.
    function test_anArchiveLeftMidAnalysisDoesNotDescribeTheNext() {
        const folder = controllerFixture.slowBackupFolder(2);
        // The precondition: analysed on its own, the first archive is
        // described.
        const control = createTemporaryObject(restoreComponent, testCase);
        control.archivePath = folder + "/backup-0.zip";
        control.analyze("");
        tryVerify(() => !control.analyzing && Object.keys(control.archiveInfo).length > 0, 5000,
                  "an analysed archive is described");

        const restore = createTemporaryObject(restoreComponent, testCase);
        restore.archivePath = folder + "/backup-0.zip";
        restore.analyze("");
        restore.archivePath = folder + "/backup-1.zip";
        tryVerify(() => !restore.analyzing, 5000, "no analysis is left running");
        verify(browseFixture.waitForScans(), "every worker has returned");
        wait(50);
        compare(Object.keys(restore.archiveInfo).length, 0,
                "nothing was analysed for the archive now chosen, so nothing describes it");
    }

    // The preview for a configuration replaced before it landed does not
    // land. refresh() was dropped while the old preview ran, so the page
    // described the old backup folder under the new one.
    function test_aStickBackupPreviewForAnOldConfigurationDoesNotLand() {
        const root = stickFixture.stickCopy(fixture());
        const before = controllerFixture.slowBackupFolder(0);
        verify(stickFixture.touchNew(before + "/GATED.zip"), "a broken archive under the stick's name in the first folder");
        const after = before + "/elsewhere";
        verify(stickFixture.makeDirectory(after), "an empty second folder");
        // The precondition, so the check below could go red: on its own,
        // the first folder's preview does find a backup.
        const control = createTemporaryObject(stickBackupComponent, testCase);
        control.configure("GATED", root + "/PIONEER", root + "/Engine Library", before);
        tryVerify(() => !control.previewing && (control.lastBackup.error || "").length > 0, 10000,
                  "the first folder's preview finds a (broken) backup there and says so");

        const controller = createTemporaryObject(stickBackupComponent, testCase);
        controller.configure("GATED", root + "/PIONEER", root + "/Engine Library", before);
        controller.configure("GATED", root + "/PIONEER", root + "/Engine Library", after);
        tryVerify(() => !controller.previewing, 10000, "the preview must end");
        verify(browseFixture.waitForScans(), "every worker has returned");
        wait(50);
        compare(controller.lastBackup.error || "", "",
                "the preview shown is the second folder's, which has no backup to find broken");
    }
}
