// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// Free Up Space's kept original analyses, on a stick copy with kept
// entries planted: two of rekordbox's of tracks on the stick, one of a
// track not on it under its name, the player's of one of those, and the
// player's of another track alone (Beat Grids & Waveforms', not listed). The section
// lists them in groups with their size, every group unticked; a tick
// stages (#388) and the page's question before Save says what removing
// them means (Restore Engine's Analysis too, for the player's); Save
// deletes the ticked group's file and nothing else.
TestCase {
    id: testCase
    name: "FreeUpSpaceKeptAnalysis"
    width: 1000
    height: 900
    visible: true
    when: windowShown

    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    Component {
        id: pageComponent
        PendingDeletionsPage {
            width: 980
            height: 860
            stickLabel: "TESTSTICK"
        }
    }

    // Nothing kept: the section is not shown, not even while it lists,
    // and the orphaned files' list is as tall as without the section.
    function test_b_nothingKeptTakesNoRoom() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const page = createTemporaryObject(pageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        verify(page !== null);
        const section = findChild(page, "keptAnalysisSection");
        compare(section.visible, false, "not shown while it lists for the first time");
        tryCompare(section.controller, "busy", false, 10000);
        compare(section.visible, false, "not shown with nothing kept");
        waitForPolish(page);
        const list = findChild(page, "pendingListView");
        const withSection = list.height;
        section.parent = null;  // the page as it would be without the section
        waitForPolish(page);
        tryCompare(list, "height", withSection, 2000, "the list's height is what it is without the section");
    }

    function test_a_listsTicksAndRemoves() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const kept = stickFixture.plantKeptAnalyses(stick, 2, 1);
        compare(kept.length, 3, "three kept entries planted");
        // The player's analysis of a track Analyse again kept rekordbox's
        // of: listed. One kept alone (Beat Grids & Waveforms) is not.
        const keptEngine = stickFixture.plantKeptEngineAnalysis(stick, "kept 0.wav");
        const engineAlone = stickFixture.plantKeptEngineAnalysis(stick, "player alone.wav");
        verify(engineAlone.length > 0);
        verify(keptEngine.length > 0, "the player's kept entry planted");
        const page = createTemporaryObject(pageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        verify(page !== null, "the page must instantiate");
        const section = findChild(page, "keptAnalysisSection");
        verify(section !== null, "the page has the section");
        tryCompare(section.controller, "totalCount", 4, 10000);
        compare(findChild(page, "keptAnalysisCountLabel").text, "Original analyses kept for 4 tracks");
        const groups = section.controller.groups;
        compare(groups.length, 3, "rekordbox's of tracks on the stick, the player's, and one of a track gone");
        compare(groups[0].kind, "rekordbox");
        compare(groups[0].gone, false);
        compare(groups[0].count, 2);
        compare(groups[1].kind, "engine");
        compare(groups[1].gone, false);
        compare(groups[2].kind, "rekordbox");
        compare(groups[2].gone, true);
        compare(groups[2].count, 1);
        for (const group of groups) {
            compare(group.included, false, "every group starts unticked, the one of a track gone too");
            verify(group.bytes > 0, "each group has its size");
        }
        compare(section.controller.includedCount, 0);
        verify(section.visible, "shown with something kept");
        // Kept where Seabass's record of its analyses had been lost: not
        // called rekordbox's.
        compare(section.groupText({kind: "earlier", gone: false, count: 2}),
                "The analysis that was on the stick before, of 2 tracks on the stick (who made it is not known)");
        compare(section.groupText({kind: "earlier", gone: true, count: 1}),
                "The analysis that was on the stick before, kept for 1 track not on the stick under that name any "
                + "more");
        compare(section.groupText(groups[0]), "rekordbox's analysis of 2 tracks on the stick");
        verify(!findChild(page, "saveButton").visible, "nothing to save until something is ticked");

        // The question before Save says what is lost, and what is known.
        const host = findChild(page, "editHost");
        verify(host !== null);
        verify(section.controller.setIncluded(2, true), "a tick stages");
        verify(/^1 kept original analysis, .+, removed for good\.$/.test(host.saveConfirmText), host.saveConfirmText);
        verify(host.saveConfirmDetail.indexOf("not on the stick under the name they were kept for any more") >= 0,
               host.saveConfirmDetail);
        verify(host.saveConfirmDetail.indexOf("safe") < 0, "nothing is called safe to remove: " + host.saveConfirmDetail);
        section.controller.setIncluded(0, true);
        verify(host.saveConfirmDetail.indexOf("\"Restore original analysis\" will no longer be possible") >= 0,
               host.saveConfirmDetail);
        verify(host.saveConfirmDetail.indexOf("Seabass's analysis stays on the stick") >= 0, host.saveConfirmDetail);
        verify(host.saveConfirmDetail.indexOf("Restore Engine's Analysis") < 0, "no Engine entry ticked yet");
        section.controller.setIncluded(1, true);
        verify(host.saveConfirmDetail.indexOf("\"Restore Engine's Analysis\" on the Beat Grids & Waveforms page will "
                                              + "no longer be possible for the 1 track") >= 0, host.saveConfirmDetail);
        section.controller.setIncluded(0, false);
        section.controller.setIncluded(1, false);
        verify(stickFixture.fileExists(kept[2]), "a tick removes nothing");

        const button = findChild(page, "saveButton");
        tryVerify(() => button.visible && button.enabled, 5000);
        mouseClick(button);
        const dialog = findChild(page, "saveConfirmDialog");
        tryVerify(() => dialog.opened, 5000);
        verify(dialog.headline.indexOf("removed for good") >= 0, dialog.headline);
        mouseClick(findChild(dialog, "confirmSaveButton"));
        tryCompare(section.controller, "totalCount", 3, 30000);
        verify(stickFixture.fileExists(kept[0]) && stickFixture.fileExists(kept[1]) && stickFixture.fileExists(keptEngine),
               "the kept of tracks on the stick stay");
        verify(stickFixture.fileExists(engineAlone), "the player's analysis kept alone is not Free Up Space's");
        verify(!stickFixture.fileExists(kept[2]), "the ticked one of a track gone is removed");
    }

    // A kept file that was read and is no entry: a group of its own that
    // says so, unticked, and removed only when ticked.
    function test_c_aDamagedEntryCanBeRemoved() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const kept = stickFixture.plantKeptAnalyses(stick, 2, 0);
        compare(kept.length, 2, "two kept entries planted");
        verify(stickFixture.writeText(kept[0], "damaged"));
        const page = createTemporaryObject(pageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        verify(page !== null);
        const section = findChild(page, "keptAnalysisSection");
        tryCompare(section.controller, "totalCount", 2, 10000);
        const groups = section.controller.groups;
        compare(groups.length, 2);
        compare(groups[1].damaged, true);
        compare(groups[1].count, 1);
        compare(groups[1].included, false, "never ticked by itself");
        compare(section.groupText(groups[1]),
                "Damaged: the original analysis kept for 1 track, which cannot be restored");
        verify(section.controller.setIncluded(1, true), "a tick stages");
        const host = findChild(page, "editHost");
        verify(host.saveConfirmDetail.indexOf("damaged and cannot be restored") >= 0, host.saveConfirmDetail);
        verify(host.saveConfirmDetail.indexOf("Restore original analysis") < 0, host.saveConfirmDetail);
        const button = findChild(page, "saveButton");
        tryVerify(() => button.visible && button.enabled, 5000);
        mouseClick(button);
        const dialog = findChild(page, "saveConfirmDialog");
        tryVerify(() => dialog.opened, 5000);
        mouseClick(findChild(dialog, "confirmSaveButton"));
        tryCompare(section.controller, "totalCount", 1, 30000);
        verify(!stickFixture.fileExists(kept[0]), "the ticked damaged one is removed");
        verify(stickFixture.fileExists(kept[1]), "the sound one stays");
    }

    // Kept analyses a change staged on another page restores from (#471):
    // the group says how many, they are left out of what is ticked, and a
    // group of only such files cannot be ticked.
    function test_d_keptAnalysesAStagedChangeNeedsSaySo() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const kept = stickFixture.plantKeptAnalyses(stick, 2, 1);
        compare(kept.length, 3, "three kept entries planted");
        const page = createTemporaryObject(pageComponent, testCase,
                                           {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        verify(page !== null);
        const section = findChild(page, "keptAnalysisSection");
        tryCompare(section.controller, "totalCount", 3, 10000);
        compare(section.controller.groups.length, 2);
        const host = findChild(page, "editHost");
        verify(stickFixture.stageNeeding(host.session, [kept[0], kept[2]]), "the other page's change is staged");
        tryVerify(() => section.controller.groups[0].needed === 1, 5000, "the group counts the needed file");
        compare(section.controller.groups[1].needed, 1);
        const rows = findChild(section, "keptAnalysisGroups");
        const onStick = rows.itemAt(0);
        const gone = rows.itemAt(1);
        verify(onStick !== null && gone !== null);
        const partly = findChild(onStick, "keptAnalysisNeededLabel");
        verify(partly.visible, "the group says some are needed");
        compare(partly.text, "A change you haven't saved yet needs 1 of these, which stays.");
        compare(findChild(onStick, "keptAnalysisGroupCheck").enabled, true, "the rest can be ticked");
        const all = findChild(gone, "keptAnalysisNeededLabel");
        verify(all.visible);
        compare(all.text, "A change you haven't saved yet needs this file. Save or discard that first.");
        compare(findChild(gone, "keptAnalysisGroupCheck").enabled, false, "a group of needed files cannot be ticked");
        verify(section.controller.setIncluded(0, true), "a tick stages the rest");
        compare(section.controller.includedCount, 1, "the needed one is not counted");
        const groupBytes = section.controller.groups[0].bytes;
        verify(section.controller.includedBytes > 0 && section.controller.includedBytes < groupBytes,
               "nor its size: " + section.controller.includedBytes + " of " + groupBytes);
        compare(section.includedOnStick, 1, "nor in the question before Save");
        host.session.discard();
    }
}
