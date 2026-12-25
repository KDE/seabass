// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The hot cue pads under the zoomed waveform (#102): a free pad pressed gets
// a cue under the line, a taken one jumps, Q takes the cue to the beat, and
// the status line says what cannot be done. Stand-ins for the player and for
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
            libraries: [], differs: false, canEdit: true, refusal: "", leftAlone: ""},
            [{state: "taken", name: "Drop", color: "#3050ff", positionMs: 64050},
             {state: "loop", name: "Round", positionMs: 80050, canEdit: false, refusal: "Pad 2 is a loop. Loops cannot be changed here."},
             {state: "elsewhere", name: "Bass", positionMs: 30050, libraries: ["Engine DJ: 0:30"]},
             {state: "taken", name: "", positionMs: 90050, unsaved: true, change: "Hot cue 4 set at 1:30"},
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
            function showTrack(format, libraryPath, sourceId, filePath, title) { shown = shown.concat([filePath]); }
            function setAt(pad, ms) { sets = sets.concat([[pad, ms]]); return true; }
            function takeBack(pad) { taken = taken.concat([pad]); return true; }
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
        press(t, "click", 1);
        compare(t.player.jumps, data.jumps === false ? [] : [1], "a taken pad");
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
        t.pads.unsavedText = "2 unsaved changes. Save them in Browse Library.";
        compare(t.status.text, "2 unsaved changes. Save them in Browse Library.");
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
    }

    // ---- Take Back ----------------------------------------------------------

    function test_takeBack_data() {
        return [{tag: "right click"}, {tag: "long press"}, {tag: "menu key"}];
    }
    function test_takeBack(data) {
        const t = open();
        const menu = findChild(t.bar, "cuePadMenu");
        verify(menu !== null);
        const ask = (number) => {
            const pad = t.pad(number);
            if (data.tag === "right click") {
                mouseClick(pad, pad.width / 2, pad.height / 2, Qt.RightButton);
            } else if (data.tag === "long press") {
                mousePress(pad);
                wait(Qt.styleHints.mousePressAndHoldInterval + 200);
                mouseRelease(pad);
            } else {
                pad.forceActiveFocus(Qt.TabFocusReason);
                keyClick(Qt.Key_Menu);
            }
        };
        ask(4);
        tryCompare(menu, "opened", true);
        compare(t.player.jumps.length + t.player.seeks.length + t.pads.sets.length, 0, "the pad itself was not pressed");
        keyClick(Qt.Key_6);
        compare(t.pads.sets, [], "a digit is not a pad while the menu is open");
        const entry = menu.itemAt(0);
        compare(entry.text, "Take Back");
        mouseClick(entry);
        compare(t.pads.taken, [4]);
        tryCompare(menu, "visible", false);
        if (data.tag !== "long press") {
            ask(1);
            wait(50);
            compare(menu.visible, false, "nothing to take back on a pad that is saved");
        }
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
        verify(Qt.colorEqual(ground(4).color, testCase.defaultColours[3]), "else in the pad's own");
        compare(ground(3).color.a, 0, "only elsewhere: an outline");
        verify(Qt.colorEqual(ground(3).border.color, testCase.defaultColours[2]));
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

    // WCAG's 4.5 for text, on each colour a pad can have by itself.
    function test_theTextIsReadableOnEveryColour() {
        const luminance = (c) => {
            const l = (v) => v <= 0.04045 ? v / 12.92 : Math.pow((v + 0.055) / 1.055, 2.4);
            return 0.2126 * l(c.r) + 0.7152 * l(c.g) + 0.0722 * l(c.b);
        };
        const pads = testCase.padMaps().map((pad) => Object.assign(pad, {state: "taken", name: "Name", color: ""}));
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
        tryCompare(w, "visible", true);
        const popup = w.popup;
        if (data.both) {
            popup.sides = originalSides();
            popup.wantBoth = true;
        }
        popup.openLoaded();
        tryCompare(popup, "opened", true);
        waitForPolish(w);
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
            verify(last <= popup.bodyRoom + 0.5, "to " + last + " of " + popup.bodyRoom);
            verify(popup.y >= 0 && popup.y + popup.height <= w.height, "inside the window");
        };
        fits();
        verify(area.height >= Theme.scaled(80), "the waveform keeps " + area.height);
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

        // Something to say, and the longest usual text: nothing moves.
        const areaAt = place(area).y;
        const areaHeight = area.height;
        const popupHeight = popup.height;
        for (const text of ["3 unsaved changes. Save them in Browse Library.", part(popup, "cuePadBar").roomFor]) {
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
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(popup.parent).save(screenshotDir + "/cue-pads-" + data.tag.replace(/[^a-z0-9]+/g, "-") + ".png");
        }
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
