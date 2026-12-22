// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Metadata Backup's save, run for real against a fixture stick, checked for
// what the page says when it lands: a toast over the window, not a modal
// popup (#390). The results a save can land with are checked through the
// page's own summary path in the same window: a clean result is one toast,
// an error or a warning opens the summary dialog and is never a toast.
// Its own file, so the tracks the save stores go into this entry's own
// SEABASS_HOME and no other case's seeded store.
TestCase {
    id: testCase
    name: "MetadataBackupSaveToast"
    width: 900
    height: 700
    visible: true
    when: windowShown

    AppSettingsController { id: realAppSettings }

    // A window with the sayDone the app's Main.qml has, so the page's
    // summary dialog finds its toast sink the way it does in the app.
    Component {
        id: toastWindowComponent
        ApplicationWindow {
            width: 900
            height: 700
            visible: true
            property var said: []
            function sayDone(text) { said.push(text); }
        }
    }

    Component {
        id: pageComponent
        MetadataBackupPage {
            width: 880
            height: 660
            stickLabel: "FIXTURE"
            rekordboxPath: "/nonexistent/FIXTURE/PIONEER"
            enginePath: "/nonexistent/FIXTURE/Engine Library"
            libraryId: ""
            appSettingsController: realAppSettings
        }
    }

    function fixture() {
        return decodeURIComponent(Qt.resolvedUrl("../fixtures/anonymized_library").toString()
            .replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    // A page hosted in a window with the sayDone the app's Main.qml has,
    // so the page's summary dialog finds its toast sink the way it does in
    // the app. The page reads its own fixture stick in the background;
    // what is checked here is the summary's outcome, not the read.
    function pageInToastWindow() {
        const stick = stickFixture.stickCopy(fixture());
        verify(stick.length > 0, "the fixture copy must be made");
        const win = createTemporaryObject(toastWindowComponent, testCase);
        verify(win, "the window must build");
        const page = pageComponent.createObject(win.contentItem, {
            rekordboxPath: stick + "/PIONEER",
            enginePath: stick + "/Engine Library",
        });
        verify(page, "page did not instantiate");
        waitForRendering(page);
        return { win: win, page: page };
    }

    // A run the way a save leaves it when the beat grids and waveforms
    // could not be kept either: the failure is the summary's error.
    function failedRun() {
        return {
            tracksSeen: 0, tracksAdded: 0, tracksUpdated: 0, tracksSkipped: 0, tracksUnchanged: 0,
            tracksWithoutIdentity: 0, cuesStored: 0, cuesAtStartLeftOut: 0, artworkFilesAdded: 0,
            artworkProblemCount: 0, artworkProblems: [], cancelled: false,
            analysisTracksKept: 0, cueOriginsKept: 0, analysesAdded: 0, analysesUnchanged: 0,
            analysisProblemCount: 0, analysisProblems: [], analysisError: "cannot write the part"
        };
    }

    // A run that stored everything staged, with nothing to read.
    function cleanRun(cuesAtStartLeftOut) {
        return {
            tracksSeen: 5, tracksAdded: 5, tracksUpdated: 0, tracksSkipped: 0, tracksUnchanged: 0,
            tracksWithoutIdentity: 0, cuesStored: 12, cuesAtStartLeftOut: cuesAtStartLeftOut || 0,
            artworkFilesAdded: 0, artworkProblemCount: 0, artworkProblems: [], cancelled: false,
            analysisTracksKept: 0, cueOriginsKept: 0, analysesAdded: 0, analysesUnchanged: 0,
            analysisProblemCount: 0, analysisProblems: [], analysisError: ""
        };
    }

    // After a metadata backup is saved, the outcome is a toast over the
    // window, not a modal popup (#390). With the default preferences the
    // save leaves first-second cues out; that line rides the toast instead
    // of opening the dialog, which before the fix it did on every such save.
    function test_aSavedBackupIsSaidAsAToastNotAPopup() {
        const stick = stickFixture.stickCopy(fixture());
        verify(stick.length > 0, "the fixture copy must be made");
        const win = createTemporaryObject(toastWindowComponent, testCase);
        verify(win, "the window must build");
        const page = pageComponent.createObject(win.contentItem, {
            rekordboxPath: stick + "/PIONEER",
            enginePath: stick + "/Engine Library",
        });
        verify(page, "page did not instantiate");
        waitForRendering(page);
        const list = findChild(page, "proposalList");
        const progress = findChild(page, "progressReport");
        // The limit only ends a hang: right after a build, a Windows laptop took
        // longer than 60 s once.
        tryVerify(() => list !== null && list.count > 0 && !progress.visible, 180000, "the stick must be read");
        // Stage everything and save, through the page's own controls.
        const toolbar = findChild(page, "browseToolbar");
        verify(toolbar, "the toolbar");
        toolbar.selectAllRequested();
        const saveButton = findChild(page, "saveButton");
        verify(saveButton, "the save button");
        tryVerify(() => saveButton.enabled, 5000, "with everything staged, Save is enabled");
        saveButton.clicked();
        const dialog = findChild(page, "summaryDialog");
        verify(dialog, "the summary dialog");
        // The save worked: said as a toast, and no modal popup.
        // The limit only ends a hang: the save of the fixture's 2920 tracks
        // took 41 s on a Windows laptop.
        tryVerify(() => win.said.length > 0, 180000, "the save's outcome is said");
        wait(500);
        compare(dialog.opened, false, "no modal popup after the backup was saved");
        compare(win.said.length, 1, "one toast, not more: " + JSON.stringify(win.said));
        verify(win.said[0].indexOf("tracks stored. ") > 0, win.said[0]);
        verify(win.said[0].indexOf("in the first second left out") > 0,
               "the first-second-cues line rides the toast as its own sentence: " + win.said[0]);
        // Let the re-read that follows the save finish, so nothing leaks.
        tryVerify(() => !progress.visible, 30000, "the re-read after the save is over");
    }

    // #390 must not hide a failure: a result with an error opens the
    // summary dialog over the window, and the window's sayDone is never
    // called. Without this case nothing proves the toast path cannot
    // swallow an error.
    function test_aResultWithAnErrorOpensTheSummaryDialogAndSaysNoToast() {
        const env = pageInToastWindow();
        const dialog = findChild(env.page, "summaryDialog");
        verify(dialog, "the summary dialog");
        dialog.show(env.page.runSummary(failedRun()));
        tryVerify(() => dialog.opened && dialog.visible, 5000,
                  "a result with an error opens the summary dialog, visible");
        wait(300);
        compare(env.win.said.length, 0, "an error is never said as a toast: " + JSON.stringify(env.win.said));
        compare(dialog.title, "Stopped with an error");
        const detail = findChild(dialog, "detailLabel");
        verify(detail, "the dialog's detail line");
        verify(detail.text.indexOf("cannot write the part") >= 0, "the dialog says the error: " + detail.text);
        dialog.close();
    }

    // A warning is something to read as well: the dialog opens, no toast.
    function test_aResultWithAWarningOpensTheSummaryDialogAndSaysNoToast() {
        const env = pageInToastWindow();
        const dialog = findChild(env.page, "summaryDialog");
        verify(dialog, "the summary dialog");
        const summary = env.page.runSummary(cleanRun(0));
        summary.warning = "The write-ahead log would not fold.";
        dialog.show(summary);
        tryVerify(() => dialog.opened && dialog.visible, 5000,
                  "a result with a warning opens the summary dialog, visible");
        wait(300);
        compare(env.win.said.length, 0, "a warning is never said as a toast: " + JSON.stringify(env.win.said));
        compare(dialog.title, "Done, with something left over");
        dialog.close();
    }

    // The toast is two sentences: the headline and the informational line
    // are joined with ". ", not run together into one.
    function test_theToastJoinsTheHeadlineAndTheInfoWithASentenceBreak() {
        const env = pageInToastWindow();
        const dialog = findChild(env.page, "summaryDialog");
        verify(dialog, "the summary dialog");
        dialog.show(env.page.runSummary(cleanRun(2)));
        compare(env.win.said.length, 1, "one toast: " + JSON.stringify(env.win.said));
        compare(env.win.said[0],
                "5 tracks stored. 2 cues in the first second left out, as Preferences asks "
                + "(Treat cues in the first second as accidental).",
                "the headline and the info are joined with \". \"");
        compare(dialog.opened, false, "a clean result does not open the dialog");
    }
}
