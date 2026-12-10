// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "PixelScale.js" as PixelScale

// Matching's candidates play from their cover, as Browse's rows do: the
// page asks for the track with what the player needs, and a streaming
// track, which has no file here, does not ask.
TestCase {
    id: testCase
    name: "MatchingPage"
    width: 700
    height: 500
    visible: true
    when: windowShown

    ScanController { id: realScan }
    Component {
        id: pageComponent
        MatchingPage {
            width: 700
            height: 500
            scanController: realScan
            keyNotation: "standard"
            anchorSourceId: "1"
            anchorTitle: "Anchor"
            anchorArtist: "A"
            anchorKey: "Am"
            anchorBpm: 128.0
            anchorArtworkPath: ""
            anchorPlaylistNames: []
            browseSelectedPlaylistIndex: -1
        }
    }
    Component { id: spyComponent; SignalSpy {} }

    function candidate(id, title, streaming) {
        return {sourceId: id, title: title, artist: "Artist", key: "Am", keyRelation: "Same key", camelotLabel: "8A",
                bpm: 128.0, rating: -1, artworkPath: "", fallbackArtworkPath: "", durationSeconds: 300,
                filePath: "/stick/Contents/" + title + ".mp3", streamingSource: streaming, playlistNames: [],
                cues: [{kind: "hot", hotCueNumber: 1, positionMs: 1000}]};
    }

    function playAreas(page) {
        const found = [];
        function walk(item) {
            if (item.objectName === "candidatePlayArea") found.push(item);
            for (let i = 0; i < item.children.length; ++i) walk(item.children[i]);
        }
        walk(page);
        return found;
    }

    // The PREVIEW badge came off on 2026-11-19 (docs/experimental-features.md):
    // no text in the panel says PREVIEW or "preview, not saved" any more.
    function test_thePanelWearsNoPreviewBadge() {
        const page = createTemporaryObject(pageComponent, testCase);
        verify(page !== null);
        waitForRendering(page);
        const texts = [];
        function walk(item) {
            if (item.text !== undefined && typeof item.text === "string") texts.push(item.text);
            if (item.ToolTip && typeof item.ToolTip.text === "string") texts.push(item.ToolTip.text);
            for (let i = 0; i < item.children.length; ++i) walk(item.children[i]);
        }
        walk(page);
        verify(texts.indexOf("Matching Tracks") >= 0, "the walk reaches the title: " + texts.join(" | "));
        for (const text of texts) {
            verify(text.indexOf("PREVIEW") < 0 && text.toLowerCase().indexOf("preview:") < 0, text);
        }
    }

    // The edit mode's Save button floats over the list's bottom corner:
    // the list scrolls two rows past its last one, clear of it.
    function test_theListScrollsClearOfTheSaveButton() {
        const page = createTemporaryObject(pageComponent, testCase);
        verify(page !== null);
        const list = findChild(page, "candidatesList");
        verify(list !== null);
        verify(list.bottomMargin >= 2 * 40, "two rows of room: " + list.bottomMargin);
    }

    function test_aCandidatesCoverPlaysIt() {
        const page = createTemporaryObject(pageComponent, testCase);
        page.candidates = [candidate("2", "Bloom", ""), candidate("3", "Stream", "Beatport")];
        waitForRendering(page);
        const spy = createTemporaryObject(spyComponent, testCase, {target: page, signalName: "playRequested"});
        tryVerify(() => playAreas(page).length === 2, 2000, "a play area on each candidate's cover");
        const areas = playAreas(page);
        mouseClick(areas[0]);
        compare(spy.count, 1, "the cover plays");
        const asked = spy.signalArguments[0][0];
        compare(asked.sourceId, "2");
        compare(asked.filePath, "/stick/Contents/Bloom.mp3", "with the file the player needs");
        compare(asked.cues.length, 1);
        mouseClick(areas[1]);
        compare(spy.count, 1, "a streaming track's cover does not");
    }

    // ---- This Playlist's combo: blank rows (Sebastian's testing), a row
    // now and then an empty gap, the right height and no text. ----

    Component {
        id: fakeScanComponent
        QtObject {
            property var playlistNames: []
            property var playlistTrackCounts: ({})
            property int totalTrackCount: 0
            function findCompatibleTracks() { return []; }
        }
    }
    Component {
        id: fakeScanPageComponent
        MatchingPage {
            width: 700
            height: 500
            keyNotation: "standard"
            anchorSourceId: "1"
            anchorTitle: "Anchor"
            anchorArtist: "A"
            anchorKey: "Am"
            anchorBpm: 128.0
            anchorArtworkPath: ""
            anchorPlaylistNames: []
            browseSelectedPlaylistIndex: -1
        }
    }

    function namesFor(scan, n, prefix) {
        const names = [];
        const counts = {};
        for (let i = 1; i <= n; ++i) {
            const name = prefix + String(i).padStart(3, "0");
            names.push(name);
            counts[name] = i;
        }
        scan.playlistTrackCounts = counts;
        scan.totalTrackCount = n;
        scan.playlistNames = names;
    }

    function checkComboRows(combo, what) {
        const list = combo.popup.contentItem;
        tryVerify(() => list.count === combo.model.length
                 && (list.itemAtIndex(0) !== null || list.itemAtIndex(list.count - 1) !== null), 3000, what + ": rows built");
        waitForRendering(list);
        let built = 0;
        for (let i = 0; i < list.count; ++i) {
            const row = list.itemAtIndex(i);
            if (row === null) {
                continue;  // not built: scrolled out of the popup
            }
            ++built;
            const name = findChild(row, "playlistRowName");
            verify(name !== null, what + ": row " + i + " has its name label");
            compare(name.text, combo.model[i].name, what + ": row " + i + "'s text");
            verify(name.visible && name.width > 0 && name.height > 0,
                   what + ": row " + i + "'s name is drawn (" + name.width + " x " + name.height + ")");
            compare(row.height, 32, what + ": row " + i + "'s height");
            verify(row.visible && row.width >= list.width - 1,
                   what + ": row " + i + " as wide as the list (" + row.width + " of " + list.width + ")");
        }
        verify(built > 5, what + ": rows built " + built);
        checkRowsDrawn(list, "playlistRowName", what);
    }

    // The panel's target playlist follows Browse: seeded from the playlist
    // Browse shows when the anchor is picked, and again whenever Browse
    // moves to another playlist while the panel is open. The combo's own
    // pick holds until Browse moves again (Sebastian 2026-10-17: the panel
    // kept the playlist it was opened from while Browse showed another).
    function test_theTargetPlaylistFollowsBrowse() {
        const scan = createTemporaryObject(fakeScanComponent, testCase);
        namesFor(scan, 5, "Playlist ");
        const page = createTemporaryObject(fakeScanPageComponent, testCase,
                                           {scanController: scan, browseSelectedPlaylistIndex: 2});
        compare(page.targetPlaylistIndex, 2, "seeded from Browse's playlist");
        compare(page.targetPlaylistName, "Playlist 002");
        page.browseSelectedPlaylistIndex = 3;
        compare(page.targetPlaylistIndex, 3, "follows Browse while open");
        page.targetPlaylistIndex = 1;  // the combo's own pick
        compare(page.targetPlaylistName, "Playlist 001");
        page.browseSelectedPlaylistIndex = 4;
        compare(page.targetPlaylistIndex, 4, "Browse moving again wins over the pick");
        page.anchorSourceId = "2";
        compare(page.targetPlaylistIndex, 4, "a new anchor seeds from Browse too");
        page.browseSelectedPlaylistIndex = 0;
        compare(page.targetPlaylistName, "", "All tracks: no target");
    }

    // The playlist combo's popup keeps its own 1 px on every side:
    // FluentWinUI3, the Windows style, gives a Popup 16 on each side
    // itself, which `padding` alone does not reach (#230). Under that
    // style on Windows and in the Fluent lane elsewhere.
    function test_thePlaylistPopupKeepsItsOwnPadding() {
        const scan = createTemporaryObject(fakeScanComponent, testCase);
        namesFor(scan, 3, "Playlist ");
        const page = createTemporaryObject(fakeScanPageComponent, testCase, {scanController: scan});
        const popup = findChild(page, "playlistCombo").popup;
        compare(popup.topPadding, 1, "top");
        compare(popup.bottomPadding, 1, "bottom");
        compare(popup.leftPadding, 1, "left");
        compare(popup.rightPadding, 1, "right");
    }

    function test_thePlaylistComboHasNoBlankRows() {
        const scan = createTemporaryObject(fakeScanComponent, testCase);
        namesFor(scan, 30, "Playlist ");
        const page = createTemporaryObject(fakeScanPageComponent, testCase, {scanController: scan});
        const combo = findChild(page, "playlistCombo");
        verify(combo !== null);
        waitForRendering(page);
        for (let round = 0; round < 20; ++round) {
            mouseClick(combo);
            tryVerify(() => combo.popup.opened, 3000, "opens, round " + round);
            checkComboRows(combo, "round " + round);
            // And scrolled to its end, the rows below built as they come.
            combo.popup.contentItem.positionViewAtEnd();
            checkComboRows(combo, "scrolled, round " + round);
            combo.popup.close();
            tryVerify(() => !combo.popup.visible, 3000, "closes, round " + round);
        }
    }

    function test_thePlaylistComboHasNoBlankRowsRightAfterTheNamesArrive() {
        const scan = createTemporaryObject(fakeScanComponent, testCase);
        const page = createTemporaryObject(fakeScanPageComponent, testCase, {scanController: scan});
        const combo = findChild(page, "playlistCombo");
        waitForRendering(page);
        for (let round = 0; round < 20; ++round) {
            namesFor(scan, 30 + round % 3, round % 2 ? "Crate " : "Playlist ");
            mouseClick(combo);
            tryVerify(() => combo.popup.opened, 3000, "opens, round " + round);
            checkComboRows(combo, "after the names changed, round " + round);
            combo.popup.close();
            tryVerify(() => !combo.popup.visible, 3000, "closes, round " + round);
        }
    }

    function test_thePlaylistComboHasNoBlankRowsWhenTheNamesChangeWhileOpen() {
        const scan = createTemporaryObject(fakeScanComponent, testCase);
        namesFor(scan, 4, "Early ");
        const page = createTemporaryObject(fakeScanPageComponent, testCase, {scanController: scan});
        const combo = findChild(page, "playlistCombo");
        waitForRendering(page);
        for (let round = 0; round < 20; ++round) {
            mouseClick(combo);
            tryVerify(() => combo.popup.opened, 3000, "opens, round " + round);
            namesFor(scan, 30 + round % 3, round % 2 ? "Crate " : "Playlist ");
            checkComboRows(combo, "changed while open, round " + round);
            combo.popup.close();
            tryVerify(() => !combo.popup.visible, 3000, "closes, round " + round);
            namesFor(scan, 4 + round % 3, "Early ");
        }
    }

    // The popup's list has rows of its own, never the combo's
    // delegateModel. Under org.kde.breeze the combo's popup is a Menu
    // with a ListView of its own on that delegateModel, and Qt 6.11 hands
    // every view every row any of them makes (QQuickItemView::createdItem):
    // a second list on the shared model kept rows it never asked for, lost
    // them when the combo rebuilt the model on a change of
    // playlistComboModel, and read one on its next wheel. Both Browse
    // crashes of 2026-10-17 were that. tests/qml-storm/tst_ScanPageStorm.qml
    // walks the list under those conditions; this pins the shape, since no
    // style the suite runs shares the model.
    function test_thePlaylistComboListHasRowsOfItsOwn() {
        const scan = createTemporaryObject(fakeScanComponent, testCase);
        namesFor(scan, 30, "Playlist ");
        const page = createTemporaryObject(fakeScanPageComponent, testCase, {scanController: scan});
        const combo = findChild(page, "playlistCombo");
        waitForRendering(page);
        mouseClick(combo);
        tryVerify(() => combo.popup.opened, 3000, "opens");
        const list = combo.popup.contentItem;
        verify(list.model !== combo.delegateModel, "the list is not on the combo's delegateModel");
        compare(list.model.length, page.playlistComboModel.length, "its rows are the page's own list");
        compare(list.count, combo.count);
    }

    // The text of every row in sight, as drawn: the window's own frame
    // (the popup is in its overlay), read under each row's name label,
    // must hold pixels unlike the row's ground beside it.
    function checkRowsDrawn(list, labelName, what) {
        // The list's own window: the overlay of the test's window, or a
        // window of the popup's own where popups are native windows.
        const ground = list.Window.contentItem;
        const image = grabImage(ground);
        // Device pixels per logical one (PixelScale.js): 2 on a Retina Mac.
        const s = PixelScale.scale(image, ground);
        const lum = c => 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b;
        let looked = 0;
        for (let i = 0; i < list.count; ++i) {
            const row = list.itemAtIndex(i);
            if (row === null || row.y - list.contentY < 0 || row.y - list.contentY + row.height > list.height) {
                continue;
            }
            if (row.mapToItem(ground, 0, row.height).y > ground.height) {
                continue;  // below the window's edge
            }
            const name = findChild(row, labelName);
            // Ink is measured against the label's own ground, the commonest
            // shade under it, not a pixel taken beside it: whatever paints
            // the row (a style's own shading, a hover, the current row's
            // outline) is then what the text is told apart from.
            const origin = name.mapToItem(ground, 0, 0);
            const shades = [];
            for (let y = 0; y < name.height; y += 1 / s) {
                for (let x = 0; x < Math.min(name.width, 60); x += 1 / s) {
                    shades.push(lum(PixelScale.pixel(image, ground, origin.x + x, origin.y + y)));
                }
            }
            const sorted = shades.slice().sort((p, q) => p - q);
            const back = sorted[Math.floor(sorted.length / 2)];
            const ink = shades.filter(v => Math.abs(v - back) > 0.15).length;
            if (ink < 3) {
                // What a run elsewhere (a Mac) needs to say why: the grab,
                // and the numbers the sampling worked from.
                const file = screenshotDir && screenshotDir.length > 0
                    ? screenshotDir + "/blank-row-matching-" + what.replace(/[^A-Za-z0-9]+/g, "-") + "-row" + i + ".png" : "";
                if (file.length > 0) {
                    image.save(file);
                }
                fail(what + ": row " + i + " (" + name.text + ") shows no text: " + ink + " pixels of ink in "
                     + shades.length + " sampled, shades " + sorted[0].toFixed(3) + " to "
                     + sorted[sorted.length - 1].toFixed(3) + ", label at " + origin.x + "," + origin.y + " "
                     + name.width + "x" + name.height + ", grab " + image.width + "x" + image.height + " of "
                     + ground.width + "x" + ground.height + " (scale " + s + ", dpr " + Screen.devicePixelRatio
                     + "), popup window " + (list.Window.window === testCase.Window.window ? "the test's" : "its own")
                     + (file.length > 0 ? ", saved " + file : ""));
            }
            ++looked;
        }
        verify(looked > 4, what + ": rows looked at " + looked);
    }

    // ---- Experimental: the kick filter, the groove order and the listen
    // pass behind them. Off, nothing of them shows and the controller is
    // asked as it always was. ----

    Component {
        id: mixScanComponent
        QtObject {
            property var playlistNames: []
            property var playlistTrackCounts: ({})
            property int totalTrackCount: 0
            property var calls: []
            property var answer: []
            property var anchorMeasures: ({ listened: false })
            property var summary: ({})
            function findCompatibleTracks() {
                calls.push(Array.prototype.slice.call(arguments));
                return answer;
            }
            function mixMeasuresOf(sourceId) { return anchorMeasures; }
            function lastMixFitSummary() { return summary; }
        }
    }
    Component {
        id: mixFitComponent
        QtObject {
            property bool busy: false
            property bool stopping: false
            property bool readingGrids: false
            property int minutesToListen: 3
            property int activateCalls: 0
            function activate() { ++activateCalls; }
            property bool ready: true
            property bool available: true
            property string unavailableReason: ""
            property string problem: ""
            property int progressDone: 0
            property int progressTotal: 0
            property string currentTrack: ""
            property int measuredCount: 0
            property int unmeasuredCount: 0
            property int noGridCount: 0
            property int unreadableCount: 0
            property int measuresRevision: 0
            property int listenCalls: 0
            property int cancelCalls: 0
            function listen() { ++listenCalls; }
            function cancel() { ++cancelCalls; }
        }
    }

    // offerGrooveOrder: the groove order is switched off as shipped; its
    // tests turn it on, so turning it on later is an already tested change.
    // Left out, the page keeps its own default, which the shipped state
    // tests check.
    function mixPage(experimental, scanProperties, fitProperties, offerGrooveOrder) {
        const scan = createTemporaryObject(mixScanComponent, testCase, scanProperties || {});
        const fit = createTemporaryObject(mixFitComponent, testCase, fitProperties || {});
        const properties = {scanController: scan, mixFitController: fit,
                            experimentalFeaturesEnabled: experimental,
                            // Room for the section's lines and a few rows below them.
                            height: 900};
        if (offerGrooveOrder === true) {
            properties.grooveOrderOffered = true;
        }
        const page = createTemporaryObject(fakeScanPageComponent, testCase, properties);
        waitForRendering(page);
        return {page: page, scan: scan, fit: fit};
    }

    function lastCall(scan) {
        return scan.calls[scan.calls.length - 1];
    }

    function mixCandidate(id, step, words, diffMs) {
        const c = candidate(id, "Track " + id, "");
        c.grooveStep = step;
        c.grooveWords = words;
        c.grooveScore = step > 0 ? 0.5 : undefined;
        c.kickDiffMs = diffMs;
        return c;
    }

    // What keeps every other write out while a pass runs in this process
    // is the dialog being modal (the hold lets a further direct write in):
    // with it open, Save's shortcut and the page's own buttons do nothing.
    Component {
        id: saveSessionComponent
        QtObject {
            property bool dirty: true
            property int pendingCount: 1
            property string state: "idle"
            property var changes: []
            property int saves: 0
            function save() { ++saves; }
        }
    }
    Component {
        id: saveButtonComponent
        SaveOverlayButton {
            x: 500
            y: 20
        }
    }

    // A row with no groove score says so where its mark would be.
    function test_noGrooveIsSaid() {
        const words = "Too little above its kick and bass to compare a groove.";
        const t = mixPage(true, {answer: [mixCandidate("2", 2, "Same swing.", 0), mixCandidate("3", 0, words, 0)]},
                          {}, true);
        const list = findChild(t.page, "candidatesList");
        tryVerify(() => list.count === 2, 2000, "two candidates");
        findChild(t.page, "mixOrderCombo").activated(1);
        const first = findChild(list.itemAtIndex(0), "grooveNoneMark");
        const second = findChild(list.itemAtIndex(1), "grooveNoneMark");
        verify(!first.visible, "a scored row has its mark, not this");
        verify(second.visible, "a row with no score says so");
        compare(second.Accessible.name, "No groove fit. " + words);
        verify(!findChild(list.itemAtIndex(1), "grooveMark").visible, "and has no mark");
    }

    function test_theDialogKeepsOtherWritesOut() {
        const t = mixPage(true, {}, {measuredCount: 2, unmeasuredCount: 3});
        const session = createTemporaryObject(saveSessionComponent, testCase);
        const save = createTemporaryObject(saveButtonComponent, testCase, {session: session});
        verify(save.visible && save.canSave, "a Save to be had");
        keySequence(StandardKey.Save);
        compare(session.saves, 1, "Ctrl+S saves while nothing listens");
        t.fit.busy = true;
        const popup = findChild(t.page, "listenPopup");
        tryVerify(() => popup.opened, 3000, "the panel while it runs");
        verify(popup.modal, "modal");
        keySequence(StandardKey.Save);
        compare(session.saves, 1, "Ctrl+S does nothing while it runs");
        mouseClick(findChild(save, "saveButton"));
        compare(session.saves, 1, "nor does Save's button");
        // A page button that would answer without the dialog over it.
        const kicks = findChild(t.page, "kicksAlikeButton");
        verify(kicks.visible && kicks.enabled, "a button that would answer");
        const wasChecked = kicks.checked;
        mouseClick(kicks);
        compare(kicks.checked, wasChecked, "nor the page's own buttons");
        t.fit.busy = false;
        tryVerify(() => !popup.opened, 3000);
    }

    function test_mixFitIsExperimental() {
        const off = mixPage(false);
        compare(findChild(off.page, "mixFitSection").visible, false, "not shown by default");
        verify(off.scan.calls.length > 0, "the page asked for candidates");
        compare(lastCall(off.scan).length, 6, "and asked as it always did, nothing of the mix fit");

        const on = mixPage(true);
        const section = findChild(on.page, "mixFitSection");
        verify(section.visible, "shown with Experimental on");
        verify(findChild(section, "experimentalBadge").visible, "and says it is experimental");
        verify(findChild(on.page, "kicksAlikeButton").visible);
        verify(!findChild(on.page, "mixOrderCombo").visible, "the groove order is not offered as shipped");
        const asked = lastCall(on.scan);
        compare(asked.length, 7, "the mix fit is asked for");
        compare(asked[6].kicksAlike, false, "the kick filter off by default");
        compare(asked[6].order, "keyAndTempo", "and today's order");

        const offered = mixPage(true, {}, {}, true);
        verify(findChild(offered.page, "mixOrderCombo").visible, "offered once switched on");
    }

    // As shipped the order by groove fit is switched off (ten pairs listened
    // to gave no clear winner): no Sort choice, no marks on rows that have a
    // score, and the controller is only ever asked for key and tempo, even
    // with mixOrder left at "groove".
    function test_theGrooveOrderIsSwitchedOff() {
        const words = "Too little above its kick and bass to compare a groove.";
        const t = mixPage(true, {answer: [mixCandidate("2", 3, "Same swing.", 0), mixCandidate("3", 0, words, 0)],
                                 summary: {grooveOrderApplied: true, withoutGrooveAfter: 1},
                                 anchorMeasures: { listened: true, error: "", steadyKick: true, hasGroove: false }});
        const list = findChild(t.page, "candidatesList");
        tryVerify(() => list.count === 2, 2000, "two candidates");
        verify(!findChild(t.page, "mixOrderCombo").visible, "no Sort choice");
        t.page.mixOrder = "groove";
        tryVerify(() => t.scan.calls.length > 0 && lastCall(t.scan)[6].order === "keyAndTempo", 2000);
        wait(300);
        verify(t.scan.calls.every(c => c[6].order === "keyAndTempo"), "never asked for the groove order");
        const mark = findChild(list.itemAtIndex(0), "grooveMark");
        const none = findChild(list.itemAtIndex(1), "grooveNoneMark");
        verify(!mark.visible, "no mark on a row with a score");
        verify(!none.visible, "nor the no groove words");
        compare(mark.Accessible.name, "", "nothing of the groove read out");
        compare(none.Accessible.name, "", "nor of its absence");
        compare(findChild(t.page, "listenButton").ToolTip.text,
                "Reads the audio of each track once to measure its kick. What is done is kept on the stick.");
        // The hidden combo leaves the badge at the row's right edge.
        const section = findChild(t.page, "mixFitSection");
        const badge = findChild(section, "experimentalBadge");
        waitForPolish(badge.parent);
        compare(Math.round(badge.mapToItem(section, 0, 0).x + badge.width), Math.round(section.width),
                "the badge at the right edge");
        compare(findChild(t.page, "anchorMixNote").text, "", "nothing said of the anchor's groove");
        compare(findChild(t.page, "mixFitLeftOutNote").text, "", "nor of tracks without one");
        verify(findChild(t.page, "kicksAlikeButton").visible, "the kick filter stays");
        compare(t.page.grooveOrderOffered, false, "switched off as shipped");
    }

    function test_theKickFilterAndTheGrooveOrderReachTheController() {
        const t = mixPage(true, {}, {}, true);
        const button = findChild(t.page, "kicksAlikeButton");
        mouseClick(button);
        verify(t.page.kicksAlike, "the button turns the filter on");
        tryVerify(() => lastCall(t.scan)[6].kicksAlike === true, 2000, "the controller is asked to filter");
        compare(lastCall(t.scan)[6].order, "keyAndTempo");

        const combo = findChild(t.page, "mixOrderCombo");
        combo.activated(1);
        compare(t.page.mixOrder, "groove");
        compare(combo.currentText, "Groove");
        tryVerify(() => lastCall(t.scan)[6].order === "groove", 2000, "the controller is asked for the groove order");
        compare(lastCall(t.scan)[6].kicksAlike, true, "the filter stays on");

        // The other filters' arguments are as they were.
        compare(lastCall(t.scan)[0], "1");
        compare(lastCall(t.scan)[3], 5);

        // New measures ask again.
        const before = t.scan.calls.length;
        t.fit.measuresRevision = 1;
        tryVerify(() => t.scan.calls.length > before, 2000, "measures arriving refresh the list");

        t.page.clearAllFilters();
        compare(t.page.kicksAlike, false, "Clear All Filters clears the kick filter too");
    }

    function test_theListenedLineAndTheProgress() {
        const t = mixPage(true, {}, {measuredCount: 2, unmeasuredCount: 3});
        verify(t.fit.activateCalls >= 1, "the panel shown with Experimental on asks for the stick's cache");
        const label = findChild(t.page, "listenedLabel");
        compare(label.text, "2 of 5 tracks listened to.");
        const listen = findChild(t.page, "listenButton");
        verify(listen.visible);
        compare(listen.text, "Listen to the rest");
        mouseClick(listen);
        compare(t.fit.listenCalls, 1, "the button starts the pass");
        const popup = findChild(t.page, "listenPopup");
        verify(popup !== null && !popup.opened, "no panel while nothing runs");
        verify(popup.modal && popup.closePolicy === Popup.NoAutoClose, "modal, and nothing closes it");
        const overlay = popup.contentItem;
        verify(findChild(t.page, "listenDialog") === null, "the old dialog is gone");
        verify(findChild(t.page, "listenProgress") === null && findChild(t.page, "listenProgressLabel") === null,
               "so are its own bar and label");

        // The pass is shown in the shared progress panel.
        t.fit.busy = true;
        t.fit.readingGrids = true;
        t.fit.progressTotal = 3;
        tryVerify(() => popup.opened, 3000, "the panel while it runs");
        const report = findChild(overlay, "progressReport");
        verify(report.indeterminate, "reading beat grids has no known total: the bar sweeps");
        compare(report.phase, "reading");
        t.fit.readingGrids = false;
        t.fit.progressDone = 1;
        t.fit.currentTrack = "Isfahan.mp3";
        compare(report.phase, "listening");
        verify(!report.indeterminate);
        compare(report.unitsDone, 1);
        compare(report.unitsTotal, 3);
        compare(findChild(report, "currentItemLabel").text, "Isfahan.mp3");
        verify(findChild(overlay, "busyOverlayNote").text.indexOf("The stick is taken") === 0,
               "the stick note stays inside the panel");
        verify(!listen.enabled, "no second pass from the page meanwhile");
        let closedMeanwhile = false;
        const watch = () => { if (!popup.opened) closedMeanwhile = true; };
        popup.openedChanged.connect(watch);
        keyClick(Qt.Key_Escape);
        mouseClick(t.page, 2, 2);
        wait(50);
        verify(!closedMeanwhile && popup.opened, "neither Escape nor a click outside closes it");
        const cancel = findChild(report, "cancelButton");
        compare(t.fit.cancelCalls, 0, "and neither cancels");
        mouseClick(cancel);
        compare(t.fit.cancelCalls, 1, "Cancel cancels");
        t.fit.stopping = true;
        compare(findChild(overlay, "busyOverlayTitle").text, "Stopping after the tracks in hand");
        verify(!cancel.enabled, "Cancel once");
        t.fit.stopping = false;

        verify(!closedMeanwhile && popup.opened, "the panel stays while the pass stops");
        popup.openedChanged.disconnect(watch);

        t.fit.busy = false;
        tryVerify(() => !popup.opened, 3000, "the panel goes when the pass has ended");
        t.fit.measuredCount = 5;
        t.fit.unmeasuredCount = 0;
        compare(label.text, "5 of 5 tracks listened to.");
        verify(!listen.visible, "nothing left to listen to: no button");
        verify(t.fit.listenCalls === 1, "and it never started by itself");
    }

    function test_noKeyReachesThePageDuringThePass() {
        const t = mixPage(true, {}, {measuredCount: 2, unmeasuredCount: 3}, true);
        const field = findChildByPlaceholder(t.page, "Filter results by title or artist…");
        verify(field !== null, "the filter field");
        field.forceActiveFocus();
        keyClick(Qt.Key_A);
        compare(field.text, "a", "typing reaches the field while nothing runs");
        t.fit.busy = true;
        const popup = findChild(t.page, "listenPopup");
        tryVerify(() => popup.opened, 3000, "the panel while it runs");
        keyClick(Qt.Key_B);
        keyClick(Qt.Key_C);
        compare(field.text, "a", "no key reaches the field during the pass");
        t.fit.busy = false;
        tryVerify(() => !popup.visible, 3000, "the panel goes");
        tryVerify(() => field.activeFocus, 2000, "the field has its focus back");
        keyClick(Qt.Key_D);
        compare(field.text, "ad", "and the keys reach the field again");
    }

    function findChildByPlaceholder(item, placeholder) {
        if (item.placeholderText === placeholder) {
            return item;
        }
        for (let i = 0; i < item.children.length; ++i) {
            const found = findChildByPlaceholder(item.children[i], placeholder);
            if (found) {
                return found;
            }
        }
        return null;
    }

    // Before it starts the panel says what listening costs: the time, and
    // the stick taken for it.
    function test_theCostIsSaidBeforeListening() {
        const t = mixPage(true, {}, {measuredCount: 2, unmeasuredCount: 300, minutesToListen: 5});
        const note = findChild(t.page, "listenCostNote");
        verify(note.visible);
        compare(note.text, "Listening takes about 5 minutes for these tracks, and the stick is taken for that time: "
                + "no other stick task can run meanwhile. Playback stops after the current track, and closing the "
                + "window asks whether to cancel listening. With rekordbox or Engine DJ running, a second warning "
                + "appears; it can be ignored while Seabass listens.");
        t.fit.minutesToListen = 1;
        verify(note.text.indexOf("about 1 minute for") >= 0, note.text);
        const dashes = [String.fromCharCode(0x2014), String.fromCharCode(0x2013), "--"];
        verify(dashes.every(d => note.text.indexOf(d) < 0), note.text);
        t.fit.unmeasuredCount = 0;
        verify(!note.visible, "nothing to listen to: nothing said");
    }

    function test_theAnchorSaysWhatIsKnownOfIt() {
        const t = mixPage(true);
        const note = findChild(t.page, "anchorMixNote");
        verify(note.visible);
        compare(note.text, "This track has not been listened to yet.");
        t.scan.anchorMeasures = { listened: true, error: "", steadyKick: false, hasGroove: true };
        t.fit.measuresRevision = 1;
        compare(note.text, "", "listened to, nothing asked of it: nothing to say");
        verify(!note.visible);
        mouseClick(findChild(t.page, "kicksAlikeButton"));
        compare(note.text, "No steady kick was found in this track, so every kick is kept.");
        t.scan.anchorMeasures = { listened: true, error: "too short", steadyKick: false, hasGroove: false };
        t.fit.measuresRevision = 2;
        compare(note.text, "This track could not be measured: it is too short to measure.");
        t.scan.anchorMeasures = { listened: true, error: "grid does not fit", steadyKick: false, hasGroove: false };
        t.fit.measuresRevision = 3;
        compare(note.text, "This track could not be measured: its beat grid does not fit its audio.");
    }

    function test_aRowShowsItsGrooveAndItsKick() {
        const words = "Same swing. Bass sits between the picked track's kicks.";
        const t = mixPage(true, {answer: [mixCandidate("2", 3, words, 3.2), mixCandidate("3", 1, "Another swing.", -2)]},
                          {}, true);
        const list = findChild(t.page, "candidatesList");
        tryVerify(() => list.count === 2, 2000, "two candidates");
        const marks = () => {
            const found = [];
            for (let i = 0; i < list.count; ++i) {
                found.push({groove: findChild(list.itemAtIndex(i), "grooveMark"), kick: findChild(list.itemAtIndex(i), "kickMark")});
            }
            return found;
        };
        verify(!marks()[0].groove.visible, "no groove mark in today's order");
        verify(!marks()[0].kick.visible, "no kick mark without the kick filter");

        findChild(t.page, "mixOrderCombo").activated(1);
        const strong = marks()[0].groove;
        verify(strong.visible, "a groove mark in the groove order");
        compare(strong.step, 3);
        compare(strong.words, "Groove fit: strong. " + words, "its tooltip says what was found");
        compare(marks()[1].groove.words, "Groove fit: weak. Another swing.");

        mouseClick(findChild(t.page, "kicksAlikeButton"));
        const later = marks()[0].kick;
        verify(later.visible, "a kick mark with the kick filter on");
        compare(later.text, "3 ms");
        compare(t.page.kickWords(later.diffMs), "Its kick lands 3 ms later than the picked track's.");
        compare(t.page.kickWords(-2), "Its kick lands 2 ms sooner than the picked track's.");
        compare(later.Accessible.name, "Its kick lands 3 ms later than the picked track's.", "said to a screen reader too");
        compare(strong.Accessible.name, strong.words, "the groove mark too");

        // No dashes in anything the section or the marks say.
        const texts = [findChild(t.page, "listenedLabel").text, strong.words, t.page.kickWords(3), t.page.kickWords(0)];
        for (const text of texts) {
            const dashes = [String.fromCharCode(0x2014), String.fromCharCode(0x2013), "--"];
            verify(dashes.every(d => text.indexOf(d) < 0), text);
        }

        t.page.experimentalFeaturesEnabled = false;
        verify(!marks()[0].groove.visible && !marks()[0].kick.visible, "Experimental off: no marks");
    }

    // Tracks that cannot be listened to are counted and said, never left
    // out of the count.
    function test_whatCannotBeListenedToIsSaid() {
        const t = mixPage(true, {}, {measuredCount: 3, unmeasuredCount: 0, noGridCount: 1, unreadableCount: 1});
        compare(findChild(t.page, "listenedLabel").text,
                "3 of 5 tracks listened to. 2 could not be listened to: 1 has no beat grid, 1 could not be read.");
        t.fit.noGridCount = 2;
        t.fit.unreadableCount = 0;
        compare(findChild(t.page, "listenedLabel").text,
                "3 of 5 tracks listened to. 2 could not be listened to: 2 have no beat grid.");
    }

    function test_listeningWaitsForTheCacheAndSaysWhatWentWrong() {
        const t = mixPage(true, {}, {measuredCount: 0, unmeasuredCount: 4, ready: false});
        const button = findChild(t.page, "listenButton");
        verify(button.visible && !button.enabled, "not before the stick's cache is read");
        t.fit.ready = true;
        verify(button.enabled, "once it is");
        verify(!findChild(t.page, "listenProblem").visible, "no problem to say");
        t.fit.problem = "Listening stopped: the stick was removed. What was measured before is kept.";
        verify(findChild(t.page, "listenProblem").visible, "a pass that stopped early says why");
        compare(findChild(t.page, "listenProblem").text, t.fit.problem);
        t.fit.available = false;
        t.fit.unavailableReason = "This is a backup being browsed: its tracks are not here to listen to.";
        verify(findChild(t.page, "listenUnavailable").visible, "a library that cannot be listened to says why");
        verify(!findChild(t.page, "listenedLabel").visible && !button.visible, "and offers nothing");
        verify(findChild(t.page, "untestedNote").visible, "and the panel says it is untested");
    }

    function test_whatTheFilterLeftOutIsSaid() {
        const t = mixPage(true, {summary: {kickFilterApplied: true, grooveOrderApplied: true, notListenedLeftOut: 37,
                                           withoutGrooveAfter: 1}}, {}, true);
        const note = findChild(t.page, "mixFitLeftOutNote");
        verify(!note.visible, "nothing said while neither is asked for");
        mouseClick(findChild(t.page, "kicksAlikeButton"));
        tryCompare(note, "text", "37 tracks that may fit were left out: not measured, for want of listening or of a "
                                 + "beat grid.");
        findChild(t.page, "mixOrderCombo").activated(1);
        tryCompare(note, "text", "37 tracks that may fit were left out: not measured, for want of listening or of a "
                                 + "beat grid. 1 track without a groove come after the others.");
    }
}
