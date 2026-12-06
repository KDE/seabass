// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// A track whose audio Seabass found damaged when it analysed it wears a
// patch on its cover, in every row that shows the track (PlayableCover),
// its tooltip the sentence the track's details say. Read from the stick's
// analysis ledger once per stick (DamagedAudioMarks), here one the test
// writes on a scratch stick or a copy of the fixture stick.
TestCase {
    id: testCase
    name: "DamagedAudioBadge"
    width: 1000
    height: 700
    visible: true
    when: windowShown

    readonly property string damagedSentence: "Audio damaged at 1:42: the beat grid after it may be off."

    // tests/qml/ -> tests/fixtures/anonymized_library (see tst_JunkCuePage).
    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    PlaybackController { id: realPlayback }
    AppSettingsController { id: realAppSettings }

    // Stands in for the player: a cover's key shows with one, and a press
    // on it is counted.
    Component {
        id: fakePlaybackComponent
        QtObject {
            property bool hasTrack: false
            property bool playing: false
            property string currentFormat: ""
            property string currentSourceId: ""
            property string currentLibraryPath: ""
            property int toggles: 0
            function togglePlay() { toggles++; }
        }
    }

    Component {
        id: coverComponent
        PlayableCover {
            width: Theme.iconSizeNormal
            height: Theme.iconSizeNormal
        }
    }

    // Four covers on a row's ground, for a look at the patch: a light and
    // a dark cover at the rows' 40 px and at 32 px.
    Component {
        id: sheetComponent
        Rectangle {
            id: sheet
            property string lightArt: ""
            property string darkArt: ""
            width: 280
            height: 64
            color: Theme.surface
            Row {
                x: Theme.tightSpacing * 2
                anchors.verticalCenter: parent.verticalCenter
                spacing: Theme.rowSpacing * 2
                Repeater {
                    model: [{art: sheet.lightArt, side: 40}, {art: sheet.darkArt, side: 40},
                            {art: sheet.lightArt, side: 32}, {art: sheet.darkArt, side: 32}]
                    PlayableCover {
                        required property var modelData
                        objectName: "sheetCover"
                        anchors.verticalCenter: parent.verticalCenter
                        width: modelData.side
                        height: modelData.side
                        source: modelData.art
                        damagedRemark: testCase.damagedSentence
                    }
                }
            }
        }
    }

    Component {
        id: rowComponent
        MetadataTrackDelegate { width: 600; title: "Major Tom"; artist: "DJ Amador" }
    }

    Component {
        id: pageComponent
        ScanPage {}
    }

    function saveScreenshot(item, name) {
        if (typeof screenshotDir !== "undefined" && screenshotDir && screenshotDir.length > 0) {
            grabImage(item).save(screenshotDir + "/" + name + ".png");
        }
    }

    // A scratch stick with a ledger: a.mp3 damaged, b.mp3 clean, c.mp3
    // unknown, e.mp3 damaged with only Engine still holding Seabass's grid.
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
        ]));
        return stick;
    }

    function coverFor(stick, format, name, extra) {
        const player = createTemporaryObject(fakePlaybackComponent, testCase);
        const library = format === "engine" ? stick + "/Engine Library" : stick + "/PIONEER";
        const cover = createTemporaryObject(coverComponent, testCase, Object.assign({
            x: 20, y: 20, playbackController: player,
            playSource: {format: format, libraryPath: library, sourceId: "1"},
            playFilePath: stick + "/Contents/" + name,
        }, extra || {}));
        verify(cover !== null);
        return cover;
    }

    function cleanup() {
        SystemFontMetrics.generalPointSizeOverride = 0;
        mouseMove(testCase, testCase.width - 1, testCase.height - 1);
    }

    // The patch shows with something said and not without; its tooltip
    // and its name for a screen reader are the sentence, exact.
    function test_thePatchShowsWithARemarkOnly() {
        const cover = createTemporaryObject(coverComponent, testCase, {x: 20, y: 20, damagedRemark: ""});
        const badge = findChild(cover, "damagedAudioBadge");
        verify(badge !== null, "the cover has the patch");
        compare(badge.visible, false, "nothing said: no patch");
        cover.damagedRemark = testCase.damagedSentence;
        compare(badge.visible, true, "something said: the patch");
        compare(badge.ToolTip.text, testCase.damagedSentence, "its tooltip is the sentence");
        compare(badge.Accessible.name, testCase.damagedSentence, "and its name");
        verify(badge.side >= 12 && badge.side <= cover.height / 2,
               "small: a body " + badge.side + " high on a " + cover.width + " px cover");
        verify(badge.drawnLeft >= 0 && badge.drawnTop >= 0 && badge.drawnRight <= badge.width
               && badge.drawnBottom <= badge.height, "the turned halves inside the drawing's box");
        // On the bottom right corner: most of it on the cover, a quarter at
        // most past its edges, turned corners included.
        const corner = badge.mapToItem(cover, badge.drawnRight, badge.drawnBottom);
        verify(corner.x >= cover.width && corner.x <= cover.width + badge.drawnWidth / 4 + 1
               && corner.y >= cover.height && corner.y <= cover.height + badge.drawnHeight / 4 + 1,
               "on the cover's bottom right corner: " + corner.x + "," + corner.y);
    }

    // The patch never covers the key's glyph, at the cover size every row
    // uses (Theme.iconSizeNormal; Sync after rekordbox Export's
    // Theme.scaled(40) is the same) and at the smallest cover a page could
    // use (Theme.iconSizeSmall), at the system's type size and at larger
    // ones. Covers and patch are Theme sizes and grow together; a fixed
    // 32 px cover beside a patch grown with the type is no row anywhere,
    // and was what failed on CI, whose type is larger than the default.
    // Both sit on whole pixels, so neither is resampled or nudged a
    // fraction into the other.
    function test_thePatchKeepsClearOfTheGlyph_data() {
        const rows = [];
        for (const type of [{tag: "system type", points: 0}, {tag: "12 pt", points: 12}, {tag: "14.3 pt", points: 14.3}]) {
            rows.push({tag: "row cover, " + type.tag, points: type.points, side: () => Theme.iconSizeNormal});
            rows.push({tag: "smallest cover, " + type.tag, points: type.points, side: () => Theme.iconSizeSmall});
        }
        return rows;
    }
    function test_thePatchKeepsClearOfTheGlyph(data) {
        SystemFontMetrics.generalPointSizeOverride = data.points;
        const side = data.side();
        const player = createTemporaryObject(fakePlaybackComponent, testCase);
        const cover = createTemporaryObject(coverComponent, testCase, {
            x: 20, y: 20, width: side, height: side, playbackController: player,
            playSource: {format: "rekordbox", libraryPath: "/nonexistent/S/PIONEER", sourceId: "1"},
            playFilePath: "/nonexistent/S/Contents/a.mp3", damagedRemark: testCase.damagedSentence});
        mouseMove(cover, cover.width / 2, cover.height / 4);
        const key = findChild(cover, "rowPlayButton");
        tryVerify(() => key.visible, 1000);
        waitForPolish(cover.Window.window);
        const glyph = key.contentItem.children[0];
        const badge = findChild(cover, "damagedAudioBadge");
        verify(glyph !== undefined && badge.visible);
        const scale = Theme.iconScale;
        // Whole pixels: the patch's item and the glyph's box.
        const bi = badge.mapToItem(cover, 0, 0);
        const g = glyph.mapToItem(cover, 0, 0);
        verify(Number.isInteger(bi.x) && Number.isInteger(bi.y), "the patch on whole pixels: " + JSON.stringify([bi.x, bi.y]));
        verify(Number.isInteger(g.y) && Number.isInteger(glyph.height), "the glyph on whole pixels: " + JSON.stringify([g.y, glyph.height]));
        // The halves as drawn, turned corners included, clear of the glyph's
        // box, a device pixel's rounding of the drawn extents allowed.
        const b = badge.mapToItem(cover, badge.drawnLeft, badge.drawnTop);
        const pixel = 1 / Screen.devicePixelRatio;
        const apart = b.x + pixel >= g.x + glyph.width || b.y + pixel >= g.y + glyph.height
            || b.x + badge.drawnWidth <= g.x + pixel || b.y + badge.drawnHeight <= g.y + pixel;
        verify(apart, "the patch " + JSON.stringify([b.x, b.y, badge.drawnWidth, badge.drawnHeight]) + " is clear of the glyph "
               + JSON.stringify([g.x, g.y, glyph.width, glyph.height]) + " on a " + side + " px cover at scale " + scale);
        verify(badge.side >= Theme.scaled(12), "and still big enough to read: a body " + badge.side + " high at scale " + scale);
        verify(glyph.height >= Theme.scaled(12), "and the glyph too: " + glyph.height + " at scale " + scale
               + " (" + Theme.scaled(12) + " wanted)");
    }

    // At a large type scale the patch grows with Theme.scaled() while the
    // row's inset (Theme.tightSpacing) does not: the part past the cover
    // stays inside the inset, which a list that clips would cut, and the
    // glyph still gives way. The patch's side stands in for the scale
    // (Theme's is the system's and cannot be set here).
    function test_thePatchStaysInsideTheRowsInset_data() {
        return [{tag: "1x", scale: 1}, {tag: "1.43x", scale: 1.43}, {tag: "2x", scale: 2}];
    }
    function test_thePatchStaysInsideTheRowsInset(data) {
        const player = createTemporaryObject(fakePlaybackComponent, testCase);
        const side = Math.round(40 * data.scale);
        const cover = createTemporaryObject(coverComponent, testCase, {
            x: 20, y: 20, width: side, height: side, playbackController: player,
            playSource: {format: "rekordbox", libraryPath: "/nonexistent/S/PIONEER", sourceId: "1"},
            playFilePath: "/nonexistent/S/Contents/a.mp3", damagedRemark: testCase.damagedSentence});
        const badge = findChild(cover, "damagedAudioBadge");
        badge.side = Math.round(16 * data.scale);
        mouseMove(cover, cover.width / 2, cover.height / 4);
        const key = findChild(cover, "rowPlayButton");
        tryVerify(() => key.visible, 1000);
        waitForPolish(cover.Window.window);
        const far = badge.mapToItem(cover, badge.drawnRight, badge.drawnBottom);
        verify(far.x - cover.width <= Theme.tightSpacing - 1 && far.y - cover.height <= Theme.tightSpacing - 1,
               "past the cover by " + (far.x - cover.width) + " of an inset of " + Theme.tightSpacing);
        const glyph = key.contentItem.children[0];
        const g = glyph.mapToItem(cover, 0, 0);
        const b = badge.mapToItem(cover, badge.drawnLeft, badge.drawnTop);
        verify(b.x >= g.x + glyph.width || b.y >= g.y + glyph.height,
               "and clear of the glyph: " + JSON.stringify([b.x, b.y]) + " vs "
               + JSON.stringify([g.x, g.y, glyph.width, glyph.height]));
    }

    // From the stick's ledger: the damaged track, and nothing for the
    // clean one, the unknown one, the one with no entry, and a row of a
    // library that has its own grid back.
    function test_theCoverAsksTheLedger() {
        const stick = scratchStick();
        const damaged = coverFor(stick, "rekordbox", "a.mp3");
        const clean = coverFor(stick, "rekordbox", "b.mp3");
        const unknown = coverFor(stick, "onelibrary", "c.mp3");
        const absent = coverFor(stick, "rekordbox", "d.mp3");
        const ownGrid = coverFor(stick, "rekordbox", "e.mp3");
        const engine = coverFor(stick, "engine", "e.mp3");
        tryCompare(damaged, "damagedRemark", testCase.damagedSentence, 10000);
        tryCompare(engine, "damagedRemark", testCase.damagedSentence, 10000);
        compare(findChild(damaged, "damagedAudioBadge").visible, true, "the damaged track wears the patch");
        compare(findChild(engine, "damagedAudioBadge").visible, true, "Engine's row of a track it still has our grid of");
        for (const cover of [clean, unknown, absent, ownGrid]) {
            compare(cover.damagedRemark, "");
            compare(findChild(cover, "damagedAudioBadge").visible, false);
        }
        // A track the page cannot play from here is still the track.
        const unplayable = coverFor(stick, "rekordbox", "a.mp3", {playFilePath: "",
                                                                  trackFilePath: stick + "/Contents/a.mp3"});
        tryCompare(unplayable, "damagedRemark", testCase.damagedSentence, 10000);
    }

    // The key still shows and plays with the patch on: over the cover, and
    // over the patch, whose tooltip shows instead of the key's; a press on
    // the patch is the key's.
    function test_theKeyStillWorksWithThePatch() {
        const stick = scratchStick();
        let asked = 0;
        const cover = coverFor(stick, "rekordbox", "a.mp3");
        cover.playRequested.connect(() => asked++);
        tryCompare(cover, "damagedRemark", testCase.damagedSentence, 10000);
        const badge = findChild(cover, "damagedAudioBadge");
        const key = findChild(cover, "rowPlayButton");
        compare(key.visible, false, "no key before the pointer comes");

        mouseMove(cover, cover.width / 2, cover.height / 2);
        tryVerify(() => key.visible, 1000, "the key shows over the cover");
        verify(badge.visible, "the patch stays in sight");
        tryVerify(() => cover.ToolTip.visible, 2000, "the cover's tooltip");
        compare(cover.ToolTip.text, "Play this track");
        verify(!badge.ToolTip.visible);
        mouseClick(cover, cover.width / 2, cover.height / 2);
        compare(asked, 1, "the key plays");

        const onBadge = badge.mapToItem(cover, badge.width / 2, badge.height / 2);
        mouseMove(cover, onBadge.x, onBadge.y);
        tryVerify(() => badge.ToolTip.visible, 2000, "over the patch, its tooltip");
        compare(badge.ToolTip.text, testCase.damagedSentence);
        verify(key.visible, "the key stays");
        verify(!cover.ToolTip.visible, "and the cover's tooltip gives way");
        mouseClick(cover, onBadge.x, onBadge.y);
        compare(asked, 2, "a press on the patch is the key's");
    }

    // The metadata pages' row (Sync, Beat Grids, Metadata Backup): the
    // patch on its cover for the damaged track only.
    function test_theMetadataRowWearsThePatch() {
        const stick = scratchStick();
        const player = createTemporaryObject(fakePlaybackComponent, testCase);
        const damaged = createTemporaryObject(rowComponent, testCase, {
            index: 0, y: 10, playbackController: player, title: "Damaged One", artist: "Someone",
            playSource: {format: "rekordbox", libraryPath: stick + "/PIONEER", sourceId: "1"},
            playFilePath: stick + "/Contents/a.mp3"});
        const clean = createTemporaryObject(rowComponent, testCase, {
            index: 1, y: 80, playbackController: player, title: "Clean One", artist: "Someone",
            playSource: {format: "rekordbox", libraryPath: stick + "/PIONEER", sourceId: "2"},
            playFilePath: stick + "/Contents/b.mp3"});
        const badge = findChild(damaged, "damagedAudioBadge");
        verify(badge !== null);
        tryVerify(() => badge.visible, 10000, "the damaged track's row wears the patch");
        compare(badge.ToolTip.text, testCase.damagedSentence);
        compare(findChild(clean, "damagedAudioBadge").visible, false, "the clean one's does not");

        const onBadge = badge.mapToItem(testCase, badge.width / 2, badge.height / 2);
        mouseMove(testCase, onBadge.x, onBadge.y);
        tryVerify(() => badge.ToolTip.visible, 2000);
        // Faded in, so the picture shows it as it is read.
        tryVerify(() => badge.ToolTip.toolTip.opened, 2000);
        waitForRendering(damaged);
        saveScreenshot(Window.contentItem, "damaged-badge-metadata-row");
    }

    // Browse on a copy of the fixture stick: no ledger, no patch; a save
    // writes one with a track damaged, and the list open asks again.
    function test_browseMarksTheDamagedTrack() {
        realAppSettings.experimentalFeaturesEnabled = false;
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture stick copies");
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1000, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings});
        verify(page !== null);
        page.playlistSidebarOpen = false;
        tryVerify(() => !findChild(page, "scanController").busy, 30000, "the stick is read");
        const list = findChild(page, "trackListView");
        tryVerify(() => list.count > 2, 10000);
        waitForRendering(page);
        let row = list.itemAtIndex(1);
        verify(row !== null && row.filePath.length > stick.length, "the row has its file: " + row.filePath);
        compare(findChild(row, "damagedAudioBadge").visible, false, "no ledger: no patch");

        const relative = row.filePath.substring(stick.length);
        verify(stickFixture.writeAnalysisLedger(stick, [
            {path: relative, damagedAudio: "d102000"},
            {path: list.itemAtIndex(0).filePath.substring(stick.length), damagedAudio: "-"},
        ]));
        // What Main.qml does when a save finishes.
        DamagedAudioMarks.refresh();
        tryVerify(() => findChild(list.itemAtIndex(1), "damagedAudioBadge").visible, 10000,
                  "the damaged track wears the patch, in the list open");
        row = list.itemAtIndex(1);
        const badge = findChild(row, "damagedAudioBadge");
        compare(badge.ToolTip.text, testCase.damagedSentence);
        compare(findChild(list.itemAtIndex(0), "damagedAudioBadge").visible, false, "the clean track does not");
        compare(findChild(list.itemAtIndex(2), "damagedAudioBadge").visible, false, "nor one the ledger has no entry for");
        waitForRendering(page);
        saveScreenshot(page, "damaged-badge-browse");

        // The key over a damaged track's cover still shows and plays.
        const cover = findChild(row, "rowCell_artwork");
        const key = cover.playKey;
        mouseMove(cover, cover.width / 2, cover.height / 2);
        tryVerify(() => key.visible, 1000, "the key shows");
        verify(badge.visible);
        const onBadge = badge.mapToItem(testCase, badge.width / 2, badge.height / 2);
        mouseMove(testCase, onBadge.x, onBadge.y);
        tryVerify(() => badge.ToolTip.visible, 2000, "the patch's tooltip");
        verify(key.visible, "the key stays");
        verify(!cover.ToolTip.visible, "Browse's own cover tooltip gives way");
        tryVerify(() => badge.ToolTip.toolTip.opened, 2000);
        waitForRendering(page);
        saveScreenshot(Window.contentItem, "damaged-badge-browse-tooltip");
        // Off the patch, its tooltip goes, and the cover plays.
        mouseMove(cover, cover.width / 2, cover.height / 2);
        tryVerify(() => !badge.ToolTip.toolTip.visible, 2000);
        mouseClick(cover, cover.width / 2, cover.height / 2);
        tryVerify(() => realPlayback.hasTrack, 10000, "the key plays the track");
        realPlayback.stop();
    }

    // The patch on a light cover and on a dark one, in the app's dark
    // colours and in a light theme: Browse on a copy of the fixture stick,
    // the damaged track given the cover its catalog names (the anonymized
    // fixture has none), made in the test.
    function test_thePatchReadsOnLightAndDarkCovers_data() {
        return [
            {tag: "light cover", cover: "#f4efe4", light: false, shot: "damaged-badge-light-cover"},
            {tag: "dark cover", cover: "#141414", light: false, shot: "damaged-badge-dark-cover"},
            {tag: "light theme", cover: "#f4efe4", light: true, shot: "damaged-badge-light-theme"},
            {tag: "light theme, dark cover", cover: "#141414", light: true, shot: "damaged-badge-light-theme-dark-cover"},
        ];
    }
    function browseOn(stick) {
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1000, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings});
        page.playlistSidebarOpen = false;
        tryVerify(() => !findChild(page, "scanController").busy, 30000, "the stick is read");
        const list = findChild(page, "trackListView");
        tryVerify(() => list.count > 2, 10000);
        return {page: page, list: list};
    }
    function test_thePatchReadsOnLightAndDarkCovers(data) {
        if (data.light) {
            Theme.useSystemTheme = true;
            Theme.materialBackground = "#fafafa";
            Theme.materialForeground = "#1c1b1f";
            Theme.materialDivider = "#1f000000";
        }
        try {
            realAppSettings.experimentalFeaturesEnabled = false;
            const stick = stickFixture.stickCopy(testCase.fixtureRoot);
            verify(stick.length > 0, "the fixture stick copies");
            // Once to learn the track and the cover it names, then again
            // with the cover there.
            const first = browseOn(stick);
            const named = first.list.itemAtIndex(1);
            const filePath = named.filePath;
            // "file:///C:/..." on Windows: the drive letter's slash goes too (#209).
            const coverFile = decodeURIComponent(String(named.artworkPath).replace(/^file:\/\//, "")
                                                 .replace(/^\/([A-Za-z]:)/, "$1"));
            verify(coverFile.length > 0, "the track names a cover");
            first.page.destroy();
            verify(stickFixture.writeColourImage(coverFile, data.cover));
            verify(stickFixture.writeAnalysisLedger(stick, [
                {path: filePath.substring(stick.length), damagedAudio: "d102000"}]));
            DamagedAudioMarks.refresh();
            const shown = browseOn(stick);
            const row = shown.list.itemAtIndex(1);
            compare(row.filePath, filePath);
            const badge = findChild(row, "damagedAudioBadge");
            tryVerify(() => badge.visible, 10000, "the damaged track wears the patch");
            const art = findChild(row, "rowArtwork");
            tryVerify(() => art.drawn && art.reveal === 1, 10000, "its cover is drawn");
            mouseMove(testCase, testCase.width - 1, testCase.height - 1);
            tryVerify(() => !findChild(row, "rowPlayButton").visible, 2000, "at rest, no key over the cover");
            waitForRendering(shown.page);
            saveScreenshot(Window.contentItem, data.shot + "-rest");
            const onBadge = badge.mapToItem(testCase, badge.width / 2, badge.height / 2);
            mouseMove(testCase, onBadge.x, onBadge.y);
            tryVerify(() => badge.ToolTip.visible && badge.ToolTip.toolTip.opened, 3000);
            compare(badge.ToolTip.text, testCase.damagedSentence);
            waitForRendering(shown.page);
            saveScreenshot(Window.contentItem, data.shot);
        } finally {
            Theme.useSystemTheme = false;
            Theme.materialBackground = "#121212";
            Theme.materialForeground = "#e0e0e0";
            Theme.materialDivider = "#33ffffff";
        }
    }

    // The patch at rest on light and dark covers, 40 px and 32 px, in the
    // app's dark colours and in a light theme.
    function test_screenshot_thePatchOnCovers_data() {
        return [{tag: "dark theme", light: false, shot: "patch-sheet-dark"},
                {tag: "light theme", light: true, shot: "patch-sheet-light"}];
    }
    function test_screenshot_thePatchOnCovers(data) {
        if (data.light) {
            Theme.useSystemTheme = true;
            Theme.materialBackground = "#fafafa";
            Theme.materialForeground = "#1c1b1f";
            Theme.materialDivider = "#1f000000";
        }
        try {
            mouseMove(testCase, testCase.width - 1, testCase.height - 1);
            const sheet = createTemporaryObject(sheetComponent, testCase, {
                x: 10, y: 10, lightArt: browseFixture.colouredArtworkUrl("#f4efe4"),
                darkArt: browseFixture.colouredArtworkUrl("#141414")});
            verify(sheet !== null);
            const arts = [];
            for (let i = 0; i < 4; ++i) {
                tryVerify(() => sheet.children[0].children[i] !== undefined, 2000);
                const cover = sheet.children[0].children[i];
                compare(findChild(cover, "damagedAudioBadge").visible, true, "the patch on cover " + i);
                arts.push(findChild(cover, "rowArtwork"));
            }
            tryVerify(() => arts.every(a => a.drawn && a.reveal === 1), 10000, "the covers are drawn");
            waitForRendering(sheet);
            saveScreenshot(sheet, data.shot);
        } finally {
            Theme.useSystemTheme = false;
            Theme.materialBackground = "#121212";
            Theme.materialForeground = "#e0e0e0";
            Theme.materialDivider = "#33ffffff";
        }
    }

    // The drawing large, for a look at the SVG as Qt draws it.
    Component {
        id: bigBadgeComponent
        Rectangle {
            width: 328
            height: 232
            color: "#888888"
            DamagedAudioBadge { objectName: "bigBadge"; side: 168; remark: "x" }
        }
    }
    function test_screenshot_theDrawingLarge() {
        const sheet = createTemporaryObject(bigBadgeComponent, testCase, {x: 10, y: 10});
        const badge = findChild(sheet, "bigBadge");
        compare(badge.width, 328);
        tryVerify(() => badge.children[0].status === Image.Ready, 5000);
        waitForRendering(sheet);
        saveScreenshot(sheet, "patch-large-qt");
    }
}
