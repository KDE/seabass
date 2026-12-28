// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "PixelScale.js" as PixelScale

// Save on quit (Main.qml's quit question): the window closes by itself
// only when every save it started saved. A save that fails, is refused or
// is cancelled keeps Seabass open with the changes still staged, says
// which stick was not saved, why and what next, and a later save of a page
// does not close the window. Nothing is discarded but by Discard Changes.
// Its other cases: tst_QuitShowsResults, tst_QuitWaitsForSaves and
// tst_QuitSavesInOrder. In four files as every case copies a whole stick or
// two, which on a slow machine was more than one file's time limit.
QuitTestCase {
    id: testCase
    name: "QuitKeepsUnsaved"

    // Save in the quit question, and press OK on what follows: with
    // master's window the summary's OK discarded every change.
    function test_okKeepsWhatWasNotSaved_data() {
        return [{tag: "one stick fails", two: false}, {tag: "one of two fails", two: true}];
    }
    function test_okKeepsWhatWasNotSaved(data) {
        const a = stick("STICKA", "fail");
        if (data.two) {
            stick("STICKB", "ok");
        }
        const w = openWindow();
        saveOnQuit(w);
        wait(100);
        pressOk(w);
        verify(sessionOf(a).dirty, "STICKA's change is still staged after OK");
        verify(!w.quitting && !EditSessionRegistry.quitting, "and Seabass is still open");
    }

    // A page of the stick is open: the window says it, the page does not
    // say it too.
    Component {
        id: hostPageComponent
        Page {
            property alias host: pageHost
            property alias libraryId: pageHost.libraryId
            property alias stickLabel: pageHost.stickLabel
            property alias rekordboxPath: pageHost.rekordboxPath
            EditSessionHost {
                id: pageHost
                anchors.fill: parent
                libraryId: ""
            }
        }
    }
    function test_anOpenPageShowsNoSecondMessage() {
        const a = stick("STICKA", "fail");
        const w = openWindow();
        const page = findChild(w, "stackView").push(hostPageComponent, {
            libraryId: EditSessionRegistry.libraryIdForPath(a + "/PIONEER"), stickLabel: "STICKA",
            rekordboxPath: a + "/PIONEER"});
        verify(page !== null && page.host.session === sessionOf(a), "the page has the stick's session");
        tryVerify(() => findChild(w, "stackView").busy === false, 5000);
        saveOnQuit(w);
        tryVerify(() => findChild(w, "quitNotSavedDialog").opened, 5000, "the window says it");
        wait(300);
        const own = findChild(page, "summaryDialog");
        verify(!own.opened && !own.visible, "the page does not show its own summary as well");
        findChild(w, "quitNotSavedDialog").close();
    }

    // Discard Changes in the stick-removed dialog while the save waited:
    // said as discarded, not as still staged.
    function test_discardedWhileTheSaveWaited() {
        const a = stick("STICKA", "ok");
        const id = EditSessionRegistry.libraryIdForPath(a + "/PIONEER");
        const w = openWindow();
        EditSessionRegistry.quitAfterSave = true;
        // As the session's end says it (prefetch_yield_test case 8): the
        // changes go only after it.
        sessionOf(a).discard();
        EditSessionRegistry.saveFinished(id, {written: 0, total: 1, cancelled: true, discarded: true, error: ""});
        const dialog = findChild(w, "quitNotSavedDialog");
        tryVerify(() => dialog.opened, 5000, "the window says it");
        compare(dialog.headline, "Seabass is still open: the changes to USB Stick STICKA were discarded.");
        verify(dialog.detailText.indexOf("USB Stick STICKA: its changes were discarded, as you chose while the save "
                                         + "waited for the stick. Nothing of them was saved.") >= 0, dialog.detailText);
        verify(!/still staged/.test(dialog.detailText), "not called still staged: " + dialog.detailText);
        verify(!w.quitting);
        dialog.close();
    }

    // One page's part discarded while the save waited, the other page's
    // changes still staged (#471): said as part of them discarded and the
    // rest staged, not as all discarded, nor as a cancelled save.
    function test_partDiscardedWhileTheSaveWaited() {
        const a = stick("STICKA", "ok");
        const id = EditSessionRegistry.libraryIdForPath(a + "/PIONEER");
        const w = openWindow();
        EditSessionRegistry.quitAfterSave = true;
        verify(sessionOf(a).dirty, "the other page's change is still staged");
        EditSessionRegistry.saveFinished(id, {written: 0, total: 1, cancelled: true, discardedPart: true, error: ""});
        const dialog = findChild(w, "quitNotSavedDialog");
        tryVerify(() => dialog.opened, 5000, "the window says it");
        compare(dialog.headline, "Seabass is still open: the changes to USB Stick STICKA were not saved.");
        verify(dialog.detailText.indexOf("USB Stick STICKA: some of its changes were discarded, as you chose while "
                                         + "the save waited for the stick. The rest are still staged.") >= 0,
               dialog.detailText);
        verify(!/cancelled/.test(dialog.detailText), "not called cancelled: " + dialog.detailText);
        verify(/close the window and choose Save/.test(dialog.detailText), "the rest can be saved: " + dialog.detailText);
        verify(!w.quitting);
        dialog.close();
    }

    // A stick without a label is "The stick" at the start of its line.
    function test_aStickWithoutALabel() {
        stick("", "fail");
        const w = openWindow();
        saveOnQuit(w);
        const dialog = findChild(w, "quitNotSavedDialog");
        tryVerify(() => dialog.opened, 5000);
        verify(dialog.detailText.indexOf("The stick: could not write the test change.") === 0, dialog.detailText);
        compare(dialog.headline, "Seabass is still open: the changes to the stick were not saved.");
        dialog.close();
    }

    function test_oneStickFails() {
        const a = stick("STICKA", "fail");
        const w = openWindow();
        saveOnQuit(w);
        verify(sessionOf(a).dirty, "the change is still staged");
        staysOpen(w, ["STICKA"], []);
        verify(findChild(w, "quitNotSavedDialog").detailText.indexOf("USB Stick STICKA: ") >= 0
               && findChild(w, "quitNotSavedDialog").detailText.indexOf("could not write the test change") >= 0,
               "and why: " + findChild(w, "quitNotSavedDialog").detailText);
        laterSaveStaysOpen(w, a);
    }

    function test_oneOfTwoRefusedWhileTheOtherSaves() {
        const a = stick("STICKA", "held");
        const b = stick("STICKB", "ok");
        verify(controllerFixture.holdStickJob(b, "backup"), "a backup holds stick B");
        const w = openWindow();
        findChild(w, "quitDialog").saveRequested();
        verify(sessionOf(a).writing, "A saves");
        verify(sessionOf(b).dirty && !sessionOf(b).writing, "B is refused at once");
        stickFixture.letQuitChangesGo(true);
        tryVerify(() => !EditSessionRegistry.anyWriting, 30000, "the save ends");
        wait(50);
        verify(!sessionOf(a).dirty && sessionOf(b).dirty, "A saved, B still staged");
        staysOpen(w, ["STICKB"], ["STICKA"]);
        controllerFixture.releaseStickJob(b);
        laterSaveStaysOpen(w, b);
    }

    function test_oneOfTwoFails() {
        const a = stick("STICKA", "ok");
        const b = stick("STICKB", "fail");
        const w = openWindow();
        saveOnQuit(w);
        verify(!sessionOf(a).dirty && sessionOf(b).dirty, "A saved, B still staged");
        staysOpen(w, ["STICKB"], ["STICKA"]);
        laterSaveStaysOpen(w, b);
    }

    // A cancel is taken between changes: the one being written still lands.
    function test_aCancelledSaveOnQuit() {
        const a = stick("STICKA", "held");
        verify(stickFixture.stageForQuit(a, "STICKA", "ok"), "one behind the change that waits");
        const w = openWindow();
        findChild(w, "quitDialog").saveRequested();
        verify(sessionOf(a).writing, "A saves");
        tryVerify(() => stickFixture.quitChangeIsHeld(), 30000, "the first change is being written");
        sessionOf(a).cancelWrite();
        stickFixture.letQuitChangesGo(true);
        tryVerify(() => !EditSessionRegistry.anyWriting, 30000, "the save ends");
        wait(50);
        verify(sessionOf(a).dirty, "the change is still staged");
        staysOpen(w, ["STICKA"], []);
        verify(findChild(w, "quitNotSavedDialog").detailText.indexOf("USB Stick STICKA: ") >= 0,
               findChild(w, "quitNotSavedDialog").detailText);
        laterSaveStaysOpen(w, a);
    }

    // Cancel during the last change is too late to stop anything: the save
    // completes, but whoever pressed it wants to stay. One line for all
    // sticks says so: a toast per stick would replace the one before.
    function test_cancelTooLateStaysOpen_data() {
        return [{tag: "one stick", modes: ["held"]},
                {tag: "two sticks", modes: ["held", "held"]},
                {tag: "cancelled on one of two", modes: ["held", "ok"]},
                // The playlist tree is saved after the other changes (#384).
                {tag: "during the tree edit", modes: ["ok"], tree: true}];
    }
    function test_cancelTooLateStaysOpen(data) {
        const roots = data.modes.map((mode, i) => stick("STICK" + "AB"[i], mode));
        if (data.tree) {
            verify(stickFixture.stageForQuit(roots[0], "STICKA", "heldtree"), "and a folder move");
        }
        const w = openWindow();
        const said = [];
        findChild(w, "quitSummaryDialog").toastSink = {sayDone: text => said.push(text)};
        findChild(w, "quitDialog").saveRequested();
        tryVerify(() => stickFixture.quitChangeIsHeld(), 30000, "the last change is being written");
        wait(100);
        for (let i = 0; i < roots.length; ++i) {
            if (data.modes[i] === "held" || data.tree) {
                sessionOf(roots[i]).cancelWrite();
            }
        }
        stickFixture.letQuitChangesGo(true);
        tryVerify(() => !EditSessionRegistry.anyWriting, 30000, "the saves end");
        wait(100);
        for (const root of roots) {
            verify(!sessionOf(root).dirty, "everything was saved");
        }
        verify(!w.quitting && !EditSessionRegistry.quitting, "Seabass stays open");
        compare(EditSessionRegistry.quitAfterSave, false, "no later save closes the window");
        const toast = findChild(w, "toastHost");
        tryVerify(() => toast.showing, 5000, "it is said");
        compare(toast.text, "Everything was already saved when you pressed Cancel. Seabass stays open.");
        compare(toast.kind, "info", "everything was saved, nothing is asked: a notice (#546)");
        compare(said.length, 0, "not a count per stick as well: " + said);
        verify(!findChild(w, "quitNotSavedDialog").opened && !findChild(w, "quitSummaryDialog").opened);
        laterSaveStaysOpen(w, roots[0]);
    }

    // A stick that skipped a change and then was cancelled: its line says
    // the cancel, and its result, with what it skipped, follows. (A save
    // that fails goes back whole: nothing of it is skipped then.)
    function test_aStickThatSkippedAndWasCancelled() {
        const a = stick("STICKA", "skip");
        verify(stickFixture.stageForQuit(a, "STICKA", "held"), "a change that waits");
        verify(stickFixture.stageForQuit(a, "STICKA", "ok"), "and one the cancel does not reach");
        const w = openWindow();
        findChild(w, "quitDialog").saveRequested();
        verify(sessionOf(a).writing, "A saves");
        tryVerify(() => stickFixture.quitChangeIsHeld(), 30000, "the change that waits is being written");
        sessionOf(a).cancelWrite();
        stickFixture.letQuitChangesGo(true);
        tryVerify(() => !EditSessionRegistry.anyWriting, 30000, "the save ends");
        wait(100);
        verify(sessionOf(a).dirty, "not all saved");
        const dialog = findChild(w, "quitNotSavedDialog");
        tryVerify(() => dialog.opened, 5000, "the window says it");
        verify(dialog.detailText.indexOf("USB Stick STICKA: ") >= 0, dialog.detailText);
        dialog.accept();
        const summary = findChild(w, "quitSummaryDialog");
        tryVerify(() => summary.opened, 5000, "then its result, with what it skipped");
        verify(summary.headline.indexOf("USB Stick STICKA: ") === 0 && summary.skipped > 0,
               summary.headline + " skipped " + summary.skipped);
        summary.accept();
        tryVerify(() => !summary.visible, 5000, "the result closes");
        wait(100);
        verify(!w.quitting, "and Seabass stays open");
    }

    // A reason that says to discard keeps "try again" from its own stick
    // only.
    function test_tryAgainPerStick() {
        stick("STICKA", "faildiscard");
        stick("STICKB", "fail");
        const w = openWindow();
        saveOnQuit(w);
        const dialog = findChild(w, "quitNotSavedDialog");
        tryVerify(() => dialog.opened, 5000);
        verify(dialog.detailText.indexOf("To try again for USB Stick STICKB, close the window and choose Save.") >= 0,
               dialog.detailText);
        verify(dialog.detailText.indexOf("To try again, close") < 0, dialog.detailText);
        dialog.close();
    }

    // How much of the top of a waveform, where the flags are, has a colour.
    // All of the popup's window is grabbed: a part of it comes out elsewhere.
    function flagPixels(popup, name, colour) {
        const waveform = findChild(popup.contentItem, name);
        const at = waveform.mapToItem(popup.parent, 0, 0);
        const image = grabImage(popup.parent);
        let count = 0;
        for (let y = 0; y < Math.min(waveform.height, 40); ++y) {
            for (let x = 0; x < waveform.width; ++x) {
                count += Qt.colorEqual(PixelScale.pixel(image, popup.parent, at.x + x, at.y + y), colour) ? 1 : 0;
            }
        }
        return count;
    }

    // A hot cue set in the zoomed waveform (#102), all the way: Browse Library
    // open on a stick, a free pad pressed in the player bar's popup, the row
    // and the details say it is not saved, the window asks before it closes,
    // and the page's Save puts it on the stick.
    function test_aHotCueNotSavedKeepsTheWindowOpen() {
        const url = Qt.resolvedUrl("../fixtures/cue-offsets/stick").toString();
        const root = stickFixture.wholeStickCopy(
            decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1")));
        verify(root.length > 0, "the fixture must copy");
        testCase.sticks.push(root);
        const w = openWindow();
        const stack = findChild(w, "stackView");
        stack.currentItem.browseRequested("STICKA", root + "/PIONEER", root + "/Engine Library");
        tryVerify(() => stack.currentItem.editsHotCues === true && !stack.busy, 10000, "Browse Library");
        const page = stack.currentItem;
        const panel = findChild(page, "trackDetailPanel");
        const scan = panel.scanController;
        tryVerify(() => !scan.busy && !scan.cuesPending && scan.tracks.trackCount() > 0, 120000, "scanned");
        let track = null;
        let trackRow = -1;
        for (let i = 0; i < scan.tracks.trackCount(); ++i) {
            const row = scan.tracks.trackAt(i);
            if (/beats-D-lame-44100\.mp3$/.test(row.filePath)) {
                track = row;
                trackRow = i;
            }
        }
        verify(track !== null, "the track is listed");

        const bar = findChild(w, "playerBar");
        bar.controller.load(page.format, page.currentPath(), track.sourceId, track.filePath, track.title, track.artist, "",
                            track.cues, "", false);
        const popup = findChild(bar, "waveformZoomPopup");
        popup.settings.snapCuesToBeat = true;
        popup.openLoaded();
        tryCompare(popup, "opened", true, 5000);
        tryVerify(() => popup.lengthKnown, 30000, "the audio is loaded");
        const pads = popup.cuePads;
        verify(pads !== null);
        tryVerify(() => pads.state !== "reading", 60000, "the pads are read");
        compare(pads.state, "ready", pads.statusText);
        const number = pads.pads.findIndex((pad) => pad.state === "free") + 1;
        verify(number > 0, "a free pad");
        popup.detach();
        // Beside a beat with no cue near it.
        popup.manualMs = 9030;
        waitForPolish(w);
        mouseClick(findChild(popup.contentItem, "cuePad" + number));
        compare(pads.unsavedCount, 1, pads.message);
        compare(findChild(popup.contentItem, "cuePad" + number).unsaved, true);
        compare(findChild(popup.contentItem, "cuePadStatus").text, pads.unsavedText);
        // Each pad has the colour of its flag, whether its cue has one or not.
        const colours = [];
        for (let n = 1; n <= number; ++n) {
            colours.push(pads.pads[n - 1].color);
            for (const place of ["zoomArea", "waveformMinimap"]) {
                tryVerify(() => flagPixels(popup, place, findChild(popup.contentItem, "cuePad" + n).cueColor) >= 20,
                          5000, "the flag of pad " + n + " in " + place);
            }
        }
        verify(colours[0].length > 0 && colours[number - 1].length === 0, "one with a colour, one without: " + colours);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(popup.parent).save(screenshotDir + "/cue-pads-real-stick.png");
        }
        popup.close();
        tryCompare(popup, "visible", false);
        verify(sessionOf(root).dirty, "staged on the page's session");

        // Its row is made only in sight.
        const list = findChild(page, "trackListView");
        list.positionViewAtIndex(trackRow, ListView.Center);
        tryVerify(() => list.itemAtIndex(trackRow) !== null, 5000, "the row is made");
        const dots = () => {
            let count = 0;
            for (let i = 0; i < list.count; ++i) {
                const row = list.itemAtIndex(i);
                count += row !== null && row.cuesUnsaved ? 1 : 0;
            }
            return count;
        };
        compare(dots(), 1, "one row has the dot");
        compare(list.itemAtIndex(trackRow).cuesUnsaved, true, "the track's");
        if (screenshotDir && screenshotDir.length > 0) {
            const width = w.width;
            // The copied stick is mounted nowhere, which the window says in
            // front of the list.
            const gone = findChild(w, "stickGoneDialog");
            gone.close();
            tryCompare(gone, "visible", false);
            for (const size of [["", width], ["-narrow", 700]]) {
                w.width = size[1];
                tryCompare(page, "width", size[1]);
                waitForPolish(w);
                grabImage(page).save(screenshotDir + "/cue-pads-row-dot" + size[0] + ".png");
            }
            w.width = width;
            tryCompare(page, "width", width);
            waitForPolish(w);
        }
        panel.showFor(track);
        compare(panel.pendingPads.length, 1, "and the details list it");

        w.close();
        const question = findChild(w, "quitDialog");
        tryVerify(() => question.opened, 5000, "the window asks");
        verify(!w.quitting);
        question.close();
        tryVerify(() => !question.visible, 5000);
        verify(sessionOf(root).dirty, "still there after Cancel");

        const saved = createTemporaryObject(signalSpyComponent, testCase, {target: pads, signalName: "padsSaved"});
        sessionOf(root).save();
        tryCompare(saved, "count", 1, 60000);
        tryVerify(() => scan.tracks.trackAt(trackRow).cueCount === track.cueCount + 1, 60000, "its row is read again");
        verify(!sessionOf(root).dirty);
        compare(dots(), 0);
        compare(panel.pendingPads.length, 0);
        const on = stickFixture.cuesOnStick(root, page.format, track.sourceId).filter((cue) => cue.hot && cue.number === number);
        compare(on.length, 1, "on the stick");
        if (page.format !== "engine") {
            // The beat, 2257 samples of lead-in later than the player has it.
            fuzzyCompare(on[0].positionMs, 9050, 1.5);
        }

        // Saved from over the open waveform (#498), paused and playing: it
        // stays open, the track is not loaded anew and stays where it was
        // (#397), and the pads are used on.
        const player = bar.controller;
        for (const plays of [false, true]) {
            popup.openLoaded();
            tryCompare(popup, "opened", true, 5000);
            tryCompare(pads, "state", "ready", 60000);
            const free = pads.pads.findIndex((pad) => pad.state === "free") + 1;
            verify(free > 0, "a free pad");
            w.requestActivate();
            tryCompare(w, "active", true);
            // Each at a place of its own, off the cues there are.
            player.seek(plays ? 15000 : 12000);
            tryVerify(() => player.position >= (plays ? 14990 : 11990), 5000);
            popup.attach();
            waitForPolish(w);
            if (plays) {
                player.play();
                tryCompare(player, "playing", true, 5000);
            }
            keyClick(Qt.Key_0 + free);
            compare(pads.unsavedCount, 1, findChild(popup.contentItem, "cuePadStatus").text);
            const overlay = findChild(popup.savePlace, "saveOverlay");
            verify(overlay !== null && overlay.visible, "Save is over the waveform");
            waitForPolish(w);
            if (!plays) {
                // It is on none of the pads, whatever the window.
                const whole = [w.width, w.height];
                for (const size of [["", whole[0], whole[1]], ["-narrow", 700, whole[1]], ["-small", 700, 500],
                                    ["-low", 1024, 500]]) {
                    w.width = size[1];
                    w.height = size[2];
                    tryCompare(page, "width", size[1]);
                    waitForPolish(w);
                    const grid = findChild(popup.contentItem, "cuePadGrid");
                    tryVerify(() => popup.savePlace.width === size[1] && popup.savePlace.height === w.height
                                  && overlay.mapToItem(null, 0, 0).y >= grid.mapToItem(null, 0, 0).y + grid.height,
                              5000, "Save is under the pads at " + size[1] + "x" + size[2]);
                    if (screenshotDir && screenshotDir.length > 0) {
                        grabImage(popup.parent).save(screenshotDir + "/cue-pads-save" + size[0] + ".png");
                    }
                }
                w.width = whole[0];
                w.height = whole[1];
                tryCompare(page, "width", whole[0]);
                waitForPolish(w);
            }
            const serial = player.trackSerial;
            const at = player.position;
            saved.clear();
            mouseClick(findChild(overlay, "saveButton"));
            tryCompare(saved, "count", 1, 60000);
            tryCompare(sessionOf(root), "writing", false, 60000);
            tryCompare(findChild(page, "writeProgressDialog"), "visible", false, 5000);
            compare(popup.opened, true, "the waveform is still open");
            compare(player.trackSerial, serial, "the same track, not loaded again");
            compare(player.playing, plays);
            if (plays) {
                verify(player.position >= at, "it plays on: " + at + " to " + player.position);
            } else {
                compare(player.position, at, "where it was");
            }
            tryVerify(() => pads.state === "ready" && pads.pads[free - 1].state === "taken" && !pads.pads[free - 1].unsaved,
                      60000, "the pad is a saved one");
            // Off the cue, then to it.
            player.seek(3000);
            tryVerify(() => player.position >= 2990 && player.position < 8000, 5000);
            keyClick(Qt.Key_0 + free);
            tryVerify(() => Math.abs(player.position - pads.pads[free - 1].positionMs) < 1500, 5000, "it jumps");
            player.seek(3000);
            tryVerify(() => player.position >= 2990 && player.position < 8000, 5000);
            waitForPolish(w);
            keyClick(Qt.Key_0 + free, Qt.ControlModifier);
            compare(pads.unsavedCount, 1, "and is moved: " + pads.message);
            pads.takeBack(free);
            compare(pads.unsavedCount, 0);
            player.pause();
            popup.close();
            tryCompare(popup, "visible", false);
        }

        // A name still being typed is one of the changes: the window asks
        // although nothing else is staged, and one click on Save, or Ctrl+S,
        // keeps it and saves.
        popup.openLoaded();
        tryCompare(popup, "opened", true, 5000);
        tryCompare(pads, "state", "ready", 60000);
        w.requestActivate();
        tryCompare(w, "active", true);
        const pad = findChild(popup.contentItem, "cuePad" + number);
        const padBar = findChild(popup.contentItem, "cuePadBar");
        const menu = findChild(padBar, "cuePadPanel");
        const onPad = findChild(padBar, "cuePadNameEdit");
        verify(menu !== null && onPad !== null);
        const nameOnStick = () => stickFixture.cuesOnStick(root, page.format, track.sourceId)
            .filter((cue) => cue.hot && cue.number === number)[0].comment;
        const typeInPanel = (key) => {
            waitForPolish(w);
            mouseClick(findChild(pad, "cuePadMenuButton"));
            tryCompare(menu, "opened", true);
            tryCompare(findChild(menu.contentItem, "cuePadNameField"), "activeFocus", true);
            keyClick(key);
        };
        const typeOnPad = (key) => {
            waitForPolish(w);
            mouseClick(findChild(pad, "cuePadNameArea"));
            tryCompare(onPad, "opened", true);
            tryCompare(onPad.contentItem, "activeFocus", true);
            keyClick(key);
        };
        const isSaved = (name) => {
            tryCompare(saved, "count", 1, 60000);
            tryCompare(sessionOf(root), "writing", false, 60000);
            tryCompare(findChild(page, "writeProgressDialog"), "visible", false, 5000);
            compare(nameOnStick(), name);
            compare(popup.opened, true);
            verify(!menu.visible && !onPad.visible);
            tryVerify(() => pads.state === "ready" && pads.pads[number - 1].name === name, 60000);
            saved.clear();
        };
        saved.clear();
        verify(!sessionOf(root).dirty);
        typeInPanel("q");
        w.close();
        tryVerify(() => question.opened, 5000, "the window asks for the name alone");
        compare(pads.unsavedCount, 1);
        verify(!w.quitting);
        question.close();
        tryVerify(() => !question.visible, 5000);
        const save = findChild(findChild(popup.savePlace, "saveOverlay"), "saveButton");
        typeInPanel("r");
        mouseClick(save);
        isSaved("r");
        typeInPanel("s");
        keySequence(StandardKey.Save);
        isSaved("s");
        typeOnPad("t");
        keySequence(StandardKey.Save);
        isSaved("t");
        typeOnPad("u");
        w.close();
        tryVerify(() => question.opened, 5000, "and for one typed on the pad");
        question.close();
        tryVerify(() => !question.visible, 5000);
        typeOnPad("v");
        mouseClick(save);
        isSaved("v");
        // Something else staged, and Save not from here.
        verify(pads.recolor(number, "#CE3239"), pads.message);
        typeOnPad("w");
        sessionOf(root).save();
        isSaved("w");
        popup.close();
        tryCompare(popup, "visible", false);
    }
}
