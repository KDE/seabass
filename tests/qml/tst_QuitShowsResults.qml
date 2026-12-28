// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// Save on quit (Main.qml's quit question): what the saves did is read to
// the end before the window closes, whatever happens meanwhile.
QuitTestCase {
    id: testCase
    name: "QuitShowsResults"

    // Two sticks, one save skipping its change: what it skipped is said,
    // named, before Seabass closes, whichever save ends last.
    function test_aSkippedChangeIsSaidBeforeQuitting_data() {
        return [{tag: "the skipping save ends first", skip: "skip", other: "held"},
                {tag: "the skipping save ends last", skip: "heldskip", other: "ok"}];
    }
    function test_aSkippedChangeIsSaidBeforeQuitting(data) {
        stick("STICKA", data.skip);
        stick("STICKB", data.other);
        const w = openWindow();
        findChild(w, "quitDialog").saveRequested();
        wait(100);
        stickFixture.letQuitChangesGo(true);
        tryVerify(() => !EditSessionRegistry.anyWriting, 30000, "the saves end");
        const summary = findChild(w, "quitSummaryDialog");
        tryVerify(() => summary.opened, 5000, "a result is shown");
        verify(!w.quitting, "not closed before it is read");
        verify(summary.headline.indexOf("USB Stick STICKA: ") === 0 && summary.skipped === 1,
               "the skipping stick's result, named: " + summary.headline);
        summary.accept();
        tryVerify(() => w.quitting, 5000, "then Seabass closes");
    }

    function test_allSavedQuitsByItself_data() {
        return [{tag: "one stick", count: 1}, {tag: "two sticks", count: 2}];
    }
    function test_allSavedQuitsByItself(data) {
        const roots = [stick("STICKA", "ok")];
        if (data.count > 1) {
            roots.push(stick("STICKB", "ok"));
        }
        const w = openWindow();
        saveOnQuit(w);
        tryVerify(() => w.quitting, 5000, "everything saved: Seabass closes by itself");
        for (const root of roots) {
            verify(!sessionOf(root).dirty, "saved");
        }
    }

    // Once decided, only the results are left to read: a stateChanged
    // meanwhile (a stick plugged in, a page's session) neither drops the
    // next result nor closes the window under the open one.
    function test_stateChangedWhileResultsAreShown() {
        stick("STICKA", "skip");
        stick("STICKB", "skip");
        const w = openWindow();
        saveOnQuit(w);
        const summary = findChild(w, "quitSummaryDialog");
        tryVerify(() => summary.opened, 5000, "the first result is shown");
        const first = summary.headline;
        EditSessionRegistry.stateChanged();
        wait(200);
        verify(!w.quitting && summary.opened && summary.headline === first, "still shown, Seabass still open");
        summary.accept();
        tryVerify(() => summary.opened, 5000, "the second result follows");
        verify(summary.headline !== first && /^USB Stick STICK[AB]: /.test(summary.headline), summary.headline);
        verify(!w.quitting, "not closed before it is read");
        summary.accept();
        tryVerify(() => w.quitting, 5000, "then Seabass closes");
    }

    // A change staged while a result is read: after the last OK the window
    // asks about it, as any close does, and nothing is lost.
    function test_aChangeStagedWhileAResultIsShown() {
        const a = stick("STICKA", "skip");
        const w = openWindow();
        saveOnQuit(w);
        const summary = findChild(w, "quitSummaryDialog");
        tryVerify(() => summary.opened, 5000, "the result is shown");
        verify(stickFixture.stageForQuit(a, "STICKA", "ok"), "a page stages a change meanwhile");
        EditSessionRegistry.stateChanged();
        wait(100);
        summary.accept();
        // The window's close runs once the result has closed.
        tryVerify(() => findChild(w, "quitDialog").opened, 5000, "the window asks about it");
        verify(!w.quitting && !EditSessionRegistry.quitting, "Seabass is still open");
        verify(sessionOf(a).dirty, "the new change is still staged");
        findChild(w, "quitDialog").close();
    }

    // A save started while a result is read: the last OK does not close
    // the window over it, and its end does not close it either.
    function test_aSaveStartedWhileAResultIsShown() {
        const a = stick("STICKA", "skip");
        const w = openWindow();
        saveOnQuit(w);
        const summary = findChild(w, "quitSummaryDialog");
        tryVerify(() => summary.opened, 5000, "the result is shown");
        verify(stickFixture.stageForQuit(a, "STICKA", "held"), "a page stages a change");
        sessionOf(a).save();
        verify(sessionOf(a).writing, "and saves it");
        summary.accept();
        tryVerify(() => !summary.visible, 5000, "the result closes");
        wait(200);
        verify(!w.quitting && !EditSessionRegistry.quitting, "not closed while it saves");
        stickFixture.letQuitChangesGo(true);
        tryVerify(() => !sessionOf(a).writing, 30000, "the save ends");
        wait(200);
        verify(!w.quitting && !EditSessionRegistry.quitting, "nor when it ends");
        verify(!sessionOf(a).dirty, "and it saved");
    }

    // Escape on the message goes through reject(): the results queued
    // behind it still show.
    function test_escapeOnTheMessageStillShowsTheResults() {
        stick("STICKA", "fail");
        stick("STICKB", "skip");
        const w = openWindow();
        saveOnQuit(w);
        const dialog = findChild(w, "quitNotSavedDialog");
        tryVerify(() => dialog.opened, 5000, "the window says it");
        dialog.reject();
        const summary = findChild(w, "quitSummaryDialog");
        tryVerify(() => summary.opened, 5000, "STICKB's result follows all the same");
        verify(summary.headline.indexOf("USB Stick STICKB: ") === 0, summary.headline);
        summary.reject();
        wait(200);
        verify(!summary.opened && !w.quitting, "one close shows nothing twice, and Seabass stays open");
    }

    // While the results are read Seabass is on its way out: new work (an
    // import's queue, which reads this) holds back. If the window stays
    // after all, it may start again.
    function test_newWorkHoldsBackWhileResultsAreRead() {
        const a = stick("STICKA", "skip");
        const w = openWindow();
        saveOnQuit(w);
        const summary = findChild(w, "quitSummaryDialog");
        tryVerify(() => summary.opened, 5000, "the result is shown");
        compare(EditSessionRegistry.quitting, true, "new work holds back while it is read");
        verify(!w.quitting, "but the window still asks if anything comes up");
        verify(stickFixture.stageForQuit(a, "STICKA", "ok"), "a page stages a change meanwhile");
        summary.accept();
        tryVerify(() => findChild(w, "quitDialog").opened, 5000, "the window asks about it");
        compare(EditSessionRegistry.quitting, false, "and new work may start again");
        findChild(w, "quitDialog").close();
    }

    // Close pressed while a result is read: the results are read to the
    // end first.
    function test_closeWhileAResultIsShown() {
        stick("STICKA", "skip");
        stick("STICKB", "skip");
        const w = openWindow();
        saveOnQuit(w);
        const summary = findChild(w, "quitSummaryDialog");
        tryVerify(() => summary.opened, 5000, "the first result is shown");
        w.show();
        w.close();
        wait(100);
        verify(w.visible && !w.quitting && summary.opened, "not closed with a result unread");
        summary.accept();
        tryVerify(() => summary.opened, 5000, "the second follows");
        summary.accept();
        tryVerify(() => w.quitting, 5000, "then Seabass closes");
    }

    // Save clicked in the open question, as a person does: the toast for
    // a save starting behind the question is not shown on the way.
    function test_saveClickedInTheQuestion() {
        stick("STICKA", "ok");
        const w = openWindow();
        w.show();
        w.close();
        const question = findChild(w, "quitDialog");
        tryVerify(() => question.opened, 5000, "the window asks");
        const save = findChild(question, "saveButton");
        verify(save !== null && save.visible);
        // Every message said on the way, not only the last (#546: one
        // said later used to replace it, and hid that it was said).
        const host = findChild(w, "toastHost");
        const said = [];
        const note = () => { said.push(host.text); };
        host.textChanged.connect(note);
        try {
            mouseClick(save);
            tryVerify(() => w.quitting, 30000, "saved: Seabass closes by itself");
        } finally {
            host.textChanged.disconnect(note);
        }
        verify(said.every((text) => text.indexOf("A save") !== 0),
               "no toast about a save behind the question: " + JSON.stringify(said));
    }
}
