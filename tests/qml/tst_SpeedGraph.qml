// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The speed graph of USB Stick Performance (#352) on made-up series: what
// it draws, what it says in words, the choice of port, and "-" or a plain
// line where there is nothing to draw.
TestCase {
    id: testCase
    name: "SpeedGraph"
    width: 900
    height: 500
    visible: true
    when: windowShown

    Component {
        id: cardComponent
        SpeedGraphCard { width: 800 }
    }

    Component {
        id: groundComponent
        Rectangle {
            id: ground
            property var speed: ({})
            width: 840
            height: 360
            color: Theme.background
            SpeedGraphCard { x: 20; y: 20; width: 800; series: ground.speed }
        }
    }
    // Pictures of the states for the person reviewing: only where a directory is given.
    function shot(data, name) {
        if (!screenshotDir || screenshotDir.length === 0) {
            return;
        }
        const g = createTemporaryObject(groundComponent, testCase, {speed: data});
        waitForRendering(g);
        wait(150);
        grabImage(g).save(screenshotDir + "/speed-graph-" + name + ".png");
    }

    function line(port, write, values) {
        const points = values.map((v, i) => ({atUtc: "2026-11-" + (i < 9 ? "0" : "") + (i + 1) + "T10:00:00Z", mbps: v}));
        return {port: port, write: write, points: points};
    }
    function series(extra) {
        return Object.assign({
            lines: [line("2-1", false, [80, 82, 79, 81]), line("2-1", true, [95, 96, 40, 41, 40])],
            ports: ["2-1", "3-2"], currentPort: "2-1", portChoiceAvailable: true, scope: "this", scopePort: "2-1",
            usualWriteMbps: 100, bandBelowMbps: 50, slowSinceUtc: "2026-11-03T10:00:00Z",
            sentence: "Writes slowed down on 3 Nov: 40 MB/s, usually 100 MB/s in this port.", enoughForTrend: true,
        }, extra || {});
    }
    function card(data) {
        const c = createTemporaryObject(cardComponent, testCase, {series: data});
        verify(c !== null);
        waitForRendering(c);
        return c;
    }

    function test_sayingItInWordsAndOfferingThePorts() {
        const c = card(series());
        compare(findChild(c, "speedSentence").text, "Writes slowed down on 3 Nov: 40 MB/s, usually 100 MB/s in this port.");
        const choice = findChild(c, "speedPortChoice");
        verify(choice.visible);
        compare(choice.model.join("|"), "This port|Port 3-2|All ports");
        compare(choice.currentIndex, 0);
        let made = null;
        c.choiceMade.connect((scope, port) => { made = [scope, port]; });
        choice.activated(1);
        compare(made.join("|"), "port|3-2", "another port is asked for by name");
        choice.activated(2);
        compare(made.join("|"), "all|", "all ports");
        compare(findChild(c, "speedLatest").text.indexOf("Read 81 MB/s") === 0, true, findChild(c, "speedLatest").text);
        verify(findChild(c, "speedLatest").text.indexOf("Write 40 MB/s") > 0, findChild(c, "speedLatest").text);
        verify(findChild(c, "speedLatest").text.indexOf("marks") < 0, "the legend says it, not the header");
    }

    // No port known (Windows, macOS for now): no choice, one line.
    function test_noPortNoChoice() {
        const c = card(series({ports: [], portChoiceAvailable: false, currentPort: "", sentence: "", usualWriteMbps: -1,
                               bandBelowMbps: -1, slowSinceUtc: "", scope: "all", scopePort: ""}));
        verify(!findChild(c, "speedPortChoice").visible);
        verify(!findChild(c, "speedSentence").visible, "nothing to say");
    }

    // Nothing measured: a dash, and no invented figures.
    function test_nothingIsADash() {
        const c = card({lines: [], ports: [], portChoiceAvailable: false, enoughForTrend: false});
        verify(findChild(c, "speedEmpty").visible);
        compare(findChild(c, "speedEmpty").text, "-");
        compare(findChild(c, "speedLatest").text.indexOf("Read -  ·  Write -"), 0, findChild(c, "speedLatest").text);
        verify(!findChild(c, "speedNotEnough").visible);
    }

    // One or two points: drawn, with no trend said.
    function test_fewPointsAreDrawnWithoutATrend() {
        const c = card(series({lines: [line("2-1", false, [80, 82])], usualWriteMbps: -1, bandBelowMbps: -1, slowSinceUtc: "",
                               sentence: "", enoughForTrend: false}));
        verify(findChild(c, "speedNotEnough").visible);
        compare(findChild(c, "speedNotEnough").text, "Not enough checks yet for a trend.");
        const graph = findChild(c, "speedGraph");
        compare(graph.marks.length, 2);
    }

    // The canvas paints the points, the usual line and the band where the graph says they are.
    function test_theCanvasPaintsWhatItSays() {
        const c = card(series());
        const graph = findChild(c, "speedGraph");
        const canvas = findChild(graph, "speedCanvas");
        tryVerify(() => canvas.paintedCount > 0, 5000, "painted");
        wait(100);
        const image = grabImage(graph);
        const diff = (p, q) => Math.abs(p.r - q.r) + Math.abs(p.g - q.g) + Math.abs(p.b - q.b);
        // What an empty place of the plot looks like (above every point, off the grid).
        const ground = image.pixel(Math.round(graph.leftMargin + graph.plotWidth * 0.62), Math.round(graph.yOf(graph.extent.top * 0.97)));
        const nearest = (x, y) => {
            let best = 0;
            for (let dx = -2; dx <= 2; ++dx) {
                for (let dy = -2; dy <= 2; ++dy) {
                    best = Math.max(best, diff(image.pixel(Math.round(x) + dx, Math.round(y) + dy), ground));
                }
            }
            return best;
        };
        for (const m of graph.marks) {
            verify(nearest(m.x, m.y) > 0.3, "a mark at " + m.x + "," + m.y);
        }
        // The band: shaded below half the usual speed, clear above it.
        const bandPixel = image.pixel(Math.round(graph.leftMargin + graph.plotWidth * 0.9), Math.round(graph.yOf(25)));
        const abovePixel = image.pixel(Math.round(graph.leftMargin + graph.plotWidth * 0.9), Math.round(graph.yOf(62)));
        verify(diff(bandPixel, ground) > 0.03, "the band below half the usual speed is shaded");
        verify(diff(abovePixel, ground) < 0.01, "and above it is not");
        // The mark at the date it got slower is a vertical line.
        const slowX = Math.round(graph.xOf("2026-11-03T10:00:00Z"));
        verify(diff(image.pixel(slowX, Math.round(graph.yOf(70))), ground) > 0.3, "the line where it got slower");
    }

    // Reads and writes have their own colours (the marks stay round and square for those who see none).
    function test_readsAndWritesHaveTheirOwnColours() {
        const c = card(series({slowSinceUtc: "", bandBelowMbps: -1, usualWriteMbps: -1}));
        const graph = findChild(c, "speedGraph");
        verify(graph.colourOfKind(false) !== graph.colourOfKind(true), "two colours");
        compare(findChild(c, "speedLegendReads").color, graph.colourOfKind(false));
        compare(findChild(c, "speedLegendWrites").color, graph.colourOfKind(true));
        tryVerify(() => graph.width > 0 && findChild(graph, "speedCanvas").paintedCount > 0, 3000);
        wait(150);
        const image = grabImage(graph);
        const ground = image.pixel(Math.round(graph.width / 2), Math.round(graph.height - 2));
        function near(a, b) { return Math.abs(a.r - b.r) + Math.abs(a.g - b.g) + Math.abs(a.b - b.b) < 0.25; }
        const w = graph.marks.filter(p => p.write)[0], r = graph.marks.filter(p => !p.write)[0];
        verify(near(image.pixel(Math.round(w.x), Math.round(w.y)), graph.colourOfKind(true)), "a write mark in the write colour");
        verify(near(image.pixel(Math.round(r.x), Math.round(r.y)), graph.colourOfKind(false)), "a read mark in the read colour");
    }

    // Hovering a point names it.
    function test_hoveringAPointNamesIt() {
        const c = card(series());
        const graph = findChild(c, "speedGraph");
        const m = graph.marks.filter(p => p.write && Math.round(p.mbps) === 96)[0];
        verify(m !== undefined);
        mouseMove(graph, m.x, m.y);
        tryVerify(() => graph.hovered !== null, 3000);
        // The day is the viewer's own, whatever zone that is.
        compare(graph.describe(graph.hovered), "Write 96 MB/s, " + Qt.formatDate(new Date(m.at), "d MMM") + ", port 2-1");
    }

    // No dash on screen: the texts the graph says have none.
    function test_pictures() {
        shot(series(), "slowed");
        shot(series({ports: ["2-1", "3-2"], scope: "all", scopePort: "", usualWriteMbps: -1, bandBelowMbps: -1,
                     slowSinceUtc: "", sentence: "", lines: [line("2-1", false, [80, 82, 79, 81]), line("2-1", true, [95, 96, 90]),
                                                              line("3-2", false, [30, 31, 29]), line("3-2", true, [20, 22])]}), "all-ports");
        shot(series({lines: [line("", false, [80, 82])], ports: [], portChoiceAvailable: false, usualWriteMbps: -1,
                     bandBelowMbps: -1, slowSinceUtc: "", sentence: "", enoughForTrend: false, scope: "all"}), "two-points");
        shot({lines: [], ports: [], portChoiceAvailable: false, enoughForTrend: false}, "empty");
    }

    // The newest figure is the newest by the instant: a stamp with milliseconds is later than the same second without.
    function test_latestComparesInstantsNotText() {
        const c = card(series({lines: [{port: "2-1", write: false, points: [
            {atUtc: "2026-11-05T10:00:00Z", mbps: 80}, {atUtc: "2026-11-05T10:00:00.500Z", mbps: 70}]}]}));
        verify(findChild(c, "speedLatest").text.indexOf("Read 70 MB/s") === 0, findChild(c, "speedLatest").text);
    }

    function test_noEmDash() {
        const c = card(series());
        for (const name of ["speedLatest", "speedSentence"]) {
            verify(!/[\u2013\u2014]/.test(findChild(c, name).text), name);
        }
    }
}
