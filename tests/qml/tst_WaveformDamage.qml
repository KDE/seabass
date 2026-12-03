// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "PixelScale.js" as PixelScale

// Where a track's audio is damaged, on its waveform (#197): what the
// stick's analysis ledger says (DamagedAudioMarks, the same read the
// cover's patch uses) is drawn on every view that shows the track -- a
// thin marker in the danger colour at the time the audio is damaged, the
// stretch from where it is unreadable to the end shaded -- and hovering
// the marker or the stretch says the same sentence as the track's
// details. Here the view itself: the marker's place against the time at
// several widths and zooms, the stretch, the tooltip, no mark on a clean
// track, and the marks as the ledger says them, with the library rule.
TestCase {
    id: testCase
    name: "WaveformDamage"
    width: 1300
    height: 500
    visible: true
    when: windowShown

    // Four minutes, so 1:42 is at 102000 of 240000 ms.
    readonly property real trackMs: 240000
    readonly property real damageMs: 102000
    readonly property real unreadableMs: 180000
    readonly property string damagedSentence: "Audio damaged at 1:42: the beat grid after it may be off."
    readonly property string unreadableSentence: "Audio unreadable from 3:00: analysed up to there."

    function init() {
        failOnWarning(/TypeError/);
        failOnWarning(/ReferenceError/);
        failOnWarning(/Cannot read property/);
        failOnWarning(/Unable to assign/);
    }

    function cleanup() {
        mouseMove(testCase, testCase.width - 1, testCase.height - 1);
    }

    // A scratch stick with a ledger: a.mp3 damaged at 1:42, b.mp3 clean,
    // c.mp3 unknown, e.mp3 damaged with only Engine still holding
    // Seabass's grid, g.mp3 unreadable from 3:00.
    function scratchStick() {
        const stick = stickFixture.scratchDirectory();
        verify(stick.length > 0);
        verify(stickFixture.makeDirectory(stick + "/PIONEER"));
        verify(stickFixture.makeDirectory(stick + "/Engine Library"));
        verify(stickFixture.writeAnalysisLedger(stick, [
            {path: "Contents/a.mp3", damagedAudio: "d102000"},
            {path: "Contents/b.mp3", damagedAudio: "-"},
            {path: "Contents/c.mp3", damagedAudio: "?"},
            {path: "Contents/e.mp3", damagedAudio: "d102000", rekordboxGrid: false},
            {path: "Contents/g.mp3", damagedAudio: "u180000"},
        ]));
        return stick;
    }

    function marksOf(format, libraryPath, filePath) {
        DamagedAudioMarks.revision;   // asked again when the ledger is in
        return DamagedAudioMarks.marksFor(format, libraryPath, filePath);
    }

    Component {
        id: spyComponent
        SignalSpy {}
    }

    Component {
        id: viewComponent
        Rectangle {
            id: ground
            property alias view: waveform
            property var paints: []
            width: 600
            height: 80
            color: Theme.background
            WaveformView {
                id: waveform
                anchors.fill: parent
            }
        }
    }

    function paintSpies(view) {
        const canvases = [view, findChild(view, "beatGridLayer"), findChild(view, "waveformOverlay")];
        return canvases.map((canvas) => {
            verify(canvas !== null, "a WaveformView has three canvases");
            return createTemporaryObject(spyComponent, testCase, {target: canvas, signalName: "painted"});
        });
    }

    function waitUntilPainted(spies, what) {
        tryVerify(() => spies.every((spy) => spy.count > 0), 5000, what || "every canvas has painted");
        waitForPolish(testCase.Window.window);
    }

    function repaintedAfter(host, change, what) {
        host.paints.forEach((spy) => spy.clear());
        change();
        // The damage marks are drawn on the overlay alone; a width change
        // repaints all three, this waits for the one that matters here.
        tryVerify(() => host.paints[2].count > 0, 5000, what || "the overlay painted again");
        waitForPolish(testCase.Window.window);
    }

    function makeView(props) {
        const host = createTemporaryObject(viewComponent, testCase);
        verify(host !== null);
        host.paints = paintSpies(host.view);
        for (const key in props) {
            host.view[key] = props[key];
        }
        waitUntilPainted(host.paints);
        return host;
    }

    function distance(a, b) {
        return Math.abs(a.r - b.r) + Math.abs(a.g - b.g) + Math.abs(a.b - b.b);
    }

    // The columns of one row that are the danger colour: the marker.
    function dangerColumns(host, y) {
        const image = grabImage(host);
        const out = [];
        for (let x = 0; x < host.width; ++x) {
            const c = PixelScale.pixel(image, host, x, y);
            if (distance(c, Theme.danger) < 0.25) {
                out.push(x);
            }
        }
        return out;
    }

    // The pixel at a logical point, and the row's ground for comparison.
    function pixelAt(host, x, y) {
        const image = grabImage(host);
        return PixelScale.pixel(image, host, x, y);
    }

    function saveScreenshot(item, name) {
        if (typeof screenshotDir !== "undefined" && screenshotDir && screenshotDir.length > 0) {
            grabImage(item).save(screenshotDir + "/" + name + ".png");
        }
    }

    // The marker stands at the damage's time: x = time * width / span,
    // at several widths of the whole track and of a stretch of it zoomed
    // in, and nowhere else; it runs the view's whole height.
    function test_theMarkerStandsAtTheDamageTime_data() {
        return [
            {tag: "whole track, 600 px", width: 600, viewStartMs: 0, viewSpanMs: 0},
            {tag: "whole track, 1200 px", width: 1200, viewStartMs: 0, viewSpanMs: 0},
            {tag: "whole track, 300 px", width: 300, viewStartMs: 0, viewSpanMs: 0},
            {tag: "zoomed: 1:00 to 3:00 at 600 px", width: 600, viewStartMs: 60000, viewSpanMs: 120000},
            {tag: "zoomed: 1:00 to 2:00 at 512 px", width: 512, viewStartMs: 60000, viewSpanMs: 60000},
        ];
    }
    function test_theMarkerStandsAtTheDamageTime(data) {
        const host = makeView({trackDurationMs: testCase.trackMs, viewStartMs: data.viewStartMs,
                               viewSpanMs: data.viewSpanMs, damageAtMs: testCase.damageMs,
                               damageRemark: testCase.damagedSentence});
        repaintedAfter(host, () => {
            host.width = data.width;
            host.paints.forEach((spy) => spy.target.requestPaint());
        }, "laid out at " + data.width);
        const span = data.viewSpanMs > 0 ? data.viewSpanMs : testCase.trackMs;
        const expectX = (testCase.damageMs - data.viewStartMs) * data.width / span;
        for (const y of [6, 40, 74]) {
            const columns = dangerColumns(host, y);
            verify(columns.length > 0, data.tag + ": a marker at y " + y + ", columns " + columns);
            for (const x of columns) {
                verify(Math.abs(x - expectX) <= 2,
                       data.tag + ": the marker at " + x + ", wanted " + expectX + " (y " + y + ")");
            }
        }
        // No marker anywhere else on the row.
        const all = dangerColumns(host, 40);
        verify(all.every((x) => Math.abs(x - expectX) <= 2), data.tag + ": only at the damage, " + all);
        saveScreenshot(host, "waveform-damage-marker-" + data.tag.replace(/[^a-z0-9]+/gi, "-"));
    }

    // Unreadable from a point: the stretch from there to the end of the
    // track is shaded in the danger colour, with a solid edge where it
    // starts, and nothing shaded before it.
    function test_theUnreadableStretchIsShadedToTheEnd_data() {
        return [
            {tag: "whole track, 600 px", width: 600, viewStartMs: 0, viewSpanMs: 0},
            {tag: "zoomed: 2:00 to 4:00 at 600 px", width: 600, viewStartMs: 120000, viewSpanMs: 120000},
        ];
    }
    function test_theUnreadableStretchIsShadedToTheEnd(data) {
        const host = makeView({trackDurationMs: testCase.trackMs, viewStartMs: data.viewStartMs,
                               viewSpanMs: data.viewSpanMs, damageUnreadableFromMs: testCase.unreadableMs,
                               damageRemark: testCase.unreadableSentence});
        repaintedAfter(host, () => {
            host.width = data.width;
            host.paints.forEach((spy) => spy.target.requestPaint());
        }, "laid out at " + data.width);
        const span = data.viewSpanMs > 0 ? data.viewSpanMs : testCase.trackMs;
        const edgeX = (testCase.unreadableMs - data.viewStartMs) * data.width / span;
        const y = 40;
        // The solid edge at the point.
        const columns = dangerColumns(host, y);
        verify(columns.length > 0, data.tag + ": an edge at " + edgeX + ", columns " + columns);
        verify(columns.every((x) => Math.abs(x - edgeX) <= 2), data.tag + ": only there, " + columns);
        // The stretch from there to the end is shaded: reddish over the
        // ground, and not the ground.
        const ground = pixelAt(host, Math.max(2, edgeX - 60), y);
        for (let x = Math.ceil(edgeX) + 3; x < data.width - 2; x += 7) {
            const c = pixelAt(host, x, y);
            verify(c.r - c.g > 0.04 && distance(c, ground) > 0.03,
                   data.tag + ": shaded at " + x + ": " + c.r + "," + c.g + "," + c.b + " over " + ground.r + "," + ground.g);
        }
        // Before it, the ground: nothing shaded.
        for (let x = 2; x < edgeX - 4; x += 7) {
            const c = pixelAt(host, x, y);
            verify(!(c.r - c.g > 0.04) || distance(c, ground) < 0.03,
                   data.tag + ": nothing shaded before the point at " + x + ": " + c.r + "," + c.g + "," + c.b);
        }
        saveScreenshot(host, "waveform-damage-stretch-" + data.tag.replace(/[^a-z0-9]+/gi, "-"));
    }

    // Hovering the marker or the stretch says the same sentence as the
    // track's details; away from them, nothing.
    function test_theTooltipSaysTheSentence() {
        const host = makeView({trackDurationMs: testCase.trackMs, damageAtMs: testCase.damageMs,
                               damageUnreadableFromMs: testCase.unreadableMs, damageRemark: testCase.damagedSentence});
        const view = host.view;
        const mouse = findChild(view, "waveformMouseArea");
        verify(mouse !== null);
        const markerX = testCase.damageMs * host.width / testCase.trackMs;
        const stretchX = testCase.unreadableMs * host.width / testCase.trackMs + 20;

        mouseMove(view, markerX, 40);
        tryCompare(view, "hoveredDamageText", testCase.damagedSentence, 2000, "hovering the marker says it");
        tryVerify(() => mouse.ToolTip.visible, 3000, "the tooltip shows");
        compare(mouse.ToolTip.text, testCase.damagedSentence, "the tooltip's text is the sentence");

        mouseMove(view, stretchX, 40);
        tryCompare(view, "hoveredDamageText", testCase.damagedSentence, 2000, "hovering the stretch says it too");
        compare(mouse.ToolTip.text, testCase.damagedSentence);

        // Away from both: nothing, and it stays nothing.
        mouseMove(view, 30, 40);
        tryCompare(view, "hoveredDamageText", "", 2000);
        tryVerify(() => !mouse.ToolTip.visible, 3000, "the tooltip goes");
        // Nothing is pending that could show it again -- the pointer is
        // off the marks and the hide has been seen -- so only the clock
        // can say it stays gone.
        wait(200);
        verify(!mouse.ToolTip.visible, "and stays gone");
    }

    // A screen reader reads the same sentence off the view, not only the
    // hover tooltip: the accessible description carries it while there is
    // damage, and goes with the mark.
    function test_theAccessibleDescriptionCarriesTheSentence() {
        const host = makeView({trackDurationMs: testCase.trackMs, damageAtMs: testCase.damageMs,
                               damageRemark: testCase.damagedSentence});
        const view = host.view;
        compare(view.Accessible.description, testCase.damagedSentence,
                "the sentence as the accessible description");
        repaintedAfter(host, () => {
            view.damageAtMs = -1;
            view.damageRemark = "";
        }, "the marker cleared");
        tryVerify(() => view.Accessible.description === "", 2000, "gone with the mark");
        const clean = makeView({trackDurationMs: testCase.trackMs});
        compare(clean.view.Accessible.description, "", "a clean track says nothing");
    }

    // A clean track: no marker, no stretch, no tooltip -- and once a
    // marker was there and is cleared, it stays gone.
    function test_noMarkOnACleanTrack() {
        const host = makeView({trackDurationMs: testCase.trackMs});
        const view = host.view;
        const mouse = findChild(view, "waveformMouseArea");
        verify(dangerColumns(host, 40).length === 0, "no marker on a clean track");
        verify(dangerColumns(host, 6).length === 0, "none in the lane either");
        mouseMove(view, testCase.damageMs * host.width / testCase.trackMs, 40);
        // Wait on the hover being delivered, not the clock: the handler
        // that would set the text runs with it.
        tryVerify(() => mouse.containsMouse, 2000, "the hover delivered");
        compare(view.hoveredDamageText, "", "no tooltip text on a clean track");
        tryVerify(() => !mouse.ToolTip.visible, 2000, "no tooltip");

        // A mark set and cleared does not stay drawn.
        repaintedAfter(host, () => {
            view.damageAtMs = testCase.damageMs;
            view.damageRemark = testCase.damagedSentence;
        }, "the marker in");
        const markerX = testCase.damageMs * host.width / testCase.trackMs;
        verify(dangerColumns(host, 40).some((x) => Math.abs(x - markerX) <= 2), "the marker drawn when set");
        repaintedAfter(host, () => {
            view.damageAtMs = -1;
            view.damageRemark = "";
        }, "the marker cleared");
        tryCompare(view, "hasDamage", false, 2000);
        // The event that would show it again is a repaint of the overlay,
        // and the one after the clear is waited for above; wait on the
        // pixels themselves, not the clock.
        tryVerify(() => dangerColumns(host, 40).length === 0, 2000, "cleared: no marker, and it stays gone");
        verify(dangerColumns(host, 6).length === 0, "none in the lane");
    }

    // The marks as the stick's ledger says them, with the library rule:
    // the damaged track's point and sentence, the unreadable one's
    // stretch, nothing for the clean, the unknown and the absent, and
    // Engine's row of a track rekordbox has its own grid back. One view
    // bound to them draws the marker where the ledger puts it.
    function test_theMarksComeFromTheLedgerWithTheLibraryRule() {
        const stick = scratchStick();
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const file = (name) => stick + "/Contents/" + name;

        tryVerify(() => testCase.marksOf("rekordbox", pioneer, file("a.mp3")).remark === testCase.damagedSentence,
                  10000, "the damaged track's sentence is in");
        const damaged = testCase.marksOf("rekordbox", pioneer, file("a.mp3"));
        compare(damaged.damagedAtMs, 102000, "the point, in ms");
        compare(damaged.unreadableFromMs, -1, "nothing unreadable");
        compare(damaged.remark, testCase.damagedSentence);

        const unreadable = testCase.marksOf("rekordbox", pioneer, file("g.mp3"));
        compare(unreadable.remark, testCase.unreadableSentence, "the unreadable one's sentence");
        compare(unreadable.unreadableFromMs, 180000, "from 3:00");
        compare(unreadable.damagedAtMs, -1, "no point");

        for (const [tag, format, library, name] of [
                ["clean", "rekordbox", pioneer, "b.mp3"],
                ["unknown", "rekordbox", pioneer, "c.mp3"],
                ["no entry", "rekordbox", pioneer, "zz.mp3"],
                ["own grid back, rekordbox row", "rekordbox", pioneer, "e.mp3"],
                ["own grid back, OneLibrary row", "onelibrary", pioneer, "e.mp3"]]) {
            const marks = testCase.marksOf(format, library, file(name));
            compare(marks.remark, "", tag + ": no remark");
            compare(marks.damagedAtMs, -1, tag + ": no point");
            compare(marks.unreadableFromMs, -1, tag + ": no stretch");
        }
        // Engine still holds Seabass's grid of e.mp3's decode: said there.
        tryVerify(() => testCase.marksOf("engine", engine, file("e.mp3")).remark === testCase.damagedSentence,
                  10000, "Engine's row of the track it still has our grid of");
        compare(testCase.marksOf("engine", engine, file("e.mp3")).damagedAtMs, 102000);

        // A view bound to the marks draws the marker where the ledger
        // puts it: 102000 of 240000 ms at 600 px is x 255.
        const host = makeView({trackDurationMs: testCase.trackMs});
        const view = host.view;
        view.damageRemark = Qt.binding(() => testCase.marksOf("rekordbox", pioneer, file("a.mp3")).remark || "");
        view.damageAtMs = Qt.binding(() => {
            const ms = testCase.marksOf("rekordbox", pioneer, file("a.mp3")).damagedAtMs;
            return ms === undefined ? -1 : ms;
        });
        tryCompare(view, "damageAtMs", 102000, 10000, "the bound view has the point");
        tryCompare(view, "damageRemark", testCase.damagedSentence, 10000);
        repaintedAfter(host, () => findChild(view, "waveformOverlay").requestPaint(), "painted with the marks");
        const columns = dangerColumns(host, 40);
        verify(columns.length > 0 && columns.every((x) => Math.abs(x - 255) <= 2),
               "the marker at the ledger's time, x 255: " + columns);
        saveScreenshot(host, "waveform-damage-from-the-ledger");
    }

    // The marks in the light theme too: the danger colour is the theme's
    // own there, and the marker and the shade read on it.
    function test_theMarksInTheLightTheme() {
        Theme.useSystemTheme = true;
        Theme.materialBackground = "#fafafa";
        Theme.materialForeground = "#1c1b1f";
        Theme.materialDivider = "#1f000000";
        try {
            const host = makeView({trackDurationMs: testCase.trackMs, damageAtMs: testCase.damageMs,
                                   damageUnreadableFromMs: testCase.unreadableMs,
                                   damageRemark: testCase.damagedSentence});
            const markerX = testCase.damageMs * host.width / testCase.trackMs;
            const edgeX = testCase.unreadableMs * host.width / testCase.trackMs;
            const columns = dangerColumns(host, 40);
            verify(columns.some((x) => Math.abs(x - markerX) <= 2), "the marker in the light theme: " + columns);
            verify(columns.some((x) => Math.abs(x - edgeX) <= 2), "the stretch's edge too: " + columns);
            const y = 40;
            const ground = pixelAt(host, 5, y);
            const shaded = pixelAt(host, edgeX + 30, y);
            verify(shaded.r - shaded.g > 0.04 && distance(shaded, ground) > 0.03,
                   "the shade reads on the light ground: " + shaded.r + "," + shaded.g + "," + shaded.b);
            saveScreenshot(host, "waveform-damage-light-theme");
        } finally {
            Theme.useSystemTheme = false;
            Theme.materialBackground = "#121212";
            Theme.materialForeground = "#e0e0e0";
            Theme.materialDivider = "#33ffffff";
        }
    }
}
