// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "TabWalk.js" as TabWalk
import "NarrowWindow.js" as NarrowWindow

// Cue Points Seabass Moved (#192) with its real controller, on a scratch
// copy of the cue-offsets stick (tests/fixtures/cue-offsets) whose cue
// points Align Cue Points moved first, through its own page and save:
// DeviceLibrary's hot cue B of rows 102 and 105 a few ms onto their beat,
// Engine's pad 1 of row 107. Each test aligns a fresh copy.
TestCase {
    id: testCase
    name: "CueOriginsPage"
    width: 900
    height: 700
    visible: true
    when: windowShown

    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/cue-offsets/stick").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    Component {
        id: alignPageComponent
        AlignCuePointsPage {
            width: 880
            height: 660
            stickLabel: "TESTSTICK"
        }
    }
    Component {
        id: pageComponent
        CueOriginsPage {
            width: 880
            height: 660
            stickLabel: "TESTSTICK"
        }
    }
    Component {
        id: sectionComponent
        CueOriginsSection {
            width: 600
        }
    }
    Component {
        id: hubComponent
        LibraryHealthHubPage {
            width: 880
            height: 660
            stickLabel: "TESTSTICK"
            playbackController: null
        }
    }

    // A path with "/" for every separator, to compare two spellings of it.
    function slashes(path) {
        return String(path).replace(/\\/g, "/");
    }

    function saveAndWait(libraryId) {
        const session = EditSessionRegistry.sessionFor(libraryId);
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

    function hotCueB(cues) {
        return cues.find(cue => cue.hot && cue.number === 2);
    }

    // A fresh copy with Align Cue Points' moves saved, and every row's
    // cues before and after them.
    function alignedStick() {
        const stick = stickFixture.wholeStickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const libraryId = EditSessionRegistry.libraryIdForPath(stick + "/PIONEER");
        if (EditSessionRegistry.hasSession(libraryId)) {
            EditSessionRegistry.closeSession(libraryId);
        }
        const before = {
            r102: stickFixture.cuesOnStick(stick, "rekordbox", "102"),
            r105: stickFixture.cuesOnStick(stick, "rekordbox", "105"),
            e107: stickFixture.cuesOnStick(stick, "engine", "107"),
        };
        const align = createTemporaryObject(alignPageComponent, testCase, {
            rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        verify(align !== null);
        tryVerify(() => align.controller.checked && !align.controller.busy, 120000, "the stick is measured");
        align.controller.toleranceMs = 100;
        align.controller.tickAll(true);
        compare(align.controller.tickedCount, 3);  // the tick stages (#225)
        compare(align.controller.stagedCount, 3);
        const summary = saveAndWait(libraryId);
        compare(summary.written, 3, JSON.stringify(summary));
        align.destroy();
        const after = {
            r102: stickFixture.cuesOnStick(stick, "rekordbox", "102"),
            r105: stickFixture.cuesOnStick(stick, "rekordbox", "105"),
            e107: stickFixture.cuesOnStick(stick, "engine", "107"),
        };
        verify(hotCueB(after.r102).positionMs !== hotCueB(before.r102).positionMs, "Align moved 102's hot cue B");
        return {stick: stick, libraryId: libraryId, before: before, after: after};
    }

    function openOn(s, props) {
        const page = createTemporaryObject(pageComponent, testCase, Object.assign({
            rekordboxPath: s.stick + "/PIONEER", enginePath: s.stick + "/Engine Library"}, props || {}));
        verify(page !== null, "the page must instantiate");
        const c = page.controller;
        tryVerify(() => c.checked && !c.busy, 120000, "the records are read");
        compare(c.errorMessage, "");
        return {page: page, c: c, list: findChild(page, "cueOriginsList")};
    }

    function rows(c) {
        const out = [];
        for (let i = 0; i < c.tracks.count; ++i) {
            out.push(c.tracks.get(i));
        }
        return out;
    }

    // The listed track whose lines include `library`'s `cue`.
    function rowWith(c, library, cue) {
        return rows(c).findIndex(row => row.lines.some(line => line.library === library && line.cue === cue));
    }

    // Every cue Align moved is listed with where it was first and where it
    // is now, the way the page says it.
    function test_listsWhatSeabassMoved() {
        const s = alignedStick();
        const o = openOn(s);
        compare(o.c.awayCount, 3, JSON.stringify(rows(o.c)));
        compare(o.c.movedSinceCount, 0);
        compare(o.c.awayTrackCount, o.c.tracks.count);
        const at = rowWith(o.c, "Engine DJ", "Pad 1");
        verify(at >= 0, "Engine's pad 1 is listed");
        const engineLine = o.c.tracks.get(at).lines.find(line => line.library === "Engine DJ");
        compare(engineLine.standing, "away");
        compare(Math.round(engineLine.firstMs), Math.round(s.before.e107[0].positionMs));
        compare(Math.round(engineLine.nowMs), Math.round(s.after.e107[0].positionMs));
        compare(engineLine.history.indexOf("First moved by Align Cue Points"), 0, engineLine.history);
        const deviceRows = rows(o.c).filter(row => row.lines.some(line => line.library === "DeviceLibrary"));
        compare(deviceRows.length, 2, "rows 102 and 105");

        // The line as written on the page, under the opened row.
        const row = findChild(o.page, "cueOriginsRow_" + at);
        verify(row !== null);
        mouseClick(findChild(row, "expandButton"));
        const line = findChild(row, "cueLine_" + engineLine.id);
        verify(line !== null, "the cue's line is shown");
        const where = findChild(line, "cueWhere").text;
        verify(where.indexOf("Engine DJ, Pad 1") === 0 && where.indexOf(": first at ") > 0, where);
        verify(where.indexOf(" ms later)") > 0 || where.indexOf(" ms earlier)") > 0, where);
        verify(where.indexOf("--") < 0 && where.indexOf(String.fromCharCode(0x2014)) < 0, "no dashes on screen: " + where);
        compare(line.opacity, 1);
        compare(findChild(row, "rowCover").playFilePath, o.c.tracks.get(at).filePath, "the cover plays the track");
    }

    // A click anywhere on the track's line opens it and a second closes
    // it; the checkbox only ticks, the cover and the cue lines do not
    // close it, and the arrow works as it did, by the keyboard too.
    function test_aClickOnTheRowOpensIt() {
        const o = openOn(alignedStick());
        const row = findChild(o.page, "cueOriginsRow_0");
        verify(row !== null);
        waitForPolish(testCase.Window.window);
        const title = findChild(row, "rowTitle");
        const state = findChild(row, "rowState");
        const button = findChild(row, "expandButton");
        compare(row.expanded, false);
        const spots = [
            {what: "the title", click: () => mouseClick(title, 5, title.height / 2)},
            {what: "the empty space after it", click: () => mouseClick(title, title.width - 5, title.height / 2)},
            {what: "the padding above it", click: () => mouseClick(row, row.width / 2, 2)},
            {what: "the badge", click: () => mouseClick(state)},
            {what: "the arrow", click: () => mouseClick(button)},
        ];
        for (const spot of spots) {
            spot.click();
            compare(row.expanded, true, spot.what + " opens it");
            waitForPolish(testCase.Window.window);
            spot.click();
            compare(row.expanded, false, spot.what + " closes it");
            waitForPolish(testCase.Window.window);
        }
        mouseClick(findChild(row, "rowCover"));
        compare(row.expanded, false, "a click on the cover, with nothing to play, does not open it");
        button.forceActiveFocus(Qt.OtherFocusReason);
        keyClick(Qt.Key_Space);
        compare(row.expanded, true, "Space on the arrow");
        waitForPolish(testCase.Window.window);
        const line = findChild(row, "cueWhere");
        mouseClick(line);
        compare(row.expanded, true, "a click on a cue's line leaves it open");
        mouseClick(findChild(row, "trackTick"));
        tryVerify(() => o.c.selectedCount > 0, 2000, "the checkbox ticks");
        compare(findChild(o.page, "cueOriginsRow_0").expanded, true, "and does nothing else");
        // Off while something is staged: a click on it is still not one on
        // the row.
        o.c.stage();
        const now = findChild(o.page, "cueOriginsRow_0");
        const tick = findChild(now, "trackTick");
        tryCompare(tick, "enabled", false);
        const before = now.expanded;
        mouseClick(tick);
        compare(now.expanded, before);
        o.c.unstage();
    }

    // One cue chosen, staged and put back: on the stick at the DJ's place
    // with its colour and comment, no longer listed; Undo Last Save puts
    // Align's place back, and the page lists it again.
    function test_putBackOneCueAndUndo() {
        const s = alignedStick();
        const o = openOn(s);
        const at = rows(o.c).findIndex(row => row.sourceId === "102" && row.format === "rekordbox");
        verify(at >= 0, "row 102 is listed: " + JSON.stringify(rows(o.c).map(r => r.format + ":" + r.sourceId)));
        const line = o.c.tracks.get(at).lines[0];
        o.c.setLineSelected(at, line.id, true);
        compare(o.c.selectedCount, 1);
        compare(o.c.tracks.get(at).selectedCount, 1);
        const stage = findChild(o.page, "stageButton");
        verify(stage.enabled);
        mouseClick(stage);
        compare(o.c.stagedCount, 1);
        const session = EditSessionRegistry.sessionFor(s.libraryId);
        compare(session.pendingCount, 1);
        compare(session.editorOwner, "cue-origins");
        compare(findChild(o.page, "selectAllButton").enabled, false, "what is staged is fixed");

        const summary = saveAndWait(s.libraryId);
        compare(summary.written, 1, JSON.stringify(summary));
        const back = stickFixture.cuesOnStick(s.stick, "rekordbox", "102");
        compare(back.length, s.before.r102.length);
        for (let i = 0; i < back.length; ++i) {
            compare(back[i].positionMs, s.before.r102[i].positionMs, "cue " + i + " where the DJ put it");
            compare(back[i].color, s.before.r102[i].color, "cue " + i + " keeps its colour");
            compare(back[i].comment, s.before.r102[i].comment, "cue " + i + " keeps its comment");
        }
        // OneLibrary's row of the song names the same analysis file.
        const oneLibraryRows = stickFixture.oneLibraryRowsOf(s.stick, "102");
        compare(oneLibraryRows.length, 1);
        compare(JSON.stringify(stickFixture.cuesOnStick(s.stick, "onelibrary", oneLibraryRows[0])), JSON.stringify(back));
        tryVerify(() => o.c.checked && !o.c.busy && o.c.stagedCount === 0, 120000, "read again after the save");
        tryVerify(() => o.c.awayCount === 2, 120000, "102 is no longer listed");
        compare(rows(o.c).findIndex(row => row.sourceId === "102" && row.format === "rekordbox"), -1);

        tryVerify(() => !findChild(o.page, "writeProgressDialog").visible, 10000, "the save's progress is gone");
        let undone = null;
        const done = (result) => { undone = result; };
        session.saveFinished.connect(done);
        session.undoLastSave();
        tryVerify(() => undone !== null, 120000, "Undo Last Save finishes");
        session.saveFinished.disconnect(done);
        compare(JSON.stringify(stickFixture.cuesOnStick(s.stick, "rekordbox", "102")), JSON.stringify(s.after.r102),
                "Undo puts Align's place back");
        tryVerify(() => o.c.checked && !o.c.busy && o.c.awayCount === 3, 120000, "listed again after Undo");
    }

    // A name and colour nobody can say who gave (Sync writes Engine's,
    // #261): Select All and the track's box take the place alone, and boxes
    // of their own, off, put the first name and colour back too.
    function test_aNameThatMayBeTheDjsStaysUnlessAskedFor() {
        for (const also of [false, true]) {
            const s = alignedStick();
            verify(stickFixture.sayCuesMovedBy(s.stick, "sync"));
            // Align's page may still be reading Engine's database.
            tryVerify(() => stickFixture.nameEngineCue(s.stick, "107", 0, "<i>My</i> drop", "#12AB34"), 30000);
            stickFixture.forgetCatalogs(s.stick);
            const o = openOn(s);
            compare(o.c.awayCount, 3);
            o.c.selectAll(true);
            compare(o.c.selectedCount, 3, "Select All takes the place");
            o.c.selectAll(false);
            const at = rowWith(o.c, "Engine DJ", "Pad 1");
            const id = o.c.tracks.get(at).lines.find(one => one.library === "Engine DJ").id;
            const line = () => o.c.tracks.get(at).lines.find(one => one.id === id);
            compare(line().name, "<i>My</i> drop");
            o.c.setTrackSelected(at, true);
            verify(line().selected && !line().alsoNameOn && !line().alsoColourOn, "the track's box takes the place");
            const row = findChild(o.page, "cueOriginsRow_" + at);
            mouseClick(findChild(row, "expandButton"));
            waitForPolish(testCase.Window.window);
            const shown = () => findChild(findChild(o.page, "cueOriginsRow_" + at), "cueLine_" + id);
            const nameBox = findChild(shown(), "alsoName");
            const firstName = s.before.e107[0].comment;
            compare(nameBox.text, firstName.length > 0 ? "Also put back the name \"" + firstName + "\""
                                                       : "Also take away the name \"<i>My</i> drop\"");
            verify(nameBox.visible && !nameBox.checked);
            const where = findChild(shown(), "cueWhere");
            compare(where.textFormat, Text.PlainText, "a name is never markup");
            verify(findChild(shown(), "alsoColour").visible && !findChild(shown(), "alsoColour").checked);
            compare(String(findChild(shown(), "colourNow").color), "#12ab34");
            if (also) {
                o.c.setTrackSelected(at, false);
                waitForPolish(testCase.Window.window);
                mouseClick(findChild(shown(), "alsoName"));  // the lines were made anew
                tryVerify(() => line().alsoNameOn && line().selected, 2000, "the box takes the line along");
                o.c.setLineLook(at, id, "colour", true);
                verify(line().alsoColourOn);
            }
            o.c.stage();
            saveAndWait(s.libraryId);
            const back = stickFixture.cuesOnStick(s.stick, "engine", "107")[0];
            compare(Math.round(back.positionMs), Math.round(s.before.e107[0].positionMs), "the place");
            compare(back.comment, also ? firstName : "<i>My</i> drop");
            compare(back.color, also ? s.before.e107[0].color : "#12AB34");
            o.page.destroy();
        }
    }

    // Space on a line's box keeps the keyboard there, not at the list.
    function test_spaceKeepsThePlace() {
        const s = alignedStick();
        verify(stickFixture.sayCuesMovedBy(s.stick, "sync"));
        tryVerify(() => stickFixture.nameEngineCue(s.stick, "107", 0, "My drop", "#12AB34"), 30000);
        stickFixture.forgetCatalogs(s.stick);
        const o = openOn(s);
        const at = rowWith(o.c, "Engine DJ", "Pad 1");
        const id = o.c.tracks.get(at).lines.find(one => one.library === "Engine DJ").id;
        const line = () => o.c.tracks.get(at).lines.find(one => one.id === id);
        const row = findChild(o.page, "cueOriginsRow_" + at);
        mouseClick(findChild(row, "expandButton"));
        waitForPolish(testCase.Window.window);
        const box = name => findChild(findChild(row, "cueLine_" + id), name);
        for (const [name, key] of [["cueTick", "selected"], ["alsoName", "alsoNameOn"], ["alsoColour", "alsoColourOn"]]) {
            for (const on of [true, false]) {
                box(name).forceActiveFocus(Qt.OtherFocusReason);
                keyClick(Qt.Key_Space);
                compare(line()[key], on, name);
                waitForPolish(testCase.Window.window);
                verify(box(name).activeFocus, name + " keeps the keyboard, " + on);
                compare(box(name).checked, on, name + " shows it");
            }
        }
    }

    // A cue only whose name or colour differs: its tick, unticked, goes
    // dead only once the keyboard has left it.
    function test_aDeadTickKeepsThePlace() {
        const s = alignedStick();
        verify(stickFixture.sayCuesMovedBy(s.stick, "sync"));
        const o = openOn(s);
        o.c.selectAll(true);
        o.c.stage();
        saveAndWait(s.libraryId);
        verify(stickFixture.sayCuesMovedBy(s.stick, "sync"));
        tryVerify(() => stickFixture.nameEngineCue(s.stick, "107", 0, "My drop", "#12AB34"), 30000);
        stickFixture.forgetCatalogs(s.stick);
        o.page.destroy();
        const again = openOn(s);
        const at = rowWith(again.c, "Engine DJ", "Pad 1");
        const id = again.c.tracks.get(at).lines.find(one => one.library === "Engine DJ").id;
        const line = () => again.c.tracks.get(at).lines.find(one => one.id === id);
        verify(!line().sure, "the place is right already");
        const row = findChild(again.page, "cueOriginsRow_" + at);
        mouseClick(findChild(row, "expandButton"));
        waitForPolish(testCase.Window.window);
        const box = name => findChild(findChild(row, "cueLine_" + id), name);
        verify(!box("cueTick").enabled);
        again.c.setLineLook(at, id, "name", true);
        waitForPolish(testCase.Window.window);
        verify(box("cueTick").enabled && box("cueTick").checked);
        box("cueTick").forceActiveFocus(Qt.OtherFocusReason);
        keyClick(Qt.Key_Space);
        verify(!line().selected && !line().alsoNameOn);
        verify(box("cueTick").activeFocus, "it keeps the keyboard");
        keyClick(Qt.Key_Tab);
        verify(box("alsoName").activeFocus, "Tab goes on to the next box");
        verify(!box("cueTick").enabled);
    }

    // A cue the DJ moved on a player after Align did: not listed for the
    // whole stick (nothing of it can go back); for that track alone it is,
    // dimmed, and cannot be chosen.
    function test_movedOnAPlayerSince() {
        const s = alignedStick();
        const index = s.after.r105.findIndex(cue => cue.hot && cue.number === 2);
        verify(stickFixture.moveCueOnStick(s.stick, "rekordbox", "105", index, 40));
        // The stick back from the player.
        stickFixture.forgetCatalogs(s.stick);
        let o = openOn(s);
        compare(o.c.awayCount, 2, "105 is not listed");
        compare(rows(o.c).findIndex(row => row.sourceId === "105" && row.format === "rekordbox"), -1);
        const file = stickFixture.oneLibraryPath(s.stick, stickFixture.oneLibraryRowsOf(s.stick, "105")[0]);
        o.page.destroy();

        o = openOn(s, {onlyFilePath: s.stick + file});
        compare(o.c.tracks.count, 1, "the track alone");
        compare(o.c.awayCount, 0);
        compare(o.c.movedSinceCount, 1);
        const line = o.c.tracks.get(0).lines[0];
        compare(line.standing, "movedSince");
        o.c.setLineSelected(0, line.id, true);
        compare(o.c.selectedCount, 0, "it cannot be chosen");
        o.c.selectAll(true);
        compare(o.c.selectedCount, 0);
        compare(findChild(o.page, "stageButton").enabled, false);
        const row = findChild(o.page, "cueOriginsRow_0");
        const shown = findChild(row, "cueLine_" + line.id);
        verify(shown !== null, "one track's details open with its lines");
        compare(shown.opacity, 0.5, "dimmed");
        compare(findChild(shown, "cueTick").enabled, false);
        verify(findChild(shown, "cueWhere").text.indexOf("moved on a player since") > 0);
        compare(findChild(row, "trackTick").enabled, false);
    }

    // The track's details: the section lists the track's moved cue points
    // and asks for the page for that track; a track Seabass did not touch
    // shows no section.
    function test_trackDetailSection() {
        const s = alignedStick();
        const o = openOn(s);
        const at = rows(o.c).findIndex(row => row.sourceId === "102" && row.format === "rekordbox");
        const filePath = o.c.tracks.get(at).filePath;
        o.page.destroy();

        const section = createTemporaryObject(sectionComponent, testCase,
                                              {libraryPath: s.stick + "/PIONEER", filePath: filePath});
        tryVerify(() => section.controller.checked && !section.controller.busy, 120000, "the record is read");
        verify(section.visible);
        // DeviceLibrary's hot cue B, and Engine's pad 1 of the same file.
        compare(JSON.stringify(section.track.lines.map(line => line.library + " " + line.cue).sort()),
                JSON.stringify(["DeviceLibrary Hot cue B", "Engine DJ Pad 1"]));
        compare(findChild(section, "cueOriginsLine") !== null, true, "the lines are shown");
        const button = findChild(section, "putBackButton");
        verify(button.enabled);
        const asked = signalSpy.createObject(testCase, {target: section, signalName: "putBackRequested"});
        mouseClick(button);
        compare(asked.count, 1);
        // In one spelling: the stick's path is the system's own (backslashes
        // on Windows), the section hands over "/".
        compare(slashes(asked.signalArguments[0][0]), slashes(s.stick + "/PIONEER"));
        compare(slashes(asked.signalArguments[0][1]), slashes(s.stick + "/Engine Library"));
        compare(asked.signalArguments[0][2], filePath);

        const untouched = createTemporaryObject(sectionComponent, testCase, {
            libraryPath: s.stick + "/PIONEER",
            filePath: s.stick + "/Contents/UnknownArtist/UnknownAlbum/beats-C-badcrc-44100.mp3"});
        tryVerify(() => untouched.controller.checked && !untouched.controller.busy, 120000);
        compare(untouched.visible, false, "nothing moved, no section");
    }

    Component {
        id: signalSpy
        SignalSpy {}
    }

    // Library Health's card counts the tracks with a cue point that can go
    // back, and opens the page.
    function test_libraryHealthCard() {
        const s = alignedStick();
        const hub = createTemporaryObject(hubComponent, testCase, {
            rekordboxPath: s.stick + "/PIONEER", enginePath: s.stick + "/Engine Library"});
        verify(hub !== null);
        tryVerify(() => hub.cueOriginsController.checked && !hub.cueOriginsController.busy && !hub.scanning, 240000,
                  "the checks ran");
        const card = findChild(hub, "cueOriginsCard");
        verify(card !== null);
        compare(card.foundCount, hub.cueOriginsController.awayTrackCount);
        verify(card.foundCount >= 2, "Align's tracks are counted: " + card.foundCount);
        compare(card.actionLabel, "Review cue points");
        const asked = signalSpy.createObject(testCase, {target: hub, signalName: "detailRequested"});
        card.actionRequested();
        compare(asked.count, 1);
        compare(asked.signalArguments[0][0], "cueorigins");
    }

    // Only what the page reads, for a long list of rows to tab through.
    Component {
        id: fakeControllerComponent
        QtObject {
            property bool busy: false
            property bool writing: false
            property bool checked: true
            property int stagedCount: 0
            property int awayCount: 60
            property int selectableCount: 60
            property int selectedCount: 0
            property int unreadableRecords: 0
            property string playlistName: ""
            property var playlistNames: []
            property var playlistTrackCounts: ({})
            property string errorMessage: ""
            property int scanCurrent: 0
            property int scanTotal: 0
            property string scanLabel: ""
            property var tracks: []
            signal scanCancelled()
            function scan(a, b) {}
            function cancelScan() {}
            function setTrackSelected(i, s) {}
            function setLineSelected(i, l, s) {}
            function setLineLook(i, l, look) {}
            function selectAll(s) {}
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

    function fakeLine(id, alsoName, alsoColour) {
        return {id: id, library: "Engine DJ", cue: "HOT CUE A", hot: true, colour: "#ff0000",
                name: "", sure: true, alsoName: alsoName, alsoNameOn: false,
                alsoColour: alsoColour, alsoColourOn: false, colourNow: "#00ff00",
                colourFirst: "#ff0000", firstMs: 1000, nowMs: 1200, offMs: 200,
                history: "", standing: "away", selected: false};
    }

    function fakeTrack(i, sureCount, lines) {
        return {key: "engine:" + i, title: "Track " + i, artist: "An artist",
                artworkPath: "", format: "engine", libraryPath: "/nonexistent",
                sourceId: String(i), filePath: "/nowhere/" + i + ".mp3", cues: [],
                lines: lines, awayCount: lines.length, selectedCount: 0, sureCount: sureCount,
                sureSelectedCount: 0, staged: false};
    }

    function tabPage(fake, trackCount) {
        const page = createTemporaryObject(pageComponent, testCase,
                                           {controllerForTesting: fake,
                                            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER",
                                            enginePath: "/nonexistent/TESTSTICK/Engine Library"});
        verify(page !== null, "the page must instantiate");
        const list = findChild(page, "cueOriginsList");
        verify(list !== null);
        tryVerify(() => list.count === trackCount && list.contentHeight > list.height + 1, 5000,
                  "a long list of " + trackCount);
        tryVerify(() => list.itemAtIndex(0) !== null, 2000, "the first row is made");
        return {page: page, list: list};
    }

    // #616: in a narrow window the picker and the buttons go below the count
    // and onto more lines, all of them inside the page.
    function cleanup() {
        SystemFontMetrics.generalPointSizeOverride = 0;
    }
    function test_controlsFitANarrowWindow_data() {
        return NarrowWindow.windows();
    }
    function test_controlsFitANarrowWindow(data) {
        const fake = createTemporaryObject(fakeControllerComponent, testCase, {
            selectedCount: 60, playlistNames: ["Peak Time", "Warm Up"], playlistTrackCounts: {"Peak Time": 40, "Warm Up": 20}});
        for (let i = 0; i < 60; ++i) {
            fake.tracks.push(fakeTrack(i, 1, []));
        }
        const page = tabPage(fake, 60).page;
        NarrowWindow.show(testCase, page, SystemFontMetrics, data);
        compare(NarrowWindow.settledProblems(testCase, page,
                    ["cueOriginsIntro", "cueOriginsSummary", "playlistPicker", "selectAllButton", "selectNoneButton",
                     "stageButton"], Theme.pageMargin), "");
        const row = findChild(page, "summaryRow");
        if (data.width < 620) {
            compare(row.fits, false, "the controls are below the count");
        }
        if (!row.fits) {
            for (const name of ["cueOriginsSummary", "playlistPicker"]) {
                compare(findChild(page, name).mapToItem(page, 0, 0).x, Theme.pageMargin, name + " is on the left line");
            }
        }
        if (data.width < 620 && typeof screenshotDir !== "undefined" && screenshotDir && screenshotDir.length > 0) {
            grabImage(page).save(screenshotDir + "/CueOriginsPage-narrow-" + data.width + (data.points > 0 ? "-large" : "") + ".png");
        }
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
            fake.tracks.push(fakeTrack(i, 1, []));
        }
        const made = tabPage(fake, 60);
        const list = made.list;
        const expected = [];
        for (let i = 0; i < 60; ++i) {
            expected.push({row: i, name: "trackTick"});
            expected.push({row: i, name: "expandButton"});
        }
        TabWalk.walkSequence(testCase, list, expected, 1);
        TabWalk.tabOut(testCase, list, 1, "Tab after the last row leaves the list");
        TabWalk.walkSequence(testCase, list, expected.slice().reverse(), -1);
        TabWalk.tabOut(testCase, list, -1, "Shift+Tab before the first row leaves the list");
        made.page.destroy();
        wait(0);
    }

    // Ticks disabled and enabled mixed: the disabled tick is passed over,
    // the row's expand button is still walked (#268).
    function test_tabSkipsDisabledTicks() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 60; ++i) {
            fake.tracks.push(fakeTrack(i, i % 3 === 0 ? 1 : 0, []));
        }
        const made = tabPage(fake, 60);
        const list = made.list;
        const expected = [];
        for (let i = 0; i < 60; ++i) {
            if (i % 3 === 0) {
                expected.push({row: i, name: "trackTick"});
            }
            expected.push({row: i, name: "expandButton"});
        }
        TabWalk.walkSequence(testCase, list, expected, 1);
        TabWalk.tabOut(testCase, list, 1, "Tab after the last row leaves the list");
        TabWalk.walkSequence(testCase, list, expected.slice().reverse(), -1);
        TabWalk.tabOut(testCase, list, -1, "Shift+Tab before the first row leaves the list");
        made.page.destroy();
        wait(0);
    }

    // An opened track's cue lines belong to that row: each line's tick and
    // its name and colour boxes are walked in visual order, forwards and
    // back (#268).
    function test_tabOpenedTrackWalksTheCueLinesControls() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 12; ++i) {
            fake.tracks.push(fakeTrack(i, 1, i === 0
                ? [fakeLine("l0", "name \"X\"", "colour"), fakeLine("l1", "", "")]
                : []));
        }
        const made = tabPage(fake, 12);
        const list = made.list;
        const row0 = list.itemAtIndex(0);
        verify(row0 !== null);
        mouseClick(findChild(row0, "expandButton"));
        tryVerify(() => row0.expanded === true, 2000, "the track opened");
        waitForRendering(made.page);
        tryVerify(() => !isPolishScheduled(made.page.Window.window), 2000, "the opened track is laid out");
        wait(0);
        tryVerify(() => TabWalk.findAll(row0, "cueTick").length === 2, 2000, "the cue lines are made");
        const expected = [{row: 0, name: "trackTick"},
                          {row: 0, name: "expandButton"},
                          {row: 0, name: "cueTick", n: 0},
                          {row: 0, name: "alsoName", n: 0},
                          {row: 0, name: "alsoColour", n: 0},
                          {row: 0, name: "cueTick", n: 1}];
        for (let i = 1; i < 12; ++i) {
            expected.push({row: i, name: "trackTick"});
            expected.push({row: i, name: "expandButton"});
        }
        TabWalk.walkSequence(testCase, list, expected, 1);
        TabWalk.tabOut(testCase, list, 1, "Tab after the last row leaves the list");
        TabWalk.walkSequence(testCase, list, expected.slice().reverse(), -1);
        TabWalk.tabOut(testCase, list, -1, "Shift+Tab before the first row leaves the list");
        made.page.destroy();
        wait(0);
    }

    // Coming in from outside: Tab from the control above the list lands
    // on the first usable row and Shift+Tab from a control below it on
    // the last, wherever the list is scrolled to (#268).
    function test_tabEntersTheListFromOutsideAtEitherEnd() {
        const fake = createTemporaryObject(fakeControllerComponent, testCase);
        for (let i = 0; i < 60; ++i) {
            fake.tracks.push(fakeTrack(i, 1, []));
        }
        fake.selectedCount = 60;
        const made = tabPage(fake, 60);
        const list = made.list;
        const page = made.page;
        const above = TabWalk.findButton(page, "Stage Selected");
        verify(above !== null && above.visible && above.enabled, "the control above the list");
        const below = createTemporaryObject(belowButtonComponent, testCase, {});
        verify(below !== null);
        const firstBox = () => findChild(list.itemAtIndex(0), "trackTick");
        const lastBox = () => findChild(list.itemAtIndex(59), "expandButton");

        list.positionViewAtBeginning();
        tryVerify(() => list.atYBeginning, 2000, "the list at the top");
        TabWalk.enterFromAbove(testCase, list, above, () => firstBox());
        TabWalk.enterFromBelow(testCase, list, below, () => lastBox());

        list.positionViewAtIndex(list.count - 1, ListView.End);
        tryVerify(() => list.contentY > 0, 2000, "the list scrolled to the end");
        TabWalk.enterFromAbove(testCase, list, above, () => firstBox());
        TabWalk.enterFromBelow(testCase, list, below, () => lastBox());

        made.page.destroy();
        wait(0);
    }
}
