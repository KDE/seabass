// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Library Health's front page: run every check this stick's library can be
// put through, then say what each one found in a sentence or two.
//
// The scan happens on arrival rather than behind a button. Checking is what
// this page is for, and a page whose first state is "press here to find
// out" makes the user ask for something they already asked for by opening
// it. It can take a while on a real stick -- reading three catalogs and
// stat-ing a few thousand files -- so each card says what it is waiting
// for, and the ones that finish early report early.
//
// Detail lives behind each card, not on it, and a card's review opens a
// page for that check alone. The old single page put every broken row
// and every stray cue in one scroll, which answered "what exactly is
// wrong with row 412" well and "is my library alright" badly; and the
// detail page after it still held every check's repair at once, so every
// card opened the same long page.
Page {
    id: root
    required property string stickLabel
    // The page this was opened from when that is not Home (Restore a Stick Backup), for
    // the breadcrumb. From Home it is empty and the stick is all there is
    // between the house and this page.
    property string hubLabel: ""
    required property string rekordboxPath
    required property string enginePath

    // A count with its noun in English, singular or plural.
    function plural(n, one, many) {
        return n === 1 ? "1 " + one : n + " " + many;
    }
    required property var playbackController

    // Opens the page of the check behind the card the user pressed: its
    // findings and its repair, and no other check's. Main maps the
    // section to the page.
    signal detailRequested(string section)

    // "Back up before you let anything near this stick." A filesystem
    // check moves and drops things; on a stick that is already damaged
    // the copy comes first, and the page offers it rather than telling
    // someone to go and find it.
    signal backupRequested(string mountPoint)

    // The stick's own root: the catalog paths sit one level inside it.
    readonly property string stickRoot: {
        var path = root.enginePath.length > 0 ? root.enginePath : root.rekordboxPath;
        var cut = Math.max(path.lastIndexOf("/"), path.lastIndexOf("\\"));  // path-ok: the stick root from a catalog folder path
        return cut > 0 ? path.substring(0, cut) : path;
    }

    LibraryConsistencyController {
        id: healthController
    }
    // Handed to each check's page so it shows this scan instead of running
    // its own. Named apart from the id: a property and an id of the same
    // name collide, and the binding would refer to itself.
    readonly property var consistencyController: healthController

    // Cue points a little off the beat of their own library's grid: the
    // measure Align Cue Points lists and fixes, run once the scan above has
    // read the catalogs (so it reads them from the cache, and the two do
    // not fight over the stick), and again when that page hands back.
    CueAlignmentController {
        id: cueAlignment
    }
    readonly property var cueAlignmentController: cueAlignment
    // A measure that failed keeps the last one's list, so its counts are
    // not shown: they could be of another tolerance, or of a stick that is
    // gone.
    readonly property bool cueAlignmentFailed: cueAlignment.errorMessage.length > 0
    readonly property int cueAlignmentFixable: root.cueAlignmentFailed ? 0 : cueAlignment.alignableSongCount
    readonly property int cueAlignmentFound: root.cueAlignmentFailed
                                             ? 0 : cueAlignment.alignableSongCount + cueAlignment.heldSongCount

    // Cue points Seabass moved that are still where it left them (#192):
    // read once the catalogs are (from the cache), and again when that
    // page hands back.
    CueOriginsController {
        id: cueOrigins
    }
    readonly property var cueOriginsController: cueOrigins
    readonly property bool cueOriginsFailed: cueOrigins.errorMessage.length > 0
    readonly property int cueOriginsFound: root.cueOriginsFailed ? 0 : cueOrigins.awayTrackCount

    // Broken analysis files (#363): reads every one of them, so it runs
    // only when its page is asked to. Held here, so that its list is still
    // there after a look at another page.
    AnalysisFilesController {
        id: analysisFiles
    }
    readonly property var analysisFilesController: analysisFiles
    // The broken ones the hub's own scan came across as it read the cues.
    Connections {
        target: healthController
        function onDamagedAnalysisChanged() {
            analysisFiles.noteMet(root.rekordboxPath, healthController.damagedAnalysisTracks);
        }
    }

    readonly property bool scanning: healthController.busy
    readonly property bool scanned: internal.hasScanned && !root.scanning

    QtObject {
        id: internal
        property bool hasScanned: false
        // Align Cue Points was opened from here: its cues may have moved.
        property bool cueAlignmentOpened: false
        // Cue Points Seabass Moved was opened from here.
        property bool cueOriginsOpened: false
    }

    function measureCueAlignment() {
        cueAlignment.scan(root.rekordboxPath, root.enginePath);
    }

    StackView.onActivated: {
        // Both pages move cue points: each one's list is read again after
        // either.
        const cuesMayHaveMoved = internal.cueAlignmentOpened || internal.cueOriginsOpened;
        internal.cueAlignmentOpened = false;
        internal.cueOriginsOpened = false;
        // One that failed is tried again, whichever page was open: a save
        // there may have held the library. Not during the checks, which
        // end with both.
        const failed = root.scanned && (root.cueAlignmentFailed || root.cueOriginsFailed);
        if (cuesMayHaveMoved || failed) {
            root.measureCueAlignment();
            cueOrigins.scan(root.rekordboxPath, root.enginePath);
        }
    }

    // The window's line about a stick changed elsewhere (OldRowsLine, #628).
    function readAgain() {
        // Not run again by itself, as it takes long.
        analysisFiles.stickChanged();
        root.runChecks();
    }

    Component.onCompleted: root.runChecks()

    // A check's page that comes back here once its save landed whole
    // (Cover Art) says so here, where the user now is: that page is gone.
    // On the window's card (#546), as every page says it.
    function sayDone(text, options) {
        WindowToast.say(root, text, options);
    }

    function runChecks() {
        internal.hasScanned = false;
        healthController.scan(root.rekordboxPath, root.enginePath);
    }

    Connections {
        target: healthController
        function onBusyChanged() {
            if (!healthController.busy) {
                internal.hasScanned = true;
                root.measureCueAlignment();
                cueOrigins.scan(root.rekordboxPath, root.enginePath);
            }
        }
        // Another Seabass instance has this stick locked, so the repair was
        // not started: the same lock dialog as every other direct write,
        // and "Remove Lock" re-runs the refused repair.
        function onLockRefused(holder, libraryId) {
            lockedDialog.openFor(libraryId, holder);
        }
        // Both outcomes get said, in the same place, in so many words.
        // Someone who just watched a stick disappear and come back is in
        // no state to work out from a green line whether it worked.
        function onFilesystemRepairFinished(repaired, declined, message) {
            if (declined) {
                repairOutcomeDialog.severity = SeabassDialog.Info;
                repairOutcomeDialog.title = "Nothing Was Checked";
                repairOutcomeDialog.headline = "The permission prompt was declined, so the stick was left exactly "
                    + "as it was.";
                repairOutcomeDialog.detailText = "Press Check and Repair again when you are ready. The system "
                    + "asks for your password because the check works on the whole drive.";
            } else if (repaired) {
                repairOutcomeDialog.severity = SeabassDialog.Success;
                repairOutcomeDialog.title = "The Stick Was Repaired";
                repairOutcomeDialog.headline = "The filesystem was checked and repaired, and the stick takes "
                    + "writes again.";
                repairOutcomeDialog.detailText = "The checks on this page have been run again on the repaired "
                    + "stick, so what they say now is what is really there. A check can find files it could not "
                    + "put back where they belong, so a look through your playlists before the next gig is worth it.";
            } else {
                repairOutcomeDialog.severity = SeabassDialog.Error;
                repairOutcomeDialog.title = "The Stick Was Not Repaired";
                repairOutcomeDialog.headline = message.length > 0 ? message
                    : "The check could not repair this stick's filesystem.";
                repairOutcomeDialog.detailText = "The stick still refuses writes, so nothing on this page can be "
                    + "fixed while it is like this. Back it up now, while it can still be read. A stick whose "
                    + "filesystem cannot be repaired is often worn out: don't take it to a gig, and copy your "
                    + "music to a new stick.";
            }
            repairOutcomeDialog.open();
        }
    }

    // Pressed Check and Repair: the copy is offered first, every time.
    // A check on a damaged filesystem is the last moment at which what is
    // still readable can be saved -- it moves files it cannot place into
    // lost+found and drops what it cannot make sense of.
    MessageDialog {
        id: repairAdviceDialog
        objectName: "repairAdviceDialog"
        severity: SeabassDialog.Warning
        title: "Back Up This Stick First?"
        headline: "The check repairs the filesystem in place: it moves files it cannot put back where they belong, "
            + "and drops what it cannot make sense of at all. Whatever is still readable is readable now."
        detailText: "A backup still works on a read-only stick, because it only reads, and Seabass marks one taken now "
            + "as an emergency copy, so a later restore says plainly what it holds. It takes as long as the stick "
            + "is big; the check will still be here afterwards."
        alternateText: "Back Up First"
        acceptText: "Check and Repair"
        rejectText: "Cancel"
        onAlternateRequested: root.backupRequested(root.stickRoot)
        onAccepted: healthController.repairStickFilesystem()
    }

    MessageDialog {
        id: repairOutcomeDialog
        objectName: "repairOutcomeDialog"
        showReject: false
        acceptText: "OK"
    }

    // Another instance is editing this stick, so the repair was refused
    // (#250); "Remove Lock" re-runs the refused repair.
    LockedLibraryDialog {
        id: lockedDialog
        objectName: "lockedDialog"
        onRemoveLockRequested: {
            EditSessionRegistry.removeLock(lockedDialog.libraryId);
            healthController.retryLockedAction();
        }
    }

    // --- what each check found, as a sentence -------------------------
    //
    // Written per check rather than from a shared template: "27 rows" and
    // "27 cues" need different sentences, and a template that fits both
    // fits neither well.

    readonly property int brokenCount: healthController.issues.count
    readonly property int repairableCount: healthController.repairableCount
    readonly property int chooseCount: healthController.chooseCount
    readonly property int junkCueCount: healthController.junkCues.count
    readonly property int artworkUnreadableCount: healthController.artworkUnreadableCount
    readonly property int artworkRepairableCount: healthController.artworkRepairableCount
    readonly property int artworkUncheckedCount: healthController.artworkUncheckedCount
    // Covers a player shows that rekordbox's list has nothing to compare
    // with, and links nobody can tell the cover of (#641).
    readonly property int artworkNotComparedCount: healthController.artworkNotComparedCount ?? 0
    readonly property int artworkCoverUnknownCount: healthController.artworkCoverUnknownCount ?? 0

    // Track files the scan could not look at, and rows whose path it could
    // not read: neither there nor missing.
    readonly property var uncheckedFiles: healthController.uncheckedFiles
    readonly property var unreadEntries: healthController.unreadEntries
    // Files a Mac cannot tell from another, or cannot open (#477).
    readonly property var namesInDoubt: healthController.namesInDoubt ?? []
    // Files that may be there, under a name with an accented letter written
    // another way than in the library (#501).
    readonly property var otherAccentForm: healthController.otherAccentForm
    readonly property string uncheckedText: {
        const parts = [];
        const count = root.uncheckedFiles.length;
        if (count > 0) {
            parts.push((count === 1
                    ? "One file could not be checked, so whether it is there is unknown: " + root.uncheckedFiles[0]
                      + ". Its tracks are left as they are."
                    : count + " files could not be checked, so whether they are there is unknown; the first is "
                      + root.uncheckedFiles[0] + ". Their tracks are left as they are.")
                + " Check the stick, then scan again.");
        }
        if (root.namesInDoubt.length > 0) {
            parts.push(root.namesInDoubtSentence(root.namesInDoubt));
        }
        const unread = root.unreadEntries.length;
        if (unread > 0) {
            parts.push(unread === 1
                ? root.unreadEntries[0] + ", then scan again. Until then it is left as it is."
                : unread + " tracks have a path that could not be read; they are left as they are. The first: "
                  + root.unreadEntries[0] + ", then scan again.");
        }
        return parts.join(" ");
    }

    function namesInDoubtSentence(names) {
        return (names.length === 1 ? "One file is left as it is, with its tracks. "
                                   : names.length + " files are left as they are, with their tracks. The first: ")
            + names[0] + ".";
    }

    // A function of the counts, so a test can read the wording (#501).
    // `settled` of them are only in DeviceLibrary, where nothing can be done.
    function otherAccentSentence(count, offered, settled) {
        if (settled === count) {
            return (count === 1 ? "DeviceLibrary spells an accented letter in the name of one track's file"
                                : "DeviceLibrary spells an accented letter in the names of " + count + " tracks' files")
                + " differently than the stick does, and can't store it otherwise. Only a player that reads nothing else may not find "
                + (count === 1 ? "it." : "them.");
        }
        return (count === 1 ? "The library spells an accented letter in the name of one track's file"
                            : "The library spells an accented letter in the names of " + count + " tracks' files")
            + " differently than the stick does, so a player may not find " + (count === 1 ? "it. " : "them. ")
            + (offered === 0 ? (count === 1 ? "Seabass can't put this one right. Review names says what helps."
                                             : "Seabass can't put these right. Review names says what helps.")
               : offered === count ? (count === 1 ? "Seabass can put it right." : "Seabass can put them right.")
                                   : "Seabass can put " + offered + " of them right.");
    }

    // A function of the counts, so a test can read the wording (#449).
    function brokenSentence(broken, repairable, choose) {
        let text = broken === 1
            ? "One track points at a file that is no longer on the stick."
            : broken + " tracks point at a file that is no longer on the stick.";
        if (repairable > 0) {
            text += " " + (repairable === broken ? "All of them" : repairable + " of them")
                 + " have a healthy copy elsewhere in the same catalog and can be repaired automatically.";
        }
        // More than one copy could replace the file: not without a copy (#449).
        if (choose > 0) {
            text += " " + (choose === 1 ? "1 needs" : choose + " need")
                 + " a copy chosen, because more than one could replace the missing file.";
        }
        const rest = broken - repairable - choose;
        if (rest > 0) {
            if (rest === broken) {
                text += " None of them can be repaired automatically, so each needs a decision.";
            } else {
                text += rest === 1 ? " 1 other needs a decision." : " " + rest + " others need a decision.";
            }
        }
        return text;
    }

    readonly property string brokenSummary: {
        if (root.scanning) {
            return "Checking every row in every catalog against the files on the stick"
                + (healthController.scanningFormat.length > 0
                    ? " (" + healthController.scanningFormat + ")..." : "...");
        }
        if (!root.scanned) {
            return "Not checked yet.";
        }
        if (root.brokenCount === 0) {
            return root.uncheckedText.length > 0
                ? root.uncheckedText
                : "Every track in every catalog on this stick points at a file that is really there.";
        }
        let text = root.brokenSentence(root.brokenCount, root.repairableCount, root.chooseCount);
        if (root.uncheckedText.length > 0) {
            text += " " + root.uncheckedText;
        }
        return text;
    }

    // The stick before its library: a read-only filesystem makes every
    // other finding on this page unfixable, so it is said first and in
    // its own words.
    // Every other card's action writes to the stick, so a read-only one
    // disables them all rather than letting a press fail a thousand times
    // over. The offer stays on screen, greyed, with the reason on hover.
    // Read by Main while this page is in front: the repair below takes
    // the stick away and brings it back on purpose (unmount, check,
    // mount), so the window must not announce it as removed.
    readonly property bool stickAwayExpected: healthController.repairingFilesystem

    readonly property string blockedByReadOnly: healthController.stickReadOnly
        ? "This stick cannot be written to. See the card above."
        : ""

    readonly property string filesystemSummary: {
        if (healthController.repairingFilesystem) {
            return "Checking and repairing this stick's filesystem. Its own permission prompt may ask first.";
        }
        if (healthController.stickTrouble === "worn") {
            return "This stick is probably worn out. Don't take it to a gig: back it up now, while it can still be "
                + "read, and copy your music to a new stick."
                + (healthController.stickReadOnly
                    ? " If the stick has a lock switch, look at that first. You can also have its filesystem checked."
                    : "");
        }
        if (healthController.stickTrouble === "switch") {
            return "This card is write-protected. Slide the lock switch on the card or its adapter, then put it in "
                + "again. If it stays write-protected with the switch open, the card is probably worn out: back it up "
                + "and use a new one.";
        }
        if (healthController.stickReadOnly) {
            return "This stick cannot be written to. Its filesystem may be damaged, which is what pulling a stick "
                + "out mid-write leaves behind: the system refuses to write to it until it has been checked. Back "
                + "it up before the check runs: reading still works, and a copy made now is the last one taken "
                + "before anything moves. If the check cannot repair it, or it keeps coming back, the stick is "
                + "probably worn out.";
        }
        if (healthController.filesystemMessage.length > 0) {
            return healthController.filesystemMessage;
        }
        return "This stick takes writes normally.";
    }

    // Cover art is a property of the Engine library rather than of one
    // track's file, and it is the fault nobody finds by looking: the art
    // simply never appears on the player, with nothing to say why.
    readonly property string artworkSummary: {
        if (root.scanning) {
            return "Checking where each Engine track's cover art is stored...";
        }
        if (!root.scanned) {
            return "Not checked yet.";
        }
        if (healthController.artworkError.length > 0) {
            return healthController.artworkError;
        }
        if (healthController.artworkTracksWithArt === 0) {
            return "No Engine library on this stick, or no track carries cover art.";
        }
        const unchecked = root.artworkUncheckedCount > 0
            ? " " + root.plural(root.artworkUncheckedCount, "stored cover", "stored covers")
              + " could not be read to check them."
            : "";
        if (root.artworkUnreadableCount === 0) {
            const playerOnly = healthController.artworkPlayerOnlyCount;
            const toCopy = healthController.artworkPlayerOnlyToCopyCount ?? 0;
            if (playerOnly > 0) {
                return playerOnly + " of " + healthController.artworkTracksWithArt + " Engine tracks keep their cover "
                    + "as the path a Denon player wrote when it imported the rekordbox library. Every Denon player "
                    + "shows them; Engine DJ on a computer does not."
                    + (toCopy > 0
                        ? " Seabass can copy " + (toCopy === playerOnly ? "them" : toCopy + " of them")
                          + " into the library so they show everywhere."
                        : "")
                    + (root.artworkNotComparedCount > 0
                        ? " " + root.artworkNotComparedCount + (root.artworkNotComparedCount === 1 ? " of them does not match"
                                                                                               : " of them do not match")
                          + " rekordbox's own list, or could not be compared with it, so "
                          + "Seabass cannot tell whether each is the right cover."
                        : "")
                    + unchecked;
            }
            return root.artworkUncheckedCount === 0
                ? "Every Engine track's cover art is stored where a player can find it."
                : unchecked.trim();
        }
        let text = root.artworkUnreadableCount + " of " + healthController.artworkTracksWithArt
            + ((healthController.artworkOtherCoverCount ?? 0) > 0
                ? " Engine tracks have a cover no player can show, or another picture than rekordbox has."
                : " Engine tracks have cover art no player can show.")
            + (root.artworkCoverUnknownCount > 0
                ? " For " + root.artworkCoverUnknownCount + " of them Seabass cannot tell which cover belongs to the song, "
                  + "so it leaves them as they are."
                : "")
            + unchecked;
        if (root.artworkRepairableCount > 0) {
            text += " " + (root.artworkRepairableCount === root.artworkUnreadableCount ? "All of them"
                                                                                       : root.artworkRepairableCount + " of them")
                 + " can be rebuilt, from the rekordbox art on this stick, the tracks' own tags, or a backup on "
                 + "this computer.";
        } else if ((healthController.artworkBackupProblem ?? "").length > 0) {
            text += " No copy of them was found on this stick or in the tracks themselves.";
        } else {
            text += " No copy of them was found on this stick, in the tracks themselves, or in a backup, so "
                 + "re-importing in Engine DJ is what would rebuild them.";
        }
        if ((healthController.artworkBackupProblem ?? "").length > 0) {
            text += " " + healthController.artworkBackupProblem;
        }
        return text;
    }

    readonly property string importPromptSummary: {
        if (root.scanning) {
            return "Checking whether a player will offer to import the rekordbox library...";
        }
        if (!root.scanned) {
            return "Not checked yet.";
        }
        if (!healthController.playerWillOfferImport) {
            return "A player will leave this stick's Engine library alone: it already knows the rekordbox "
                + "library beside it.";
        }
        return "On the next insert, a Denon player will ask whether to update the Engine library from the "
            + "rekordbox one on this stick, and say that existing playlist and track metadata will be "
            + "overwritten. That is what it means: accepting replaces the Engine side, cues, playlists and "
            + "cover art included, with whatever the rekordbox library holds. Seabass can tell Engine the "
            + "library is already imported, and the question stops being asked.";
    }

    readonly property int sampleRateMissingCount: healthController.sampleRateMissingCount
    readonly property int sampleRateFixableCount: healthController.sampleRateFixableCount

    readonly property string sampleRateSummary: {
        if (root.scanning) {
            return "Checking whether every Engine track says what sample rate it is...";
        }
        if (!root.scanned) {
            return "Not checked yet.";
        }
        if (healthController.sampleRateError.length > 0) {
            return healthController.sampleRateError;
        }
        if (root.sampleRateMissingCount === 0) {
            return "Every Engine track says what sample rate it is, so its cues sit where they were put.";
        }
        let text = root.plural(root.sampleRateMissingCount, "Engine track", "Engine tracks")
            + (root.sampleRateMissingCount === 1
                ? " does not say what sample rate it is. Engine "
                : " do not say what sample rate they are. Engine ")
            + "stores cue positions as a count of samples, so a player and Seabass both have to guess the rate to "
            + "turn those into times, and a guess of 44.1 kHz on a 48 kHz track puts a cue five minutes in "
            + "almost half a minute out of place.";
        if (root.sampleRateFixableCount > 0) {
            text += " " + (root.sampleRateFixableCount === root.sampleRateMissingCount ? "Every one of their files"
                                                                                       : root.sampleRateFixableCount
                                                                                         + " of their files")
                 + " says what the rate really is, and Seabass can write it into the library.";
        } else {
            text += " None of their files could be read to find out, so there is nothing to copy in.";
        }
        return text;
    }

    // #61. Playlists that differ between the libraries, and Engine
    // entries naming no track: see PlaylistSyncPage. Only once the last
    // leg has every catalog.
    readonly property bool playlistsShown: healthController.playlistsChecked
        || healthController.playlistsError.length > 0
    readonly property int noPlaylistTrackCount: healthController.noPlaylistTrackCount
    readonly property string noPlaylistSummary: {
        if (root.noPlaylistTrackCount === 0) {
            return "Every track is in at least one playlist.";
        }
        const counted = root.noPlaylistTrackCount === 1 ? "One track is" : root.noPlaylistTrackCount + " tracks are";
        return healthController.stickHasPlaylists
            ? counted + " in no playlist in any library. You can delete the ones you do not need."
            : counted + " listed because this stick has no playlists at all.";
    }
    // #103. Rows whose file is gone, beside the files no catalog names:
    // see MovedFilesPage. Only once the last leg has every catalog.
    // Files an interrupted import left in the stick's Contents folder: a
    // copy that never became a track. Removing one is a save, with a
    // backup and Undo; importing the same track again takes a whole copy
    // in without copying it a second time.
    readonly property bool importLeftoversShown: healthController.importLeftoversChecked
        || healthController.importLeftoversError.length > 0
    readonly property int importLeftoverCount: healthController.importLeftoverCount
    readonly property int importLeftoverStagedCount: healthController.importLeftoverStagedCount
    readonly property string importLeftoversSummary: {
        if (healthController.importLeftoversError.length > 0) {
            return healthController.importLeftoversError;
        }
        const count = root.importLeftoverCount;
        if (count === 0) {
            return "No files left over from an interrupted import.";
        }
        const list = healthController.importLeftovers;
        const shown = [];
        for (let i = 0; i < list.length && i < 3; ++i) {
            shown.push("\u201c" + list[i].name + "\u201d");
        }
        const more = count > shown.length ? " and " + (count - shown.length) + " more" : "";
        const what = (count === 1 ? "One file" : count + " files") + " ("
            + shown.join(", ") + more + ") " + (count === 1 ? "was" : "were")
            + " copied by an import that did not finish, so no library lists "
            + (count === 1 ? "it" : "them") + " and the player does not see "
            + (count === 1 ? "it" : "them") + ".";
        if (root.importLeftoverStagedCount > 0) {
            return what + " Removal is staged: press Save to remove "
                + (count === 1 ? "it" : "them") + ", Undo puts "
                + (count === 1 ? "it" : "them") + " back.";
        }
        // A whole copy is taken in by a new import of the track; a part
        // of one never is.
        let whole = 0;
        for (let i = 0; i < list.length; ++i) {
            if (list[i].whole) {
                ++whole;
            }
        }
        const parts = count - whole;
        let advice = "";
        if (parts === 0) {
            advice = " To keep a track, import it again: Seabass takes the finished copy in without"
                + " copying it a second time. Otherwise remove " + (count === 1 ? "it" : "them") + ".";
        } else if (whole === 0) {
            advice = " " + (parts === 1 ? "It is" : "They are") + " only part of a track, which no import"
                + " uses, so removing " + (parts === 1 ? "it" : "them") + " loses nothing.";
        } else {
            advice = " " + (whole === 1 ? "One is a finished copy" : whole + " are finished copies")
                + ": to keep such a track, import it again, and Seabass takes the copy in without copying it"
                + " a second time. " + (parts === 1 ? "One is" : parts + " are")
                + " only part of a track, which no import uses. Remove what you do not keep.";
        }
        return what + advice + " Seabass keeps a backup on the stick so Undo can put "
            + (count === 1 ? "it" : "them") + " back; the space comes back once you prune the backups of"
            + " earlier saves under Free Up Space.";
    }
    readonly property bool movedFilesShown: healthController.movedFilesChecked
        || healthController.movedFilesError.length > 0
    readonly property int movedFileCount: healthController.movedFileCount
    readonly property int movedFileFoundCount: healthController.movedFileFoundCount
    readonly property string movedFilesSummary: {
        if (healthController.movedFilesError.length > 0) {
            return healthController.movedFilesError;
        }
        if (root.movedFileCount === 0) {
            if (root.uncheckedText.length > 0) {
                return "No moved file was found for the tracks that could be checked.";
            }
            return "Every track's file is where its library expects it.";
        }
        return (root.movedFileCount === 1 ? "One track points" : root.movedFileCount + " tracks point")
            + " at a file that is not there. Found on the stick: " + root.movedFileFoundCount + ".";
    }
    // #57. OneLibrary rows whose cue table holds cues their analysis
    // file does not: see CueTablePage. Only on a stick with OneLibrary,
    // once its leg has read it.
    readonly property bool cueTablesShown: healthController.cueTablesChecked
        || healthController.cueTablesError.length > 0
    readonly property int cueTableRowCount: healthController.cueTableRowCount
    // Rows not compared at all: their analysis file was not read, or the
    // table holds a cue kind Seabass does not know. Never "all agree".
    readonly property int cueTableLeftAloneCount: healthController.cueTableLeftAloneCount
    readonly property string cueTableSummary: {
        if (healthController.cueTablesError.length > 0) {
            return healthController.cueTablesError;
        }
        const leftAlone = root.cueTableLeftAloneCount === 0 ? ""
            : (root.cueTableLeftAloneCount === 1 ? "One track's cue table was" : root.cueTableLeftAloneCount
                                                                                 + " tracks' cue tables were")
              + " not compared: Seabass could not read the analysis file, or the table holds cues of a kind "
              + "Seabass does not know.";
        if (root.cueTableRowCount === 0) {
            return leftAlone.length > 0 ? leftAlone
                                        : "Every OneLibrary cue table agrees with the analysis file the players read.";
        }
        return (root.cueTableRowCount === 1 ? "One track's" : root.cueTableRowCount + " tracks'")
            + " OneLibrary cue table holds cues its analysis file does not, left there by an earlier Seabass "
            + "build. Seabass can remove them from the table; nothing else changes."
            + (leftAlone.length > 0 ? " " + leftAlone : "");
    }
    readonly property int playlistDifferenceCount: healthController.playlistDifferenceCount
    readonly property int danglingPlaylistEntryCount: healthController.danglingPlaylistEntryCount
    readonly property int unresolvedPlaylistEntryCount: healthController.unresolvedPlaylistEntryCount ?? 0
    readonly property string playlistSummary: {
        if (healthController.playlistsError.length > 0) {
            return healthController.playlistsError;
        }
        if (root.playlistDifferenceCount === 0 && root.danglingPlaylistEntryCount === 0
            && root.unresolvedPlaylistEntryCount === 0) {
            return "Every playlist holds the same tracks in every library on this stick.";
        }
        const parts = [];
        if (root.playlistDifferenceCount > 0) {
            parts.push((root.playlistDifferenceCount === 1 ? "One playlist does" : root.playlistDifferenceCount
                        + " playlists do")
                       + " not hold the same tracks in every library on this stick, so a Pioneer and a Denon "
                       + "player play different sets from it.");
        }
        if (root.danglingPlaylistEntryCount > 0) {
            parts.push(root.danglingPlaylistEntryCount + " Engine playlist "
                       + (root.danglingPlaylistEntryCount === 1 ? "entry points" : "entries point")
                       + " at a track the library no longer has.");
        }
        if (root.unresolvedPlaylistEntryCount > 0) {
            parts.push(root.unresolvedPlaylistEntryCount + " Engine playlist "
                       + (root.unresolvedPlaylistEntryCount === 1 ? "entry" : "entries")
                       + " the player cannot see.");
        }
        return parts.join(" ");
    }

    // #38. Deliberately has no action: see engine_analysis_state.hpp, and
    // the wording says so outright rather than leaving people waiting for
    // a button that is never coming.
    readonly property string analysisSummary: {
        if (root.scanning) {
            return "Counting the tracks an Engine player will have to analyse...";
        }
        if (!root.scanned) {
            return "Not checked yet.";
        }
        if (healthController.analysisError.length > 0) {
            return healthController.analysisError;
        }
        if (!healthController.analysisLibraryPresent) {
            return "No Engine library on this stick, so there is nothing for an Engine player to analyse.";
        }
        if (!healthController.analysisKnown) {
            return "This Engine library does not record whether its tracks have been analysed, so there is "
                 + "nothing to report. Engine 1.x libraries predate that.";
        }
        if (healthController.analysisNotAnalyzedCount === 0) {
            return "Every Engine track has been analysed, so each one loads instantly with its waveform already "
                 + "drawn.";
        }
        return healthController.analysisNotAnalyzedCount + " of " + healthController.analysisTracksChecked
             + " tracks have not been analysed for Engine players. The player analyses each one the first time "
             + "it is loaded, which takes a moment, happens once, and is written back to the stick, but that "
             + "moment is spent on the deck, and the waveform only appears when it finishes. Load them once "
             + "before the gig, or let Engine DJ analyse the library, and the first load at the gig is instant. "
             + "Seabass does not do this itself: the analysis is the player's own beatgrid, waveform and key "
             + "detection, and anything written here instead would be a worse guess that also stopped the "
             + "player ever doing it properly.";
    }

    readonly property string cueAlignmentSummary: {
        if (root.scanning || cueAlignment.busy) {
            return "Measuring cue points against the beat grids...";
        }
        if (root.cueAlignmentFailed) {
            return cueAlignment.errorMessage;
        }
        if (!cueAlignment.checked) {
            return "Not checked yet.";
        }
        if (cueAlignment.tracksMeasured === 0) {
            return "No track here has both cue points and a beat grid to measure them against.";
        }
        const within = cueAlignment.toleranceMs + " ms";
        if (root.cueAlignmentFound === 0) {
            return "Every cue point within " + within + " of a beat sits on it.";
        }
        const parts = [];
        const alignable = cueAlignment.alignableSongCount;
        if (alignable > 0) {
            parts.push((alignable === 1 ? "One track has" : alignable + " tracks have")
                       + " cue points up to " + within + " off the beat of their own library's grid: placed a "
                       + "little early or late, or left behind when the track got a better grid. Seabass can "
                       + "move them onto the beat.");
        }
        const held = cueAlignment.heldSongCount;
        if (held > 0) {
            parts.push((held === 1 ? "One track has" : held + " tracks have")
                       + " every cue point off by the same amount, which is more likely a shifted grid than "
                       + "misplaced cues, so " + (held === 1 ? "it is" : "they are") + " listed but not moved.");
        }
        return parts.join(" ");
    }

    readonly property string analysisFilesSummary: {
        if (analysisFiles.busy) {
            return "Reading the analysis files...";
        }
        if (analysisFiles.errorMessage.length > 0) {
            return analysisFiles.errorMessage;
        }
        const met = analysisFiles.met.length;
        if (met > 0 && (!analysisFiles.checked || analysisFiles.outdated)) {
            return (met === 1 ? "Seabass could not read the cue points of 1 track: its analysis file is broken."
                              : "Seabass could not read the cue points of " + met + " tracks: their analysis files are broken.")
                + " Repair them, or check the whole stick for more.";
        }
        if (!analysisFiles.checked) {
            return "Not checked. This reads every track's beat grid and waveform files, which can take a while on "
                + "a big stick, so it starts only when you ask for it.";
        }
        if (analysisFiles.outdated) {
            return "The stick was written to since the last check. Check again to see what is broken now.";
        }
        // With those met: a stopped check may not have come to them.
        const broken = analysisFiles.brokenCount + met;
        const found = broken === 0 ? "No broken analysis files found."
            : broken === 1 ? "One track has a broken analysis file." : broken + " tracks have broken analysis files.";
        return found + (analysisFiles.stopped
            ? " The check was stopped after " + analysisFiles.checkedCount + " of " + analysisFiles.trackCount + " tracks."
            : "") + (analysisFiles.unreadLibraries.length > 0
            ? " " + analysisFiles.unreadLibraries.join(" and ") + " could not be read, so its tracks were not checked." : "");
    }

    readonly property string cueOriginsSummary: {
        if (root.scanning || cueOrigins.busy) {
            return "Reading where the cue points were first...";
        }
        if (root.cueOriginsFailed) {
            return cueOrigins.errorMessage;
        }
        if (!cueOrigins.checked) {
            return "Not checked yet.";
        }
        const unreadable = cueOrigins.unreadableRecords > 0
            ? " " + (cueOrigins.unreadableRecords === 1 ? "One track's record" : cueOrigins.unreadableRecords
                     + " tracks' records") + " of where they were first could not be read."
            : "";
        if (root.cueOriginsFound === 0) {
            return "Every cue point Seabass moved is back where you put it, or you moved it on a player since."
                + unreadable;
        }
        return (root.cueOriginsFound === 1 ? "One track has" : root.cueOriginsFound + " tracks have")
            + " cue points that Seabass moved and that are still where it left them. Seabass noted where you "
            + "put each one first and can put it back." + unreadable;
    }

    readonly property string junkCueSummary: {
        if (root.scanning) {
            return "Looking for cues sitting at the very start of a track...";
        }
        if (!root.scanned) {
            return "Not checked yet.";
        }
        if (root.junkCueCount === 0) {
            return "No cues are sitting at the very start of a track.";
        }
        // Said in tracks, and true to both rules: a cue within the first
        // second, or hot cues crowded into the first two. The same cue is
        // a row in every library that holds it, so the row count alone
        // read as several times the problem there is.
        const tracks = Math.max(1, healthController.junkCues.trackCount());
        return (tracks === 1 ? "One track has" : tracks + " tracks have")
             + " cues in the first second, or hot cues crowded into the first two ("
             + root.junkCueCount + (root.junkCueCount === 1 ? " cue" : " cues")
             + " across the libraries that hold them). These are almost always accidental: a stray press"
             + " while the track was at the start, rather than something you placed on purpose.";
    }

    // The same header every other section page uses. This one had the
    // breadcrumb as the bare header, which is why it looked wrong in two
    // ways at once: no toolbar background or margin above the content,
    // and the crumbs spread across the full width, because a Page
    // stretches its header and a RowLayout with nothing to absorb the
    // slack hands it to the gaps between segments. The trailing filler
    // is what keeps them packed to the left.
    header: ToolBar {
        // Opaque background override: KDE's Breeze style bleeds the
        // window behind Seabass through an unstyled ToolBar.
        background: Rectangle { color: Theme.surface }
        // Every side zeroed so the header's inset is Theme.pageMargin
        // and nothing else. `padding` alone does not do it: styles set
        // horizontalPadding or leftPadding of their own on top of it.
        leftPadding: 0
        rightPadding: 0
        topPadding: 0
        bottomPadding: Theme.headerBottomPadding
        RowLayout {
            anchors.fill: parent
            anchors.margins: Theme.pageMargin
            spacing: Theme.rowSpacing
            BackBreadcrumb {
                stack: root.StackView.view
                stickLabel: root.stickLabel
                middleLabel: root.hubLabel
                title: "Library Health"
                // The filesystem repair unmounts, checks and remounts the
                // stick and cannot be stopped: the page stays until it has
                // said how it went (the controller would wait for it
                // anyway, with the window frozen).
                backEnabled: !healthController.repairingFilesystem
                backDisabledTooltip: "Wait for the filesystem check to finish before leaving this page"
                onHomeRequested: root.StackView.view.pop(null)
                onBackRequested: root.StackView.view.pop()
            }
            Item { Layout.fillWidth: true }
            SeabassBusyIndicator {
                running: root.scanning
                visible: root.scanning
                implicitWidth: Theme.iconSizeSmall
                implicitHeight: Theme.iconSizeSmall
            }
        }
    }

    PageScrollView {
        objectName: "healthScroll"
        anchors.fill: parent
        // Every other page that uses PageScrollView insets its content
        // by this much. This one did not, so its cards ran to the window
        // edge while the breadcrumb above them kept its own spacing, and
        // the page read as broken rather than as tight.
        anchors.margins: Theme.pageMargin

        ColumnLayout {
            objectName: "healthColumn"
            width: parent.width
            spacing: Theme.sectionSpacing

            // The page's intro, in the muted body text every other page
            // opens with, not a heading.
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                color: Theme.textMuted
                text: root.scanning
                    ? "Checking this library. This can take a minute on a full stick."
                    : "Everything Seabass can check about this library, and what it found."
            }

            // How far the check is, and in which step. The cards below
            // each only spin, and a whole-library check on a full USB stick
            // takes minutes: every step (a catalog, then each audit) says
            // its own total, so this counts instead of sweeping.
            ProgressReport {
                objectName: "healthScanProgress"
                Layout.fillWidth: true
                visible: root.scanning
                unitsDone: healthController.scanCurrent
                unitsTotal: healthController.scanTotal
                currentItem: healthController.scanPhase
            }

            HealthCheckCard {
                objectName: "stickFilesystemCard"
                title: "The stick itself"
                summary: root.filesystemSummary
                running: healthController.repairingFilesystem
                // A worn stick can take writes at the moment: then there is
                // nothing to check, and the backup is what is offered.
                readonly property bool onlyBackUp: !healthController.stickReadOnly
                    && healthController.stickTrouble === "worn"
                ok: !healthController.stickReadOnly && !onlyBackUp
                failed: healthController.stickReadOnly || onlyBackUp
                actionLabel: onlyBackUp ? "Back Up"
                    : healthController.stickReadOnly && healthController.stickTrouble !== "switch"
                    ? "Check and Repair" : ""
                actionEnabled: !healthController.repairingFilesystem && !root.scanning
                actionDisabledReason: root.scanning ? "Wait for the scan to finish" : ""
                onActionRequested: onlyBackUp ? root.backupRequested(root.stickRoot) : repairAdviceDialog.open()
            }

            HealthCheckCard {
                objectName: "brokenFilesCard"
                fixableCount: root.repairableCount
                foundCount: root.brokenCount
                actionEnabled: !healthController.stickReadOnly
                actionDisabledReason: root.blockedByReadOnly
                title: "Tracks and their files"
                summary: root.brokenSummary
                running: root.scanning
                ok: root.brokenCount === 0 && root.uncheckedText.length === 0
                actionLabel: root.brokenCount > 0 ? "Review these tracks" : ""
                onActionRequested: root.detailRequested("broken")
            }

            HealthCheckCard {
                objectName: "junkCuesCard"
                // Every stray cue can be taken out; the count is there to
                // say so, not to qualify it.
                fixableCount: root.junkCueCount
                foundCount: root.junkCueCount
                actionEnabled: !healthController.stickReadOnly
                actionDisabledReason: root.blockedByReadOnly
                title: "Cues at 0:00"
                summary: root.junkCueSummary
                running: root.scanning
                ok: root.junkCueCount === 0
                actionLabel: root.junkCueCount > 0 ? "Review these cues" : ""
                onActionRequested: root.detailRequested("junkcues")
            }

            HealthCheckCard {
                objectName: "cueAlignmentCard"
                fixableCount: root.cueAlignmentFixable
                foundCount: root.cueAlignmentFound
                actionEnabled: !healthController.stickReadOnly
                actionDisabledReason: root.blockedByReadOnly
                title: "Cue points off the beat"
                summary: root.cueAlignmentSummary
                running: root.scanning || cueAlignment.busy
                ok: root.cueAlignmentFound === 0 && !root.cueAlignmentFailed
                failed: root.cueAlignmentFailed
                actionLabel: root.cueAlignmentFound > 0 ? "Review cue points" : ""
                onActionRequested: {
                    internal.cueAlignmentOpened = true;
                    root.detailRequested("aligncues");
                }
            }

            HealthCheckCard {
                objectName: "cueOriginsCard"
                fixableCount: root.cueOriginsFound
                foundCount: root.cueOriginsFound
                actionEnabled: !healthController.stickReadOnly
                actionDisabledReason: root.blockedByReadOnly
                title: "Cue points Seabass moved"
                summary: root.cueOriginsSummary
                running: root.scanning || cueOrigins.busy
                ok: root.cueOriginsFound === 0 && !root.cueOriginsFailed
                failed: root.cueOriginsFailed
                actionLabel: root.cueOriginsFound > 0 ? "Review cue points" : ""
                onActionRequested: {
                    internal.cueOriginsOpened = true;
                    root.detailRequested("cueorigins");
                }
            }

            HealthCheckCard {
                objectName: "importPromptCard"
                fixableCount: healthController.playerWillOfferImport ? 1 : 0
                foundCount: healthController.playerWillOfferImport ? 1 : 0
                actionEnabled: !healthController.stickReadOnly
                actionDisabledReason: root.blockedByReadOnly
                title: "The player's import prompt"
                summary: root.importPromptSummary
                running: root.scanning
                ok: !healthController.playerWillOfferImport
                actionLabel: healthController.playerWillOfferImport ? "Review this" : ""
                onActionRequested: root.detailRequested("import")
            }

            HealthCheckCard {
                objectName: "sampleRateCard"
                fixableCount: root.sampleRateFixableCount
                foundCount: root.sampleRateMissingCount
                actionEnabled: !healthController.stickReadOnly
                actionDisabledReason: root.blockedByReadOnly
                title: "Sample rates"
                summary: root.sampleRateSummary
                running: root.scanning
                ok: root.sampleRateMissingCount === 0 && healthController.sampleRateError.length === 0
                failed: healthController.sampleRateError.length > 0
                actionLabel: root.sampleRateMissingCount > 0 ? "Review sample rates" : ""
                onActionRequested: root.detailRequested("samplerates")
            }

            HealthCheckCard {
                objectName: "analysisStateCard"
                // No actionLabel, ever: the card hides its whole action
                // row when that is empty, which is what a check that only
                // reports should look like.
                //
                // And no tally either, deliberately. The tally reads
                // "<fixable> / <found>", so giving this one a count would
                // draw "0 / 1214" in red -- "Seabass can fix none of
                // these" -- when the truth is that fixing them is the
                // player's job and doing it here would be worse. The
                // number belongs in the sentence, where it comes with
                // that explanation attached.
                title: "Track analysis"
                summary: root.analysisSummary
                running: root.scanning
                ok: healthController.analysisError.length === 0
                    && (!healthController.analysisKnown || healthController.analysisNotAnalyzedCount === 0)
                failed: healthController.analysisError.length > 0
            }

            HealthCheckCard {
                objectName: "analysisFilesCard"
                title: "Broken analysis files"
                summary: root.analysisFilesSummary
                visible: root.rekordboxPath.length > 0
                running: analysisFiles.busy
                notRun: analysisFiles.met.length === 0 && (!analysisFiles.checked || analysisFiles.outdated)
                ok: analysisFiles.met.length === 0 && analysisFiles.brokenCount === 0
                    && analysisFiles.unreadLibraries.length === 0
                failed: analysisFiles.errorMessage.length > 0
                actionWhileRunning: true
                actionLabel: analysisFiles.busy ? "Show check"
                    : analysisFiles.met.length > 0 || (!analysisFiles.outdated && analysisFiles.brokenCount > 0)
                        ? "Review broken files" : "Check analysis files"
                onActionRequested: root.detailRequested("analysisfiles")
            }

            HealthCheckCard {
                objectName: "analysisFolderCard"
                title: "Analysis in the wrong folder"
                visible: root.rekordboxPath.length > 0
                fixableCount: healthController.analysisFolderCount
                foundCount: healthController.analysisFolderCount
                actionEnabled: !healthController.stickReadOnly
                actionDisabledReason: root.blockedByReadOnly
                summary: healthController.analysisFolderError.length > 0 ? healthController.analysisFolderError
                    : root.scanning || !healthController.analysisFoldersChecked ? ""
                    : healthController.analysisFolderCount === 0 ? "Every song's analysis is where players look for it."
                    : root.plural(healthController.analysisFolderCount, "song has its", "songs have their")
                        + " analysis in another folder than the one players look in."
                running: root.scanning
                notRun: !root.scanning && !healthController.analysisFoldersChecked
                    && healthController.analysisFolderError.length === 0
                ok: healthController.analysisFoldersChecked && healthController.analysisFolderCount === 0
                    && healthController.analysisFolderError.length === 0
                failed: healthController.analysisFolderError.length > 0
                actionLabel: healthController.analysisFolderCount > 0 ? "Review folders" : ""
                onActionRequested: root.detailRequested("analysisfolder")
            }

            HealthCheckCard {
                objectName: "coverArtCard"
                fixableCount: root.artworkRepairableCount
                foundCount: root.artworkUnreadableCount
                actionEnabled: !healthController.stickReadOnly
                actionDisabledReason: root.blockedByReadOnly
                title: "Cover art"
                summary: root.artworkSummary
                running: root.scanning
                ok: root.artworkUnreadableCount === 0 && root.artworkUncheckedCount === 0
                    && root.artworkNotComparedCount === 0
                    && healthController.artworkError.length === 0
                failed: healthController.artworkError.length > 0
                // Player-resolved covers rekordbox agrees with are fine, and the
                // page still offers to make them self-contained.
                actionLabel: root.artworkUnreadableCount > 0 || root.artworkUncheckedCount > 0
                        || healthController.artworkPlayerOnlyCount > 0
                    ? "Review cover art" : ""
                onActionRequested: root.detailRequested("artwork")
            }

            HealthCheckCard {
                objectName: "playlistSyncCard"
                visible: root.playlistsShown
                fixableCount: root.playlistDifferenceCount + (root.danglingPlaylistEntryCount > 0 ? 1 : 0)
                    + (root.unresolvedPlaylistEntryCount > 0 ? 1 : 0)
                foundCount: root.playlistDifferenceCount + (root.danglingPlaylistEntryCount > 0 ? 1 : 0)
                    + (root.unresolvedPlaylistEntryCount > 0 ? 1 : 0)
                actionEnabled: !healthController.stickReadOnly
                actionDisabledReason: root.blockedByReadOnly
                title: "Playlists"
                summary: root.playlistSummary
                running: root.scanning
                ok: root.playlistDifferenceCount === 0 && root.danglingPlaylistEntryCount === 0
                    && root.unresolvedPlaylistEntryCount === 0 && healthController.playlistsError.length === 0
                failed: healthController.playlistsError.length > 0
                actionLabel: root.playlistDifferenceCount > 0 || root.danglingPlaylistEntryCount > 0
                    || root.unresolvedPlaylistEntryCount > 0 ? "Review playlists" : ""
                onActionRequested: root.detailRequested("playlists")
            }

            HealthCheckCard {
                objectName: "noPlaylistCard"
                visible: root.playlistsShown
                fixableCount: healthController.stickHasPlaylists ? root.noPlaylistTrackCount : 0
                foundCount: root.noPlaylistTrackCount
                actionEnabled: !healthController.stickReadOnly
                actionDisabledReason: root.blockedByReadOnly
                title: "Tracks not in any playlist"
                summary: root.noPlaylistSummary
                running: root.scanning
                ok: root.noPlaylistTrackCount === 0
                actionLabel: root.noPlaylistTrackCount > 0 ? "Review tracks" : ""
                onActionRequested: root.detailRequested("noplaylist")
            }

            HealthCheckCard {
                objectName: "movedFilesCard"
                visible: root.movedFilesShown
                fixableCount: root.movedFileFoundCount
                foundCount: root.movedFileCount
                actionEnabled: !healthController.stickReadOnly
                actionDisabledReason: root.blockedByReadOnly
                title: "Moved files"
                summary: root.movedFilesSummary
                running: root.scanning
                ok: root.movedFileCount === 0 && healthController.movedFilesError.length === 0
                failed: healthController.movedFilesError.length > 0
                actionLabel: root.movedFileCount > 0 ? "Review moved files" : ""
                onActionRequested: root.detailRequested("movedfiles")
            }

            HealthCheckCard {
                objectName: "accentNamesCard"
                visible: root.otherAccentForm.length > 0
                fixableCount: healthController.accentNameOfferedCount
                foundCount: root.otherAccentForm.length - healthController.accentNameOnlyDeviceLibraryCount
                actionEnabled: !healthController.stickReadOnly
                actionDisabledReason: root.blockedByReadOnly
                title: "Names with an accented letter written another way"
                summary: healthController.accentNamesError.length > 0 ? healthController.accentNamesError
                    : root.scanning ? "" : root.otherAccentSentence(root.otherAccentForm.length, healthController.accentNameOfferedCount,
                                                                healthController.accentNameOnlyDeviceLibraryCount)
                running: root.scanning
                ok: root.otherAccentForm.length === healthController.accentNameOnlyDeviceLibraryCount
                    && healthController.accentNamesError.length === 0
                failed: healthController.accentNamesError.length > 0
                actionLabel: healthController.accentNames.length > 0 ? "Review names" : ""
                onActionRequested: root.detailRequested("accentnames")
            }

            HealthCheckCard {
                objectName: "importLeftoversCard"
                visible: root.importLeftoversShown
                fixableCount: root.importLeftoverCount
                foundCount: root.importLeftoverCount
                actionEnabled: !healthController.stickReadOnly
                actionDisabledReason: root.blockedByReadOnly
                title: "Files left by an interrupted import"
                summary: root.importLeftoversSummary
                running: root.scanning
                ok: root.importLeftoverCount === 0 && healthController.importLeftoversError.length === 0
                failed: healthController.importLeftoversError.length > 0
                actionLabel: root.importLeftoverCount === 0 ? ""
                    : root.importLeftoverStagedCount > 0 ? "Keep these files" : "Remove these files"
                onActionRequested: root.importLeftoverStagedCount > 0
                    ? healthController.unstageImportLeftovers()
                    : healthController.removeImportLeftovers()
            }

            HealthCheckCard {
                objectName: "cueTableCard"
                visible: root.cueTablesShown
                fixableCount: root.cueTableRowCount
                foundCount: root.cueTableRowCount
                actionEnabled: !healthController.stickReadOnly
                actionDisabledReason: root.blockedByReadOnly
                title: "OneLibrary cue tables"
                summary: root.cueTableSummary
                running: root.scanning
                ok: root.cueTableRowCount === 0 && root.cueTableLeftAloneCount === 0
                    && healthController.cueTablesError.length === 0
                failed: healthController.cueTablesError.length > 0
                actionLabel: root.cueTableRowCount > 0 || root.cueTableLeftAloneCount > 0 ? "Review cue tables" : ""
                onActionRequested: root.detailRequested("cuetables")
            }

            // Inset to the card TEXT, not to the card edge. These three
            // sit under a column of cards, and the eye follows the text:
            // at the page margin they read as stepping twenty pixels left
            // of the sentence directly above them. Theme.cardTextInset is
            // the same value HealthCheckCard insets its content by, so
            // the two cannot drift apart.
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                Layout.topMargin: 8
                Layout.leftMargin: Theme.cardTextInset
                visible: root.scanned
                text: "Checked " + root.stickLabel + " just now."
                color: Theme.textMuted
                font.pointSize: Theme.fontSmall
            }

            Button {
                objectName: "recheckButton"
                Layout.alignment: Qt.AlignLeft
                // The control's own padding IS the inset, rather than a
                // margin outside it. A margin cannot do this job: the
                // style pads by 24 and the inset is 20, so landing the
                // label on the line would need a margin of -4, and the
                // label is what has to be on the line -- the button's
                // box is invisible on a flat style.
                leftPadding: Theme.cardTextInset
                visible: root.scanned
                text: "Check again"
                onClicked: root.runChecks()
            }

            Label {
                textFormat: Text.PlainText
                objectName: "errorLabel"
                Layout.fillWidth: true
                Layout.leftMargin: Theme.cardTextInset
                visible: healthController.errorMessage.length > 0
                text: healthController.errorMessage
                color: Theme.danger
                wrapMode: Text.WordWrap
            }
        }
    }
}
