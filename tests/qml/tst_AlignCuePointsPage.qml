// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "TabWalk.js" as TabWalk

// Maintain's Align Cue Points page with its real controller, on a scratch
// copy of the cue-offsets stick (tests/fixtures/cue-offsets: seven click
// tracks, a click every 0.5 s from 1.000 s, in rekordbox's export and a
// Prime 4's Engine library, with Engine's pad 1 put into the states its
// README lists).
TestCase {
    id: testCase
    name: "AlignCuePointsPage"
    width: 900
    height: 700
    visible: true
    when: windowShown

    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/cue-offsets/stick").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    Component {
        id: pageComponent
        AlignCuePointsPage {
            width: 880
            height: 660
            stickLabel: "TESTSTICK"
        }
    }

    function openOn(stick) {
        const libraryId = EditSessionRegistry.libraryIdForPath(stick + "/PIONEER");
        if (EditSessionRegistry.hasSession(libraryId)) {
            EditSessionRegistry.closeSession(libraryId);
        }
        const page = createTemporaryObject(pageComponent, testCase, {
            rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        verify(page !== null, "the page must instantiate");
        const c = page.controller;
        tryVerify(() => c.checked && !c.busy, 120000, "the stick is measured");
        compare(c.errorMessage, "");
        return {page: page, c: c, libraryId: libraryId, list: findChild(page, "alignList")};
    }

    // The rows listed, as {key, format, title, offCount, largestOffMs,
    // sameOffset, ticked, staged, detail}.
    function rows(c) {
        const out = [];
        for (let i = 0; i < c.tracks.count; ++i) {
            out.push(c.tracks.get(i));
        }
        return out;
    }

    function byKey(c) {
        const out = {};
        for (const row of rows(c)) {
            out[row.key] = row;
        }
        return out;
    }

    function saveAndWait(o) {
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        verify(session !== null);
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));
        return summary;
    }

    function freshStick() {
        const stick = stickFixture.wholeStickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        return stick;
    }

    // Engine ids: 91 badcrc (pad 1 right), 92 noencoder, 103 D-lame-44100,
    // 104 D-lame-48000 (those three hold rekordbox's number, an MP3's
    // offset from the click), 107 Lavc (moved by the player). rekordbox
    // ids 102 and 105: a pad a few ms off its click.
    //
    // Each library against its own grid: Engine's pad on the right click
    // (91) is not listed, which it would be by its file's 51 ms were its
    // cues set against the grid on the wrong timeline; the three holding
    // rekordbox's number are listed by just that offset. A DeviceLibrary
    // row and the OneLibrary row of the same analysis file are one cue
    // source, listed once.
    function test_eachLibraryAgainstItsOwnGrid() {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        const listed = byKey(o.c);
        compare(JSON.stringify(Object.keys(listed).sort()),
                JSON.stringify(["engine:103", "engine:104", "engine:107", "engine:92", "rekordbox:102", "rekordbox:105"]));
        compare(listed["engine:103"].detail, "Pad 1 50 ms late");
        compare(listed["engine:92"].detail, "Pad 1 26 ms late");
        compare(listed["engine:104"].detail, "Pad 1 46 ms late");
        compare(listed["engine:107"].detail, "Pad 1 28 ms early");
        compare(listed["rekordbox:102"].detail, "Hot cue B 2 ms late");
        compare(listed["rekordbox:105"].detail, "Hot cue B 3 ms early");
        compare(o.c.cuePointCount, 6);
        // The three holding rekordbox's number are off by their file's
        // own offset between the libraries: listed, said so, and not to
        // be ticked. Which side is wrong is Sync Cue Points' to say.
        for (const key of ["engine:103", "engine:104", "engine:92"]) {
            compare(listed[key].libraryOffset, true, key);
            compare(listed[key].sameOffset, true, key + " cannot be ticked");
        }
        compare(listed["engine:107"].libraryOffset, false, "moved by the player, by another amount");
        compare(o.c.tickableCount, 3);
        o.c.tickAll(true);
        compare(o.c.tickedCount, 3);
        compare(byKey(o.c)["engine:103"].ticked, false);
        verify(o.c.tracksMeasured > 0 && o.c.tracksWithCues >= o.c.tracksMeasured);
    }

    // The slider says how far off the beat still counts: it filters what
    // was read, with nothing read again, and a track it no longer lists is
    // no longer ticked.
    function test_theSliderFiltersByHowFarOffTheBeat() {
        const o = openOn(freshStick());
        const slider = findChild(o.page, "toleranceSlider");
        const label = findChild(o.page, "toleranceLabel");
        verify(slider !== null && label !== null);
        o.c.toleranceMs = 10;
        compare(slider.value, 10);
        compare(label.text, "10 ms");
        compare(JSON.stringify(Object.keys(byKey(o.c)).sort()), JSON.stringify(["rekordbox:102", "rekordbox:105"]));
        compare(findChild(o.page, "alignSummary").text, "2 cue points off the beat in 2 tracks");

        o.c.toleranceMs = 30;
        compare(JSON.stringify(Object.keys(byKey(o.c)).sort()),
                JSON.stringify(["engine:107", "engine:92", "rekordbox:102", "rekordbox:105"]));
        o.c.tickAll(true);
        compare(o.c.tickedCount, 3, "not the one off by its MP3's offset");
        compare(findChild(o.page, "alignSummary").text, "4 cue points off the beat in 4 tracks, 3 ticked");

        // By the slider itself, a step at a time.
        slider.forceActiveFocus();
        keyClick(Qt.Key_Left);
        compare(o.c.toleranceMs, 29);
        compare(label.text, "29 ms");
        o.c.toleranceMs = 27;
        compare(JSON.stringify(Object.keys(byKey(o.c)).sort()), JSON.stringify(["engine:92", "rekordbox:102", "rekordbox:105"]),
                "the pad 28 ms off is past the tolerance now");
        compare(o.c.tickedCount, 2, "and no longer ticked");
        o.c.toleranceMs = 30;
        compare(byKey(o.c)["engine:107"].ticked, false, "listed again, not ticked again");

        o.c.toleranceMs = 2;
        compare(o.c.tracks.count, 1, "2 ms: the one pad just over a millisecond and a half off");
        o.c.toleranceMs = 1;
        compare(o.c.toleranceMs, 2, "never under 2 ms");
        o.c.toleranceMs = 500;
        compare(o.c.toleranceMs, o.c.maximumToleranceMs);
        compare(o.c.maximumToleranceMs, 250, "the slider runs up to 250 ms");
        compare(slider.to, 250);
        o.c.toleranceMs = 250;
        const fresh = createTemporaryObject(otherControllerComponent, testCase);
        compare(fresh.toleranceMs, 250, "a saved 250 ms is read back as 250 ms, not clamped down");
        o.c.toleranceMs = 20;
    }

    Component {
        id: otherControllerComponent
        CueAlignmentController {}
    }

    // The tolerance is saved for the whole run of this file: a test that
    // fails half way must not leave its own for the tests after it.
    function cleanup() {
        const controller = createTemporaryObject(otherControllerComponent, testCase);
        controller.toleranceMs = 20;
    }

    // A tolerance saved elsewhere while changes are staged here does not
    // reach this page with its next read of the stick (after a save that
    // left some staged, say): what is staged stays listed as it was staged.
    // With nothing staged, the next read takes it.
    function test_aReadUnderStagedChangesKeepsTheirTolerance() {
        const stick = freshStick();
        const o = openOn(stick);
        o.c.toleranceMs = 100;
        const index = key => rows(o.c).findIndex(row => row.key === key);
        o.c.setTicked(index("rekordbox:102"), true);
        o.c.setTicked(index("engine:107"), true);
        const stage = findChild(o.page, "stageButton");
        mouseClick(stage);
        compare(o.c.stagedCount, 2);
        const stagedRows = JSON.stringify(rows(o.c));

        const other = createTemporaryObject(otherControllerComponent, testCase);
        other.toleranceMs = 10;
        compare(other.toleranceMs, 10, "saved from outside");
        o.c.scan(stick + "/PIONEER", stick + "/Engine Library");
        tryVerify(() => o.c.checked && !o.c.busy, 120000, "read again");
        compare(o.c.toleranceMs, 100);
        compare(o.c.stagedCount, 2);
        compare(JSON.stringify(rows(o.c)), stagedRows);

        mouseClick(stage);
        compare(o.c.stagedCount, 0, "Unstage");
        o.c.scan(stick + "/PIONEER", stick + "/Engine Library");
        tryVerify(() => o.c.checked && !o.c.busy && o.c.toleranceMs === 10, 120000,
                  "with nothing staged the saved tolerance is taken");
        o.c.toleranceMs = 20;
    }

    // Ticked, staged and saved: the listed cue points of the ticked tracks
    // are on their beats when the stick is read again, in rekordbox's
    // analysis file and in Engine's row, and what was not ticked is as it
    // was. Staged, the tolerance and the ticks hold still; Unstage takes
    // it back with nothing written.
    function test_stagedTracksAreAlignedBySave() {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        const before = byKey(o.c);
        const stage = findChild(o.page, "stageButton");
        compare(stage.enabled, false, "nothing ticked");
        const index = key => rows(o.c).findIndex(row => row.key === key);
        o.c.setTicked(index("rekordbox:102"), true);
        o.c.setTicked(index("engine:107"), true);
        compare(o.c.tickedCount, 2);
        compare(stage.text, "Stage Selected");
        mouseClick(stage);
        compare(o.c.stagedCount, 2);
        compare(o.c.errorMessage, "");
        compare(stage.text, "Unstage");
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        compare(session.pendingCount, 2);
        compare(byKey(o.c)["engine:107"].staged, true);
        compare(findChild(o.page, "toleranceSlider").enabled, false, "what is staged was staged at this tolerance");
        o.c.toleranceMs = 10;
        compare(o.c.toleranceMs, 100);

        mouseClick(stage);
        compare(o.c.stagedCount, 0, "Unstage");
        compare(session.pendingCount, 0);
        compare(o.c.tickedCount, 2, "the ticks stay");
        mouseClick(stage);
        compare(session.pendingCount, 2);

        const stick = o.page.rekordboxPath.replace(/\/PIONEER$/, "");
        const rekordboxBefore = stickFixture.cuesOnStick(stick, "rekordbox", "102");
        const engineBefore = stickFixture.cuesOnStick(stick, "engine", "107");
        verify(rekordboxBefore.length > 1 && engineBefore.length > 0, "both rows have cues to compare");

        const summary = saveAndWait(o);
        compare(summary.written, 2, JSON.stringify(summary));

        // On the stick itself, read past every cache: the listed cue point
        // is on its beat (rekordbox's hot cue B 2 ms earlier, Engine's pad
        // on a beat of Engine's own grid, 28 ms later than it was), and
        // every other cue of the two tracks is
        // exactly as it was, with its colour and comment.
        const rekordboxAfter = stickFixture.cuesOnStick(stick, "rekordbox", "102");
        compare(rekordboxAfter.length, rekordboxBefore.length, "no cue lost or gained");
        let moved = 0;
        for (let i = 0; i < rekordboxBefore.length; ++i) {
            const was = rekordboxBefore[i];
            const is = rekordboxAfter[i];
            compare(is.hot, was.hot);
            compare(is.number, was.number);
            compare(is.color, was.color, "cue " + i + " keeps its colour");
            compare(is.comment, was.comment, "cue " + i + " keeps its comment");
            if (is.positionMs !== was.positionMs) {
                ++moved;
                compare(was.hot && was.number === 2, true, "only hot cue B moved: " + JSON.stringify(was));
                // By the 2 ms the page listed, late, so earlier now; the
                // page no longer listing it (below) says it is on a beat.
                const by = was.positionMs - is.positionMs;
                verify(by >= 1.5 && by <= 3, was.positionMs + " to " + is.positionMs);
            }
        }
        compare(moved, 1);
        // OneLibrary's row of the song names the same analysis file, so
        // what a player reads there moved with it; its cue table, which
        // DeviceLibrary does not share, is written to match.
        const oneLibraryRows = stickFixture.oneLibraryRowsOf(stick, "102");
        compare(oneLibraryRows.length, 1);
        compare(JSON.stringify(stickFixture.cuesOnStick(stick, "onelibrary", oneLibraryRows[0])), JSON.stringify(rekordboxAfter));
        const table = stickFixture.oneLibraryCueTable(stick, oneLibraryRows[0]);
        verify(tableHoldsHotCuesOf(table, rekordboxAfter),
               "OneLibrary's cue table has the moved cue: " + JSON.stringify(table) + " against " + JSON.stringify(rekordboxAfter));
        const engineAfter = stickFixture.cuesOnStick(stick, "engine", "107");
        compare(engineAfter.length, engineBefore.length);
        moved = 0;
        for (let i = 0; i < engineBefore.length; ++i) {
            const delta = engineAfter[i].positionMs - engineBefore[i].positionMs;
            if (Math.abs(delta) > 0.01) {
                ++moved;
                compare(engineBefore[i].hot && engineBefore[i].number === 1, true, "only pad 1 moved");
                verify(Math.abs(delta - 28) < 1.5, "28 ms later, onto its beat: " + delta);
            }
            compare(engineAfter[i].color, engineBefore[i].color);
            compare(engineAfter[i].comment, engineBefore[i].comment);
        }
        compare(moved, 1);
        tryVerify(() => o.c.checked && !o.c.busy && o.c.stagedCount === 0, 120000, "read again after the save");
        tryVerify(() => byKey(o.c)["rekordbox:102"] === undefined, 120000, "rekordbox's pad is on its beat");
        const after = byKey(o.c);
        verify(after["engine:107"] === undefined, "Engine's pad is on its beat: " + JSON.stringify(after["engine:107"]));
        for (const key of ["engine:103", "engine:104", "engine:92", "rekordbox:105"]) {
            compare(JSON.stringify(after[key]), JSON.stringify(before[key]), key + " was not ticked and is as it was");
        }
        compare(o.c.tracks.count, 4);
        compare(o.c.tickedCount, 0);
    }

    // Cue points changed on the stick after the page read them, by
    // something else: Save leaves those tracks alone and says so, and
    // what the other program wrote is still there. The list the page
    // holds is the one it read, and would go over it.
    function test_cuesChangedSinceTheScanAreNotWrittenOver() {
        const o = openOn(freshStick());
        const stick = o.page.rekordboxPath.replace(/\/PIONEER$/, "");
        o.c.toleranceMs = 100;
        const index = key => rows(o.c).findIndex(row => row.key === key);
        o.c.setTicked(index("rekordbox:102"), true);
        o.c.setTicked(index("engine:107"), true);
        o.c.setTicked(index("rekordbox:105"), true);
        mouseClick(findChild(o.page, "stageButton"));
        compare(o.c.stagedCount, 3);

        // Behind the page's back: another cue of each of two of them moved.
        verify(stickFixture.moveCueOnStick(stick, "rekordbox", "102", 0, 4000), "rekordbox's first cue moved by 4 s");
        verify(stickFixture.moveCueOnStick(stick, "engine", "107", 0, 4000), "Engine's first cue moved by 4 s");
        const rekordboxOutside = JSON.stringify(stickFixture.cuesOnStick(stick, "rekordbox", "102"));
        const engineOutside = JSON.stringify(stickFixture.cuesOnStick(stick, "engine", "107"));

        const summary = saveAndWait(o);
        compare(summary.written, 1, "only the track that is as it was read: " + JSON.stringify(summary));
        verify(JSON.stringify(summary).indexOf("its cue points changed after they were read") > 0, JSON.stringify(summary));
        compare(JSON.stringify(stickFixture.cuesOnStick(stick, "rekordbox", "102")), rekordboxOutside,
                "rekordbox's row is as the other program left it");
        compare(JSON.stringify(stickFixture.cuesOnStick(stick, "engine", "107")), engineOutside,
                "Engine's row is as the other program left it");
        tryVerify(() => o.c.checked && !o.c.busy && o.c.stagedCount === 0, 120000, "read again after the save");
        verify(byKey(o.c)["rekordbox:105"] === undefined, "the one that was as read is aligned");
    }

    // The read of the stick is one counted bar (#58), on the page's busy
    // overlay: one total announced before anything is counted and never
    // replaced, a count that only goes up and ends on it, and a label for
    // each library read and measured. The plan is the work: each library's
    // measuring takes as many units as it has rows (one when it has none),
    // and the last one ends on the total by its own count, not by the jump
    // the end of the operation makes to it. Also with an Engine library
    // that holds no track, read once already so the catalog cache serves
    // it: what the bar then counts is this page's own measuring. (The
    // cache's own reads of a library without rows are not planned exactly,
    // which is the cache's matter, not this page's.)
    function test_theScanIsOneCountedBar_data() {
        return [{tag: "whole stick", emptyEngine: false},
                {tag: "an Engine library without tracks, catalogs already read", emptyEngine: true}];
    }
    function test_theScanIsOneCountedBar(data) {
        const stick = freshStick();
        const page = createTemporaryObject(pageComponent, testCase, {
            rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        verify(page !== null, "the page must instantiate");
        const c = page.controller;
        const overlay = findChild(page, "alignBusyOverlay");
        verify(overlay !== null);
        // The page scanned as it opened; this one is watched from its start.
        tryVerify(() => c.checked && !c.busy, 120000, "the first read ends");
        // A fresh copy, so the catalogs are read again rather than served.
        const again = freshStick();
        if (data.emptyEngine) {
            verify(stickFixture.emptyEngineLibrary(again), "the copy's Engine library is emptied");
            c.scan(again + "/PIONEER", again + "/Engine Library");
            tryVerify(() => c.checked && !c.busy, 120000, "the catalogs are read once");
        }
        const log = [];
        const shown = [];
        c.scanProgressChanged.connect(() => log.push({current: c.scanCurrent, total: c.scanTotal, label: c.scanLabel}));
        overlay.currentChanged.connect(() => shown.push({current: overlay.current, total: overlay.total}));
        overlay.totalChanged.connect(() => shown.push({current: overlay.current, total: overlay.total}));
        c.scan(again + "/PIONEER", again + "/Engine Library");
        verify(c.busy, "scanning");
        tryVerify(() => c.checked && !c.busy, 120000, "the read ends");
        compare(c.errorMessage, "");

        verify(log.length > 0, "the bar must have moved at all");
        let total = 0;
        let last = 0;
        const labels = [];
        const startOf = {};
        for (let i = 0; i < log.length; ++i) {
            const e = log[i];
            if (total === 0) {
                if (e.total <= 0) {
                    compare(e.current, 0, "nothing is counted before the total is known (state " + i + ")");
                    continue;
                }
                total = e.total;
            }
            compare(e.total, total, "one total, announced once and never replaced (state " + i + ")");
            verify(e.current >= last, "the count never goes back: " + last + " then " + e.current);
            verify(e.current <= total, "and never past the total");
            last = e.current;
            if (labels.indexOf(e.label) < 0) {
                labels.push(e.label);
                startOf[e.label] = e.current;
            }
        }
        verify(total > 0, "a total must have been announced: " + JSON.stringify(log));
        compare(last, total, "the count ends on the total");
        for (const label of ["Measuring DeviceLibrary cue points", "Measuring OneLibrary cue points",
                             "Measuring Engine OS cue points"]) {
            verify(labels.indexOf(label) >= 0, "the bar must name \"" + label + "\"; it named " + JSON.stringify(labels));
        }
        const measuring = [
            {label: "Measuring DeviceLibrary cue points", format: "rekordbox", path: again + "/PIONEER"},
            {label: "Measuring OneLibrary cue points", format: "onelibrary", path: again + "/PIONEER"},
            {label: "Measuring Engine OS cue points", format: "engine", path: again + "/Engine Library"},
        ];
        for (const step of measuring) {
            const rowCount = stickFixture.catalogTrackCount(step.format, step.path);
            verify(rowCount >= 0, step.format + " is counted");
            if (step.format === "engine") {
                compare(rowCount === 0, data.emptyEngine);
            }
            const at = labels.indexOf(step.label);
            const end = at + 1 < labels.length ? startOf[labels[at + 1]] : total;
            compare(end - startOf[step.label], Math.max(1, rowCount),
                    step.label + " takes a unit a row: " + JSON.stringify(labels.map(l => [l, startOf[l]])) + " of " + total);
        }
        verify(shown.some(e => e.total === total && e.current > 0 && e.current < total),
               "the overlay showed the count part way: " + JSON.stringify(shown));
    }

    // A OneLibrary row naming an analysis file of its own is a cue source
    // of its own: it is listed as itself, and aligning the DeviceLibrary
    // row of the same song writes DeviceLibrary's file and leaves
    // OneLibrary's as it was. Aligned in turn, OneLibrary's row gets its
    // own cues onto its beats, the cue only it has where it was, and
    // DeviceLibrary's file is not touched by that.
    function test_aOneLibraryRowWithItsOwnAnalysisIsNotMirroredOver() {
        const stick = freshStick();
        const contentId = stickFixture.giveOneLibraryItsOwnAnalysis(stick, "102");
        verify(contentId.length > 0, "OneLibrary's row of 102 must get a file of its own");
        // OneLibrary's copy now holds one cue DeviceLibrary's does not:
        // its first cue 4 s later, on another click.
        verify(stickFixture.moveCueOnStick(stick, "onelibrary", contentId, 0, 4000), "OneLibrary's first cue moved");
        const oneBefore = stickFixture.cuesOnStick(stick, "onelibrary", contentId);
        const deviceBefore = stickFixture.cuesOnStick(stick, "rekordbox", "102");
        verify(oneBefore.length > 1 && oneBefore.length === deviceBefore.length, JSON.stringify(oneBefore));
        verify(Math.abs(oneBefore[0].positionMs - deviceBefore[0].positionMs - 4000) < 1.5,
               "the two files differ in the first cue: " + JSON.stringify([oneBefore[0], deviceBefore[0]]));

        const o = openOn(stick);
        o.c.toleranceMs = 100;
        const oneKey = "onelibrary:" + contentId;
        const listed = byKey(o.c);
        verify(listed[oneKey] !== undefined, "OneLibrary's row is listed by itself: " + JSON.stringify(Object.keys(listed)));
        compare(listed[oneKey].detail, "Hot cue B 2 ms late");
        verify(listed["rekordbox:102"] !== undefined);
        const index = key => rows(o.c).findIndex(row => row.key === key);

        o.c.setTicked(index("rekordbox:102"), true);
        mouseClick(findChild(o.page, "stageButton"));
        compare(o.c.stagedCount, 1);
        let summary = saveAndWait(o);
        compare(summary.written, 1, JSON.stringify(summary));
        compare(JSON.stringify(stickFixture.cuesOnStick(stick, "onelibrary", contentId)), JSON.stringify(oneBefore),
                "OneLibrary's own file is as it was");
        const deviceAligned = stickFixture.cuesOnStick(stick, "rekordbox", "102");
        compare(deviceAligned.length, deviceBefore.length);
        compare(deviceAligned[0].positionMs, deviceBefore[0].positionMs, "DeviceLibrary's first cue where it was");
        tryVerify(() => o.c.checked && !o.c.busy && o.c.stagedCount === 0, 120000, "read again after the save");
        tryVerify(() => byKey(o.c)["rekordbox:102"] === undefined, 120000, "DeviceLibrary's pad is on its beat");
        verify(byKey(o.c)[oneKey] !== undefined, "OneLibrary's is still off it");

        o.c.setTicked(index(oneKey), true);
        compare(o.c.tickedCount, 1);
        // The save's progress is modal, and a style's exit transition keeps
        // its dimmed backdrop over the page for a moment after the save:
        // the click goes in once it is gone.
        tryVerify(() => !findChild(o.page, "writeProgressDialog").visible, 10000, "the save's progress is gone");
        mouseClick(findChild(o.page, "stageButton"));
        compare(o.c.stagedCount, 1);
        summary = saveAndWait(o);
        compare(summary.written, 1, JSON.stringify(summary));
        const oneAfter = stickFixture.cuesOnStick(stick, "onelibrary", contentId);
        compare(oneAfter.length, oneBefore.length);
        let moved = 0;
        for (let i = 0; i < oneBefore.length; ++i) {
            compare(oneAfter[i].color, oneBefore[i].color, "cue " + i + " keeps its colour");
            compare(oneAfter[i].comment, oneBefore[i].comment, "cue " + i + " keeps its comment");
            if (oneAfter[i].positionMs !== oneBefore[i].positionMs) {
                ++moved;
                compare(oneBefore[i].hot && oneBefore[i].number === 2, true, "only hot cue B moved: " + JSON.stringify(oneBefore[i]));
                const by = oneBefore[i].positionMs - oneAfter[i].positionMs;
                verify(by >= 1.5 && by <= 3, oneBefore[i].positionMs + " to " + oneAfter[i].positionMs);
            }
        }
        compare(moved, 1);
        compare(JSON.stringify(stickFixture.cuesOnStick(stick, "rekordbox", "102")), JSON.stringify(deviceAligned),
                "DeviceLibrary's file is not touched by OneLibrary's alignment");
        tryVerify(() => o.c.checked && !o.c.busy && o.c.stagedCount === 0, 120000, "read again after the second save");
        tryVerify(() => byKey(o.c)[oneKey] === undefined, 120000, "OneLibrary's pad is on its beat");
    }

    // Whether a OneLibrary row's cue table holds the hot cues `file` holds
    // (the analysis file's as cuesOnStick reads it), each within a
    // millisecond: the table keeps microseconds, the file milliseconds.
    function tableHoldsHotCuesOf(table, file) {
        const hot = file.filter(cue => cue.hot && !cue.loop);
        const tableHot = table.filter(cue => cue.hot && !cue.loop);
        return hot.length > 0 && hot.length === tableHot.length
            && hot.every(cue => tableHot.some(t => t.number === cue.number && Math.abs(t.positionMs - cue.positionMs) < 1));
    }

    // Two OneLibrary rows for one song (exports do list a file twice):
    // the first names DeviceLibrary's analysis file, the second a copy of
    // its own whose first cue only it has, 4 s later on another click. The
    // page lists DeviceLibrary's row and the second OneLibrary row, the
    // first being DeviceLibrary's in another catalog.
    function twoOneLibraryRows() {
        const stick = freshStick();
        const ids = stickFixture.addOneLibraryRowWithItsOwnAnalysis(stick, "102");
        verify(ids.shared !== undefined && ids.own !== undefined && ids.shared.length > 0 && ids.own.length > 0,
               "OneLibrary gets a second row of 102 with files of its own: " + JSON.stringify(ids));
        compare(JSON.stringify(stickFixture.oneLibraryRowsOf(stick, "102").sort()), JSON.stringify([ids.shared, ids.own].sort()));
        verify(stickFixture.moveCueOnStick(stick, "onelibrary", ids.own, 0, 4000), "the second row's first cue moved");
        const device = stickFixture.cuesOnStick(stick, "rekordbox", "102");
        verify(JSON.stringify(stickFixture.cuesOnStick(stick, "onelibrary", ids.shared)) === JSON.stringify(device),
               "the first row reads DeviceLibrary's file");
        const own = stickFixture.cuesOnStick(stick, "onelibrary", ids.own);
        verify(Math.abs(own[0].positionMs - device[0].positionMs - 4000) < 1.5, JSON.stringify([own[0], device[0]]));
        const o = openOn(stick);
        o.c.toleranceMs = 100;
        const listed = byKey(o.c);
        verify(listed["rekordbox:102"] !== undefined && listed["onelibrary:" + ids.own] !== undefined
               && listed["onelibrary:" + ids.shared] === undefined, JSON.stringify(Object.keys(listed)));
        const ownTable = stickFixture.oneLibraryCueTable(stick, ids.own);
        verify(ownTable.length > 0, "the second row has cue table rows of its own to keep");
        return {stick: stick, ids: ids, o: o, device: device, own: own, ownTable: ownTable};
    }

    // Only the cue at `index` of `after` differs from `before`, by 1.5 to
    // 3 ms earlier (hot cue B, 2 ms late), and every other cue is exact.
    function verifyOnlyHotCueBMoved(before, after, what) {
        compare(after.length, before.length, what);
        let moved = 0;
        for (let i = 0; i < before.length; ++i) {
            if (after[i].positionMs !== before[i].positionMs) {
                ++moved;
                compare(before[i].hot && before[i].number === 2, true, what + ": only hot cue B moved: " + JSON.stringify(before[i]));
                const by = before[i].positionMs - after[i].positionMs;
                verify(by >= 1.5 && by <= 3, what + ": " + before[i].positionMs + " to " + after[i].positionMs);
            }
        }
        compare(moved, 1, what);
    }

    // Aligning DeviceLibrary's row of a song OneLibrary lists twice: the
    // OneLibrary row sharing DeviceLibrary's analysis file gets the moved
    // cue in its cue table too, and the row with files of its own is left
    // as it was, file and table.
    function test_aSharedOneLibraryRowIsMirroredBesideOneWithItsOwnFiles() {
        const t = twoOneLibraryRows();
        const index = key => rows(t.o.c).findIndex(row => row.key === key);
        t.o.c.setTicked(index("rekordbox:102"), true);
        mouseClick(findChild(t.o.page, "stageButton"));
        compare(t.o.c.stagedCount, 1);
        const summary = saveAndWait(t.o);
        compare(summary.written, 1, JSON.stringify(summary));
        const device = stickFixture.cuesOnStick(t.stick, "rekordbox", "102");
        verifyOnlyHotCueBMoved(t.device, device, "DeviceLibrary's file");
        const table = stickFixture.oneLibraryCueTable(t.stick, t.ids.shared);
        verify(tableHoldsHotCuesOf(table, device),
               "the shared row's cue table has the aligned cues: " + JSON.stringify(table) + " against " + JSON.stringify(device));
        compare(JSON.stringify(stickFixture.cuesOnStick(t.stick, "onelibrary", t.ids.own)), JSON.stringify(t.own),
                "the other row's own file is as it was");
        compare(JSON.stringify(stickFixture.oneLibraryCueTable(t.stick, t.ids.own)), JSON.stringify(t.ownTable),
                "and its cue table");
    }

    // A second OneLibrary row naming DeviceLibrary's analysis file, its
    // path spelt another way (in capitals beside the exact spelling, or
    // in a folder no fold makes the same): the page hides it by the file
    // it names, as the first, so aligning DeviceLibrary's row has to
    // reach its cue table by that file too, or nothing would.
    function test_aRowNamingDeviceLibrarysFileUnderAnotherPathIsMirrored_data() {
        return [{tag: "capitals", path: p => p.toUpperCase()},
                {tag: "another folder", path: p => "/Contents/Elsewhere/" + p.split("/").pop()}];
    }
    function test_aRowNamingDeviceLibrarysFileUnderAnotherPathIsMirrored(data) {
        const stick = freshStick();
        const shared = stickFixture.oneLibraryRowsOf(stick, "102");
        compare(shared.length, 1, "OneLibrary lists 102 once");
        const twin = stickFixture.addOneLibraryRowSharingItsFile(stick, shared[0]);
        verify(twin.length > 0, "a second row naming the same file");
        const path = stickFixture.oneLibraryPath(stick, twin);
        verify(path.length > 0 && stickFixture.setOneLibraryPath(stick, twin, data.path(path)), "its path spelt another way");
        const deviceBefore = stickFixture.cuesOnStick(stick, "rekordbox", "102");

        const o = openOn(stick);
        o.c.toleranceMs = 100;
        const listed = byKey(o.c);
        verify(listed["rekordbox:102"] !== undefined && listed["onelibrary:" + shared[0]] === undefined
               && listed["onelibrary:" + twin] === undefined, JSON.stringify(Object.keys(listed)));
        const index = key => rows(o.c).findIndex(row => row.key === key);
        o.c.setTicked(index("rekordbox:102"), true);
        mouseClick(findChild(o.page, "stageButton"));
        compare(o.c.stagedCount, 1);
        const summary = saveAndWait(o);
        compare(summary.written, 1, JSON.stringify(summary));

        const device = stickFixture.cuesOnStick(stick, "rekordbox", "102");
        verifyOnlyHotCueBMoved(deviceBefore, device, "DeviceLibrary's file");
        for (const id of [shared[0], twin]) {
            const table = stickFixture.oneLibraryCueTable(stick, id);
            verify(tableHoldsHotCuesOf(table, device),
                   id + "'s cue table has the aligned cues: " + JSON.stringify(table) + " against " + JSON.stringify(device));
        }
    }

    // Both staged in one save: each row's own file and table gets its own
    // list, DeviceLibrary's file never the other row's.
    function test_eachOneLibraryRowOfASongWritesOnlyItsOwnFile() {
        const t = twoOneLibraryRows();
        const ownKey = "onelibrary:" + t.ids.own;
        const index = key => rows(t.o.c).findIndex(row => row.key === key);
        t.o.c.setTicked(index("rekordbox:102"), true);
        t.o.c.setTicked(index(ownKey), true);
        mouseClick(findChild(t.o.page, "stageButton"));
        compare(t.o.c.stagedCount, 2);
        const summary = saveAndWait(t.o);
        compare(summary.written, 2, JSON.stringify(summary));
        const device = stickFixture.cuesOnStick(t.stick, "rekordbox", "102");
        verifyOnlyHotCueBMoved(t.device, device, "DeviceLibrary's file");
        const own = stickFixture.cuesOnStick(t.stick, "onelibrary", t.ids.own);
        verifyOnlyHotCueBMoved(t.own, own, "the second row's own file");
        verify(tableHoldsHotCuesOf(stickFixture.oneLibraryCueTable(t.stick, t.ids.shared), device),
               "the shared row's table follows DeviceLibrary's file");
        verify(tableHoldsHotCuesOf(stickFixture.oneLibraryCueTable(t.stick, t.ids.own), own),
               "the second row's table follows its own file");
        tryVerify(() => t.o.c.checked && !t.o.c.busy && t.o.c.stagedCount === 0, 120000, "read again after the save");
        tryVerify(() => byKey(t.o.c)[ownKey] === undefined && byKey(t.o.c)["rekordbox:102"] === undefined, 120000,
                  "both on their beats");
    }

    // Two OneLibrary rows of one song naming one analysis file that no
    // DeviceLibrary row names are one cue source, as a DeviceLibrary row
    // and the OneLibrary rows sharing its file are: listed once, and
    // aligned once, the file and the cue table of each row.
    function test_oneLibraryRowsSharingAFileAreAlignedAsOne() {
        const stick = freshStick();
        const first = stickFixture.giveOneLibraryItsOwnAnalysis(stick, "102");
        verify(first.length > 0, "OneLibrary's row of 102 gets a file of its own");
        const second = stickFixture.addOneLibraryRowSharingItsFile(stick, first);
        verify(second.length > 0, "and a second row naming that same file");
        const fileBefore = stickFixture.cuesOnStick(stick, "onelibrary", first);
        compare(JSON.stringify(stickFixture.cuesOnStick(stick, "onelibrary", second)), JSON.stringify(fileBefore));
        const deviceBefore = stickFixture.cuesOnStick(stick, "rekordbox", "102");
        for (const id of [first, second]) {
            const table = stickFixture.oneLibraryCueTable(stick, id);
            verify(table.length > 0 && tableHoldsHotCuesOf(table, fileBefore), id + "'s table starts as the file: " + JSON.stringify(table));
        }

        const o = openOn(stick);
        o.c.toleranceMs = 100;
        const listed = Object.keys(byKey(o.c)).filter(key => key === "onelibrary:" + first || key === "onelibrary:" + second);
        compare(JSON.stringify(listed), JSON.stringify(["onelibrary:" + first]), "the two rows are listed once, as the first");
        const index = key => rows(o.c).findIndex(row => row.key === key);
        o.c.setTicked(index(listed[0]), true);
        mouseClick(findChild(o.page, "stageButton"));
        compare(o.c.stagedCount, 1);
        const summary = saveAndWait(o);
        compare(summary.written, 1, JSON.stringify(summary));

        const fileAfter = stickFixture.cuesOnStick(stick, "onelibrary", first);
        verifyOnlyHotCueBMoved(fileBefore, fileAfter, "the shared file");
        for (const id of [first, second]) {
            const table = stickFixture.oneLibraryCueTable(stick, id);
            verify(tableHoldsHotCuesOf(table, fileAfter),
                   id + "'s cue table holds the aligned cues: " + JSON.stringify(table) + " against " + JSON.stringify(fileAfter));
        }
        compare(JSON.stringify(stickFixture.cuesOnStick(stick, "rekordbox", "102")), JSON.stringify(deviceBefore),
                "DeviceLibrary's own file is not touched");
    }

    // An Engine pad that has no colour, moved onto its beat, still has
    // none, and one Engine keeps black stays black: the pad's default
    // colour is for a cue copied in from rekordbox, not for one Engine
    // already holds.
    function test_anEngineCueKeepsItsColourOrItsLackOfOne_data() {
        return [{tag: "no colour", colour: ""}, {tag: "black", colour: "#000000"}];
    }
    function test_anEngineCueKeepsItsColourOrItsLackOfOne(data) {
        const stick = freshStick();
        verify(stickFixture.setEngineHotCueColours(stick, "107", data.colour), "Engine's row 107 has hot cues to colour");
        const before = stickFixture.cuesOnStick(stick, "engine", "107");
        const hotBefore = before.filter(cue => cue.hot && !cue.loop);
        verify(hotBefore.length > 0 && hotBefore.every(cue => cue.color === data.colour), JSON.stringify(before));

        const o = openOn(stick);
        o.c.toleranceMs = 100;
        const index = key => rows(o.c).findIndex(row => row.key === key);
        verify(index("engine:107") >= 0, "Engine's pad 1 is listed");
        o.c.setTicked(index("engine:107"), true);
        mouseClick(findChild(o.page, "stageButton"));
        compare(o.c.stagedCount, 1);
        const summary = saveAndWait(o);
        compare(summary.written, 1, JSON.stringify(summary));

        const after = stickFixture.cuesOnStick(stick, "engine", "107");
        compare(after.length, before.length);
        let moved = 0;
        for (let i = 0; i < before.length; ++i) {
            compare(after[i].color, before[i].color, "cue " + i + " keeps its colour, or its lack of one");
            if (Math.abs(after[i].positionMs - before[i].positionMs) > 0.01) {
                ++moved;
            }
        }
        compare(moved, 1, "pad 1 moved onto its beat");
    }

    function test_theSaveButtonSaysAlign() {
        const page = createTemporaryObject(pageComponent, testCase, {
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER", enginePath: "/nonexistent/TESTSTICK/Engine Library"});
        verify(page !== null, "the page must instantiate");
        compare(findChild(page, "saveOverlay").label, "Align");
        tryVerify(() => !page.controller.busy, 30000);
        compare(page.controller.tracks.count, 0);
    }

    // Only what the page reads, for a long list of rows to tab through.
    Component {
        id: fakeControllerComponent
        QtObject {
            property bool busy: false
            property bool writing: false
            property bool checked: true
            property int stagedCount: 0
            property int toleranceMs: 20
            property int maximumToleranceMs: 500
            property int cuePointCount: 60
            property int tickableCount: 60
            property int tickedCount: 0
            property int tracksMeasured: 60
            property string errorMessage: ""
            property int scanCurrent: 0
            property int scanTotal: 0
            property string scanLabel: ""
            property var tracks: ListModel {}
            function scan(a, b) {}
            function cancelScan() {}
            function setTicked(i, t) {}
            function tickAll(t) {}
            function stage() {}
            function unstage() {}
        }
    }

    // A stand-in button created after the page, so it sits after the
    // list in the window's focus chain: Shift+Tab from it is the keyboard
    // coming into the list from below.
    Component {
        id: belowButtonComponent
        Button { objectName: "belowListButton"; text: "Below the list" }
    }

    function fakeTrackRow(i, sameOffset) {
        return {key: "engine:" + i, format: "engine", title: "Track " + i, artist: "An artist",
                offCount: 1, largestOffMs: 3, detail: "Pad 1 3 ms late", sameOffset: sameOffset,
                libraryOffset: false, ticked: false, staged: false};
    }

    // Tab and Shift+Tab reach every row of a list longer than the page,
    // in order, with the focused control checked after every key press
    // and fully in view, and at either end the focus leaves the list
    // (#268).
    function test_tabWalksEveryRowOfALongList() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 60; ++i) {
            fake.tracks.append(fakeTrackRow(i, false));
        }
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controllerForTesting: fake,
                                            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER",
                                            enginePath: "/nonexistent/TESTSTICK/Engine Library"});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "alignList");
        verify(list !== null);
        tryVerify(() => list.count === 60 && list.contentHeight > list.height + 1, 5000, "a long list");
        tryVerify(() => list.itemAtIndex(0) !== null, 2000, "the first row is made");
        const expected = [];
        for (let i = 0; i < 60; ++i) {
            expected.push({row: i, name: "rowTick"});
        }
        TabWalk.walkSequence(testCase, list, expected, 1);
        TabWalk.tabOut(testCase, list, 1, "Tab after the last row leaves the list");
        TabWalk.walkSequence(testCase, list, expected.slice().reverse(), -1);
        TabWalk.tabOut(testCase, list, -1, "Shift+Tab before the first row leaves the list");
        page.destroy();
        wait(0);
    }

    // Tracks whose cue points are all off by the same amount have their
    // tick disabled and are passed over, without being made only to be
    // looked at (#268).
    function test_tabSkipsRowsWithNoUsableControl() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 60; ++i) {
            fake.tracks.append(fakeTrackRow(i, i % 3 !== 0));
        }
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controllerForTesting: fake,
                                            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER",
                                            enginePath: "/nonexistent/TESTSTICK/Engine Library"});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "alignList");
        verify(list !== null);
        tryVerify(() => list.count === 60 && list.contentHeight > list.height + 1, 5000, "a long list");
        tryVerify(() => list.itemAtIndex(0) !== null, 2000, "the first row is made");
        const expected = [];
        for (let i = 0; i < 60; i += 3) {
            expected.push({row: i, name: "rowTick"});
        }
        TabWalk.walkSequence(testCase, list, expected, 1);
        TabWalk.tabOut(testCase, list, 1, "Tab after the last usable row leaves the list");
        TabWalk.walkSequence(testCase, list, expected.slice().reverse(), -1);
        TabWalk.tabOut(testCase, list, -1, "Shift+Tab before the first usable row leaves the list");
        page.destroy();
        wait(0);
    }

    // Coming in from outside: Tab from the control above the list lands
    // on the first usable row and Shift+Tab from a control below it on
    // the last, wherever the list is scrolled to (#268).
    function test_tabEntersTheListFromOutsideAtEitherEnd() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 60; ++i) {
            fake.tracks.append(fakeTrackRow(i, false));
        }
        fake.tickedCount = 60;
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controllerForTesting: fake,
                                            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER",
                                            enginePath: "/nonexistent/TESTSTICK/Engine Library"});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "alignList");
        verify(list !== null);
        tryVerify(() => list.count === 60 && list.contentHeight > list.height + 1, 5000, "a long list");
        tryVerify(() => list.itemAtIndex(0) !== null, 2000, "the first row is made");
        const above = TabWalk.findButton(page, "Stage Selected");
        verify(above !== null && above.visible && above.enabled, "the control above the list");
        const below = createTemporaryObject(belowButtonComponent, testCase, {});
        verify(below !== null);
        const firstBox = () => findChild(list.itemAtIndex(0), "rowTick");
        const lastBox = () => findChild(list.itemAtIndex(59), "rowTick");

        list.positionViewAtBeginning();
        tryVerify(() => list.atYBeginning, 2000, "the list at the top");
        TabWalk.enterFromAbove(testCase, list, above, () => firstBox());
        TabWalk.enterFromBelow(testCase, list, below, () => lastBox());

        list.positionViewAtIndex(list.count - 1, ListView.End);
        tryVerify(() => list.contentY > 0, 2000, "the list scrolled to the end");
        TabWalk.enterFromAbove(testCase, list, above, () => firstBox());
        TabWalk.enterFromBelow(testCase, list, below, () => lastBox());

        page.destroy();
        wait(0);
    }
}
