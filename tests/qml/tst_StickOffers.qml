// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// What is said about a plugged-in stick while its tools are hidden (#553):
// a DJ stick is offered them, once per plugging in; an ordinary one is not;
// and a save or restore that did not finish is always told.
TestCase {
    id: testCase
    name: "StickOffers"
    width: 900
    height: 300
    visible: true
    when: windowShown

    Component { id: modelComponent; ListModel {} }
    Component { id: spyComponent; SignalSpy {} }
    Component {
        id: settingsComponent
        QtObject { property bool justPlayer: true }
    }
    Component {
        id: registryComponent
        QtObject {
            property bool anyWriting: false
            property int unfinishedRestoresRevision: 0
            property var restores: ({})
            property var lockedByOther: []
            property var locksNow: []
            function refreshLocks() { lockedByOther = locksNow; }
            function unfinishedRestoreAt(mountPoint) { return restores[mountPoint] || ({}); }
        }
    }
    Component {
        id: checkComponent
        QtObject {
            property var asked: []
            property var ids: []
            property var away: []
            signal looked(string mountPoint, string state)
            function look(mountPoint, stickId) {
                asked = asked.concat([mountPoint]);
                ids = ids.concat([stickId]);
            }
            function putAway(mountPoint) { away = away.concat([mountPoint]); }
            function stop() {}
        }
    }
    Component {
        id: offersComponent
        StickOffers {}
    }
    Component {
        id: stripComponent
        StickOfferStrip { width: 800 }
    }

    function stick(overrides) {
        return Object.assign({label: "GIGS", mountPoint: "/media/GIGS", devicePath: "/dev/sdb1", mounted: true,
            hasRekordbox: true, hasEngine: false, hasOneLibrary: false, isFolder: false, isBrowsedBackup: false},
            overrides);
    }
    function make(sticks) {
        const model = createTemporaryObject(modelComponent, testCase);
        sticks.forEach((row) => model.append(row));
        const made = {
            model: model,
            settings: createTemporaryObject(settingsComponent, testCase),
            registry: createTemporaryObject(registryComponent, testCase),
            check: createTemporaryObject(checkComponent, testCase),
        };
        made.offers = createTemporaryObject(offersComponent, testCase, {sticks: model,
            appSettingsController: made.settings, editRegistry: made.registry, saveCheck: made.check});
        made.strip = createTemporaryObject(stripComponent, testCase, {offers: made.offers});
        waitForRendering(made.strip);
        return made;
    }

    function test_aDjStickIsOfferedItsTools() {
        const m = make([]);
        compare(m.strip.visible, false);
        m.model.append(stick({}));
        compare(m.strip.visible, true);
        compare(findChild(m.strip, "askStripTitle").text, "GIGS is a DJ stick");
        compare(findChild(m.strip, "askStripText").text, "Show the tools for it?");
        compare(findChild(m.strip, "askStripClose").visible, false);

        const shown = createTemporaryObject(spyComponent, testCase, {target: m.offers, signalName: "toolsShown"});
        waitForRendering(m.strip);
        mouseClick(findChild(m.strip, "askStripAccept"));
        compare(m.settings.justPlayer, false);
        compare(shown.count, 1);
        compare(shown.signalArguments[0][0], "");
        compare(m.strip.visible, false, "nothing to offer with the tools there");
    }

    function test_notNowLastsUntilItIsPluggedInAgain() {
        const m = make([stick({})]);
        mouseClick(findChild(m.strip, "askStripDecline"));
        compare(m.strip.visible, false);
        compare(m.settings.justPlayer, true);
        // Unmounted and mounted again, it was never taken out.
        m.model.setProperty(0, "mounted", false);
        m.model.setProperty(0, "mountPoint", "");
        m.model.setProperty(0, "mountPoint", "/media/GIGS");
        m.model.setProperty(0, "mounted", true);
        compare(m.strip.visible, false);
        // Another one is another question.
        m.model.append(stick({label: "SPARE", mountPoint: "/media/SPARE", devicePath: "/dev/sdc1"}));
        compare(findChild(m.strip, "askStripTitle").text, "SPARE is a DJ stick");
        m.model.remove(1);
        compare(m.strip.visible, false);
        m.model.remove(0);
        m.model.append(stick({}));
        compare(findChild(m.strip, "askStripTitle").text, "GIGS is a DJ stick");
    }

    function test_whatIsNoDjStick_data() {
        return [
            {tag: "no library", row: {hasRekordbox: false}, visible: false},
            {tag: "Engine", row: {hasRekordbox: false, hasEngine: true}, visible: true},
            {tag: "OneLibrary", row: {hasRekordbox: false, hasOneLibrary: true}, visible: true},
            {tag: "a folder", row: {isFolder: true}, visible: false},
            {tag: "a backup", row: {isBrowsedBackup: true}, visible: false},
            {tag: "not mounted", row: {mounted: false}, visible: false},
            {tag: "does not answer", row: {unanswered: true}, visible: false},
        ];
    }
    function test_whatIsNoDjStick(data) {
        compare(make([stick(data.row)]).strip.visible, data.visible);
    }

    // On any stick, before the question about another, and not to put off.
    function test_anUnfinishedSaveIsTold() {
        const m = make([stick({}), stick({label: "HALF", mountPoint: "/media/HALF", devicePath: "/dev/sdc1",
                                          hasRekordbox: false})]);
        compare(m.check.asked.join(), "/media/GIGS,/media/HALF");
        const title = findChild(m.strip, "askStripTitle");
        m.check.looked("/media/GIGS", "");
        m.offers.notNow();
        compare(m.strip.visible, false);
        m.check.looked("/media/HALF", "unfinished");
        compare(m.strip.visible, true);
        compare(title.text, "The last save to HALF did not finish");
        verify(findChild(m.strip, "askStripText").text.indexOf("Undo Last Save") >= 0);
        compare(findChild(m.strip, "askStripDecline").visible, false);
        m.offers.notNow();
        compare(m.strip.visible, true);
        compare(m.check.away.length, 0);
        // Taken out, and in again: looked at anew.
        m.model.remove(1);
        compare(m.strip.visible, false);
        m.model.append(stick({label: "HALF", mountPoint: "/media/HALF", devicePath: "/dev/sdc1", hasRekordbox: false}));
        compare(m.check.asked.length, 3);
        compare(m.strip.visible, false, "the old answer is not this plugging in's");
        // Another stick in its place, told in one go.
        m.check.looked("/media/HALF", "unfinished");
        compare(m.strip.visible, true);
        m.model.setProperty(1, "devicePath", "/dev/sdd1");
        compare(m.check.asked.length, 4);
        compare(m.strip.visible, false, "the other stick's answer is not this one's");
    }

    // What cannot be read stays so for good, so it can be put away.
    function test_whatCannotBeReadCanBePutAway() {
        const m = make([stick({libraryId: "GIGS-1", hasRekordbox: false})]);
        compare(m.check.ids.join(), "GIGS-1");
        m.check.looked("/media/GIGS", "unknown");
        compare(findChild(m.strip, "askStripTitle").text, "Seabass could not read whether the last save to GIGS finished");
        waitForRendering(m.strip);
        const decline = findChild(m.strip, "askStripDecline");
        compare(decline.visible, true);
        mouseClick(decline);
        compare(m.strip.visible, false);
        compare(m.check.away.join(), "/media/GIGS");
        m.check.looked("/media/GIGS", "unfinished");
        compare(m.strip.visible, true, "another finding is told");
        compare(decline.visible, false);
    }

    // The command line saves to it: nothing to say, and looked at again until
    // that has ended.
    function test_aStickBeingWrittenToIsLookedAtAgain() {
        const m = make([stick({hasRekordbox: false})]);
        m.check.looked("/media/GIGS", "busy");
        compare(m.strip.visible, false);
        tryVerify(() => m.check.asked.length === 2, 5000);
        // One that does not answer is not asked again, nor from the start page.
        wait(4500);
        m.offers.lookOver();
        compare(m.check.asked.length, 2, "one look at a time");
        m.check.looked("/media/GIGS", "");
        wait(2500);
        compare(m.check.asked.length, 2, "ended: not looked at any more");
    }

    // Back on the start page all are looked at again, and what is said stays
    // until the answer.
    function test_theStartPageLooksOver() {
        const m = make([stick({hasRekordbox: false})]);
        m.check.looked("/media/GIGS", "unfinished");
        compare(m.offers.urgent, true);
        m.offers.lookOver();
        compare(m.check.asked.length, 2);
        compare(m.strip.visible, true);
        m.check.looked("/media/GIGS", "");
        compare(m.strip.visible, false);
        m.settings.justPlayer = false;
        m.offers.lookOver();
        compare(m.check.asked.length, 2);
    }

    // Whether the start may go on to the music.
    function test_theSticksAreSettledOnceAllAnswered() {
        const m = make([stick({})]);
        compare(m.offers.settled, false);
        m.check.looked("/media/GIGS", "");
        compare(m.offers.settled, true);
        compare(m.offers.offer.kind, "stick");
        compare(m.offers.urgent, false);
        m.model.append(stick({label: "SETS", mountPoint: "/media/SETS", devicePath: "/dev/sdc1"}));
        compare(m.offers.settled, false);
        m.check.looked("/media/SETS", "unknown");
        compare(m.offers.settled, true);
        compare(m.offers.urgent, true);
        // Plugged in again at the same place it is another look, whatever is out.
        const asked = m.check.asked.length;
        m.offers.lookOver();
        m.model.remove(1);
        m.model.append(stick({label: "SETS", mountPoint: "/media/SETS", devicePath: "/dev/sdc1"}));
        compare(m.check.asked.length, asked + 3);
    }

    // With the tools back the strip is gone, so what to do there is said again.
    function test_whatToDoIsSaidWithTheTools() {
        const m = make([stick({})]);
        const shown = createTemporaryObject(spyComponent, testCase, {target: m.offers, signalName: "toolsShown"});
        m.check.looked("/media/GIGS", "unfinished");
        compare(findChild(m.strip, "askStripText").text,
                "Show the tools, then open Browse Library. Undo Last Save is there and puts the stick back as it was.");
        m.offers.showTools();
        compare(shown.signalArguments[0][0], "Open Browse Library. Undo Last Save is there and puts the stick back as it was.");
        compare(shown.signalArguments[0][1], "/media/GIGS");
    }

    function test_anUnfinishedRestoreIsTold() {
        const m = make([stick({hasRekordbox: false})]);
        compare(m.strip.visible, false);
        m.registry.restores = {"/media/GIGS": {found: true, backupName: "GIGS, 3 May"}};
        m.registry.unfinishedRestoresRevision += 1;
        compare(m.strip.visible, true);
        compare(findChild(m.strip, "askStripTitle").text, "The restore onto GIGS did not finish");
        verify(findChild(m.strip, "askStripText").text.indexOf("GIGS, 3 May") >= 0);
        compare(findChild(m.strip, "askStripDecline").visible, false);
    }

    // A save that is running has its note there too: looked at when it ends.
    function test_aRunningSaveIsNotCalledUnfinished() {
        const m = make([stick({})]);
        m.check.looked("/media/GIGS", "unfinished");
        m.registry.anyWriting = true;
        compare(m.strip.visible, false);
        m.registry.anyWriting = false;
        compare(m.check.asked.length, 2);
        compare(findChild(m.strip, "askStripTitle").text, "GIGS is a DJ stick", "the old answer is gone");
    }

    // A save or restore another Seabass is at has its note there too, and is
    // looked at again once that one lets go of the stick.
    function test_whatAnotherSeabassWritesIsNotCalledUnfinished() {
        const m = make([]);
        m.registry.locksNow = ["GIGS-1"];
        m.registry.restores = {"/media/GIGS": {found: true, backupName: "GIGS, 3 May"}};
        m.model.append(stick({libraryId: "GIGS-1", hasRekordbox: false}));
        const asked = m.check.asked.length;
        m.check.looked("/media/GIGS", "unfinished");
        compare(m.strip.visible, false);
        m.registry.restores = {};
        m.registry.locksNow = [];
        tryVerify(() => m.check.asked.length === asked + 1, 5000, "let go: looked at again");
        compare(m.strip.visible, false, "the old answer is gone");
        // Taken again while it is being looked at.
        m.registry.locksNow = ["GIGS-1"];
        m.check.looked("/media/GIGS", "unfinished");
        compare(m.strip.visible, false);
        // Let go just before the answer: that is from the other's writing.
        m.registry.locksNow = [];
        const before = m.check.asked.length;
        m.check.looked("/media/GIGS", "unfinished");
        compare(m.strip.visible, false, "asked while it was held");
        compare(m.check.asked.length, before + 1, "and asked again");
        // Another stick's lock does not matter.
        m.registry.locksNow = ["SPARE-1"];
        m.registry.refreshLocks();
        m.check.looked("/media/GIGS", "unfinished");
        compare(findChild(m.strip, "askStripTitle").text, "The last save to GIGS did not finish");
    }

    function test_withTheToolsThereNothingIsAskedOrLookedAt() {
        const m = make([]);
        m.settings.justPlayer = false;
        m.model.append(stick({}));
        compare(m.strip.visible, false);
        compare(m.check.asked.length, 0);
        m.settings.justPlayer = true;
        compare(m.check.asked.join(), "/media/GIGS");
        compare(m.strip.visible, true);
    }
}
