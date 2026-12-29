// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui
import "Breadcrumb.js" as Breadcrumb


// The Cover Art page, both ways round: nothing to report on one library,
// and the right words on one where every track's art points at the
// computer that ran Engine's import.
//
// The controller is reached through the page's own consistencyController
// property, not findChild(): the page's instance carries an id and no
// objectName, so a findChild("consistencyController") returns null, and
// the assertions that used to sit behind `if (controller !== null)` were
// all skipped, every run, silently.
TestCase {
    id: testCase
    name: "CoverArtPage"
    width: 1000
    height: 700
    visible: true
    when: windowShown

    // tests/qml/ -> tests/fixtures/anonymized_library/engine, which is a
    // real Engine library: 1562 tracks whose AlbumArt.hash is an
    // "image://fileart//media/WHALESHARK2/..." path from the machine that
    // imported it, and no rekordbox art beside it here. A local path, not
    // a URL (see tst_SettingsPage.qml for why the naive strip is wrong).
    readonly property string fixtureEngineRoot: {
        var url = Qt.resolvedUrl("../fixtures/anonymized_library/engine").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    Component {
        id: pageComponent
        CoverArtPage {
            width: 980
            height: 660
            stickLabel: "TESTSTICK"
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER"
            enginePath: "/nonexistent/TESTSTICK/Engine Library"
        }
    }

    // A copy, never the fixture itself: pointing a page at a library opens
    // an edit session on the stick it sits on, which writes Seabass/backups
    // and a .write.lock beside it -- into the source tree, if that is where
    // the library is.
    property string mixedFaultLibrary: ""

    Component {
        id: fixturePageComponent
        CoverArtPage {
            width: 980
            height: 660
            stickLabel: "FIXTURE"
            rekordboxPath: ""
            enginePath: testCase.mixedFaultLibrary
        }
    }

    // A library whose only cover-art fault is deleted image files: the
    // rows are proper hashes, the Artwork folder is empty. Built here,
    // because the committed fixture carries both faults at once and cannot
    // show what the page says about this one on its own.
    property string missingImagesLibrary: ""

    Component {
        id: missingImagesPageComponent
        CoverArtPage {
            width: 980
            height: 660
            stickLabel: "MISSING"
            rekordboxPath: ""
            enginePath: testCase.missingImagesLibrary
        }
    }

    // A library whose every cover sits in a row the audit cannot read to
    // check: nothing is a fault, and nothing may be called healthy either.
    property string uncheckedLibrary: ""

    Component {
        id: uncheckedPageComponent
        CoverArtPage {
            width: 980
            height: 660
            stickLabel: "UNCHECKED"
            rekordboxPath: ""
            enginePath: testCase.uncheckedLibrary
        }
    }

    Component {
        id: hubControllerComponent
        LibraryConsistencyController {}
    }

    // Only what the scan overlay reads.
    Component {
        id: scanningControllerComponent
        QtObject {
            property bool busy: true
            property bool writing: false
            property bool scanCancellable: true
            property int scanCurrent: 0
            property int scanTotal: 0
            property string scanningFormat: "engine"
            property string scanPhase: ""
            property string errorMessage: ""
            property string statusMessage: ""
            signal scanCancelled()
            function scan(a, b) {}
            function cancelScan() {}
        }
    }

    // The overlay counts the step it is in and names it: the cover-art
    // audit reads its images and then its tracks, each with its own total.
    function test_theOverlayCountsAndNamesEachStep() {
        const fake = createTemporaryObject(scanningControllerComponent, testCase);
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: fake});
        const report = findChild(page, "progressReport");
        verify(report !== null && report.visible, "scanning, behind the overlay");
        for (const step of [{phase: "Reading cover images", total: 40}, {phase: "Checking cover art", total: 1564}]) {
            fake.scanPhase = step.phase;
            fake.scanTotal = step.total;
            fake.scanCurrent = 7;
            verify(!report.indeterminate, step.phase + ": a counted bar");
            compare(findChild(report, "unitsLabel").text, "7 / " + step.total);
            compare(findChild(report, "currentItemLabel").text, step.phase);
        }
    }

    // The hub's controller can go before this page does (a stick pulled and
    // its changes discarded); nothing here may read it afterwards.
    function test_aSharedControllerThatGoesAwayIsNotReadAfterwards() {
        failOnWarning(/Cannot read property/);
        failOnWarning(/Unable to assign/);
        var controller = hubControllerComponent.createObject(testCase);
        var page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        verify(page.consistencyController === controller);
        controller.destroy();
        wait(50);
        verify(page.consistencyController !== null, "the page falls back to a controller of its own");
    }

    function test_theCoverArtNoticeDoesNotOfferAReimportForDeletedImages() {
        testCase.missingImagesLibrary = artworkFixture.libraryWithMissingImages(testCase.fixtureEngineRoot);
        verify(testCase.missingImagesLibrary.length > 0, "the fixture library must be built");
        var page = createTemporaryObject(missingImagesPageComponent, testCase);
        var controller = page.consistencyController;
        tryVerify(function() { return controller.busy === false; }, 60000, "the scan must finish");

        compare(controller.artworkError, "");
        verify(controller.artworkTracksWithArt > 0, "the copy's tracks ask for art");
        compare(controller.artworkMissingFileCount,
                controller.artworkTracksWithArt - controller.artworkBrokenRowCount,
                "every row that has a hash has lost its image file");
        compare(controller.artworkImportedCount, 0, "and none of them came from an import");
        compare(controller.artworkRepairableCount, 0);

        var explanation = findChild(page, "coverArtExplanation");
        verify(explanation.visible, "the page says what it found");
        verify(explanation.text.indexOf("Engine Library/Artwork") >= 0,
               "it says where the pictures should be: " + explanation.text);
        // The advice for an import these tracks never had. Offering it here
        // sent the user to re-import a rekordbox library that has nothing
        // to do with the fault.
        verify(explanation.text.indexOf("import rekordbox library") < 0,
               "and does not blame an import that never happened: " + explanation.text);
        verify(explanation.text.indexOf("None of their images are on this stick") < 0,
               "nor offer to copy in images that were never there: " + explanation.text);
    }

    // Both non-imported faults at once, which is where a shared closing
    // sentence attached itself to the wrong one: rows with no hash were
    // told Engine DJ would write their pictures again, which it cannot do
    // for a row with no hash to write them under.
    property string twoFaultLibrary: ""

    Component {
        id: twoFaultPageComponent
        CoverArtPage {
            width: 980
            height: 660
            stickLabel: "TWOFAULT"
            rekordboxPath: ""
            enginePath: testCase.twoFaultLibrary
        }
    }

    function test_eachCoverArtFaultCarriesItsOwnAdvice() {
        testCase.twoFaultLibrary =
            artworkFixture.libraryWithMissingImagesAndEmptyRows(testCase.fixtureEngineRoot, 3);
        verify(testCase.twoFaultLibrary.length > 0, "the fixture library must be built");
        var page = createTemporaryObject(twoFaultPageComponent, testCase);
        var controller = page.consistencyController;
        tryVerify(function() { return controller.busy === false; }, 60000, "the scan must finish");

        compare(controller.artworkImportedCount, 0);
        compare(controller.artworkRepairableCount, 0);
        verify(controller.artworkMissingFileCount > 0, "some rows have hashes whose file is gone");
        verify(controller.artworkBrokenRowCount > 0, "and some have no hash at all");

        var explanation = findChild(page, "coverArtExplanation");
        var text = explanation.text;
        verify(text.indexOf("Engine Library/Artwork") >= 0, "the missing-image fault is named: " + text);
        // Not "there is no image to look for" any more: a row without a
        // hash has no name to look one up BY, which is a different claim
        // -- the track still names its file, and the file or a backup can
        // still have the cover.
        verify(text.indexOf("no name to look the image up by") >= 0, "the hash-less fault is named: " + text);
        // The advice belongs to the fault it can help. Said last, after the
        // hash-less sentence, it described rows it cannot help at all.
        var adviceAt = text.indexOf("Engine DJ writes those again");
        var brokenAt = text.indexOf("point at an art row with nothing in it");
        verify(adviceAt >= 0, "the missing-image fault keeps its advice: " + text);
        verify(adviceAt < brokenAt, "and the advice comes before the fault it does not apply to: " + text);
        verify(text.indexOf("import rekordbox library") < 0,
               "neither fault came from an import: " + text);
    }

    // Staging is the whole point of staging: the button that offers the
    // fix must put it in the save queue and touch nothing. It wrote
    // straight to the stick once, which made the Save press -- and the
    // user's decision behind it -- meaningless.
    property string repairableLibrary: ""

    Component {
        id: repairablePageComponent
        CoverArtPage {
            width: 980
            height: 660
            stickLabel: "REPAIRABLE"
            rekordboxPath: ""
            enginePath: testCase.repairableLibrary
        }
    }

    function test_theFixStagesAndWritesNothingUntilSave() {
        testCase.repairableLibrary = artworkFixture.libraryWithRepairableArt(testCase.fixtureEngineRoot);
        verify(testCase.repairableLibrary.length > 0, "the fixture library must be built");
        var page = createTemporaryObject(repairablePageComponent, testCase);
        var controller = page.consistencyController;
        tryVerify(function() { return controller.busy === false; }, 300000, "the scan must finish");
        verify(controller.artworkRepairableCount > 1000, "each song has its cover: " + controller.artworkRepairableCount);
        var before = controller.artworkReadableCount;

        var button = findChild(page, "fixCoverArtButton");
        verify(button !== null && button.visible, "the fix is offered");
        button.clicked();

        compare(controller.artworkRepairStaged, true, "it is staged");
        var note = findChild(page, "coverArtStagedNote");
        verify(note !== null && note.visible, "and the page says it is not saved yet");
        compare(button.text, "Unstage", "the same button takes it back");
        // Nothing reached the library: the counts come from the database,
        // and they have not moved.
        compare(controller.artworkReadableCount, before, "nothing was written");
        compare(controller.artworkRepairableCount > 0, true);

        button.clicked();
        compare(controller.artworkRepairStaged, false, "unstaging takes it back out");
    }

    // Covers a player shows only through the stick's own name: the page
    // says so in those words, and offers the copy that makes them
    // independent of it, so a library can be made label-proof before it
    // is cloned onto a stick called something else. Only of covers known to
    // be the song's: copied, a wrong one could never be found again (#641).
    property string playerStickLibrary: ""
    property string playerStickRekordbox: ""

    Component {
        id: playerStickPageComponent
        CoverArtPage {
            width: 980
            height: 660
            stickLabel: "WHALESHARK2"
            rekordboxPath: testCase.playerStickRekordbox
            enginePath: testCase.playerStickLibrary
        }
    }

    function test_coversThatDependOnTheStickNameSaySo() {
        testCase.playerStickRekordbox = "";
        testCase.playerStickLibrary = artworkFixture.libraryOnItsPlayerStick(testCase.fixtureEngineRoot);
        verify(testCase.playerStickLibrary.length > 0, "the fixture library must be built");
        const page = createTemporaryObject(playerStickPageComponent, testCase);
        const controller = page.consistencyController;
        tryVerify(function() { return controller.busy === false; }, 300000, "the scan must finish");
        const playerOnly = controller.artworkPlayerOnlyCount;
        verify(playerOnly > 1000, "the fixture's links name this stick: " + playerOnly);
        compare(controller.artworkPlayerOnlyLabel, "WHALESHARK2");

        const text = findChild(page, "coverArtExplanation").text;
        verify(text.indexOf(playerOnly + " covers are shown by a player only while this stick is called WHALESHARK2.")
               === 0, "the sentence leads: " + text);
        // No rekordbox library to compare them with here: that is said, and
        // nothing calls them right (#641).
        compare(controller.artworkNotComparedCount, playerOnly);
        verify(text.indexOf("cannot tell whether each is the right cover") >= 0, text);
        verify(text.indexOf("Nothing is broken") < 0, text);
        verify(text.indexOf(playerOnly + " of them stay as they are") >= 0, text);
        verify(text.indexOf("Seabass can copy") < 0, "and no copy is promised: " + text);
        const button = findChild(page, "embedCoverArtButton");
        verify(button !== null && !button.visible, "nothing here is known to be right, so no copy is offered");
        controller.embedPlayerOnlyArtwork();
        compare(controller.artworkRepairStaged, false, "and none is staged");
        compare(findChild(page, "coverArtEditHost").session?.dirty ?? false, false);
    }

    // #641: the same library, each MP3 with its cover inside. Those covers
    // are the songs' own, so they are offered.
    function test_theSongsOwnCoversAreOffered() {
        testCase.playerStickRekordbox = "";
        testCase.playerStickLibrary = artworkFixture.libraryOnItsPlayerStickWithTaggedSongs(testCase.fixtureEngineRoot);
        verify(testCase.playerStickLibrary.length > 0, "the fixture library must be built");
        const page = createTemporaryObject(playerStickPageComponent, testCase);
        const controller = page.consistencyController;
        tryVerify(() => controller.busy === false, 300000, "the scan must finish");
        const playerOnly = controller.artworkPlayerOnlyCount;
        compare(controller.artworkNotComparedCount, playerOnly);
        const text = findChild(page, "coverArtExplanation").text;
        verify(text.indexOf("Where a song has its cover inside it, Seabass copies that one.") >= 0, text);
        const button = findChild(page, "embedCoverArtButton");
        verify(button.visible, "the copy is offered");
        button.clicked();
        const staged = /^Staged copying the covers of (\d+) track/.exec(controller.statusMessage);
        verify(staged !== null, controller.statusMessage);
        verify(Number(staged[1]) > 0 && Number(staged[1]) <= playerOnly, staged[1] + " of " + playerOnly);
    }

    // #641: a rekordbox library beside it that has most of the songs. The
    // covers it says are right are copied; the rest are counted and stay.
    function test_onlyTheComparedCoversAreCopied() {
        testCase.playerStickLibrary =
            artworkFixture.libraryBesideRekordboxOnItsPlayerStick(testCase.fixtureEngineRoot);
        verify(testCase.playerStickLibrary.length > 0, "the fixture library must be built");
        testCase.playerStickRekordbox = testCase.playerStickLibrary.replace(/Engine Library$/, "PIONEER");
        const page = createTemporaryObject(playerStickPageComponent, testCase);
        const controller = page.consistencyController;
        tryVerify(() => controller.busy === false, 300000, "the scan must finish");
        const notCompared = controller.artworkNotComparedCount;
        const compared = controller.artworkPlayerOnlyCount - notCompared;
        verify(notCompared > 100, "songs rekordbox does not have: " + notCompared);
        verify(compared > 1000, "songs it has the same picture for: " + compared);
        const text = findChild(page, "coverArtExplanation").text;
        verify(text.indexOf("Seabass can copy " + compared + " of them into Engine Library/Artwork") >= 0, text);
        verify(text.indexOf(notCompared + " of them stay as they are") >= 0, text);
        const button = findChild(page, "embedCoverArtButton");
        verify(button.visible, "the copy is offered");
        button.clicked();
        verify(controller.statusMessage.indexOf("Staged copying the covers of " + compared + " track(s)") === 0,
               "only the compared ones: " + controller.statusMessage);
        // The next case has a stick of the same name, and so the same changes.
        EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(testCase.playerStickLibrary)).discard();
    }

    // A save needs to know what the page read of the library (#627), so the
    // repair is saved here too, each way the page is opened: by itself, and
    // from Library Health, whose list has done the reading.
    function stagedRepair(row) {
        const embed = row.button === "embedCoverArtButton";
        // Copied are only covers known to be the song's (#641): here the ones
        // inside the songs.
        const library = embed ? artworkFixture.libraryOnItsPlayerStickWithTaggedSongs(testCase.fixtureEngineRoot)
                              : artworkFixture.libraryWithRepairableArt(testCase.fixtureEngineRoot);
        verify(library.length > 0, "the fixture library must be built");
        const properties = {};
        if (row.fromTheList) {
            const list = createTemporaryObject(hubControllerComponent, testCase);
            list.scan("", library);
            tryVerify(() => !list.busy, 300000, "the list's scan must finish");
            properties.sharedController = list;
        }
        if (embed) {
            testCase.playerStickRekordbox = "";
            testCase.playerStickLibrary = library;
        } else {
            testCase.repairableLibrary = library;
        }
        const page = createTemporaryObject(embed ? playerStickPageComponent : repairablePageComponent, testCase, properties);
        const controller = page.consistencyController;
        tryVerify(() => !controller.busy, 300000, "the scan must finish");
        compare(controller.artworkError, "");
        const count = embed ? controller.artworkPlayerOnlyToCopyCount : controller.artworkRepairableCount;
        verify(count > 0, "there are covers to write");
        const button = findChild(page, row.button);
        verify(button !== null && button.visible, "the fix is offered");
        button.clicked();
        compare(controller.artworkRepairStaged, true, "it is staged");
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(library));
        verify(session !== null && session.pendingCount === count, "one change for each cover");
        return {library: library, controller: controller, session: session, count: count};
    }

    function saveAndWait(session) {
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 300000, "the save finishes");
        session.saveFinished.disconnect(done);
        return summary;
    }

    function test_theRepairIsSaved_data() {
        return [
            {tag: "the page by itself", button: "fixCoverArtButton", fromTheList: false},
            {tag: "from Library Health", button: "fixCoverArtButton", fromTheList: true},
            {tag: "covers copied into the library", button: "embedCoverArtButton", fromTheList: false}
        ];
    }

    function test_theRepairIsSaved(row) {
        const t = stagedRepair(row);
        const readable = t.controller.artworkReadableCount;
        const repairable = t.controller.artworkRepairableCount;
        const linksLeft = row.button === "embedCoverArtButton" ? t.controller.artworkPlayerOnlyCount - t.count : 0;
        const summary = saveAndWait(t.session);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.written, t.count, "every cover was written: " + JSON.stringify(summary));
        compare(t.session.pendingCount, 0);
        // The numbers come from the library, read again after the save.
        tryVerify(() => !t.controller.busy && t.controller.artworkTracksWithArt > 0, 300000, "the rescan finishes");
        compare(t.controller.artworkRepairableCount, 0, "nothing is left to repair");
        compare(t.controller.artworkPlayerOnlyCount, linksLeft, "and only covers nobody can compare depend on its name");
        compare(t.controller.artworkReadableCount, readable + repairable, "a player finds them now");
    }

    function test_theRepairIsNotSavedOverAnotherProgramsWork_data() {
        return [
            {tag: "the page by itself", button: "fixCoverArtButton", fromTheList: false},
            {tag: "from Library Health", button: "fixCoverArtButton", fromTheList: true}
        ];
    }

    function test_theRepairIsNotSavedOverAnotherProgramsWork(row) {
        const t = stagedRepair(row);
        const read = artworkFixture.contentsOf(t.library);
        verify(artworkFixture.setOnlyHotCue(t.library, 1, 1234.0), "a player sets a cue");
        const before = artworkFixture.contentsOf(t.library);
        verify(before.length > 0 && before !== read, "precondition: the library changed");
        const summary = saveAndWait(t.session);
        verify(summary.error.indexOf("the Engine DJ library has changed on the stick since Seabass read it") >= 0
               && summary.error.indexOf("Nothing was written") >= 0, "refused, and why: " + summary.error);
        verify(artworkFixture.contentsOf(t.library) === before, "nothing was written, no picture either");
        compare(t.session.pendingCount, t.count, "still staged");
        EditSessionRegistry.dropChangedStick();
        compare(t.controller.artworkRepairStaged, false, "dropped when asked to");
    }

    // #641: the stick has a picture with each link's number, and nothing
    // says it is the same song's. Counted, explained, and not offered.
    property string numberedLibrary: ""
    Component {
        id: numberedPageComponent
        CoverArtPage {
            width: 980
            height: 660
            stickLabel: "NUMBERED"
            rekordboxPath: ""
            enginePath: testCase.numberedLibrary
        }
    }

    function test_aPictureWithTheSameNumberIsNotOffered() {
        testCase.numberedLibrary = artworkFixture.libraryWithNumberedPicturesOnly(testCase.fixtureEngineRoot);
        verify(testCase.numberedLibrary.length > 0, "the fixture library must be built");
        const page = createTemporaryObject(numberedPageComponent, testCase);
        const controller = page.consistencyController;
        tryVerify(() => controller.busy === false, 300000, "the scan must finish");
        const unknown = controller.artworkCoverUnknownCount;
        verify(unknown > 1000, "the fixture's links are to another stick: " + unknown);
        compare(controller.artworkRepairableCount, 0);
        const text = findChild(page, "coverArtExplanation").text;
        verify(text.indexOf(unknown + " point at a picture on another stick or computer") >= 0, text);
        verify(text.indexOf("cannot tell which cover belongs to the song") >= 0, text);
        verify(text.indexOf("export the song to this stick again in rekordbox") >= 0, "and what to do: " + text);
        verify(!findChild(page, "fixCoverArtButton").visible, "nothing is offered");
    }

    function test_anotherPictureThanRekordboxsIsSaid() {
        const controller = createTemporaryObject(scannedControllerComponent, testCase, {
            artworkMissingFileCount: 0, artworkOtherCoverCount: 3, artworkRepairableCount: 3});
        const page = createTemporaryObject(pageComponent, testCase, {sharedController: controller});
        compare(findChild(page, "coverArtHeadline").text, "3 of 3 Engine tracks show another picture on a player than rekordbox has");
        const text = findChild(page, "coverArtExplanation").text;
        verify(text.indexOf("3 show another picture on a player than rekordbox has for the song") === 0, text);
        verify(findChild(page, "fixCoverArtButton").visible, "the fix is offered");
    }

    // "Press Save to write it to the stick" is only true while something is
    // waiting to be saved. It used to be set once and left there, so a page
    // whose work had already landed -- or been taken back -- went on telling
    // the user to press a button with nothing behind it.
    //
    // The third way it goes (the save lands) needs a real save, which only
    // the live suite does; tst_LiveEditMode asserts it there.
    function test_theStagedLineGoesWhenNothingIsStaged() {
        testCase.repairableLibrary = artworkFixture.libraryWithRepairableArt(testCase.fixtureEngineRoot);
        verify(testCase.repairableLibrary.length > 0, "the fixture library must be built");
        var page = createTemporaryObject(repairablePageComponent, testCase);
        var controller = page.consistencyController;
        tryVerify(function() { return controller.busy === false; }, 300000, "the scan must finish");
        compare(controller.statusMessage, "", "a scan that found things to fix says nothing about saving");

        var button = findChild(page, "fixCoverArtButton");
        button.clicked();
        verify(controller.statusMessage.indexOf("Press Save") >= 0,
               "staging says what Save would do: " + controller.statusMessage);

        button.clicked();
        compare(controller.artworkRepairStaged, false);
        compare(controller.statusMessage, "", "and taking it back takes the line with it");
    }

    Component {
        id: scannedControllerComponent
        QtObject {
            property bool busy: false
            property bool writing: false
            property bool stickReadOnly: false
            property string artworkError: ""
            property string artworkBackupProblem: ""
            property string artworkPlayerOnlyLabel: ""
            property int artworkTracksWithArt: 3
            property int artworkReadableCount: 0
            property int artworkUnreadableCount: 3
            property int artworkRepairableCount: 0
            property int artworkImportedCount: 0
            property int artworkCoverUnknownCount: 0
            property int artworkOtherCoverCount: 0
            property int artworkNotComparedCount: 0
            property int artworkPlayerOnlyToCopyCount: 0
            property int artworkMissingFileCount: 3
            property int artworkEmptyFileCount: 0
            property int artworkBrokenRowCount: 0
            property int artworkEmptyInDatabaseCount: 0
            property int artworkLeftAloneCount: 0
            property int artworkPlayerOnlyCount: 0
            property int artworkUncheckedCount: 0
            property bool artworkRepairStaged: false
        }
    }

    function test_theCoverArtNoticeStaysAwayWithNothingToReport() {
        var page = createTemporaryObject(pageComponent, testCase);
        verify(page !== null, "the page must instantiate");
        var controller = page.consistencyController;
        verify(controller !== null && controller !== undefined, "the page must have a controller");
        tryVerify(function() { return controller.busy === false; }, 60000, "the scan must finish");
        // The page is the report: with nothing to say it says so, and
        // offers no action.
        var headline = findChild(page, "coverArtHeadline");
        verify(headline !== null && headline.visible, "the page must say what it found");
        verify(headline.text.indexOf("No Engine library") >= 0 || headline.text.indexOf("can find it") >= 0,
               "it reports a library with nothing wrong: " + headline.text);
        var fix = findChild(page, "fixCoverArtButton");
        verify(fix === null || !fix.visible, "and offers no fix");
        compare(controller.artworkUnreadableCount, 0);
        compare(controller.artworkRepairableCount, 0);
        compare(controller.artworkRepairStaged, false);
        // A path that is not there is not a library that could not be read:
        // the audit never ran, so there is no fault to report either.
        compare(controller.artworkError, "");
    }

    function test_theCoverArtNoticeNamesTheFaultItFound() {
        testCase.mixedFaultLibrary = artworkFixture.libraryCopy(testCase.fixtureEngineRoot);
        verify(testCase.mixedFaultLibrary.length > 0, "the fixture copy must be made");
        var page = createTemporaryObject(fixturePageComponent, testCase);
        verify(page !== null, "the page must instantiate");
        var controller = page.consistencyController;
        tryVerify(function() { return controller.busy === false; }, 300000, "the fixture scan must finish");

        compare(controller.artworkError, "", "the fixture's database reads");
        verify(controller.artworkTracksWithArt > 0, "the fixture's tracks ask for art");
        compare(controller.artworkReadableCount, 0, "none of it is stored the way a player reads");
        compare(controller.artworkUnreadableCount, controller.artworkTracksWithArt);
        // The fixture carries both faults at once, which is exactly the
        // pair the notice used to describe with one sentence: most rows are
        // imported paths from the machine that ran the import, and the rest
        // are proper hash rows whose image file is not in the library. None
        // of their images are on this stick (no PIONEER/Artwork here), so
        // the repair has nothing to offer either way.
        verify(controller.artworkImportedCount > 0, "the fixture has imported paths");
        verify(controller.artworkMissingFileCount > 0, "and hash rows whose file is gone");
        compare(controller.artworkImportedCount + controller.artworkMissingFileCount
                + controller.artworkBrokenRowCount,
                controller.artworkUnreadableCount, "and nothing else");
        compare(controller.artworkRepairableCount, 0);

        var headline = findChild(page, "coverArtHeadline");
        verify(headline !== null && headline.visible, "a library in this state must say so");
        verify(headline.text.indexOf(String(controller.artworkUnreadableCount)) >= 0,
               "the headline counts them: " + headline.text);
        var explanation = findChild(page, "coverArtExplanation");
        verify(explanation.text.indexOf("import rekordbox library") >= 0,
               "and names the import that did it: " + explanation.text);
        verify(explanation.text.indexOf("Engine Library/Artwork") >= 0,
               "and the missing image files too, which are a different fault: " + explanation.text);
        verify(explanation.text.indexOf(String(controller.artworkImportedCount)) >= 0
               && explanation.text.indexOf(String(controller.artworkMissingFileCount)) >= 0,
               "with how many of each: " + explanation.text);
        var button = findChild(page, "fixCoverArtButton");
        verify(button === null || !button.visible, "nothing to copy in, so nothing to offer");
        var nothing = findChild(page, "coverArtNothingToDo");
        verify(nothing !== null && nothing.visible, "and the page says why there is no button");
    }

    function test_coversThatCouldNotBeCheckedAreNotCalledHealthy() {
        testCase.uncheckedLibrary = artworkFixture.libraryWithUncheckedCovers(testCase.fixtureEngineRoot);
        verify(testCase.uncheckedLibrary.length > 0, "the fixture copy must be made");
        const page = createTemporaryObject(uncheckedPageComponent, testCase);
        const controller = page.consistencyController;
        tryVerify(function() { return controller.busy === false; }, 300000, "the fixture scan must finish");
        compare(controller.artworkError, "");
        compare(controller.artworkUnreadableCount, 0, "nothing here is a fault");
        verify(controller.artworkUncheckedCount > 0, "and every cover could not be checked");
        const headline = findChild(page, "coverArtHeadline");
        verify(headline.text.indexOf("can find it") < 0, "it does not claim every cover is found: " + headline.text);
        verify(headline.text.indexOf(String(controller.artworkUncheckedCount)) >= 0,
               "it counts the covers it could not check: " + headline.text);
    }

    // Pushed from the Library Health hub only: Home > stick > Library
    // Health > Cover Art.
    function test_breadcrumbNamesTheStickAndLibraryHealth() {
        const page = createTemporaryObject(pageComponent, testCase);
        waitForRendering(page);
        const crumb = Breadcrumb.read(page.header);
        compare(crumb.stick, "TESTSTICK");
        compare(crumb.middle, "Library Health");
        compare(crumb.title, "Cover Art");
    }
}
