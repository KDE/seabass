// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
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

    // Bound as Main.qml binds the app's one player, for the waveforms of
    // the open rows' tiles.
    PlaybackController {
        id: realPlayback
        writePlaces: EditSessionRegistry.writePlaces
    }

    function openOn(stick, withPlayer) {
        const libraryId = EditSessionRegistry.libraryIdForPath(stick + "/PIONEER");
        if (EditSessionRegistry.hasSession(libraryId)) {
            EditSessionRegistry.closeSession(libraryId);
        }
        const page = createTemporaryObject(pageComponent, testCase, {
            rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library",
            playbackController: withPlayer === true ? realPlayback : null});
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
        // Ticked is staged (#225), and what is staged holds the tolerance.
        compare(slider.enabled, false);
        o.c.tickAll(false);
        compare(o.c.tickedCount, 0);
        compare(slider.enabled, true);

        // By the slider itself, a step at a time.
        slider.forceActiveFocus();
        keyClick(Qt.Key_Left);
        compare(o.c.toleranceMs, 29);
        compare(label.text, "29 ms");
        o.c.toleranceMs = 27;
        compare(JSON.stringify(Object.keys(byKey(o.c)).sort()), JSON.stringify(["engine:92", "rekordbox:102", "rekordbox:105"]),
                "the pad 28 ms off is past the tolerance now");
        o.c.toleranceMs = 30;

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
        SystemFontMetrics.generalPointSizeOverride = 0;
        realPlayback.stop();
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
        compare(o.c.stagedCount, 2, "ticked is staged");
        const stagedRows = JSON.stringify(rows(o.c));

        const other = createTemporaryObject(otherControllerComponent, testCase);
        other.toleranceMs = 10;
        compare(other.toleranceMs, 10, "saved from outside");
        o.c.scan(stick + "/PIONEER", stick + "/Engine Library");
        tryVerify(() => o.c.checked && !o.c.busy, 120000, "read again");
        compare(o.c.toleranceMs, 100);
        compare(o.c.stagedCount, 2);
        compare(JSON.stringify(rows(o.c)), stagedRows);

        mouseClick(findChild(o.page, "selectNoneButton"));
        compare(o.c.stagedCount, 0, "Select None");
        o.c.scan(stick + "/PIONEER", stick + "/Engine Library");
        tryVerify(() => o.c.checked && !o.c.busy && o.c.toleranceMs === 10, 120000,
                  "with nothing staged the saved tolerance is taken");
        o.c.toleranceMs = 20;
    }

    // Ticked, staged and saved: the listed cue points of the ticked tracks
    // are on their beats when the stick is read again, in rekordbox's
    // analysis file and in Engine's row, and what was not ticked is as it
    // was. Staged, the tolerance holds still; Select None takes it back
    // with nothing written.
    function test_stagedTracksAreAlignedBySave() {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        const before = byKey(o.c);
        const selectNone = findChild(o.page, "selectNoneButton");
        compare(selectNone.enabled, false, "nothing staged");
        const index = key => rows(o.c).findIndex(row => row.key === key);
        o.c.setTicked(index("rekordbox:102"), true);
        o.c.setTicked(index("engine:107"), true);
        compare(o.c.tickedCount, 2);
        compare(o.c.stagedCount, 2);
        compare(o.c.errorMessage, "");
        compare(selectNone.enabled, true);
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        compare(session.pendingCount, 2);
        compare(byKey(o.c)["engine:107"].staged, true);
        compare(findChild(o.page, "toleranceSlider").enabled, false, "what is staged was staged at this tolerance");
        o.c.toleranceMs = 10;
        compare(o.c.toleranceMs, 100);

        mouseClick(selectNone);
        compare(o.c.stagedCount, 0, "Select None");
        compare(session.pendingCount, 0);
        compare(o.c.tickedCount, 0, "and unticked");
        o.c.setTicked(index("rekordbox:102"), true);
        o.c.setTicked(index("engine:107"), true);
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
        compare(o.c.stagedCount, 3);

        // Behind the page's back: another cue of each of two of them moved.
        verify(stickFixture.moveCueOnStick(stick, "rekordbox", "102", 0, 4000), "rekordbox's first cue moved by 4 s");
        verify(stickFixture.moveCueOnStick(stick, "engine", "107", 0, 4000), "Engine's first cue moved by 4 s");
        const rekordboxOutside = JSON.stringify(stickFixture.cuesOnStick(stick, "rekordbox", "102"));
        const engineOutside = JSON.stringify(stickFixture.cuesOnStick(stick, "engine", "107"));

        // As the save ends, before the stick is read again.
        let atOnce = [];
        const look = () => { atOnce = rows(o.c).map(r => r.key); };
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        session.saveFinished.connect(look);
        const summary = saveAndWait(o);
        session.saveFinished.disconnect(look);
        verify(atOnce.indexOf("rekordbox:102") >= 0 && atOnce.indexOf("engine:107") >= 0,
               "the two left alone stay listed: " + atOnce);
        verify(atOnce.indexOf("rekordbox:105") < 0, "the one written does not: " + atOnce);
        compare(summary.written, 1, "only the track that is as it was read: " + JSON.stringify(summary));
        verify(findChild(o.page, "alignSaveReport").text.indexOf("Aligned 1 cue point in 1 track. 2 tracks were skipped.") === 0,
               "the report counts what was written: " + findChild(o.page, "alignSaveReport").text);
        verify(JSON.stringify(summary).indexOf("its cue points changed after they were read") > 0, JSON.stringify(summary));
        compare(JSON.stringify(stickFixture.cuesOnStick(stick, "rekordbox", "102")), rekordboxOutside,
                "rekordbox's row is as the other program left it");
        compare(JSON.stringify(stickFixture.cuesOnStick(stick, "engine", "107")), engineOutside,
                "Engine's row is as the other program left it");
        tryVerify(() => o.c.checked && !o.c.busy && o.c.stagedCount === 0, 120000, "read again after the save");
        verify(byKey(o.c)["rekordbox:105"] === undefined, "the one that was as read is aligned");
        verify(byKey(o.c)["rekordbox:102"] !== undefined && byKey(o.c)["engine:107"] !== undefined,
               "and the two left alone are listed still");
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
                             "Measuring Engine DJ cue points"]) {
            verify(labels.indexOf(label) >= 0, "the bar must name \"" + label + "\"; it named " + JSON.stringify(labels));
        }
        const measuring = [
            {label: "Measuring DeviceLibrary cue points", format: "rekordbox", path: again + "/PIONEER"},
            {label: "Measuring OneLibrary cue points", format: "onelibrary", path: again + "/PIONEER"},
            {label: "Measuring Engine DJ cue points", format: "engine", path: again + "/Engine Library"},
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

        // The save's progress is modal, and a style's exit transition keeps
        // its dimmed backdrop over the page for a moment after the save:
        // the tick goes in once it is gone.
        tryVerify(() => !findChild(o.page, "writeProgressDialog").visible, 10000, "the save's progress is gone");
        o.c.setTicked(index(oneKey), true);
        compare(o.c.tickedCount, 1);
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

    // #203: a row opens to show its listed cues on the beat grid, one tile
    // a cue. The row with the keyboard focus opens with Space or Right and
    // closes with Left; any number of rows are open at once.
    function rowItem(o, key) {
        return findChild(o.page, "alignRow_" + key);
    }
    // The row scrolled to the top of the list and laid out. A click inside
    // an open row goes through showInRow: with a large font the row's
    // waveform can still sit below the list's edge.
    function showRow(o, key) {
        const index = rows(o.c).findIndex(row => row.key === key);
        verify(index >= 0, key + " is listed");
        findChild(o.page, "alignList").positionViewAtIndex(index, ListView.Beginning);
        verify(waitForPolish(testCase.Window.window));
    }
    // The row on the screen, then the list scrolled on until all of item
    // shows: with a large font an open row is taller, and its waveform can
    // sit below the list's edge even with the row's top at the top
    // (macOS at 14 pt), where a click reaches nothing.
    function showInRow(o, key, item) {
        showRow(o, key);
        const list = findChild(o.page, "alignList");
        // The page's own rule: wholly in view and clear of the bottom
        // margin the floating Save button sits over.
        list.scrollBoxIntoView(item);
        verify(waitForPolish(testCase.Window.window));
        const middle = item.mapToItem(list, item.width / 2, item.height / 2);
        verify(middle.y >= 0 && middle.y <= list.height - list.bottomMargin,
               "the item's middle is in view, clear of the bottom margin: y " + middle.y + " of "
               + (list.height - list.bottomMargin));
    }
    function tileOf(o, key) {
        const row = rowItem(o, key);
        return row ? findChild(row, "cueTile_0") : null;
    }

    // Tab goes from a row's tick through the tiles of an open row to the
    // next row's tick, and Shift+Tab back (#225 on top of #268).
    function test_tabWalksTheTickAndTheTilesOfAnOpenRow() {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        const keys = rows(o.c).map(r => r.key);
        verify(keys.length >= 2, "two rows");
        const row = rowItem(o, keys[0]);
        mouseClick(findChild(row, "rowExpander"));
        compare(row.expanded, true);
        const tiles = row.cuePoints.length;
        verify(tiles >= 1, "an open row offers its tiles to Tab");
        const expected = [{row: 0, name: "rowTick"}];
        for (let i = 0; i < tiles; ++i) {
            expected.push({row: 0, name: "cueTile_" + i});
        }
        expected.push({row: 1, name: "rowTick"});
        TabWalk.walkSequence(testCase, o.list, expected, 1);
        TabWalk.walkSequence(testCase, o.list, expected.slice().reverse(), -1);
    }

    // Right on a row's tick opens the row, Left closes it.
    function test_rightAndLeftOnTheTickOpenAndCloseTheRow() {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        const row = rowItem(o, rows(o.c)[0].key);
        const tick = findChild(row, "rowTick");
        tick.forceActiveFocus(Qt.TabFocusReason);
        verify(tick.activeFocus, "the tick has the focus");
        compare(row.expanded, false);
        keyClick(Qt.Key_Right);
        compare(row.expanded, true, "Right on the tick opens the row");
        verify(tick.activeFocus, "and the tick keeps the focus");
        keyClick(Qt.Key_Left);
        compare(row.expanded, false, "Left on the tick closes it");
        verify(tick.activeFocus, "and the tick keeps the focus");
    }

    // The last row open: Tab passes its tiles and then leaves the list (a same-offset last row is skipped),
    // Shift+Tab from below lands on the last tile.
    function test_tabOutOfTheListPassesTheTilesOfAnOpenLastRow() {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        // The last row with a usable tick (a same-offset row is passed over).
        const all = rows(o.c);
        let last = all.length - 1;
        while (last >= 0 && all[last].sameOffset) {
            --last;
        }
        verify(last >= 1, "two usable rows");
        showRow(o, all[last].key);
        const row = rowItem(o, all[last].key);
        verify(row !== null);
        mouseClick(findChild(row, "rowExpander"));
        compare(row.expanded, true);
        verify(waitForPolish(testCase.Window.window));
        const tiles = row.cuePoints.length;
        verify(tiles >= 1, "the last row offers tiles");
        const expected = [{row: last, name: "rowTick"}];
        for (let i = 0; i < tiles; ++i) {
            expected.push({row: last, name: "cueTile_" + i});
        }
        TabWalk.walkSequence(testCase, o.list, expected, 1);
        TabWalk.tabOut(testCase, o.list, 1, "Tab after the last tile of the last row leaves the list");

        const below = createTemporaryObject(belowButtonComponent, testCase, {});
        verify(below !== null);
        below.forceActiveFocus(Qt.OtherFocusReason);
        keyClick(Qt.Key_Backtab, Qt.ShiftModifier);
        const lastTile = findChild(row, "cueTile_" + (tiles - 1));
        verify(lastTile !== null);
        verify(lastTile.activeFocus, "Shift+Tab from below lands on the last tile");
    }

    // Closing a row with the arrow while one of its tiles has the focus
    // must not drop the focus to the window: the row's tick takes it.
    function test_closingARowWithAFocusedTileKeepsTheFocus() {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        const keys = rows(o.c).map(r => r.key);
        verify(keys.length >= 2, "two rows");
        showRow(o, keys[0]);
        const row = rowItem(o, keys[0]);
        const expander = findChild(row, "rowExpander");
        mouseClick(expander);
        compare(row.expanded, true);
        const tile = findChild(row, "cueTile_0");
        verify(tile !== null);
        tile.forceActiveFocus(Qt.TabFocusReason);
        verify(tile.activeFocus, "a tile has the focus");
        verify(waitForPolish(testCase.Window.window));
        mouseClick(expander);
        compare(row.expanded, false, "the arrow closed the row");
        const tick = findChild(row, "rowTick");
        verify(tick.activeFocus, "the focus went to the row's tick");
        keyClick(Qt.Key_Tab);
        const next = findChild(o.list.itemAtIndex(1), "rowTick");
        verify(next !== null && next.activeFocus, "Tab goes on to the next row's tick");
    }

    function test_rowsOpenByArrowAndKeys() {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        const row = rowItem(o, "rekordbox:102");
        verify(row !== null, "the row is there");
        compare(row.expanded, false, "rows start closed");
        compare(tileOf(o, "rekordbox:102"), null, "and hold no tile closed");
        mouseClick(findChild(row, "rowExpander"));
        compare(row.expanded, true, "the arrow opens it");
        verify(tileOf(o, "rekordbox:102") !== null, "open, a tile for its cue");
        compare(tileOf(o, "rekordbox:102").name, "Hot cue B");

        // A row other than that one, with a row after it for Down.
        const keys = rows(o.c).map(r => r.key);
        const other = rowItem(o, keys[0] !== "rekordbox:102" ? keys[0] : keys[1]);
        other.forceActiveFocus();
        keyClick(Qt.Key_Space);
        compare(other.expanded, true, "Space opens the focused row");
        compare(row.expanded, true, "and the other stays open");
        keyClick(Qt.Key_Left);
        compare(other.expanded, false, "Left closes it");
        keyClick(Qt.Key_Right);
        compare(other.expanded, true, "Right opens it");
        keyClick(Qt.Key_Down);
        verify(!other.activeFocus, "Down moves to the next row");
    }

    function test_expandAllOpensEveryRow() {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        const button = findChild(o.page, "expandAllButton");
        verify(button !== null);
        compare(button.text, "Expand All");
        mouseClick(button);
        for (const r of rows(o.c)) {
            verify(o.page.isExpanded(r.key), r.key + " is open");
        }
        compare(button.text, "Collapse All");
        mouseClick(button);
        for (const r of rows(o.c)) {
            verify(!o.page.isExpanded(r.key), r.key + " is closed");
        }
        compare(button.text, "Expand All");
    }

    // A click in a tile places that cue on the beat under the pointer,
    // its own or one or two either side, staged with the Save bar.
    function test_aClickOnABeatStagesThatCue() {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        mouseClick(findChild(rowItem(o, "rekordbox:102"), "rowExpander"));
        const tile = tileOf(o, "rekordbox:102");
        verify(tile !== null);
        const wave = findChild(tile, "tileWaveform");
        verify(wave !== null && wave.width > 0);
        const beats = tile.beats;
        compare(beats.length, 5);
        // The tile on the screen before its place there is read.
        showInRow(o, "rekordbox:102", wave);
        // A little after the beat one later: snapped onto it.
        mouseClick(wave, wave.xAt(beats[3] + 40), wave.height / 2);
        compare(o.c.stagedCount, 1, "staged");
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        compare(session.pendingCount, 1);
        compare(findChild(o.page, "saveOverlay").visible, true, "the Save bar shows it");
        let point = byKey(o.c)["rekordbox:102"].cuePoints[0];
        compare(point.placedBeats, 1);
        compare(point.targetMs, beats[3]);
        // Two beats before its own, once the row has taken in the first.
        verify(waitForPolish(testCase.Window.window));
        mouseClick(wave, wave.xAt(beats[0] + 10), wave.height / 2);
        point = byKey(o.c)["rekordbox:102"].cuePoints[0];
        compare(point.placedBeats, -2);
        compare(session.pendingCount, 1, "re-staged, not added");
        compare(findChild(tile, "tileState").text, "Staged: 2 beats earlier");
    }

    // In a tile Left and Right pick a beat, Enter stages the cue on it,
    // Delete takes it back, Escape goes back to the row.
    function test_keysInATilePickStageAndUnstage() {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        const row = rowItem(o, "rekordbox:102");
        row.forceActiveFocus();
        keyClick(Qt.Key_Right);
        const tile = tileOf(o, "rekordbox:102");
        verify(tile !== null);
        keyClick(Qt.Key_Tab);
        verify(findChild(row, "rowTick").activeFocus, "Tab goes from the row to its tick");
        keyClick(Qt.Key_Tab);
        verify(tile.activeFocus, "and from the tick of an open row into its first tile");
        compare(tile.picked, 0, "its own beat is picked first");
        keyClick(Qt.Key_Right);
        compare(tile.picked, 1);
        compare(row.expanded, true, "Right in a tile picks a beat, it does not touch the row");
        keyClick(Qt.Key_Right);
        keyClick(Qt.Key_Right);
        compare(tile.picked, 2, "never past two beats");
        keyClick(Qt.Key_Left);
        compare(tile.picked, 1);
        compare(o.c.stagedCount, 0, "picking stages nothing");
        keyClick(Qt.Key_Return);
        compare(o.c.stagedCount, 1, "Enter stages");
        compare(byKey(o.c)["rekordbox:102"].cuePoints[0].placedBeats, 1);
        keyClick(Qt.Key_Delete);
        compare(o.c.stagedCount, 0, "Delete unstages");
        keyClick(Qt.Key_Escape);
        verify(row.activeFocus, "Escape goes back to the row");
        keyClick(Qt.Key_Left);
        compare(row.expanded, false, "where Left closes it");
    }

    // The zoom shows the picked beat alone, so a few milliseconds show.
    function test_theZoomShowsOneBeat() {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        mouseClick(findChild(rowItem(o, "rekordbox:102"), "rowExpander"));
        const tile = tileOf(o, "rekordbox:102");
        const wave = findChild(tile, "tileWaveform");
        const beatMs = tile.beats[3] - tile.beats[2];
        verify(Math.abs(wave.viewSpanMs - 4 * beatMs) < 1, "four beats: " + wave.viewSpanMs);
        verify(waitForPolish(testCase.Window.window));
        findChild(tile, "tileZoom").currentIndex = 1;
        compare(tile.zoomed, true);
        verify(Math.abs(wave.viewSpanMs - beatMs) < 1, "one beat: " + wave.viewSpanMs);
        verify(wave.viewStartMs < tile.beats[2] && wave.viewStartMs + wave.viewSpanMs > tile.beats[2], "round its beat");
        // Zoomed, a click anywhere still snaps to the beat shown.
        showInRow(o, "rekordbox:102", wave);
        mouseClick(wave, 4, wave.height / 2);
        compare(byKey(o.c)["rekordbox:102"].cuePoints[0].placedBeats, 0);
        compare(o.c.stagedCount, 1);
    }

    // The open rows as the DJ sees them, with the waveforms the player
    // reads: one cue placed a beat later and staged, one tile picked by
    // keys, then one zoomed to a beat. Saved as pictures when the lane
    // has a screenshot directory.
    // At the system font size of the machine, and at 14 pt: with a larger
    // font the rows are taller and the second row's tile starts below the
    // list's edge (mekka's 12 pt Noto Sans put it 5 px under), where a
    // click reaches nothing unless the row is scrolled into view.
    function test_screenshot_openRows_data() {
        return [{tag: "system font", points: 0, suffix: ""}, {tag: "14 pt", points: 14, suffix: "-14pt"}];
    }
    function test_screenshot_openRows(data) {
        SystemFontMetrics.generalPointSizeOverride = data.points;
        const o = openOn(freshStick(), true);
        o.c.toleranceMs = 100;
        mouseClick(findChild(o.page, "expandAllButton"));
        const tile = tileOf(o, "rekordbox:102");
        verify(tile !== null);
        const wave = findChild(tile, "tileWaveform");
        tryVerify(() => wave.beatTicks.length >= 4, 10000, "the player's grid is drawn in the tile");
        showInRow(o, "rekordbox:102", wave);
        mouseClick(wave, wave.xAt(tile.beats[3]), wave.height / 2);
        compare(o.c.stagedCount, 1);
        const other = tileOf(o, "engine:107");
        verify(other !== null);
        other.forceActiveFocus();
        keyClick(Qt.Key_Left);
        waitForRendering(o.page);
        if (typeof screenshotDir !== "undefined" && screenshotDir && screenshotDir.length > 0) {
            grabImage(o.page).save(screenshotDir + "/AlignCuePointsPage-open-rows" + data.suffix + ".png");
        }
        findChild(tile, "tileZoom").currentIndex = 1;
        compare(tile.zoomed, true);
        waitForRendering(o.page);
        if (typeof screenshotDir !== "undefined" && screenshotDir && screenshotDir.length > 0) {
            grabImage(o.page).save(screenshotDir + "/AlignCuePointsPage-zoomed" + data.suffix + ".png");
        }
    }

    // #395: the rows that cannot be aligned come last, under a heading of
    // their own, and look disabled as a whole; their tick still says why on
    // hover, and they still open. A list read again keeps its order and
    // stays where it was scrolled to.
    function test_rowsThatCannotBeAlignedComeLast_data() {
        return [{tag: "normal", width: 880, suffix: ""}, {tag: "narrow", width: 620, suffix: "-narrow"}];
    }
    function test_rowsThatCannotBeAlignedComeLast(data) {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        o.page.width = data.width;
        const all = rows(o.c);
        const firstHeld = all.findIndex((r) => r.sameOffset);
        verify(firstHeld > 0, "both kinds are listed: " + JSON.stringify(all.map((r) => r.sameOffset)));
        all.forEach((r, i) => compare(r.sameOffset, i >= firstHeld, "row " + i + " " + r.key + " in its group"));
        const heldCount = all.length - firstHeld;

        o.list.positionViewAtEnd();
        tryVerify(() => o.list.itemAtIndex(firstHeld) !== null && o.list.itemAtIndex(firstHeld - 1) !== null,
                  5000, "the rows either side of the heading are made");
        waitForRendering(o.page);
        const heading = findChild(o.list, "heldHeading");
        verify(heading !== null && heading.visible && heading.height > 0, "the heading is shown");
        const headingText = findChild(heading, "heldHeadingText");
        compare(headingText.text, "Can't be aligned");
        verify(!headingText.truncated, "the heading is not cut off");
        compare(findChild(heading, "heldHeadingCount").text, String(heldCount));
        const tickableHeading = findChild(o.list, "tickableHeading");
        verify(tickableHeading === null || tickableHeading.height === 0, "the first group has no heading");
        const heldRow = o.list.itemAtIndex(firstHeld);
        const lastTickable = o.list.itemAtIndex(firstHeld - 1);
        verify(heading.mapToItem(o.list.contentItem, 0, 0).y >= lastTickable.y + lastTickable.height - 1
               && heading.mapToItem(o.list.contentItem, 0, heading.height).y <= heldRow.y + 1,
               "the heading sits between the two groups");

        for (const name of ["rowTitle", "rowState", "rowDetail", "rowFormat"]) {
            compare(findChild(heldRow, name).opacity, o.page.heldRowOpacity, name + " of a held row is faint");
            compare(findChild(lastTickable, name).opacity, 1, name + " of a row that can be ticked is not");
        }
        compare(findChild(heldRow, "rowTick").enabled, false);

        // The greyed tick takes no hover; the item around it does, and says why.
        const zone = findChild(heldRow, "rowTickHoverZone");
        mouseMove(zone, zone.width / 2, zone.height / 2);
        tryVerify(() => zone.showsReason, 2000, "hovering the greyed tick shows the reason");
        verify(zone.reason.indexOf("same amount") >= 0 || zone.reason.indexOf("sits apart") >= 0, zone.reason);
        mouseMove(o.page, 1, 1);
        tryVerify(() => !zone.showsReason, 2000);

        waitForRendering(o.page);
        if (typeof screenshotDir !== "undefined" && screenshotDir && screenshotDir.length > 0) {
            grabImage(o.page).save(screenshotDir + "/AlignCuePointsPage-held-last" + data.suffix + ".png");
        }

        // It still opens, by its arrow, and shows its cue points.
        const key = all[firstHeld].key;
        mouseClick(findChild(heldRow, "rowExpander"));
        tryVerify(() => o.page.isExpanded(key), 2000, "the held row opens");
        tryVerify(() => tileOf(o, key) !== null, 5000, "and shows its cue points");

        // Select All leaves the held rows out; the list read again keeps
        // its order and its place.
        const contentY = o.list.contentY;
        mouseClick(findChild(o.page, "selectAllButton"));
        compare(rows(o.c).map((r) => r.key), all.map((r) => r.key), "the order stays");
        rows(o.c).forEach((r) => compare(r.ticked, !r.sameOffset, r.key));
        tryCompare(o.list, "contentY", contentY, 2000, "the list does not jump");
    }

    // #615: in a narrow window the controls above the list wrap or stack,
    // and none of them runs past the page's edge.
    function test_controlsAboveTheListFitANarrowWindow_data() {
        return [{tag: "880", width: 880}, {tag: "620", width: 620}, {tag: "460", width: 460}, {tag: "340", width: 340}];
    }
    function test_controlsAboveTheListFitANarrowWindow(data) {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        o.page.width = data.width;
        waitForPolish(testCase.Window.window);
        waitForRendering(o.page);
        const names = ["alignIntro", "toleranceSlider", "toleranceLabel", "alignSummary", "playlistPicker",
                       "expandAllButton", "selectAllButton", "selectNoneButton"];
        let shown = 0;
        for (const name of names) {
            const item = findChild(o.page, name);
            verify(item !== null, name);
            if (!item.visible) {
                continue;
            }
            ++shown;
            const at = item.mapToItem(o.page, 0, 0);
            verify(at.x >= 0 && at.x + item.width <= o.page.width + 0.5,
                   name + " inside the page at " + data.width + ": " + at.x + " + " + item.width);
            verify(item.width > 0, name + " keeps a width");
        }
        verify(shown >= 7, "the controls are there: " + shown);
        const slider = findChild(o.page, "toleranceSlider");
        verify(slider.width >= Theme.scaled(100) - 0.5, "the slider stays usable: " + slider.width);
        // Each style has its own button widths: the row stacks exactly when
        // Expand All, Select All and Select None do not fit side by side.
        const all = findChild(o.page, "selectAllButton");
        const expand = findChild(o.page, "expandAllButton");
        const row = findChild(o.page, "selectRow");
        const needed = expand.implicitWidth + findChild(o.page, "selectButtons").implicitWidth + Theme.scaled(24);
        compare(row.fits, data.width - 2 * Theme.pageMargin >= needed, "stacks only when the three do not fit");
        if (!row.fits) {
            verify(all.mapToItem(o.page, 0, 0).y > expand.mapToItem(o.page, 0, 0).y + expand.height - 1,
                   "below Expand All");
        }
        waitForRendering(o.page);
        if (data.width < 620 && typeof screenshotDir !== "undefined" && screenshotDir && screenshotDir.length > 0) {
            grabImage(o.page).save(screenshotDir + "/AlignCuePointsPage-narrow-" + data.width + ".png");
        }
    }

    // #225 (2): a click anywhere on the row opens and closes it; its
    // checkbox stays its own.
    function test_aClickOnTheRowOpensIt() {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        const row = rowItem(o, "rekordbox:102");
        verify(row !== null);
        verify(waitForPolish(testCase.Window.window));
        mouseClick(findChild(row, "rowTitle"));
        compare(row.expanded, true, "a click on the title opens it");
        verify(waitForPolish(testCase.Window.window));
        mouseClick(findChild(row, "rowDetail"));
        compare(row.expanded, false, "a click on the detail closes it");
        verify(waitForPolish(testCase.Window.window));
        mouseClick(findChild(row, "rowTick"));
        compare(row.expanded, false, "the checkbox does not open it");
    }

    // #225 (3): the zoom is a combo box, "Zoom:" with "4 beats" and "1 beat".
    function test_theZoomComboSwitchesTheTile() {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        const row = rowItem(o, "rekordbox:102");
        row.forceActiveFocus();
        keyClick(Qt.Key_Right);
        const tile = tileOf(o, "rekordbox:102");
        const combo = findChild(tile, "tileZoom");
        verify(combo !== null);
        compare(findChild(tile, "tileZoomLabel").text, "Zoom:");
        compare(combo.count, 2);
        compare(combo.textAt(0), "4 beats");
        compare(combo.textAt(1), "1 beat");
        compare(combo.currentText, "4 beats", "four beats to start with");
        const wave = findChild(tile, "tileWaveform");
        const beatMs = tile.beats[3] - tile.beats[2];
        combo.currentIndex = 1;
        compare(tile.zoomed, true);
        verify(Math.abs(wave.viewSpanMs - beatMs) < 1, "one beat: " + wave.viewSpanMs);
        tile.forceActiveFocus();
        keyClick(Qt.Key_Z);
        compare(combo.currentText, "4 beats", "Z goes back, and the combo says so");
        verify(Math.abs(wave.viewSpanMs - 4 * beatMs) < 1);
    }

    // #225 (4): Select All stages every cue of every row
    // that can be moved, and the Align count says so.
    function test_selectAllStagesEveryCue() {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        const button = findChild(o.page, "selectAllButton");
        verify(button !== null);
        compare(button.text, "Select All");
        mouseClick(button);
        compare(o.c.stagedCount, o.c.tickableCount);
        compare(o.c.stagedCount, 3);
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        compare(session.pendingCount, 3);
        compare(findChild(o.page, "saveOverlay").pendingCount, 3, "the Align count");
        for (const r of rows(o.c)) {
            compare(r.ticked, !r.sameOffset, r.key);
            for (const point of r.cuePoints) {
                if (!r.sameOffset) {
                    compare(point.targetMs, point.beatMs, r.key + " onto its own beat");
                }
            }
        }
        mouseClick(findChild(o.page, "selectNoneButton"));
        compare(o.c.stagedCount, 0);
        compare(findChild(o.page, "saveOverlay").pendingCount, 0);
    }

    // #225 (5): a cue placed by a click or by keys ticks its row.
    function test_aPlacedCueTicksItsRow() {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        const row = rowItem(o, "rekordbox:102");
        row.forceActiveFocus();
        keyClick(Qt.Key_Right);
        keyClick(Qt.Key_Tab);
        keyClick(Qt.Key_Tab);
        keyClick(Qt.Key_Right);
        keyClick(Qt.Key_Return);
        compare(o.c.stagedCount, 1);
        compare(findChild(row, "rowTick").checked, true, "placed by keys: the row is ticked");
        compare(findChild(o.page, "saveOverlay").pendingCount, 1);
        keyClick(Qt.Key_Delete);
        compare(findChild(row, "rowTick").checked, false, "taken back: unticked");
        const tile = tileOf(o, "rekordbox:102");
        const wave = findChild(tile, "tileWaveform");
        showInRow(o, "rekordbox:102", wave);
        mouseClick(wave, wave.xAt(tile.beats[1]), wave.height / 2);
        compare(findChild(row, "rowTick").checked, true, "placed by a click: ticked");
    }

    // #225 (6): the row's checkbox stages and unstages its cues, and the
    // Align count follows.
    function test_theCheckboxStagesAndUnstages() {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        const row = rowItem(o, "rekordbox:102");
        const tick = findChild(row, "rowTick");
        verify(waitForPolish(testCase.Window.window));
        mouseClick(tick);
        compare(o.c.stagedCount, 1, "ticking stages");
        compare(byKey(o.c)["rekordbox:102"].staged, true);
        compare(findChild(o.page, "saveOverlay").pendingCount, 1, "the Align count");
        const point = byKey(o.c)["rekordbox:102"].cuePoints[0];
        compare(point.targetMs, point.beatMs);
        const other = findChild(rowItem(o, "engine:107"), "rowTick");
        mouseClick(other);
        compare(findChild(o.page, "saveOverlay").pendingCount, 2, "another row ticked while one is staged");
        mouseClick(tick);
        compare(o.c.stagedCount, 1, "unticking unstages");
        compare(tick.checked, false);
        compare(findChild(o.page, "saveOverlay").pendingCount, 1);
    }

    function tickedKeys(o) {
        return rows(o.c).filter(r => r.ticked).map(r => r.key).sort();
    }

    // A checklist: Select All ticks every row that can be, Select None
    // unticks them. A cue placed by hand keeps its place.
    function test_selectAllAndNoneSetTheTicks() {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        const all = findChild(o.page, "selectAllButton");
        const none = findChild(o.page, "selectNoneButton");
        compare(none.enabled, false, "nothing to untick");
        const placed = byKey(o.c)["rekordbox:102"].cuePoints[0];
        verify(o.c.placeCue(rows(o.c).findIndex(r => r.key === "rekordbox:102"), placed.point, 1));
        verify(waitForPolish(testCase.Window.window));
        mouseClick(all);
        compare(tickedKeys(o), ["engine:107", "rekordbox:102", "rekordbox:105"], "every row that can be aligned");
        for (const key of tickedKeys(o)) {
            compare(findChild(rowItem(o, key), "rowTick").checked, true, key + " shows its tick");
        }
        compare(byKey(o.c)["rekordbox:102"].cuePoints[0].placedBeats, 1, "the placed cue keeps its place");
        compare(findChild(o.page, "saveOverlay").pendingCount, 3);
        compare(all.enabled, false, "no more to tick");
        mouseClick(none);
        compare(tickedKeys(o), []);
        compare(findChild(o.page, "saveOverlay").pendingCount, 0);
    }

    // A click opens the row and marks nothing: no highlight, no frame.
    // The frame is the keyboard's.
    function test_aClickHighlightsNothing() {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        const keys = rows(o.c).map(r => r.key);
        const row = rowItem(o, keys[0]);
        verify(waitForPolish(testCase.Window.window));
        mouseClick(findChild(row, "rowTitle"));
        compare(row.expanded, true);
        verify(Qt.colorEqual(row.color, Theme.rowHover), "the open row's own colour: " + row.color);
        compare(row.border.width, 0);
        verify(waitForPolish(testCase.Window.window));
        mouseClick(findChild(row, "rowTitle"));
        mouseMove(o.page, 2, 2);
        tryVerify(() => Qt.colorEqual(row.color, Theme.surface), 2000, "closed, as before it was clicked: " + row.color);
        compare(row.border.width, 0);
        keyClick(Qt.Key_Down);
        compare(rowItem(o, keys[1]).activeFocus, true, "the keys go on from the row clicked");
        compare(rowItem(o, keys[1]).border.width, 2, "framed for the keyboard");
    }

    // Saved, the aligned track leaves the list at once, while the stick is
    // still being read again.
    function test_anAlignedTrackLeavesTheListWithTheSave() {
        const o = openOn(freshStick());
        o.c.toleranceMs = 100;
        o.c.setTicked(rows(o.c).findIndex(r => r.key === "rekordbox:102"), true);
        const before = o.list.count;
        // As the save ends: the read after it has not come in yet.
        let atOnce = -1;
        const look = () => { atOnce = o.list.count; };
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        session.saveFinished.connect(look);
        saveAndWait(o);
        session.saveFinished.disconnect(look);
        compare(atOnce, before - 1, "gone as the save ends");
        tryVerify(() => !o.c.busy, 120000);
        compare(o.list.count, before - 1, "and after the read");
        compare(byKey(o.c)["rekordbox:102"], undefined);
    }

    // #394: a clean Align save still says what it did, under the summary,
    // from what the save wrote: the cue points and tracks aligned, and what
    // stays listed and why. True after the read that follows the save,
    // and gone with the next tick or tolerance.
    function test_aSaveSaysWhatItAligned_data() {
        return [{tag: "with held rows", tolerance: 100,
                 text: "Aligned 3 cue points in 3 tracks. Left as they were: 3 cue points off by the MP3's offset."},
                {tag: "nothing held", tolerance: 20, text: "Aligned 2 cue points in 2 tracks."}];
    }
    function test_aSaveSaysWhatItAligned(data) {
        const o = openInShell(freshStick());
        o.c.toleranceMs = data.tolerance;
        const report = findChild(o.page, "alignSaveReport");
        verify(report !== null);
        compare(report.visible, false, "nothing saved yet");
        mouseClick(findChild(o.page, "selectAllButton"));
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        let summary = null;
        let atOnce = "";
        const done = (result) => { summary = result; atOnce = report.text; };
        session.saveFinished.connect(done);
        mouseClick(findChild(findChild(o.page, "saveOverlay"), "saveButton"));
        tryVerify(() => summary !== null, 120000, "a click on Align writes");
        session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));
        compare(atOnce, data.text, "said as the save ends");
        tryVerify(() => !o.c.busy, 120000, "read again");
        verify(waitForPolish(testCase.Window.window));
        compare(report.text, data.text, "still true after the read");
        compare(report.visible, true);
        compare(report.color, Theme.good);
        verify(report.text.indexOf("\u2014") < 0 && report.text.indexOf("--") < 0);
        if (data.tolerance === 100) {
            if (typeof screenshotDir !== "undefined" && screenshotDir && screenshotDir.length > 0) {
                grabImage(o.shell).save(screenshotDir + "/AlignCuePointsPage-after-save.png");
            }
            o.c.toleranceMs = 90;
            compare(report.visible, false, "a new tolerance takes it away");
        } else {
            o.c.toleranceMs = 100;
            compare(report.text, "", "a new tolerance takes it away");
        }
        closeShell(o);
    }

    // The row's cues on the stick, in the player's shape, `shiftMs` later.
    function playerCuesOf(stick, format, id, shiftMs) {
        return stickFixture.cuesOnStick(stick, format, id).map(cue => ({
            kind: cue.hot ? "hot" : "memory", hotCueNumber: cue.number, positionMs: cue.positionMs + shiftMs,
            isLoop: cue.loop, loopEndMs: cue.loop ? cue.loopEndMs + shiftMs : 0, color: cue.color, comment: cue.comment}));
    }

    // Whether the player holds these cues, in any order.
    function playerHolds(expected) {
        const inOrder = cues => Array.from(cues).sort((a, b) => a.kind.localeCompare(b.kind)
                                                     || a.hotCueNumber - b.hotCueNumber || a.positionMs - b.positionMs);
        const wanted = inOrder(expected);
        const held = inOrder(realPlayback.cues);
        return held.length === wanted.length && wanted.every((cue, i) => held[i].kind === cue.kind
            && held[i].hotCueNumber === cue.hotCueNumber && Math.abs(held[i].positionMs - cue.positionMs) < 0.1);
    }

    // #394: a track loaded in the player shows its cue points where the
    // save put them, whichever row it was loaded from: the one listed, the
    // OneLibrary row hidden behind it, or Engine's. A page hands cue points
    // over on rekordbox's timeline and the player holds them on Engine's,
    // 25.057 ms earlier for this file.
    readonly property string lavcFile: "/Contents/UnknownArtist/UnknownAlbum/beats-B-lavc-44100.mp3"
    readonly property real lavcShiftMs: 25.057
    function test_thePlayersCuesMoveWithTheSave_data() {
        return [{tag: "DeviceLibrary", key: "rekordbox:102", format: "rekordbox", id: "102", moves: true},
                {tag: "OneLibrary", key: "rekordbox:102", format: "onelibrary", id: "", moves: true},
                {tag: "Engine", key: "engine:107", format: "engine", id: "107", moves: true},
                {tag: "the other library", key: "engine:107", format: "rekordbox", id: "102", moves: false}];
    }
    function test_thePlayersCuesMoveWithTheSave(data) {
        const stick = freshStick();
        const id = data.id.length > 0 ? data.id : stickFixture.oneLibraryRowsOf(stick, "102")[0];
        const engine = data.format === "engine";
        const o = openOn(stick, true);
        o.c.toleranceMs = 100;
        const held = () => playerCuesOf(stick, data.format, id, engine ? 0 : -lavcShiftMs);
        const before = held();
        verify(before.length > 0);
        realPlayback.load(data.format, stick + (engine ? "/Engine Library" : "/PIONEER"), id, stick + lavcFile,
                          "T", "A", "", playerCuesOf(stick, data.format, id, engine ? lavcShiftMs : 0), "", false);
        verify(playerHolds(before), "as loaded: " + JSON.stringify(realPlayback.cues));
        o.c.setTicked(rows(o.c).findIndex(r => r.key === data.key), true);
        verify(playerHolds(before), "ticked, not saved");
        const summary = saveAndWait(o);
        compare(summary.written, 1, JSON.stringify(summary));
        const after = held();
        const moved = after.filter((cue, i) => Math.abs(cue.positionMs - before[i].positionMs) > 1.5).length;
        compare(moved, data.moves ? 1 : 0, "on the stick");
        tryVerify(() => playerHolds(after), 30000, "saved: " + JSON.stringify(after));
        tryVerify(() => o.c.checked && !o.c.busy, 120000, "read again after the save");
    }

    // #394: a save that left its one track alone says so.
    function test_aSaveThatSkippedItsOnlyTrackAlignedNothing() {
        const stick = freshStick();
        const o = openOn(stick);
        o.c.toleranceMs = 100;
        o.c.setTicked(rows(o.c).findIndex(r => r.key === "rekordbox:102"), true);
        verify(stickFixture.moveCueOnStick(stick, "rekordbox", "102", 0, 4000), "moved behind the page");
        const summary = saveAndWait(o);
        compare(summary.written, 0, JSON.stringify(summary));
        const text = findChild(o.page, "alignSaveReport").text;
        verify(text.indexOf("No track was aligned. 1 track was skipped.") === 0, text);
        tryVerify(() => o.c.checked && !o.c.busy && o.c.stagedCount === 0, 120000, "read again after the save");
        verify(byKey(o.c)["rekordbox:102"] !== undefined, "and the track is listed still");
    }

    // The picker offers the controller's playlists, hands it the one picked
    // (which tracks that lists: cue_alignment_placement_playlist_test), and
    // says how many ticked tracks are not shown.
    function test_thePlaylistPickerLimitsTheList() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        fake.playlistNames = ["Sets/Friday", "Warm-up"];
        fake.playlistTrackCounts = {"Sets/Friday": 2, "Warm-up": 5};
        for (let i = 0; i < 5; ++i) {
            fake.tracks.append(fakeTrackRow(i, false));
        }
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controllerForTesting: fake,
                                            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER",
                                            enginePath: "/nonexistent/TESTSTICK/Engine Library"});
        const picker = findChild(page, "playlistPicker");
        verify(picker.visible && picker.enabled);
        compare(picker.count, 3);
        compare(picker.displayText, "All tracks");
        if (screenshotDir && screenshotDir.length > 0) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/AlignCuePointsPage-picker.png");
        }
        picker.playlistPicked(2, picker.model[2]);
        compare(fake.playlistName, "Warm-up");
        compare(picker.currentIndex, 2);
        fake.stagedCount = fake.tickedCount = 7;
        fake.hiddenTickedCount = 4;
        compare(picker.enabled, true, "a view: ticks do not hold it");
        verify(findChild(page, "alignSummary").text.endsWith(", 7 ticked (4 not shown)"),
               findChild(page, "alignSummary").text);
        fake.tracks.clear();
        tryCompare(findChild(page, "alignSummary"), "text", "No cue point in \"Warm-up\" is off its beat by 20 ms or less. 4 ticked tracks are not shown.");
        compare(findChild(page, "selectNoneButton").visible, true, "what is ticked can still be unticked");
        picker.playlistPicked(0, picker.model[0]);
        compare(fake.playlistName, "", "All tracks");
        compare(picker.currentIndex, 0);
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
            property int hiddenTickedCount: 0
            property int tracksMeasured: 60
            property string errorMessage: ""
            property string playlistName: ""
            property var playlistNames: []
            property var playlistTrackCounts: ({})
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
                libraryOffset: false, ticked: false, staged: false, sourceId: "", libraryPath: "",
                durationMs: 0, cuePoints: [], changedSinceChosen: false};
    }

    // #425: a track a save left alone says why it is back and not ticked.
    function test_aTrackChangedSinceItWasChosenIsMarked() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase, {tickableCount: 1});
        for (let i = 0; i < 2; ++i) {
            const row = fakeTrackRow(i, false);
            row.changedSinceChosen = i === 1;
            fake.tracks.append(row);
        }
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controllerForTesting: fake,
                                            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER",
                                            enginePath: "/nonexistent/TESTSTICK/Engine Library"});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "alignList");
        tryVerify(() => list.count === 2 && list.itemAtIndex(1) !== null, 5000, "the rows are made");
        compare(findChild(list.itemAtIndex(0), "changedSinceChosenNote").visible, false);
        const note = findChild(list.itemAtIndex(1), "changedSinceChosenNote");
        compare(note.visible, true);
        compare(note.text, "Changed on the stick since you chose it");
        compare(findChild(list.itemAtIndex(1), "rowTick").enabled, true, "and can be ticked on its own");
        page.destroy();
        wait(0);
    }

    // Select All and Select None look alike. Where no row shown can be
    // ticked, the page says why, and what puts it right, instead of
    // offering greyed ticks and buttons alone.
    function test_nothingTickableIsSaid_data() {
        const none = "None of these tracks can be ticked: ";
        return [{tag: "beat grid", library: [false, false],
                 says: none + "each one's cue points are all off by the same amount, so the beat grid is more likely "
                       + "shifted than the cue points misplaced. Analyse the track again, or copy rekordbox's beat "
                       + "grid in Beat Grids & Waveforms."},
                {tag: "MP3 offset", library: [true, true],
                 says: none + "their cue points are off by exactly what the MP3 sits apart in rekordbox and in Engine "
                       + "DJ. Sync Cue Points puts that right; moving them to the nearest beat would not."},
                {tag: "both", library: [true, false],
                 says: none + "some are off by the MP3's offset between rekordbox and Engine DJ, which Sync Cue Points "
                       + "puts right, and the others have every cue point off by the same amount, which points at a "
                       + "shifted beat grid. Each row says which, on a line of its own."},
                {tag: "one", library: [true],
                 says: "This track cannot be ticked: its cue points are off by exactly what the MP3 sits apart in "
                       + "rekordbox and in Engine DJ. Sync Cue Points puts that right; moving them to the nearest beat "
                       + "would not."},
                {tag: "one tickable", library: [true, null], says: ""}];
    }
    function test_nothingTickableIsSaid(data) {
        const fake = createTemporaryObject(fakeControllerComponent, testCase, {tickableCount: 0});
        data.library.forEach((library, i) => {
            const row = fakeTrackRow(i, library !== null);
            row.libraryOffset = library === true;
            fake.tracks.append(row);
        });
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controllerForTesting: fake,
                                            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER",
                                            enginePath: "/nonexistent/TESTSTICK/Engine Library"});
        verify(page !== null, "the page must instantiate");
        tryCompare(findChild(page, "alignList"), "count", data.library.length);
        const note = findChild(page, "alignNothingTickable");
        if (data.says.length === 0) {
            compare(note.visible, false, note.text);
        } else {
            verify(note.visible, "said on the page");
            compare(note.text, data.says);
        }
        compare(findChild(page, "selectAllButton").flat, findChild(page, "selectNoneButton").flat, "the two look alike");
        page.destroy();
        wait(0);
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
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controllerForTesting: fake,
                                            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER",
                                            enginePath: "/nonexistent/TESTSTICK/Engine Library"});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "alignList");
        verify(list !== null);
        tryVerify(() => list.count === 60 && list.contentHeight > list.height + 1, 5000, "a long list");
        tryVerify(() => list.itemAtIndex(0) !== null, 2000, "the first row is made");
        const above = TabWalk.findButton(page, "Select All");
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

    // #393: the page as Main.qml shows it, pushed on the app's stack with
    // the player bar under it and the watermark (the brand mark and the
    // playing track's ring) drawn over it, so a click goes through
    // whatever sits over a row in the app.
    Component {
        id: shellPageComponent
        AlignCuePointsPage { stickLabel: "TESTSTICK" }
    }
    Component {
        id: mainShellComponent
        Item {
            id: shell
            width: testCase.width
            height: testCase.height
            required property var player
            readonly property alias stack: shellStack
            Rectangle {
                anchors.fill: parent
                color: Theme.background
            }
            ColumnLayout {
                anchors.fill: parent
                spacing: 0
                FadeStackView {
                    id: shellStack
                    objectName: "stackView"
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    arriveDuration: 0
                    leaveDuration: 0
                }
                PlayerBar {
                    objectName: "playerBar"
                    Layout.fillWidth: true
                    visible: shell.player.hasTrack
                    controller: shell.player
                }
            }
            WatermarkLayer {
                objectName: "watermarkLayer"
                source: "qrc:/qt/qml/SeabassGui/qml/icons/seabass_mascot.png"
            }
            WatermarkRing {
                objectName: "watermarkRing"
                playbackController: shell.player
            }
        }
    }
    // A player with a track loaded and playing: the bar shows, and so does
    // the ring where a shader runs.
    Component {
        id: loadedPlayerComponent
        QtObject {
            signal seeked()
            property bool hasTrack: true
            property string title: "Click track"
            property string artist: "Seabass"
            property string artworkPath: ""
            property string fallbackArtworkPath: ""
            property real position: 20000
            property real duration: 180000
            property bool playing: true
            property string errorMessage: ""
            property var waveform: []
            property var cues: []
            property int trackSerial: 1
            property int durationSerial: 1
            property real bpm: 120
            property string musicKey: "8A"
            property string currentFormat: "rekordbox"
            function beatTicksAt(durationMs, widthPx) { return []; }
            function togglePlay() {}
            function seek(ms) {}
            function stop() {}
        }
    }
    function openInShell(stick, fake) {
        const libraryId = EditSessionRegistry.libraryIdForPath(stick + "/PIONEER");
        if (EditSessionRegistry.hasSession(libraryId)) {
            EditSessionRegistry.closeSession(libraryId);
        }
        const player = createTemporaryObject(loadedPlayerComponent, testCase);
        const shell = createTemporaryObject(mainShellComponent, testCase, {player: player});
        verify(shell !== null, "the app's frame must instantiate");
        const props = {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library",
                       playbackController: fake ? null : realPlayback};
        if (fake) {
            props.controllerForTesting = fake;
        }
        const page = shell.stack.push(shellPageComponent, props);
        verify(page !== null, "the page must instantiate");
        tryVerify(() => !shell.stack.busy, 5000, "the page has arrived");
        const c = page.controller;
        tryVerify(() => c.checked && !c.busy, 120000, "the stick is measured");
        const bar = findChild(shell, "playerBar");
        verify(bar.visible && bar.height > 0, "the player bar is up");
        verify(page.height < shell.height, "the page is above the bar");
        verify(findChild(shell, "watermarkRing") !== null);
        verify(waitForPolish(testCase.Window.window));
        return {shell: shell, page: page, c: c, libraryId: libraryId, list: findChild(page, "alignList")};
    }
    // The page off the stack before the frame (and a fake controller) go.
    function closeShell(o) {
        o.shell.stack.clear();
        o.shell.destroy();
        wait(0);
    }

    // #393: a real click on a row's tick ticks it, past the player bar and
    // the watermark over the page, and opens nothing. With nothing ticked
    // Align is greyed and says why; a click on it writes nothing. Ticked,
    // it writes the row.
    function test_aClickOnATickTicksItOnThePageAsTheAppShowsIt() {
        const o = openInShell(freshStick());
        o.c.toleranceMs = 100;
        verify(waitForPolish(testCase.Window.window));
        const overlay = findChild(o.page, "saveOverlay");
        const save = findChild(overlay, "saveButton");
        const reason = findChild(overlay, "saveBlockedLabel");
        compare(overlay.visible, true, "Align is there before anything is ticked");
        compare(overlay.canSave, false, "and greyed");
        compare(reason.visible, true, "saying why");
        compare(reason.text, "Tick a track first");
        compare(save.ToolTip.text, "Show the first track that can be ticked");
        mouseClick(save);
        compare(o.c.stagedCount, 0, "a click on it ticks nothing");
        compare(EditSessionRegistry.sessionFor(o.libraryId).pendingCount, 0, "and stages nothing");
        const first = rows(o.c).findIndex(r => !r.sameOffset);
        verify(first >= 0, "a row shown can be ticked");
        tryVerify(() => o.list.itemAtIndex(first) !== null && o.list.itemAtIndex(first).activeFocus, 2000,
                  "the click shows the first row that can be ticked");
        compare(rows(o.c)[first].ticked, false, "and ticks nothing");

        showRow(o, "rekordbox:102");
        const row = rowItem(o, "rekordbox:102");
        const tick = findChild(row, "rowTick");
        compare(tick.enabled, true);
        mouseClick(tick);
        compare(tick.checked, true, "the click ticks it");
        compare(byKey(o.c)["rekordbox:102"].ticked, true);
        compare(o.c.stagedCount, 1);
        compare(row.expanded, false, "the row does not take the tick's click");
        compare(overlay.canSave, true, "Align is enabled");
        compare(reason.visible, false);

        const session = EditSessionRegistry.sessionFor(o.libraryId);
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        mouseClick(save);
        tryVerify(() => summary !== null, 120000, "a click on Align writes it");
        session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));
        tryVerify(() => !o.c.busy, 120000);
        compare(byKey(o.c)["rekordbox:102"], undefined, "aligned, and gone from the list");
        closeShell(o);
    }

    // #393: a held-back row says why on its own line, not only in the
    // tooltip of a tick that takes no hover, and a real click on its tick
    // ticks nothing and opens nothing.
    function test_aHeldRowSaysWhyAndItsTickTakesNoClick() {
        const o = openInShell(freshStick());
        o.c.toleranceMs = 100;
        showRow(o, "engine:103");
        const row = rowItem(o, "engine:103");
        compare(row.sameOffset, true);
        compare(row.libraryOffset, true);
        const why = findChild(row, "rowHeldReason");
        verify(why !== null, "the row has a reason line");
        compare(why.visible, true);
        compare(why.text, "Can't be ticked: off by exactly what this MP3 sits apart in rekordbox and in Engine DJ. "
                + "Sync Cue Points puts that right.");
        const tick = findChild(row, "rowTick");
        compare(tick.enabled, false);
        mouseClick(tick);
        compare(tick.checked, false, "the click ticks nothing");
        compare(o.c.stagedCount, 0);
        compare(row.expanded, false, "and opens nothing");
        compare(findChild(rowItem(o, "rekordbox:102"), "rowHeldReason").visible, false, "a row that can be ticked has none");
        closeShell(o);
    }

    // #393: Select All ticks the rows that can be ticked and no other, and
    // it and Select None look alike.
    function test_selectAllTicksOnlyTheTickableRowsOnThePageAsTheAppShowsIt() {
        const o = openInShell(freshStick());
        o.c.toleranceMs = 100;
        verify(waitForPolish(testCase.Window.window));
        const all = findChild(o.page, "selectAllButton");
        const none = findChild(o.page, "selectNoneButton");
        compare(all.flat, none.flat, "alike");
        compare(all.flat, false);
        compare(String(all).replace(/\(.*$/, "").replace(/_QML.*$/, ""),
                String(none).replace(/\(.*$/, "").replace(/_QML.*$/, ""), "one control");
        mouseClick(all);
        compare(tickedKeys(o), ["engine:107", "rekordbox:102", "rekordbox:105"]);
        for (const r of rows(o.c)) {
            compare(r.ticked, !r.sameOffset, r.key);
        }
        mouseClick(none);
        compare(tickedKeys(o), []);
        closeShell(o);
    }

    // #393: where no row shown can be ticked (here a playlist of held rows,
    // with rows to tick in other playlists), Select All, Select None and
    // Align are greyed, and the page says why. Each row says its own why.
    Component {
        id: recordingFakeComponent
        QtObject {
            property bool busy: false
            property bool writing: false
            property bool checked: true
            property int stagedCount: 0
            property int toleranceMs: 20
            property int maximumToleranceMs: 250
            property int cuePointCount: 2
            property int tickableCount: 2
            property int tickedCount: 0
            property int hiddenTickedCount: 0
            property int tracksMeasured: 6
            property string errorMessage: ""
            property string playlistName: "Warm-up"
            property var playlistNames: ["Warm-up", "Peak"]
            property var playlistTrackCounts: ({"Warm-up": 2, "Peak": 2})
            property int scanCurrent: 0
            property int scanTotal: 0
            property string scanLabel: ""
            property var tracks: ListModel {}
            property var calls: []
            function scan(a, b) {}
            function cancelScan() {}
            function setTicked(i, t) { calls.push("setTicked"); }
            function tickAll(t) { calls.push("tickAll"); }
            function stage() {}
            function unstage() {}
        }
    }
    function test_onlyHeldRowsGreySelectAllAndSayWhy() {
        const fake = createTemporaryObject(recordingFakeComponent, testCase);
        const grid = fakeTrackRow(0, true);
        const mp3 = fakeTrackRow(1, true);
        mp3.libraryOffset = true;
        fake.tracks.append(grid);
        fake.tracks.append(mp3);
        const o = openInShell("/nonexistent/TESTSTICK", fake);
        tryCompare(o.list, "count", 2);
        verify(waitForPolish(testCase.Window.window));
        const all = findChild(o.page, "selectAllButton");
        const none = findChild(o.page, "selectNoneButton");
        compare(all.visible && none.visible, true);
        compare(all.enabled, false, "Select All has nothing shown to tick");
        compare(none.enabled, false, "nor Select None to untick");
        const note = findChild(o.page, "alignNothingTickable");
        compare(note.visible, true, "the page says why");
        verify(note.text.startsWith("None of these tracks can be ticked: "), note.text);
        mouseClick(all);
        mouseClick(none);
        compare(fake.calls, [], "the greyed buttons do nothing");
        const overlay = findChild(o.page, "saveOverlay");
        compare(overlay.visible, true);
        compare(overlay.canSave, false);
        compare(findChild(overlay, "saveBlockedLabel").text, "Nothing here can be aligned");
        compare(findChild(overlay, "saveButton").ToolTip.text, "No track shown can be ticked: each row says why.");
        mouseClick(findChild(overlay, "saveButton"));
        compare(fake.calls, []);
        const gridRow = findChild(o.page, "alignRow_engine:0");
        compare(findChild(gridRow, "rowHeldReason").visible, true);
        compare(findChild(gridRow, "rowHeldReason").text,
                "Can't be ticked: every cue point is off by the same amount, so the beat grid is more likely "
                + "shifted. Analyse the track again, or copy rekordbox's beat grid.");
        mouseClick(findChild(gridRow, "rowTick"));
        compare(fake.calls, [], "a greyed tick takes no click");
        compare(gridRow.expanded, false);
        compare(findChild(findChild(o.page, "alignRow_engine:1"), "rowHeldReason").text,
                "Can't be ticked: off by exactly what this MP3 sits apart in rekordbox and in Engine DJ. "
                + "Sync Cue Points puts that right.");
        closeShell(o);
    }

    // #393: with no row shown, Align is still there, greyed, and says
    // why in the empty list's own words: for the playlist picked, or for
    // every track.
    function test_anEmptyListStillSaysWhyAlignIsGreyed_data() {
        return [{tag: "playlist", playlist: "Warm-up",
                 tip: "Every cue point in this playlist is on its beat, or far from one."},
                {tag: "all tracks", playlist: "", tip: "Every cue point is on its beat, or far from one."}];
    }
    function test_anEmptyListStillSaysWhyAlignIsGreyed(data) {
        const fake = createTemporaryObject(recordingFakeComponent, testCase,
                                           {playlistName: data.playlist, tickableCount: 0, cuePointCount: 0});
        const o = openInShell("/nonexistent/TESTSTICK", fake);
        compare(o.list.count, 0);
        verify(waitForPolish(testCase.Window.window));
        compare(findChild(o.page, "alignEmptyState").visible, true);
        const overlay = findChild(o.page, "saveOverlay");
        const save = findChild(overlay, "saveButton");
        compare(overlay.visible, true, "Align is there");
        compare(overlay.canSave, false, "greyed");
        compare(findChild(overlay, "saveBlockedLabel").visible, true);
        compare(findChild(overlay, "saveBlockedLabel").text, "Nothing is listed to align");
        compare(save.ToolTip.text, data.tip);
        mouseClick(save);
        compare(fake.calls, [], "a click on it does nothing");
        closeShell(o);
    }
}
