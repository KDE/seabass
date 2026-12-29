// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "PixelScale.js" as PixelScale

// The hot cue pads under the zoomed waveform (#102): a free pad pressed gets
// a cue under the line, a taken one jumps, Q takes the cue to the beat, and
// the status line says what cannot be done. A pad's menu moves, clears, names
// and colours its cue. Stand-ins for the player and for
// CuePadController (its own test is cue_pad_controller_test); on a real stick
// and in the real window: tst_QuitKeepsUnsaved.
TestCase {
    id: testCase
    name: "CuePads"
    width: 1400
    height: 800
    visible: true
    when: windowShown

    readonly property real trackMs: 240000

    Component {
        id: playerComponent
        QtObject {
            property bool hasTrack: true
            property string currentFormat: "rekordbox"
            property string currentSourceId: "7"
            property string currentLibraryPath: "/fixture/PIONEER"
            property string currentFilePath: "/fixture/Contents/a.mp3"
            property string title: "Major Tom"
            property string artist: "DJ Amador"
            property real duration: testCase.trackMs
            property real position: 0
            property bool playing: false
            property var waveform: []
            property string waveformLook: "rekordbox-3band"
            property var cues: [{kind: "hot", hotCueNumber: 1, positionMs: 64000, color: "#e62828", isLoop: false,
                                 comment: "Drop"}]
            property var stickCues: cues
            property int trackSerial: 1
            property int durationSerial: trackSerial
            property var beatTimesMs: []
            property var seeks: []
            property var jumps: []
            // A beat every 500 ms from 1000 to 200000, drawn.
            property bool hasDrawnBeats: true
            function nearestBeat(ms) {
                return hasDrawnBeats && ms >= 1000 && ms <= 200000 ? Math.round(ms / 500) * 500 : undefined;
            }
            function cuePositionAt(ms) { return ms + 50; }
            function beatTicksAt(durationMs, widthPx) { return []; }
            // Cues are held 50 ms after the player's time.
            function cuesOnGridTimeline(format, path, cues) {
                return cues.map((cue) => Object.assign({}, cue, {positionMs: cue.positionMs - (format === "engine" ? 50 : 0)}));
            }
            function jumpToHotCue(number) {
                jumps = jumps.concat([number]);
                return cues.some((cue) => cue.hotCueNumber === number);
            }
            function seek(ms) { seeks = seeks.concat([ms]); position = ms; seeked(ms); }
            function togglePlay() { playing = !playing; }
            signal seeked(real positionMs)
            signal trackChanged()
            function changeTrack() {
                currentFilePath = "/fixture/Contents/b.mp3";
                currentSourceId = "8";
                ++trackSerial;
                trackChanged();
            }
        }
    }

    // CuePadController's names. Pad 1 a cue, 2 a loop, 3 only in Engine, 4 set
    // and 5 cleared but not saved, 6 to 8 free.
    // Engine's colours for the pads (engineDefaultPadColour).
    readonly property var defaultColours: ["#f4d338", "#ef8130", "#aa55c4", "#ce3239", "#86c64b", "#20c670", "#00a8a9", "#1571e2"]
    function padMaps() {
        return testCase.defaultColours.map((colour, i) => Object.assign({
            pad: i + 1, state: "free", name: "", color: "", defaultColor: colour, positionMs: -1, unsaved: false, change: "",
            ownColor: false, libraries: [], differs: false, canEdit: true, refusal: "", leftAlone: ""},
            [{state: "taken", name: "Drop", color: "#3050ff", positionMs: 64050},
             {state: "loop", name: "Round", positionMs: 80050, canEdit: false, refusal: "Pad 2 is a loop. Loops cannot be changed here."},
             {state: "elsewhere", name: "Bass", positionMs: 30050, libraries: ["DeviceLibrary: no cue", "Engine DJ: 0:30.050"],
              differs: true},
             {state: "taken", name: "", positionMs: 90050, unsaved: true, isNew: true, change: "Hot cue 4 set at 1:30"},
             {state: "cleared", unsaved: true, change: "Hot cue 5 cleared"}][i] || {}));
    }
    Component {
        id: padsComponent
        QtObject {
            property string state: "ready"
            property string statusText: ""
            property bool canEdit: true
            property bool canReadAgain: false
            property var pads: testCase.padMaps()
            property int unsavedCount: 0
            property string unsavedText: ""
            property int pendingRevision: 0
            property string message: ""
            property var shown: []
            property var sets: []
            property var taken: []
            property int reads: 0
            property var moves: []
            property var cleared: []
            property var everywhere: []
            // [pad, name, colour], undefined for what was not asked.
            property var labels: []
            // Every edit is refused with it.
            property string refuseWith: ""
            function edited() { message = refuseWith; return refuseWith.length === 0; }
            function showTrack(format, libraryPath, sourceId, filePath, title) { shown = shown.concat([filePath]); }
            function setAt(pad, ms) {
                if (refuseWith.length === 0) {
                    sets = sets.concat([[pad, ms]]);
                }
                return edited();
            }
            function moveTo(pad, ms) { moves = moves.concat([[pad, ms]]); return edited(); }
            function clear(pad) { cleared = cleared.concat([pad]); return edited(); }
            function setInEveryLibrary(pad) { everywhere = everywhere.concat([pad]); return edited(); }
            function label(pad, name, color) { labels = labels.concat([[pad, name, color]]); return edited(); }
            function rename(pad, name) { return label(pad, name, undefined); }
            function recolor(pad, color) { return label(pad, undefined, color); }
            function takeBack(pad) { taken = taken.concat([pad]); return true; }
            // [pad, "move" | "hot" | "loop"] (#516).
            property var splits: []
            function moveLoop(pad) { splits = splits.concat([[pad, "move"]]); return edited(); }
            function keepHotCue(pad) { splits = splits.concat([[pad, "hot"]]); return edited(); }
            function keepLoop(pad) { splits = splits.concat([[pad, "loop"]]); return edited(); }
            function readAgain() { ++reads; }
            function clearMessage() { message = ""; }
        }
    }
    Component { id: settingsComponent; AppSettingsController {} }
    Component { id: popupComponent; WaveformZoomPopup {} }
    Component {
        id: windowComponent
        ApplicationWindow {
            id: smallWindow
            property alias popup: windowPopup
            required property var player
            required property var pads
            visible: true
            Item {
                WaveformZoomPopup {
                    id: windowPopup
                    playbackController: smallWindow.player
                    cuePads: smallWindow.pads
                }
            }
        }
    }

    function init() {
        failOnWarning(/TypeError/);
        failOnWarning(/ReferenceError/);
        failOnWarning(/Unable to assign/);
        failOnWarning(/Binding loop/);
    }
    function cleanup() {
        SystemFontMetrics.generalPointSizeOverride = 0;
    }

    function part(popup, name) {
        const item = findChild(popup.contentItem, name);
        verify(item !== null, name);
        return item;
    }
    // A popup open on a player at 60120 ms, with pads that can be set unless
    // `edits` is false. Q is off, so a cue goes where the line is.
    function open(options) {
        const o = options || {};
        const player = createTemporaryObject(playerComponent, testCase, Object.assign({position: 60120}, o.player || {}));
        // Keys go to the active window, which test_everythingFits' may have been.
        testCase.Window.window.requestActivate();
        tryCompare(testCase.Window.window, "active", true);
        // Off the pads, where the test before may have left it.
        mouseMove(testCase, 1, 1);
        const pads = o.edits === false ? null : createTemporaryObject(padsComponent, testCase, o.pads || {});
        const popup = createTemporaryObject(popupComponent, testCase, Object.assign(
            {playbackController: player, cuePads: pads, frameClock: false}, o.popup || {}));
        popup.openLoaded();
        tryCompare(popup, "opened", true);
        waitForPolish(testCase.Window.window);
        const bar = part(popup, "cuePadBar");
        bar.localSnap = o.snap === true;
        return {player: player, pads: pads, popup: popup, bar: bar, pad: (n) => part(popup, "cuePad" + n),
                status: part(popup, "cuePadStatus")};
    }

    // The ways to press a pad.
    function press(t, how, number) {
        const pad = t.pad(number);
        if (how === "tap") {
            touchEvent(pad).press(0, pad).commit();
            touchEvent(pad).release(0, pad).commit();
        } else if (how === "digit") {
            keyClick(Qt.Key_0 + number);
        } else if (how === "return") {
            pad.forceActiveFocus(Qt.TabFocusReason);
            keyClick(Qt.Key_Return);
        } else {
            mouseClick(pad);
        }
    }
    // The panel of a pad, open.
    function menuOf(bar, pad) {
        const panel = findChild(bar, "cuePadPanel");
        verify(panel !== null);
        tryCompare(panel, "visible", false);
        mouseClick(pad, pad.width / 2, pad.height / 2, Qt.RightButton);
        tryCompare(panel, "opened", true);
        waitForPolish(pad.Window.window);
        return panel;
    }
    // One of its actions chosen. The keys are the pads' again once it is gone.
    function choose(panel, name) {
        mouseClick(part(panel, name));
        tryCompare(panel, "visible", false);
    }
    // The panel of a pad, open with the keyboard in the name.
    function panelOf(bar, pad) {
        const panel = menuOf(bar, pad);
        tryCompare(part(panel, "cuePadNameField"), "activeFocus", true);
        return panel;
    }
    function ways() {
        return [{tag: "click"}, {tag: "tap"}, {tag: "digit"}, {tag: "return"}];
    }

    function test_padFreeSets_data() { return ways(); }
    function test_padFreeSets(data) {
        const t = open();
        compare(t.pads.shown, ["/fixture/Contents/a.mp3"], "the pads are of the track loaded");
        press(t, data.tag, 6);
        compare(t.pads.sets, [[6, 60120]], "a cue under the line");
        // Cleared and not saved: free again.
        press(t, data.tag, 5);
        compare(t.pads.sets, [[6, 60120], [5, 60120]]);
        compare(findChild(t.bar, "cuePadPanel").visible, false, "nor a menu");
        compare(t.player.jumps, []);
        compare(t.player.seeks, [], "and the player stays where it is");
    }

    function test_padTakenJumps_data() { return ways(); }
    function test_padTakenJumps(data) {
        const t = open();
        press(t, data.tag, 1);
        compare(t.player.jumps, [1]);
        // On the stick by now and not in the player's list, and one only the
        // other library has: both at the player's time for them.
        press(t, data.tag, 2);
        compare(t.player.seeks, [80000], "a loop's start");
        press(t, data.tag, 3);
        compare(t.player.seeks, [80000, 30000], "from the timeline cues are held on");
        compare(t.pads.sets, [], "a taken pad is never overwritten");
    }

    // Playing, a cue goes where the line was when the pad went down.
    function test_pressNotRelease() {
        const t = open({player: {playing: true}});
        const pad = t.pad(7);
        const before = t.popup.centerMs;
        mousePress(pad);
        t.popup.advanceClock(0.5);
        verify(t.popup.centerMs > before + 400, "it plays on");
        mouseRelease(pad);
        compare(t.pads.sets.length, 1);
        fuzzyCompare(t.pads.sets[0][1], before, 0.01, "the time of the press");
    }

    // Another track came between press and release: nothing is set on it.
    function test_theTrackChangedWhilePressed() {
        const t = open();
        mousePress(t.pad(7));
        t.player.changeTrack();
        mouseRelease(t.pad(7));
        compare(t.pads.sets, []);
        compare(t.pads.shown, ["/fixture/Contents/a.mp3", "/fixture/Contents/b.mp3"], "and its own pads are asked for");
    }

    // ---- Q ----------------------------------------------------------------

    function test_snapsToTheBeatShown() {
        const t = open({snap: true});
        const area = part(t.popup, "zoomArea");
        const mark = part(t.popup, "cueSnapMark");
        compare(mark.visible, true, "the beat is shown before a pad is pressed");
        fuzzyCompare(mark.mapToItem(area, mark.width / 2, 0).x, t.popup.stripX + 60000 * t.popup.pxPerMs, 1);
        mouseClick(t.pad(6));
        compare(t.pads.sets, [[6, 60000]]);

        // Before the first beat there is none to go to.
        t.player.seek(400);
        compare(mark.visible, false);
        mouseClick(t.pad(6));
        compare(t.pads.sets[1], [6, 400]);

        t.player.seek(60120);
        mouseClick(part(t.popup, "cueSnapButton"));
        compare(mark.visible, false, "Q off");
        mouseClick(t.pad(6));
        compare(t.pads.sets[2], [6, 60120]);
    }

    function test_noGridNothingToSnapTo() {
        const t = open({snap: true, player: {hasDrawnBeats: false}});
        const q = part(t.popup, "cueSnapButton");
        compare(part(t.popup, "cueSnapMark").visible, false);
        compare(q.on, false);
        verify(q.contentItem.opacity < 1, "greyed");
        mouseClick(q);
        compare(t.status.text, "This track has no beat grid, so there is nothing to snap to. Cues go exactly under the line.");
        compare(t.bar.snaps, true, "the choice stays for the next track");
        mouseClick(t.pad(6));
        compare(t.pads.sets, [[6, 60120]], "a cue can be set all the same");
    }

    function test_qIsRemembered() {
        const settings = createTemporaryObject(settingsComponent, testCase);
        settings.snapCuesToBeat = true;
        const t = open({popup: {settings: settings}});
        compare(t.bar.snaps, true);
        mouseClick(part(t.popup, "cueSnapButton"));
        compare(settings.snapCuesToBeat, false);
        compare(createTemporaryObject(settingsComponent, testCase).snapCuesToBeat, false, "after a restart");
        settings.snapCuesToBeat = true;
    }

    // ---- What cannot be done ------------------------------------------------

    function originalSides(t) {
        const track = {format: "rekordbox", libraryPath: "/fixture/PIONEER", sourceId: "7", filePath: "/fixture/Contents/a.mp3"};
        return [{label: "Seabass's", available: true, track: track, waveform: []},
                {label: "Original", available: true, track: track, viewOnly: true, waveform: []}];
    }
    // Nothing is set, the reason is on screen, and a taken pad still jumps.
    function test_refusals_data() {
        const saving = "Seabass is saving to the stick. Hot cues can be changed again when it is done.";
        return [
            {tag: "refused by the controller", make: (t) => {
                t.pads.canEdit = false;
                t.pads.statusText = saving;
            }, text: saving},
            {tag: "the original analysis", make: (t) => {
                t.popup.sides = originalSides(t);
                t.popup.viewedSide = 1;
            }, text: "This is the original analysis, for looking only. Switch to Seabass's to set hot cues."},
            {tag: "still loading", make: (t) => { t.player.durationSerial = 0; }, jumps: false,
             text: "The track is still loading. Press again in a moment."},
            {tag: "thrown by hand", make: (t) => {
                t.player.playing = true;
                t.popup.attached = false;
                t.popup.draggedByHand = true;
            }, text: "The waveform is still moving. Press again when it has stopped."},
        ];
    }
    function test_refusals(data) {
        const t = open({snap: true});
        data.make(t);
        for (const how of ["click", "digit"]) {
            press(t, how, 6);
            compare(t.pads.sets, [], how);
            compare(t.status.text, data.text);
        }
        keyClick(Qt.Key_1, Qt.ControlModifier);
        compare(t.pads.moves, [], "nor moved");
        compare(t.status.text, data.text);
        // The menu says it too, where a cue cannot be changed at all.
        const menu = menuOf(t.bar, t.pad(1));
        const never = data.tag !== "thrown by hand";
        compare(part(menu, "cuePadRefusal").text, never ? data.text : "");
        for (const name of ["cuePadNameField", "cuePadColors", "cuePadMove", "cuePadClear"]) {
            compare(part(menu, name).enabled, !never, name);
        }
        if (!never) {
            compare(part(menu, "cuePadMove").text, "Move Here", "no place yet");
        }
        menu.close();
        tryCompare(menu, "visible", false);
        press(t, "click", 1);
        compare(t.player.jumps, data.jumps === false ? [] : [1], "a taken pad");
        if (never) {
            keyClick(Qt.Key_Delete);
            compare(t.pads.cleared, []);
        }
        if (t.pads.statusText.length > 0 || t.popup.viewedSide === 1) {
            compare(part(t.popup, "cueSnapMark").visible, false, "no beat is offered");
            verify(t.pad(6).dimmed);
        }
    }
    // What the controller says to one press is shown, until the next.
    function test_theControllersMessageIsShown() {
        const t = open();
        t.pads.message = "Hot cue 6 was not set: the stick is not here.";
        compare(t.status.text, "Hot cue 6 was not set: the stick is not here.");
        press(t, "click", 1);
        compare(t.status.text, "");
        t.pads.unsavedText = "2 unsaved changes.";
        compare(t.status.text, "2 unsaved changes.");
        t.pads.message = "Hot cue 6 was not set: the stick is not here.";
        t.popup.close();
        tryCompare(t.popup, "visible", false);
        compare(t.pads.message, "", "gone with the popup");
    }
    function test_padsThatWereNotRead() {
        const unread = testCase.padMaps().map((pad) => Object.assign(pad, {state: "unknown", positionMs: -1, canEdit: false, name: "",
                                                                      unsaved: false, change: ""}));
        const t = open({pads: {state: "reading", statusText: "Reading the hot cues.", canEdit: false, pads: unread}});
        compare(t.pad(1).padState, "taken", "the player's cue while the stick is read");
        compare(t.pad(1).name, "Drop");
        compare(t.pad(6).padState, "unknown", "not called free");
        compare(t.pad(6).Accessible.name, "Hot cue 6, not known");
        compare(part(t.popup, "cuePadReadAgain").visible, false);

        t.pads.state = "failed";
        t.pads.statusText = "The hot cues of this track could not be read.";
        t.pads.canReadAgain = true;
        compare(t.pad(1).padState, "unknown");
        press(t, "click", 6);
        compare(t.pads.sets, []);
        compare(t.status.text, "The hot cues of this track could not be read.");
        waitForPolish(testCase.Window.window);
        mouseClick(part(t.popup, "cuePadReadAgain"));
        compare(t.pads.reads, 1);
    }

    // Everywhere but in Browse Library the pads show the player's cues and
    // jump.
    function test_editorElsewhere() {
        const t = open({edits: false, snap: true});
        compare(t.pad(1).padState, "taken");
        compare(t.pad(2).padState, "free");
        compare(part(t.popup, "cueSnapMark").visible, false);
        press(t, "click", 1);
        compare(t.player.jumps, [1]);
        press(t, "click", 2);
        compare(t.status.text, "Open this track in Browse Library to set hot cues.");
        press(t, "digit", 1);
        compare(t.player.jumps, [1, 1]);
        compare(t.status.text, "");
        for (const change of [() => mouseClick(t.pad(1), 10, 10, Qt.RightButton), () => keyClick(Qt.Key_1, Qt.ControlModifier),
                              () => keyClick(Qt.Key_Delete), () => keyClick(Qt.Key_Menu)]) {
            press(t, "digit", 1);
            compare(t.status.text, "");
            change();
            compare(t.status.text, "Open this track in Browse Library to set hot cues.");
            compare(findChild(t.bar, "cuePadPanel").visible, false);
        }
    }

    // ---- A pad's menu ---------------------------------------------------------

    function test_takeBack_data() {
        return [{tag: "menu button"}, {tag: "tap on the menu button"}, {tag: "right click"}, {tag: "long press"},
                {tag: "touch and hold"}, {tag: "menu key"}];
    }
    function test_takeBack(data) {
        const t = open();
        const menu = findChild(t.bar, "cuePadPanel");
        verify(menu !== null);
        const ask = (number) => {
            const pad = t.pad(number);
            const button = findChild(pad, "cuePadMenuButton");
            if (data.tag === "menu button") {
                mouseClick(button);
            } else if (data.tag === "tap on the menu button") {
                touchEvent(button).press(0, button).commit();
                touchEvent(button).release(0, button).commit();
            } else if (data.tag === "right click") {
                mouseClick(pad, pad.width / 2, pad.height / 2, Qt.RightButton);
            } else if (data.tag === "long press") {
                mousePress(pad);
                wait(Qt.styleHints.mousePressAndHoldInterval + 200);
                mouseRelease(pad);
            } else if (data.tag === "touch and hold") {
                touchEvent(pad).press(0, pad).commit();
                wait(Qt.styleHints.mousePressAndHoldInterval + 200);
                touchEvent(pad).release(0, pad).commit();
            } else {
                pad.forceActiveFocus(Qt.TabFocusReason);
                keyClick(Qt.Key_Menu);
            }
        };
        ask(4);
        tryCompare(menu, "opened", true);
        waitForPolish(testCase.Window.window);
        compare(t.player.jumps.length + t.player.seeks.length + t.pads.sets.length, 0, "the pad itself was not pressed");
        keyClick(Qt.Key_6);
        compare(t.pads.sets, [], "a digit is not a pad while the menu is open");
        compare(part(menu, "cuePadTakeBack").text, "Take Back New Cue", "all of it goes");
        choose(menu, "cuePadTakeBack");
        compare(t.pads.taken, [4]);
        tryCompare(menu, "visible", false);
        if (data.tag === "right click" || data.tag === "menu key") {
            ask(6);
            wait(50);
            compare(menu.visible, false, "nothing to change on a free pad");
        }
        // Saved before and changed since: back to what is on the stick.
        t.pads.pads = t.pads.pads.map((pad) => pad.pad === 1 ? Object.assign({}, pad, {unsaved: true}) : pad);
        compare(part(menuOf(t.bar, t.pad(1)), "cuePadTakeBack").text, "Take Back");
    }

    // What each pad's menu offers, and the lines above.
    function test_theMenuOfEachPad_data() {
        const all = ["cuePadNameField", "cuePadColors", "cuePadMove", "cuePadClear"];
        return [
            {tag: "taken", pad: 1, offers: all, usable: true, about: "", refusal: ""},
            {tag: "loop", pad: 2, offers: all, usable: false, about: "",
             refusal: "Pad 2 is a loop. Loops cannot be changed here."},
            {tag: "libraries differ", pad: 3, offers: all.concat("cuePadEverywhere"), usable: true,
             about: "DeviceLibrary: no cue\nEngine DJ: 0:30.050", refusal: ""},
            {tag: "not saved", pad: 4, offers: all.concat("cuePadTakeBack"), usable: true,
             about: "Not saved yet: Hot cue 4 set at 1:30", refusal: ""},
            {tag: "cleared", pad: 5, offers: ["cuePadTakeBack"], usable: true, about: "Not saved yet: Hot cue 5 cleared",
             refusal: ""},
        ];
    }
    function test_theMenuOfEachPad(data) {
        const t = open();
        const menu = menuOf(t.bar, t.pad(data.pad));
        const offered = [];
        for (const name of ["cuePadNameField", "cuePadColors", "cuePadMove", "cuePadClear", "cuePadEverywhere", "cuePadTakeBack"]) {
            const item = part(menu, name);
            if (item.visible) {
                offered.push(name);
                compare(item.enabled, data.usable, name);
            }
        }
        compare(offered, data.offers);
        compare(part(menu, "cuePadLibraries").text, data.about);
        compare(part(menu, "cuePadRefusal").text, data.refusal);
    }

    // Move Here goes where the line was when the pad went down, and says where.
    function test_moveHere() {
        const t = open();
        let menu = menuOf(t.bar, t.pad(1));
        compare(part(menu, "cuePadMove").text, "Move Here (1:00.170)", "as the libraries will have it");
        choose(menu, "cuePadMove");
        compare(t.pads.moves, [[1, 60120]]);
        compare(t.player.jumps, []);
        keyClick(Qt.Key_3, Qt.ControlModifier);
        compare(t.pads.moves, [[1, 60120], [3, 60120]], "Ctrl and the digit");
        compare(t.pads.sets, []);
        t.bar.localSnap = true;
        keyClick(Qt.Key_1, Qt.ControlModifier);
        compare(t.pads.moves[2], [1, 60000], "to the beat with Q on");
        t.bar.localSnap = false;

        t.player.playing = true;
        const before = t.popup.centerMs;
        menu = menuOf(t.bar, t.pad(1));
        t.popup.advanceClock(0.5);
        verify(t.popup.centerMs > before + 400, "it plays on");
        choose(menu, "cuePadMove");
        verify(t.pads.moves[3][1] < before + 100, "moved to " + t.pads.moves[3][1] + ", asked for at " + before);
    }
    function test_setInEveryLibrary() {
        const t = open();
        choose(menuOf(t.bar, t.pad(3)), "cuePadEverywhere");
        compare(t.pads.everywhere, [3]);
    }

    // Delete is for the pad last used, which has the ring.
    function test_deleteClearsTheRingedPad() {
        const t = open();
        const ringed = () => testCase.defaultColours.map((c, i) => i + 1).filter((n) => findChild(t.pad(n), "cuePadRing").visible);
        compare(ringed(), []);
        keyClick(Qt.Key_Delete);
        compare(t.pads.cleared, [], "no pad used yet");
        press(t, "click", 1);
        compare(ringed(), [1]);
        keyClick(Qt.Key_Delete);
        compare(t.pads.cleared, [1]);
        press(t, "digit", 3);
        compare(ringed(), [3]);
        keyClick(Qt.Key_Backspace);
        compare(t.pads.cleared, [1, 3], "a Mac's Delete key");
        choose(menuOf(t.bar, t.pad(4)), "cuePadClear");
        compare(t.pads.cleared, [1, 3, 4], "from the menu");
        compare(ringed(), [4]);
        // With the keyboard on a pad there is one ring, not two.
        t.pad(6).forceActiveFocus(Qt.TabFocusReason);
        compare(ringed(), [6]);
        press(t, "digit", 1);
        compare(ringed(), [1]);
        verify(t.pad(1).activeFocus);
        t.popup.contentItem.forceActiveFocus();
        t.player.changeTrack();
        compare(ringed(), [], "it was another track's");
        keyClick(Qt.Key_Delete);
        compare(t.pads.cleared, [1, 3, 4]);
    }

    // ---- Name and colour ----------------------------------------------------

    function test_nameAndColour_data() {
        return [
            {tag: "nothing changed", name: "Drop", choice: -1, labels: []},
            {tag: "the name", name: "Break", choice: -1, labels: [[1, "Break", undefined]]},
            {tag: "no name", name: "", choice: -1, labels: [[1, "", undefined]]},
            {tag: "the colour", name: "Drop", choice: 2, labels: [[1, undefined, "#f4d338"]]},
            {tag: "default colour", name: "Drop", choice: 0, labels: [[1, undefined, ""]]},
            // Each with its own click or key.
            {tag: "both", name: "Break", choice: 9, labels: [[1, "Break", undefined], [1, undefined, "#1571e2"]]},
        ];
    }
    function test_nameAndColour(data) {
        const t = open();
        const panel = panelOf(t.bar, t.pad(1));
        const field = part(panel, "cuePadNameField");
        compare(field.text, "Drop");
        // Default, the cue's own colour, which is none of the eight, and those.
        compare(panel.choices.length, 10);
        compare(part(panel, "cuePadColor1").chosen, true, "as the cue is");
        field.selectAll();
        keyClick(Qt.Key_Delete);
        for (const letter of data.name) {
            keyClick(letter);
        }
        if (data.choice >= 0) {
            mouseClick(part(panel, "cuePadColor" + data.choice));
            compare(part(panel, "cuePadColor" + data.choice).chosen, true);
            compare(part(panel, "cuePadColor1").chosen, false);
            compare(t.pads.labels, data.labels, "with the click");
            compare(panel.opened, true, "and the panel stays");
            field.forceActiveFocus();
        }
        keyClick(Qt.Key_Return);
        compare(t.pads.labels, data.labels);
        tryCompare(panel, "visible", false);
        compare(t.popup.opened, true);
    }

    // Engine's own colour for the pad is what nobody chose.
    function test_defaultIsShownAsDefault() {
        const pads = testCase.padMaps();
        Object.assign(pads[0], {color: "#F4D338", ownColor: true});
        const t = open({pads: {pads: pads}});
        const panel = panelOf(t.bar, t.pad(1));
        compare(panel.choices.length, 9);
        compare(part(panel, "cuePadColor0").chosen, true);
        // By keyboard: Tab to the colours, the arrows, Enter.
        keyClick(Qt.Key_Tab);
        keyClick(Qt.Key_Right);
        keyClick(Qt.Key_Right);
        compare(t.pads.labels, [], "the arrows only go along");
        keyClick(Qt.Key_Return);
        compare(part(panel, "cuePadColor2").chosen, true);
        compare(t.pads.labels, [[1, undefined, "#ef8130"]]);
    }

    // The field's keys are its own, and Escape closes the panel alone.
    function test_keysWhileTyping() {
        const t = open();
        press(t, "click", 1);
        const panel = panelOf(t.bar, t.pad(1));
        const field = part(panel, "cuePadNameField");
        const span = t.popup.shownSpanMs;
        field.cursorPosition = field.length;
        keyClick("3");
        keyClick("+");
        field.cursorPosition = 0;
        keyClick(Qt.Key_Delete);
        compare(field.text, "rop3+");
        keyClick(Qt.Key_2, Qt.ControlModifier);
        compare(t.player.jumps, [1], "only the click before");
        compare([t.pads.sets, t.pads.moves, t.pads.cleared], [[], [], []]);
        compare(t.popup.shownSpanMs, span);
        keyClick(Qt.Key_Escape);
        tryCompare(panel, "visible", false);
        compare(t.popup.opened, true, "the waveform stays");
        compare(t.pads.labels, []);
        keyClick(Qt.Key_1);
        compare(t.player.jumps, [1, 1], "the digits are the pads' again");
    }

    function test_longNames() {
        const longName = "A name of more than sixty characters, as another program has put it on the stick";
        const pads = testCase.padMaps();
        pads[0].name = longName;
        const t = open({pads: {pads: pads}});
        let panel = panelOf(t.bar, t.pad(1));
        let field = part(panel, "cuePadNameField");
        compare(field.text, longName, "shown whole");
        mouseClick(part(panel, "cuePadColor0"));
        compare(t.pads.labels, [[1, undefined, ""]], "and kept");
        keyClick(Qt.Key_Escape);
        tryCompare(panel, "visible", false);

        panel = panelOf(t.bar, t.pad(4));
        for (let i = 0; i < 70; ++i) {
            keyClick("a");
        }
        compare(field.text.length, 60);
        keyClick(Qt.Key_Escape);
        tryCompare(panel, "visible", false);
        compare(t.pads.labels.length, 1, "Escape keeps nothing");
    }

    // A click beside the panel keeps the name, closes the panel and nothing
    // else: the waveform stays, and nothing is pressed.
    function test_aClickBesideThePanelKeepsTheName() {
        const t = open();
        for (const beside of ["the waveform", "the window"]) {
            const panel = panelOf(t.bar, t.pad(1));
            keyClick("x");
            if (beside === "the window") {
                mouseClick(testCase, 3, 3);
            } else {
                mouseClick(part(t.popup, "zoomArea"), 20, 20);
            }
            tryCompare(panel, "visible", false);
            compare(t.popup.opened, true, beside);
        }
        compare(t.pads.labels, [[1, "x", undefined], [1, "x", undefined]]);
        compare(t.player.seeks, []);
        // As before, with nothing over it.
        mouseClick(testCase, 3, 3);
        tryCompare(t.popup, "visible", false);
    }

    // ---- The name, on the pad ---------------------------------------------------

    function nameEditOf(t, number) {
        const area = findChild(t.pad(number), "cuePadNameArea");
        mouseClick(area);
        const edit = findChild(t.bar, "cuePadNameEdit");
        tryCompare(edit, "opened", true);
        const field = edit.contentItem;
        tryCompare(field, "activeFocus", true);
        return {edit: edit, field: field, area: area};
    }
    function test_aClickOnTheNameEditsIt_data() {
        return [{tag: "enter", kept: true}, {tag: "a click on another pad", kept: true}, {tag: "a click on the waveform", kept: true},
                {tag: "escape", kept: false}];
    }
    function test_aClickOnTheNameEditsIt(data) {
        const t = open();
        const e = nameEditOf(t, 1);
        compare(e.area.cursorShape, Qt.IBeamCursor);
        compare(t.player.jumps, [], "the pad was not pressed");
        compare(e.field.selectedText, "Drop", "all of it");
        const playing = t.player.playing;
        keyClick("7");
        keyClick(Qt.Key_Space);
        keyClick("1");
        keyClick("x");
        keyClick(Qt.Key_Left);
        keyClick(Qt.Key_Delete);
        compare(e.field.text, "7 1", "the keys are the field's");
        compare([t.player.jumps, t.pads.sets, t.pads.cleared, t.player.playing], [[], [], [], playing]);
        if (data.tag === "enter") {
            keyClick(Qt.Key_Return);
        } else if (data.tag === "escape") {
            keyClick(Qt.Key_Escape);
        } else {
            mouseClick(data.tag === "a click on another pad" ? t.pad(6) : part(t.popup, "zoomArea"), 30, 5);
        }
        tryCompare(e.edit, "visible", false);
        compare(t.pads.labels, data.kept ? [[1, "7 1", undefined]] : []);
        compare([t.player.seeks, t.pads.sets], [[], []], "a click elsewhere only keeps");
        compare(t.popup.opened, true);
        keyClick(Qt.Key_1);
        compare(t.player.jumps, [1], "the digits are the pads' again");
    }
    // The number and the pad beside the name jump, however long the name.
    function test_onlyTheNameIsEdited() {
        const pads = testCase.padMaps();
        pads[0].name = "A name far too long for any pad, whatever the window is";
        const t = open({pads: {pads: pads}});
        const edit = findChild(t.bar, "cuePadNameEdit");
        const pad = t.pad(1);
        const area = findChild(pad, "cuePadNameArea");
        const at = area.mapToItem(pad, 0, 0).x;
        const button = findChild(pad, "cuePadMenuButton");
        const end = button.mapToItem(pad, 0, 0).x;
        verify(end - at - area.width >= Theme.scaled(5), "room beside it: " + (end - at - area.width));
        mouseClick(pad, at / 2, pad.height / 2);
        mouseClick(pad, (at + area.width + end) / 2, pad.height / 2);
        compare(t.player.jumps, [1, 1]);
        compare(edit.visible, false);
        // No name, and one that cannot be changed: all of the pad jumps.
        for (const number of [4, 2]) {
            const its = findChild(t.pad(number), "cuePadName");
            mouseClick(t.pad(number), its.mapToItem(t.pad(number), 4, 0).x, t.pad(number).height / 2);
            compare(edit.visible, false);
        }
        compare(t.player.jumps.concat(t.player.seeks).length, 4);
        // Another track: what was typed is not this one's name.
        const e = nameEditOf(t, 1);
        keyClick("x");
        t.player.changeTrack();
        tryCompare(e.edit, "visible", false);
        compare(t.pads.labels, []);
        compare(t.status.text, "Another track is loaded now, so the name was not kept.");
    }

    // Another window for a moment: typing goes on, and Escape still leaves
    // the name as it was.
    function test_anotherWindowWhileTyping_data() {
        return [{tag: "in the panel", panel: true}, {tag: "on the pad", panel: false}];
    }
    Component { id: otherWindowComponent; Window { width: 100; height: 100; visible: true } }
    function test_anotherWindowWhileTyping(data) {
        const t = open();
        const popup = data.panel ? panelOf(t.bar, t.pad(1)) : nameEditOf(t, 1).edit;
        const field = data.panel ? part(popup, "cuePadNameField") : popup.contentItem;
        keyClick("b");
        const other = createTemporaryObject(otherWindowComponent, null);
        other.requestActivate();
        tryCompare(other, "active", true);
        tryCompare(field, "activeFocus", false);
        compare(t.pads.labels, []);
        other.close();
        testCase.Window.window.requestActivate();
        tryCompare(field, "activeFocus", true);
        compare(field.text, "b");
        keyClick(Qt.Key_Escape);
        tryCompare(popup, "visible", false);
        compare(t.pads.labels, []);
    }

    // Its cue cannot be changed any more while a name is typed: said.
    function test_aNameLostIsSaid() {
        const t = open();
        const panel = panelOf(t.bar, t.pad(1));
        keyClick("x");
        t.pads.statusText = "The stick is not here.";
        mouseClick(part(t.popup, "zoomArea"), 20, 20);
        tryCompare(panel, "visible", false);
        compare(t.pads.labels, []);
        compare(t.status.text, "The name was not kept. The stick is not here.");
    }

    // Refused, the panel stays with what was typed; with another track it goes.
    function test_theNameCannotBeKept() {
        const t = open();
        const panel = panelOf(t.bar, t.pad(1));
        const refused = part(panel, "cuePadPanelRefused");
        compare(refused.visible, false);
        t.pads.refuseWith = "Hot cue 1 was not changed: the stick is not here.";
        keyClick("x");
        keyClick(Qt.Key_Return);
        compare(panel.opened, true);
        compare(refused.visible, true);
        compare(refused.text, t.pads.refuseWith);
        compare(part(panel, "cuePadNameField").text, "x");
        t.player.changeTrack();
        tryCompare(panel, "visible", false);
        compare(t.status.text, "Another track is loaded now, so the name was not kept.");
        compare(t.pads.labels.length, 1);
    }

    // ---- What a pad looks like ------------------------------------------------

    function test_theStatesAreToldApart() {
        const t = open();
        compare(testCase.defaultColours.map((c, i) => t.pad(i + 1).padState),
                ["taken", "loop", "elsewhere", "taken", "cleared", "free", "free", "free"]);
        compare(t.pad(1).Accessible.name, "Hot cue 1, Drop, at 1:04");
        compare(t.pad(2).Accessible.name, "Hot cue 2, loop, Round, at 1:20");
        compare(t.pad(3).Accessible.name, "Hot cue 3, Bass, at 0:30, only in another library");
        compare(t.pad(4).Accessible.name, "Hot cue 4, at 1:30, not saved");
        compare(t.pad(5).Accessible.name, "Hot cue 5, cleared, not saved");
        compare(t.pad(6).Accessible.name, "Hot cue 6, free");
        const ground = (n) => findChild(t.pad(n), "cuePadGround");
        verify(Qt.colorEqual(ground(1).color, "#3050ff"), "in the library's colour");
        verify(Qt.colorEqual(ground(4).color, "#ffcc00"), "yellow without one, as its flag");
        compare(ground(3).color.a, 0, "only elsewhere: an outline");
        verify(Qt.colorEqual(ground(3).border.color, "#ffcc00"));
        compare([1, 2, 3, 4, 5, 6].filter((n) => findChild(t.pad(n), "cuePadUnsavedDot").visible), [4, 5]);
        compare([1, 2, 3].filter((n) => findChild(t.pad(n), "cuePadLoopMark").visible), [2]);
        compare(t.pad(1).toolTipText, "Hot cue 1: Drop");
        verify(t.pad(3).toolTipText.indexOf("Engine DJ: 0:30") > 0, t.pad(3).toolTipText);
        verify(t.pad(4).toolTipText.indexOf("Not saved yet: Hot cue 4 set at 1:30") > 0, t.pad(4).toolTipText);
        compare(t.pad(6).toolTipText, "Set hot cue 6 under the line");
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(testCase).save(screenshotDir + "/cue-pads-states.png");
        }
    }

    // The menu button's icon is as far in from the pad's right edge as the
    // number is from its left (#498), in the ink drawn, and the button still
    // reaches the edge. In a row of eight and on the narrow pads of two rows.
    function test_menuIconGap_data() {
        return [{tag: "wide", width: 1400, height: 800, columns: 8}, {tag: "narrow", width: 700, height: 500, columns: 4}];
    }
    function test_menuIconGap(data) {
        const player = createTemporaryObject(playerComponent, testCase, {position: 60120});
        // A long name, a loop with a name and a dot not saved, beside the rest.
        const maps = testCase.padMaps().map((pad) => pad.pad === 6
            ? Object.assign({}, pad, {state: "taken", name: "A rather long name for one pad", color: "#20c670", positionMs: 100050})
            : pad.pad === 7 ? Object.assign({}, pad, {state: "loop", name: "Build", positionMs: 120050, unsaved: true,
                                                      change: "Hot cue 7 renamed"})
            : pad);
        const pads = createTemporaryObject(padsComponent, testCase, {pads: maps});
        const w = createTemporaryObject(windowComponent, testCase, {width: data.width, height: data.height, player: player,
                                                                      pads: pads});
        w.requestActivate();
        tryCompare(w, "active", true);
        const popup = w.popup;
        popup.openLoaded();
        tryCompare(popup, "opened", true);
        waitForPolish(w);
        // No hover ring or tooltip on a pad.
        mouseMove(w.contentItem, 1, 1);
        waitForPolish(w);
        compare(part(popup, "cuePadGrid").columns, data.columns);
        // One grab of the whole window: grabImage() crops by an item's own x
        // and y, which are not the window's for a pad in the popup.
        const image = grabImage(w.contentItem);
        if (screenshotDir && screenshotDir.length > 0) {
            image.save(screenshotDir + "/cue-pads-menu-gap-" + data.tag + ".png");
        }
        const s = PixelScale.scale(image, w.contentItem);
        for (const number of [1, 6, 7]) {
            const pad = part(popup, "cuePad" + number);
            const button = findChild(pad, "cuePadMenuButton");
            verify(button.visible, "pad " + number + " has a menu");
            compare(button.mapToItem(pad, button.width, 0).x, pad.width, "pad " + number + ": the button reaches the edge");
            const at = pad.mapToItem(null, 0, 0);
            const ground = pad.cueColor;
            const ink = pad.ink;
            const isInk = (c) => {
                const fromInk = Math.abs(c.r - ink.r) + Math.abs(c.g - ink.g) + Math.abs(c.b - ink.b);
                const fromGround = Math.abs(c.r - ground.r) + Math.abs(c.g - ground.g) + Math.abs(c.b - ground.b);
                return fromInk < fromGround;
            };
            // Columns with ink in the middle third, where the number and the
            // icon's lines are and the corners are not.
            const left0 = Math.round(at.x * s);
            const right0 = Math.round((at.x + pad.width) * s);
            const top = Math.round((at.y + pad.height / 3) * s);
            const bottom = Math.round((at.y + pad.height * 2 / 3) * s);
            let first = -1;
            let last = -1;
            for (let x = left0; x < right0; ++x) {
                for (let y = top; y < bottom; ++y) {
                    if (isInk(image.pixel(x, y))) {
                        first = first < 0 ? x : first;
                        last = x;
                        break;
                    }
                }
            }
            verify(first >= 0, "pad " + number + " has ink");
            const left = (first - left0) / s;
            const right = (right0 - 1 - last) / s;
            verify(Math.abs(left - right) <= 1.5, "pad " + number + ": the number " + left + " px in from the left, the icon "
                   + right + " px from the right");
            verify(right >= Theme.tightSpacing - 0.5, "pad " + number + ": the icon " + right + " px from the edge");
        }
        // Nothing on a narrow pad goes over another part of it.
        for (const number of [2, 4, 6, 7]) {
            const pad = part(popup, "cuePad" + number);
            const button = findChild(pad, "cuePadMenuButton");
            const buttonLeft = button.mapToItem(pad, 0, 0).x;
            const name = findChild(pad, "cuePadName");
            verify(name.mapToItem(pad, name.width, 0).x <= buttonLeft + 0.5, "pad " + number + ": the name ends before the menu");
            const dot = findChild(pad, "cuePadUnsavedDot");
            if (dot.visible) {
                verify(dot.mapToItem(pad, dot.width, 0).x <= buttonLeft + 0.5, "pad " + number + ": the dot is left of the menu");
            }
            const mark = findChild(pad, "cuePadLoopMark");
            if (mark.visible) {
                verify(mark.mapToItem(pad, mark.width, 0).x <= buttonLeft + 0.5, "pad " + number + ": the loop mark is left of the menu");
            }
        }
    }

    // A pad with a hot cue and a loop, as a Sync of Engine's separate lists
    // leaves it (#516): the panel says what the two are and offers to move
    // the loop to a free pad, the main choice, or to keep one; with no pad
    // free only the two others, and a line says why and which pads can be
    // cleared. A choice that would lose what Engine has there is not offered,
    // and a line says what Engine has.
    function test_pairPanel_data() {
        return [{tag: "free", loopTo: 6, choice: "cuePadMoveLoop", how: "move", keepLoop: ""},
                {tag: "nofree", loopTo: 0, choice: "cuePadKeepLoop", how: "loop", keepLoop: ""},
                {tag: "engine", loopTo: 6, choice: "cuePadMoveLoop", how: "move",
                 keepLoop: "Engine DJ has only the hot cue on pad 1, at 1:01.3, and no loop: keeping only the loop would leave "
                     + "pad 1 empty there. Move the loop instead, or Sync the track first."}];
    }
    function test_pairPanel(data) {
        const player = createTemporaryObject(playerComponent, testCase, {position: 60120});
        const pairText = "pad 1 holds a hot cue at 1:01.3 and a loop at 0:05.1, and a player shows only one of them.";
        // As CuePadController::noFreePadText() says it for these pads: pad 2
        // a loop, pad 4 a change not saved yet.
        const noFree = "The loop cannot go to another pad: every other pad holds a cue point in one library at least. To free "
            + "one, clear the hot cue on pads 3, 5, 6, 7 or 8 here. Pad 4 has a change not saved yet: save it first. Pad 2 "
            + "holds a loop or a cue point Seabass does not change here: clear it in rekordbox and export the track again. "
            + "Or keep one of the two.";
        const engineLine = data.tag === "engine" ? "Engine DJ: 1:01.300" : "Engine DJ: 1:01.300, loop at 0:05.100";
        const names = ["", "", "", "", "Kick", "Break", "Vocal", "Outro"];
        const maps = testCase.padMaps().map((pad) => pad.pad === 1
            ? Object.assign({}, pad, {positionMs: 61300, pair: true, pairText: pairText, canSplit: true, loopTo: data.loopTo,
                                      noFreeText: data.loopTo > 0 ? "" : noFree, canEdit: false,
                                      moveLoopRefusal: "", keepHotRefusal: "", keepLoopRefusal: data.keepLoop,
                                      refusal: "Hot cue 1 cannot be changed: " + pairText
                                          + " Move the loop to a free pad or keep only one of the two, then make the change again.",
                                      libraries: ["DeviceLibrary: 1:01.300", "OneLibrary: 1:01.300", engineLine]})
            // With no pad free all eight are taken; else the one named is free.
            : data.loopTo === 0 && pad.pad >= 5
            ? Object.assign({}, pad, {state: "taken", name: names[pad.pad - 1], positionMs: 100000 + pad.pad * 10000,
                                      unsaved: false, change: ""})
            : pad);
        const pads = createTemporaryObject(padsComponent, testCase, {pads: maps});
        const w = createTemporaryObject(windowComponent, testCase, {width: 1024, height: 700, player: player, pads: pads});
        w.requestActivate();
        tryCompare(w, "active", true);
        w.popup.openLoaded();
        tryCompare(w.popup, "opened", true);
        waitForPolish(w);
        const bar = part(w.popup, "cuePadBar");
        if (data.loopTo > 0) {
            compare(bar.shownPads[data.loopTo - 1].state, "free", "the pad named is free in the bar");
        } else {
            for (let i = 1; i < 8; ++i) {
                verify(bar.shownPads[i].state !== "free", "pad " + (i + 1) + " is taken");
            }
        }
        const panel = menuOf(bar, part(w.popup, "cuePad1"));
        compare(part(panel, "cuePadPair").visible, true, "what the pad holds");
        // A line of its own, so a sentence: the words follow a colon elsewhere.
        compare(part(panel, "cuePadPair").text, "P" + pairText.slice(1));
        compare(part(panel, "cuePadRefusal").visible, false, "said once");
        compare(part(panel, "cuePadMoveLoop").visible, data.loopTo > 0);
        if (data.loopTo > 0) {
            compare(part(panel, "cuePadMoveLoop").text, "Move the Loop to Pad 6");
            tryCompare(part(panel, "cuePadMoveLoop"), "activeFocus", true);
        }
        compare(part(panel, "cuePadKeepHot").visible, true);
        compare(part(panel, "cuePadKeepLoop").visible, data.keepLoop === "", "a choice that loses Engine's is not offered");
        compare(part(panel, "cuePadSplitRefusal").visible, data.keepLoop !== "", "a line says what Engine has");
        if (data.keepLoop !== "") {
            compare(part(panel, "cuePadSplitRefusal").text, data.keepLoop);
        }
        compare(part(panel, "cuePadNoFreePad").visible, data.loopTo === 0, "a line says why the loop cannot move");
        for (const name of ["cuePadPair", "cuePadNoFreePad", "cuePadSplitRefusal", "cuePadMoveLoop", "cuePadKeepHot",
                            "cuePadKeepLoop"]) {
            const item = part(panel, name);
            if (item.visible) {
                verify(!/--|\u2014/.test(item.text), name + " has no dash");
            }
        }
        waitForPolish(w);
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(w.contentItem.parent).save(screenshotDir + "/cue-pads-pair-" + data.tag + ".png");
        }
        choose(panel, data.choice);
        compare(pads.splits, [[1, data.how]]);
    }

    // WCAG's 4.5 for text, on each colour the panel offers.
    function test_theTextIsReadableOnEveryColour() {
        const luminance = (c) => {
            const l = (v) => v <= 0.04045 ? v / 12.92 : Math.pow((v + 0.055) / 1.055, 2.4);
            return 0.2126 * l(c.r) + 0.7152 * l(c.g) + 0.0722 * l(c.b);
        };
        const pads = testCase.padMaps().map((pad) => Object.assign(pad, {state: "taken", name: "Name", color: pad.defaultColor}));
        const t = open({pads: {pads: pads}});
        for (let n = 1; n <= 8; ++n) {
            const a = luminance(t.pad(n).cueColor);
            const b = luminance(t.pad(n).ink);
            const ratio = (Math.max(a, b) + 0.05) / (Math.min(a, b) + 0.05);
            verify(ratio >= 4.5, t.pad(n).cueColor + ": " + ratio.toFixed(1));
        }
    }

    // ---- The room -------------------------------------------------------------

    function test_everythingFits_data() {
        return [{tag: "wide", width: 1400, height: 800, points: 0}, {tag: "1024x600", width: 1024, height: 600, points: 0},
                {tag: "1024x600, larger text", width: 1024, height: 600, points: 14},
                {tag: "small", width: 700, height: 500, points: 0},
                {tag: "1024x600, both", width: 1024, height: 600, points: 0, both: true}];
    }
    function test_everythingFits(data) {
        SystemFontMetrics.generalPointSizeOverride = data.points;
        const player = createTemporaryObject(playerComponent, testCase, {position: 60120});
        const pads = createTemporaryObject(padsComponent, testCase);
        const w = createTemporaryObject(windowComponent, testCase, {width: data.width, height: data.height, player: player,
                                                                      pads: pads});
        // The keyboard is in the panel only of an active window.
        w.requestActivate();
        tryCompare(w, "active", true);
        const popup = w.popup;
        if (data.both) {
            popup.sides = originalSides();
            popup.wantBoth = true;
        }
        if (data.points > 0) {
            // The desktop's font is the application's too.
            w.font.pointSize = data.points;
        }
        popup.openLoaded();
        tryCompare(popup, "opened", true);
        waitForPolish(w);
        if (data.points > 0) {
            compare(part(popup, "cuePadStatus").font.pointSize, data.points);
        }
        compare(popup.showingBoth, data.both === true);
        const area = part(popup, "zoomArea");
        const names = ["zoomTitle", "waveformMinimap", "zoomArea", "cuePadBar", "zoomFoot"];
        const place = (item) => item.mapToItem(popup.contentItem, 0, 0);
        const fits = () => {
            let last = 0;
            for (const name of names) {
                const item = part(popup, name);
                verify(place(item).y >= last - 0.5, name + " at " + place(item).y + ", under " + last);
                last = place(item).y + item.height;
            }
            // With each part, for a font there is no trying out here.
            verify(last <= popup.bodyRoom + 0.5, "to " + last + " of " + popup.bodyRoom + ": "
                   + names.map((name) => name + " " + place(part(popup, name)).y + " + " + part(popup, name).height + " ("
                                         + part(popup, name).implicitHeight + ")").join(", ")
                   + ", the waveform at least " + Theme.scaled(64) + ", the status " + part(popup, "cuePadStatus").implicitHeight
                   + " in room for " + part(popup, "cuePadStatusRoom").implicitHeight);
            verify(popup.y >= 0 && popup.y + popup.height <= w.height, "inside the window");
        };
        fits();
        // Where the row under the pads gave its lines up, a little less.
        const least = Theme.scaled(part(popup, "zoomFoot").oneLine === true ? 64 : 72);
        verify(area.height >= least, "the waveform keeps " + area.height);
        if (data.tag === "small") {
            // The desktop's font may be taller than the one here: with as
            // little room, the waveform gives way and not the last row.
            const height = w.height;
            w.height -= Math.round(area.roomHeight - Theme.scaled(76));
            tryVerify(() => Math.abs(area.roomHeight - Theme.scaled(76)) < 2, 5000, "room for " + area.roomHeight);
            waitForPolish(w);
            fits();
            w.height = height;
            tryCompare(popup.parent, "height", height);
            waitForPolish(w);
        }
        let right = -1;
        let row = -1;
        for (let n = 1; n <= 8; ++n) {
            const pad = part(popup, "cuePad" + n);
            const at = place(pad);
            verify(at.y > row || at.x >= right, "pad " + n + " beside the one before");
            right = at.x + pad.width;
            row = at.y;
            verify(right <= popup.availableWidth + 0.5, "pad " + n + " ends at " + right);
            verify(pad.height >= Theme.iconSizeNormal, "as tall as the other buttons");
            verify(pad.width >= Theme.iconSizeNormal);
        }
        compare(place(part(popup, "cueSnapButton")).x, 0, "on the left line");

        const shot = (what) => {
            if (screenshotDir && screenshotDir.length > 0) {
                // No tooltip over it.
                mouseMove(w.contentItem, 1, 1);
                waitForPolish(w);
                grabImage(popup.parent).save(screenshotDir + "/cue-pads-" + data.tag.replace(/[^a-z0-9]+/g, "-") + "-" + what
                                             + ".png");
            }
        };
        pads.unsavedText = "2 unsaved changes.";
        shot("unsaved");
        const bar = part(popup, "cuePadBar");
        const inside = (over, name) => {
            const at = over.contentItem.mapToItem(popup.parent, -over.leftPadding, -over.topPadding);
            verify(at.x >= 0 && at.y >= 0 && at.x + over.width <= w.width && at.y + over.height <= w.height,
                   name + " at " + at.x + "," + at.y + ", " + over.width + " x " + over.height);
        };
        // The last pad is the one nearest to the window's edge.
        for (const [number, what] of [[2, "menu-refused"], [3, "menu"], [4, "menu-unsaved"], [1, "menu-apart"], [8, ""]]) {
            if (number === 1) {
                // As CuePadController says it, the names as long as they get.
                const longName = "An unusually long name for a hot cue, y\u2026";
                pads.pads = pads.pads.map((pad) => pad.pad === 1 ? Object.assign({}, pad, {differs: true, libraries: [
                    "DeviceLibrary: 1:04.050, \"" + longName + "\"", "OneLibrary: 1:04.050, \"Drop\"",
                    "Engine DJ: 1:05.050, \"" + longName + "\"", "The colour is not the same in every library."]}) : pad);
            }
            if (number === 8) {
                pads.pads = pads.pads.map((pad) => pad.pad === 8 ? Object.assign({}, pad, {state: "taken", name: "Last"}) : pad);
            }
            const menu = menuOf(bar, part(popup, "cuePad" + number));
            inside(menu, "the menu of pad " + number);
            for (const note of ["cuePadLibraries", "cuePadRefusal"]) {
                const item = part(menu, note);
                const itsEnd = item.mapToItem(menu.contentItem, 0, item.height).y;
                verify(!item.visible || itsEnd <= menu.availableHeight + 0.5, note + " in the panel");
                verify(note !== "cuePadLibraries" || number !== 1 || item.text.split("\n").length === 4, "a line for each library");
                verify(!item.visible || item.contentHeight <= item.height + 0.5, note + " is whole");
            }
            if (what.length > 0) {
                shot(what);
            }
            menu.close();
            tryCompare(menu, "visible", false);
        }
        for (const number of [1, 8]) {
            const panel = panelOf(bar, part(popup, "cuePad" + number));
            inside(panel, "the panel of pad " + number);
            for (const name of ["cuePadNameField", "cuePadColor0", "cuePadColor" + (panel.choices.length - 1), "cuePadMove", "cuePadClear"]) {
                const item = part(panel, name);
                const at = item.mapToItem(panel.contentItem, 0, 0);
                verify(at.x >= -0.5 && at.x + item.width <= panel.availableWidth + 0.5
                       && at.y + item.height <= panel.availableHeight + 0.5, name + " in the panel");
            }
            if (number === 1) {
                shot("panel");
            }
            panel.close();
            tryCompare(panel, "visible", false);
        }
        // The name being edited on the pad at the edge.
        for (const number of [1, 8]) {
            const edit = findChild(bar, "cuePadNameEdit");
            mouseClick(findChild(part(popup, "cuePad" + number), "cuePadNameArea"));
            tryCompare(edit, "opened", true);
            inside(edit, "the name of pad " + number);
            verify(edit.width >= Theme.scaled(130), "room to type: " + edit.width);
            shot("name-edited-" + number);
            keyClick(Qt.Key_Escape);
            tryCompare(edit, "visible", false);
        }
        // Refused by the controller, each as it says it.
        for (const [what, text] of [["no-place", bar.roomFor],
                                    ["add-cue", "Hot cue 6 was not changed: a cue added to it with Add Cue is not saved yet. "
                                                + "Save it or take it back, then make the change again."]]) {
            pads.refuseWith = text;
            mouseClick(part(popup, "cuePad6"));
            compare(pads.sets, []);
            compare(part(popup, "cuePadStatus").text, text);
            shot(what);
        }
        pads.refuseWith = "";
        pads.message = "";
        player.hasDrawnBeats = false;
        shot("no-grid");
        player.hasDrawnBeats = true;
        fits();

        // Something to say, and the longest usual text: nothing moves.
        const areaAt = place(area).y;
        const areaHeight = area.height;
        const popupHeight = popup.height;
        for (const text of ["3 unsaved changes.", part(popup, "cuePadBar").roomFor]) {
            pads.message = text;
            waitForPolish(w);
            const status = part(popup, "cuePadStatus");
            compare(status.text, text);
            verify(status.contentHeight <= status.height + 0.5 && status.contentWidth <= status.width + 0.5, "whole");
            compare(place(area).y, areaAt);
            compare(area.height, areaHeight);
            compare(popup.height, popupHeight);
            fits();
        }
        popup.close();
        tryCompare(popup, "visible", false);
    }

    // Too low for the waveform at its least and a row of several lines, as a
    // tall font makes it on Windows (#588): the row keeps one line, and a
    // longer text is whole in a tooltip.
    function test_lowWindowKeepsTheLastRow() {
        SystemFontMetrics.generalPointSizeOverride = 14;
        const player = createTemporaryObject(playerComponent, testCase, {position: 60120});
        const pads = createTemporaryObject(padsComponent, testCase);
        const w = createTemporaryObject(windowComponent, testCase, {width: 700, height: 780, player: player, pads: pads});
        w.requestActivate();
        tryCompare(w, "active", true);
        w.font.pointSize = 14;
        const popup = w.popup;
        popup.openLoaded();
        tryCompare(popup, "opened", true);
        waitForPolish(w);
        const area = part(popup, "zoomArea");
        const foot = part(popup, "zoomFoot");
        const status = part(popup, "cuePadStatus");
        const room = part(popup, "cuePadStatusRoom");
        const text = part(popup, "cuePadBar").roomFor;
        pads.message = text;
        waitForPolish(w);
        verify(room.lineCount > 1, "a usual text takes " + room.lineCount + " lines");
        compare(status.lineCount, room.lineCount, "and has them where there is room");
        compare(status.truncated, false);
        // Half of what the lines but the first take is missing.
        const line = room.implicitHeight / room.lineCount;
        const lack = Math.round((room.implicitHeight - line) / 2);
        const before = w.height;
        const height = Math.round(before - (area.roomHeight - Theme.scaled(64)) - lack);
        const end = () => foot.mapToItem(popup.contentItem, 0, foot.height).y;
        w.height = height;
        tryCompare(popup.parent, "height", height);
        waitForPolish(w);
        verify(end() <= popup.bodyRoom + 0.5, "the last row ends at " + end() + " of " + popup.bodyRoom);
        verify(area.height >= Theme.scaled(64), "the waveform keeps " + area.height);
        compare(status.text, text);
        compare(status.lineCount, 1);
        verify(status.truncated, "shortened");
        // The pointer may be on a pad's menu button here. Straight from there,
        // the pad would take the one tooltip there is right after the text has.
        mouseMove(w.contentItem, 1, 1);
        waitForPolish(w);
        mouseMove(status, status.width / 2, line / 2);
        tryVerify(() => status.ToolTip.visible, 5000, "the whole text in a tooltip");
        compare(status.ToolTip.text, text);
        // Something short is whole, and has no tooltip.
        pads.message = "3 unsaved changes.";
        waitForPolish(w);
        compare(status.truncated, false);
        tryVerify(() => !status.ToolTip.visible, 5000, "no tooltip");
        verify(end() <= popup.bodyRoom + 0.5, "the last row ends at " + end() + " of " + popup.bodyRoom);
        mouseMove(w.contentItem, 1, 1);
        // Taller again, all its lines are back.
        pads.message = text;
        w.height = before;
        tryCompare(popup.parent, "height", before);
        waitForPolish(w);
        compare(status.truncated, false);
        compare(status.lineCount, room.lineCount);
        popup.close();
        tryCompare(popup, "visible", false);
    }

    // The waveform above takes its clicks, wheel and keys as before.
    function test_waveformUntouched() {
        const t = open();
        const area = part(t.popup, "zoomArea");
        verify(part(t.popup, "cuePadGrid").mapToItem(area, 0, 0).y >= area.height, "the pads are under it");
        const aimed = Math.round(t.popup.centerMs + (area.width - 40 - t.popup.lineX) / t.popup.pxPerMs);
        mouseClick(area, area.width - 40, area.height - 4);
        compare(t.player.seeks.length, 1, "a click at its lower edge seeks");
        fuzzyCompare(t.player.seeks[0], aimed, 2);
        const at = t.popup.centerMs;
        mouseWheel(area, area.width / 2, area.height / 2, 0, -120);
        verify(t.popup.centerMs > at, "the wheel scrolls");
        const span = t.popup.shownSpanMs;
        keyClick(Qt.Key_Plus);
        verify(t.popup.shownSpanMs < span, "+ zooms in");
        keyClick(Qt.Key_Minus);
        fuzzyCompare(t.popup.shownSpanMs, span, 1);
        compare(t.pads.sets, []);
        // Scrolled away, paused: a cue goes to what is under the line.
        const scrolled = t.popup.centerMs;
        press(t, "click", 6);
        compare(t.pads.sets.length, 1);
        fuzzyCompare(t.pads.sets[0][1], scrolled, 0.01);
    }
}
