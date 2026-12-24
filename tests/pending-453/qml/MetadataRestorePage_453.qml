// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #453, plan test 6: test functions for tests/qml/tst_MetadataRestorePage.qml,
// next to test_aBeatGridHasATickOfItsOwn (they use makeFilled() and
// metadataRestoreFixture.offerAnalyses()). Pending
// (tests/pending-453/README.md): they need the product, and one fixture call
// that does not exist yet:
//   metadataRestoreFixture.setGridOverCues(controller, index, finding, count):
//   gives the offer of row `index` the planner's finding ("OffTheBeat" or
//   "CannotTell") and the count of cue points off the beat.
//
// Decision 1: the default leaves the analysis. Only the row's own
// "Restore the grid anyway" takes it, never Select All.

    function test_aGridOverCuesSaysWhyAndIsNeverTickedByItself() {
        const page = makeFilled();
        verify(metadataRestoreFixture.offerAnalyses(page.controller));
        verify(metadataRestoreFixture.setGridOverCues(page.controller, 0, "OffTheBeat", 2));
        verify(metadataRestoreFixture.setGridOverCues(page.controller, 2, "CannotTell", 0));
        waitForRendering(page);
        const list = findChild(page, "proposalList");
        const first = list.itemAtIndex(0);
        const note = findChild(first, "gridOverCuesLabel");
        verify(note && note.visible, "the row says it");
        compare(note.text,
                "Analysis left as it is: the backup's beat grid would move the beat under 2 cue points set on today's grid.");
        const unsure = findChild(list.itemAtIndex(2), "gridOverCuesLabel");
        compare(unsure.text, "Analysis left as it is: it could not be compared with the cue points on the track.");

        // Select All leaves both rows unticked.
        clickOn(findChild(page, "selectAllButton"));
        compare(findChild(first, "analysisCheckBox").checked, false, "Select All does not tick it");
        compare(findChild(list.itemAtIndex(2), "analysisCheckBox").checked, false, "nor the one that cannot be told");

        // The row's own control does.
        const anyway = findChild(first, "restoreAnywayCheckBox");
        verify(anyway && anyway.visible);
        compare(anyway.text, "Restore the grid anyway (2 cue points end up off the beat)");
        mouseClick(anyway);
        compare(anyway.checked, true);
        compare(findChild(first, "analysisCheckBox").checked, true, "now it goes back");
    }
