// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #453, plan test 6: test functions for tests/qml/tst_BeatGridsWaveformsPage.qml,
// next to test_restoreEngineAnalysisThenUndo (they use its helpers: t73(),
// openOn(), copyT73New(), row(), finished(), waitSettled()). Pending
// (tests/pending-453/README.md): they need the product, and one fixture
// call that does not exist yet:
//   stickFixture.engineBeatsMs(stickRoot, trackId): the row's grid, its
//   beats in ms on rekordbox's timeline.
// artworkFixture.setOnlyHotCue() exists.
//
// The rule: a cue point counts as on today's beat up to 20 ms beside it, and
// objects when the player's grid would leave it more than 5 ms further from
// a beat than today. copyT73New copies rekordbox's grids, so the player's
// grid and the copy's differ; the hot cue goes on a beat of the copy's grid
// that is more than 25 ms off every beat of the player's.

    // The first beat of the copy's grid on row `id` at least 25 ms off
    // every beat the player's grid had (`playerBeats`).
    function beatOffThePlayers(stick, id, playerBeats) {
        const copied = stickFixture.engineBeatsMs(stick, id);
        for (const beat of copied) {
            if (beat < 5000)
                continue;
            const off = playerBeats.every(p => Math.abs(p - beat) > 25);
            if (off)
                return beat;
        }
        return -1;
    }

    function test_restoreEngineAnalysisLeavesAGridUnderACue() {
        const stick = t73();
        const db = stick + "/Engine Library/Database2/m.db";
        const playerBeats = stickFixture.engineBeatsMs(stick, parseInt(n1));
        const o = openOn(stick);
        const session = copyT73New(o);
        const beat = beatOffThePlayers(stick, parseInt(n1), playerBeats);
        verify(beat > 0, "the copy moved a beat of n1's grid");
        verify(artworkFixture.setOnlyHotCue(stick + "/Engine Library", parseInt(n1), beat));
        o.c.refresh();
        waitSettled(o.c, "worked out again with the cue");
        compare(row(o.c, n1).note,
                "Engine's analysis kept: putting it back would move the beat under 1 cue point set on today's grid",
                "the row says the grid stays, and why");
        compare(o.c.restorableCount, 2, "the other two still go back");
        const restore = findChild(o.page, "restoreButton");
        clickOn(restore);
        compare(o.c.stagedCount, 2, "Restore Engine's Analysis stages the two that go back");
        const before = stickFixture.sha256(db);
        const saved = finished(session, () => session.save(), "the restore");
        compare(saved.error, "", JSON.stringify(saved));
        compare(saved.written, 2);
        compare(stickFixture.keptEngineAnalyses(stick), 1, "n1's kept entry stays");
        waitSettled(o.c, "worked out again after the restore");
        verify(row(o.c, n1).note.indexOf("would move the beat under 1 cue point") >= 0, row(o.c, n1).note);

        // "Restore the grid anyway": that row's own control, never Select All.
        const anyway = findChild(trackDelegate(o.page, n1), "restoreAnywayButton");
        verify(anyway && anyway.visible, "the row offers to restore the grid anyway");
        compare(anyway.text, "Restore the grid anyway");
        clickOn(anyway);
        compare(o.c.stagedCount, 1);
        const again = finished(session, () => session.save(), "the restore anyway");
        compare(again.error, "", JSON.stringify(again));
        compare(stickFixture.keptEngineAnalyses(stick), 0);
    }
