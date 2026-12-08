// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// The background watermark has to sit just inside the window's
// bottom-right corner: fully visible, and close enough to the corner to
// read as part of the background rather than a logo floating in the
// middle of nowhere.
//
// It is easy to get wrong because the brand SVG is a square viewBox with
// a much wider-than-tall fish centred in it, so the artwork's bounding
// box is nowhere near the ink. WatermarkLayer compensates with per-axis
// margins, and those numbers only hold while the mark keeps roughly its
// current proportions. When tools/flatten_logo.py reshaped the fish to
// span almost the full width of its viewBox, the old single margin
// sliced 5% off the nose and nobody noticed, because nothing rendered
// this component at all.
//
// So this measures the rendered pixels rather than trusting the numbers:
// no ink may touch the window edge, and ink must reach close to it.
TestCase {
    id: testCase
    name: "Watermark"
    // Must be the whole window, not a corner of it: grabImage() captures
    // the test case's own window, so a smaller one here quietly returns
    // an all-black image with the watermark outside it, and every "is it
    // clipped" check then passes by seeing nothing at all.
    width: 1100
    height: 720
    visible: true
    when: windowShown

    readonly property string brandMark:
        "qrc:/qt/qml/SeabassGui/qml/icons/seabass_mascot.png"

    Component {
        id: windowLike
        Rectangle {
            // Stands in for the main window: same default size, and it
            // clips exactly the way ApplicationWindow does.
            width: 1100
            height: 720
            color: "black"
            clip: true

            property alias watermark: mark

            WatermarkLayer {
                id: mark
                objectName: "watermark"
                // The real one sits at 0.18 so it reads as background.
                // Full opacity here only so a pixel is unambiguously ink
                // or unambiguously the window behind it.
                opacity: 1.0
            }
        }
    }

    function isInk(image, x, y) {
        var c = image.pixel(x, y);
        return c.r > 0.02 || c.g > 0.02 || c.b > 0.02;
    }

    function columnHasInk(image, x) {
        for (var y = 0; y < image.height; ++y) {
            if (isInk(image, x, y)) {
                return true;
            }
        }
        return false;
    }

    function rowHasInk(image, y) {
        for (var x = 0; x < image.width; ++x) {
            if (isInk(image, x, y)) {
                return true;
            }
        }
        return false;
    }

    function test_theMarkSitsInsideTheCornerWithoutBeingClipped() {
        var host = createTemporaryObject(windowLike, testCase, {});
        verify(host !== null);
        host.watermark.source = brandMark;
        tryVerify(function() { return host.watermark.width > 0; });
        waitForRendering(host);

        var image = grabImage(host);
        if (screenshotDir && screenshotDir.length > 0) {
            image.save(screenshotDir + "/watermark.png");
        }

        // Nothing may be cut off. The window clips, so ink in the very
        // last column or row means the mark runs off the edge.
        verify(!columnHasInk(image, image.width - 1),
            "the watermark is clipped by the window's right edge");
        verify(!rowHasInk(image, image.height - 1),
            "the watermark is clipped by the window's bottom edge");

        // ...and it still has to hug the corner. A mark that drifted into
        // open space would pass the checks above while looking wrong.
        var nearRight = Math.round(image.width * 0.94);
        var nearBottom = Math.round(image.height * 0.94);
        var reachesRight = false;
        for (var x = nearRight; x < image.width && !reachesRight; ++x) {
            reachesRight = columnHasInk(image, x);
        }
        var reachesBottom = false;
        for (var y = nearBottom; y < image.height && !reachesBottom; ++y) {
            reachesBottom = rowHasInk(image, y);
        }
        verify(reachesRight,
            "the watermark does not reach the window's right edge any more");
        verify(reachesBottom,
            "the watermark does not reach the window's bottom edge any more");
    }

    // The watermark's ring needs a shader. On this suite's platform there
    // is none, and the ring must then say it does not show -- that is what
    // Main.qml goes by to keep the cover art watermark instead.
    Component {
        id: watermarkRingComponent
        WatermarkRing { playbackController: ({hasTrack: true, playing: true, position: 1000, duration: 5000}) }
    }
    // The mark follows the platform: drawn where a shader runs, absent
    // where one cannot. Asserted through `available` rather than against
    // a fixed expectation, so the same case covers a machine with a GPU,
    // this suite's software OpenGL, and a software-rendered fallback.
    function test_theMarkFollowsWhetherAShaderCanRun() {
        const mark = createTemporaryObject(watermarkRingComponent, testCase);
        verify(mark !== null);
        // The mark has no `available` of its own: it asks the ring
        // inside it, which is where GraphicsInfo is read.
        const ring = findChild(mark, "watermarkTrackRing");
        verify(ring !== null, "the mark is built around a ring");
        const canDraw = ring.available;
        if (typeof shaderExpected !== "undefined" && shaderExpected) {
            verify(canDraw, "this run is on a display with a shader, so the mark must be drawable");
        }
        compare(mark.shows, canDraw,
                canDraw ? "a shader runs here, so the mark is drawn"
                        : "no shader runs here, so the mark stays away");
        compare(mark.visible, canDraw);
    }

    // A cover is asked for at one size, so resizing the window neither
    // reads it again nor fills the cover cache.
    function test_resizingDoesNotLoadTheCoverAgain() {
        const host = createTemporaryObject(windowLike, testCase, {});
        const image = findChild(host.watermark, "watermarkImage");
        host.watermark.isArtwork = true;
        host.watermark.source = browseFixture.presentArtworkUrl();
        tryCompare(image, "status", Image.Ready);
        const size = image.sourceSize.width;
        const width = host.watermark.width;
        host.height = 500;
        verify(host.watermark.width !== width);
        compare(image.sourceSize.width, size);
        compare(image.status, Image.Ready);
    }

    // A cover the stick does not have is no cover: the fallback when
    // there is one, the brand mark when not, and never an empty corner.
    function test_aMissingCoverFallsBackThenShowsTheMark() {
        const host = createTemporaryObject(windowLike, testCase, {});
        verify(host !== null);
        const layer = host.watermark;
        const image = findChild(layer, "watermarkImage");
        layer.isArtwork = true;
        layer.fallbackSource = browseFixture.presentArtworkUrl();
        layer.source = browseFixture.missingArtworkUrl();
        tryCompare(image, "status", Image.Ready);
        // A local file goes through the cover cache, as ArtworkImage's does.
        compare(image.source.toString(), "image://cover/" + encodeURIComponent(browseFixture.presentArtworkUrl()));
        compare(layer.drawsArtwork, true);

        layer.fallbackSource = "";
        layer.source = browseFixture.missingArtworkUrl() + ".png";
        tryCompare(layer, "drawsArtwork", false);
        compare(image.source.toString(), brandMark);
        tryCompare(image, "status", Image.Ready);
        compare(image.visible, true, "the mark is drawn as itself, not through the blur");
    }
}
