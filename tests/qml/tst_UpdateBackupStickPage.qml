// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "../qml-live/LiveHelpers.js" as Live

// Update Backup Stick (#348): which sticks it offers and what it shows of two
// that differ, read off real copies of the fixture. Nothing is written.
TestCase {
    id: testCase
    name: "UpdateBackupStickPage"
    width: 1000
    height: 800
    visible: true
    when: windowShown

    Component {
        id: pageComponent
        UpdateBackupStickPage {}
    }
    Component {
        id: spyComponent
        SignalSpy {}
    }
    Component {
        id: controllerComponent
        BackupUpdateController {}
    }
    // The window's MediaController as the page asks it.
    Component {
        id: mediaComponent
        QtObject {
            property var rows: []
            readonly property QtObject sticks: QtObject {
                signal modelReset()
                function rowCount() { return rows.length; }
                function get(i) { return rows[i]; }
            }
        }
    }
    // The player: what it is asked to play.
    Component {
        id: playerComponent
        QtObject {
            property var loaded: []
            property bool hasTrack: false
            property bool playing: false
            property string currentFormat: ""
            property string currentLibraryPath: ""
            property string currentSourceId: ""
            function load(format, libraryPath, sourceId, filePath, title, artist, artwork, cues) {
                loaded = loaded.concat([{format: format, libraryPath: libraryPath, sourceId: sourceId, filePath: filePath,
                                         title: title, cues: cues}]);
            }
        }
    }
    // A controller that only notes what it is asked.
    Component {
        id: fakeControllerComponent
        QtObject {
            property bool busy: false
            property string errorMessage: ""
            property bool compared: false
            property bool nothingToDo: false
            property bool hasNote: false
            property string noteTrouble: ""
            property int scanCurrent: 0
            property int scanTotal: 0
            property string scanLabel: ""
            property var rows: []
            property var asked: []
            property int cancels: 0
            function compare(a, b, c, d) { asked = asked.concat([[a, b, c, d]]); }
            function cancel() { ++cancels; }
            function toggleFold(row) {}
        }
    }

    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/anonymized_library").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }
    function cleanup() {
        controllerFixture.restoreStickIdentityProbe();
    }

    function stick(label, root, changes) {
        return Object.assign({
            label: label, libraryId: "id-" + label, mountPoint: root, devicePath: "", hasRekordbox: true,
            rekordboxPath: root + "/PIONEER", hasEngine: true, enginePath: root + "/Engine Library",
            isBrowsedBackup: false, readOnly: false, mounted: true, isFolder: false}, changes || {});
    }
    function makePage(rows, controller, player) {
        const media = createTemporaryObject(mediaComponent, testCase, {rows: rows});
        const main = rows[0];
        const properties = {width: 880, height: 660, stickLabel: main.label, rekordboxPath: main.rekordboxPath,
                            enginePath: main.enginePath, mediaController: media,
                            playbackController: player ?? null};
        if (controller) {
            properties.controller = controller;
        }
        const page = createTemporaryObject(pageComponent, testCase, properties);
        verify(page !== null);
        waitForRendering(page);
        return page;
    }
    function part(page, name) {
        const found = Live.findByObjectName(page, name);
        verify(found !== null, name + " is on the page");
        return found;
    }
    function picture(page, name) {
        if (screenshotDir && screenshotDir.length > 0) {
            waitForRendering(page);
            grabImage(page).save(screenshotDir + "/" + name + ".png");
        }
    }
    // The row's cover, read and faded in.
    function coverDrawn(page, row) {
        const cover = Live.findByObjectName(part(page, "differenceList").itemAtIndex(row), "rowCover");
        const art = Live.findByObjectName(cover, "rowArtwork");
        tryCompare(art, "drawn", true, 10000, "the cover " + cover.source);
        tryCompare(art, "reveal", 1);
    }
    // The model's lines as objects; roles as BackupUpdateListModel has them.
    function linesOf(controller) {
        const names = ["kind", "group", "count", "folded", "about", "title", "artist", "lines", "libraries", "declinedBefore",
                       "artwork", "play", "counts"];
        const lines = [];
        for (let row = 0; row < controller.rows.rowCount(); ++row) {
            const line = {};
            names.forEach((name, i) => {
                line[name] = controller.rows.data(controller.rows.index(row, 0), Qt.UserRole + 1 + i);
            });
            lines.push(line);
        }
        return lines;
    }
    function headersOf(controller) {
        return linesOf(controller).filter(line => line.kind === "header").map(line =>
            line.group + " " + (line.counts ? line.counts.tracks : line.count));
    }

    function test_theOneOtherStickIsComparedWithAtOnce() {
        const controller = createTemporaryObject(fakeControllerComponent, testCase);
        const page = makePage([stick("MAIN", "/nonexistent/MAIN"), stick("SPARE", "/nonexistent/SPARE")], controller);
        compare(JSON.stringify(controller.asked),
                JSON.stringify([["/nonexistent/MAIN/PIONEER", "/nonexistent/MAIN/Engine Library",
                                 "/nonexistent/SPARE/PIONEER", "/nonexistent/SPARE/Engine Library"]]));
        compare(part(page, "stickChoice").displayText, "SPARE");
        mouseClick(part(page, "compareAgainButton"));
        compare(controller.asked.length, 2);
        controller.busy = true;
        compare(part(page, "stickChoice").enabled, false);
        compare(part(page, "compareAgainButton").enabled, false);
        compare(part(page, "compareBusyOverlay").busy, true);
        part(page, "compareBusyOverlay").cancelRequested();
        compare(controller.cancels, 1);
    }

    function test_ofSeveralNoneIsChosen() {
        const controller = createTemporaryObject(fakeControllerComponent, testCase);
        const page = makePage([stick("MAIN", "/nonexistent/MAIN"), stick("SPARE", "/nonexistent/a/SPARE"),
                               stick("SPARE", "/nonexistent/b/SPARE"),
                               stick("OLD", "/nonexistent/OLD", {isBrowsedBackup: true}),
                               stick("OUT", "/nonexistent/OUT", {mounted: false}),
                               stick("EMPTY", "/nonexistent/EMPTY", {hasRekordbox: false, hasEngine: false})], controller);
        compare(controller.asked.length, 0);
        compare(JSON.stringify(page.others.map(other => other.name)),
                JSON.stringify(["SPARE (/nonexistent/a/SPARE)", "SPARE (/nonexistent/b/SPARE)"]));
        compare(part(page, "stickChoice").displayText, "Choose a stick");
        compare(part(page, "compareAgainButton").visible, false);
        part(page, "stickChoice").activated(1);
        compare(controller.asked.length, 1);
        compare(controller.asked[0][2], "/nonexistent/b/SPARE/PIONEER");
    }

    function test_withoutAnotherStickItSaysSo() {
        const controller = createTemporaryObject(fakeControllerComponent, testCase);
        const page = makePage([stick("MAIN", "/nonexistent/MAIN")], controller);
        compare(part(page, "noOtherStick").visible, true);
        compare(part(page, "stickChoice").visible, false);
        // It is plugged in while the page is open.
        page.mediaController.rows = [stick("MAIN", "/nonexistent/MAIN"), stick("SPARE", "/nonexistent/SPARE")];
        page.mediaController.sticks.modelReset();
        compare(part(page, "noOtherStick").visible, false);
        compare(part(page, "stickChoice").visible, true);
        compare(controller.asked.length, 0, "one plugged in later is chosen by hand");
    }

    function test_theWordsAboveTheList() {
        const controller = createTemporaryObject(fakeControllerComponent, testCase);
        const page = makePage([stick("MAIN", "/nonexistent/MAIN"), stick("SPARE", "/nonexistent/SPARE")], controller);
        for (const name of ["nothingToDo", "alikeText", "noNoteText", "noteBanner", "compareError"]) {
            compare(part(page, name).visible, false, name + " says nothing before a comparison");
        }
        controller.nothingToDo = true;
        controller.compared = true;
        compare(part(page, "nothingToDo").visible, true);
        compare(part(page, "nothingToDo").text, "No difference found");
        const never = "Not compared: the order of the playlists, track colours, covers, years and play counts.";
        verify(part(page, "nothingToDo").detail.endsWith(". " + never), part(page, "nothingToDo").detail);
        compare(part(page, "alikeText").text, "No difference in what could be compared. " + never);
        compare(page.headerText("cues", 3, undefined), "Cue points (3)");
        const counts = (tracks, playlists, libraries, more) =>
            page.headerText("notCompared", 9, {tracks: tracks, playlists: playlists, libraries: libraries, more: more});
        compare(counts(23, 0, 0, false), "Not compared (23 tracks)");
        compare(counts(1, 1, 1, false), "Not compared (1 track, 1 playlist, 1 library)");
        compare(counts(2, 3, 2, true), "Not compared (2 tracks, 3 playlists, 2 libraries and more)");
        compare(counts(0, 0, 0, true), "Not compared");
        verify(part(page, "introText").text.indexOf("no track, playlist or library on either stick is changed") > 0);
        compare(page.groupTitle("backupsOwn"), "Left as they are on SPARE");
        compare(page.groupText("backupsOwn"), "On SPARE and not on MAIN. An update would leave them as they are.");
        compare(part(page, "alikeText").visible, false);
        controller.nothingToDo = false;
        compare(part(page, "nothingToDo").visible, false);
        compare(part(page, "noNoteText").visible, true);
        controller.noteTrouble = "The note is damaged.";
        compare(part(page, "noNoteText").visible, false);
        compare(part(page, "noteBanner").visible, true);
        compare(page.groupText("cues"), "On MAIN and missing on SPARE. An update would add it.", "nobody knows who changed it");
        controller.hasNote = true;
        compare(page.groupText("cues"), "Changed or added on MAIN. An update would bring SPARE in line.");
        verify(page.groupText("backupsOwn").startsWith("Changed, added or taken out on SPARE"));
        controller.errorMessage = "Gone.";
        compare(part(page, "compareError").visible, true);
    }

    function test_whatCannotBeCompared() {
        const controller = createTemporaryObject(controllerComponent, testCase);
        controller.compare("", "", "/nonexistent/SPARE/PIONEER", "");
        compare(controller.errorMessage, "A stick without a library cannot be compared.");
        controller.compare("/nonexistent/MAIN/PIONEER", "", "", "/nonexistent/MAIN/Engine Library");
        compare(controller.errorMessage, "This is one stick. Choose another one to compare it with.");
        compare(controller.busy, false);
        compare(controller.compared, false);
        // Neither is there: an error, not two sticks alike.
        controller.compare("/nonexistent/MAIN/PIONEER", "", "/nonexistent/SPARE/PIONEER", "");
        tryCompare(controller, "busy", false, 30000);
        compare(controller.compared, false);
        compare(controller.errorMessage, "No library was found at /nonexistent/MAIN.");
    }

    // On Windows a track's file and the fixture's stick have backslashes.
    function slashed(path) {
        return path.replace(/\\/g, "/");
    }

    // Two alike, then changed on both sides, without a note and with one.
    function test_twoSticks() {
        const main = stickFixture.stickCopyWithSongs(testCase.fixtureRoot);
        const backup = stickFixture.stickCopyWithSongs(testCase.fixtureRoot);
        verify(main.length > 0 && backup.length > 0, "two sticks with songs");
        // Covers: small drawn pictures, in Engine's own table.
        const pictures = ["89504e470d0a1a0a0000000d49484452000000080000000808020000004b6d29dc0000002c4944415478da6338e1668315316015b591c3260114c52201114597808ba248208b2224d044a11298a2400400da2d3ed1f823edac0000000049454e44ae426082",
                                      "89504e470d0a1a0a0000000d49484452000000080000000808020000004b6d29dc0000002c4944415478da63b0a938811531601515d10860c02a8a4502228a2e0117459140164548a0894225304581080011d944c1622172640000000049454e44ae426082",
                                      "89504e470d0a1a0a0000000d49484452000000080000000808020000004b6d29dc0000002c4944415478da6378b6ca082b62c02a5a6124c78055148b0444145d022e8a22812c8a904013854a608a021100e62b55298d1822130000000049454e44ae426082",
                                      "89504e470d0a1a0a0000000d49484452000000080000000808020000004b6d29dc0000002c4944415478da63705b90871531601515b1b161c02a8a4502228a2e0117459140164548a0894225304581080037ac3f216101df120000000049454e44ae426082",
                                      "89504e470d0a1a0a0000000d49484452000000080000000808020000004b6d29dc0000002c4944415478da639816b50f2b62c02aaa2117c58055148b0444145d022e8a22812c8a904013854a608a02110044ed4df9f4a30cdc0000000049454e44ae426082"];
        for (const root of [main, backup]) {
            verify(stickFixture.changeEngineLibrary(root, pictures.map((picture, i) =>
                "INSERT OR REPLACE INTO AlbumArt (id, hash, albumArt) VALUES (" + (90000 + i) + ", 'drawn" + i + "', X'" + picture
                + "');").join("") + "UPDATE Track SET albumArtId = 90000 + id % 5;"), "covers for " + root);
        }
        const player = createTemporaryObject(playerComponent, testCase);
        const page = makePage([stick("MAIN", main), stick("SPARE", backup)], null, player);
        const controller = page.controller;
        compare(controller.busy, true, "it starts by itself");
        // No save of either while they are read.
        verify(stickFixture.readRefusalOf(main).indexOf("to compare it with another stick") > 0,
               stickFixture.readRefusalOf(main));
        verify(stickFixture.readRefusalOf(backup).length > 0);
        controller.cancel();
        tryCompare(controller, "busy", false, 60000);
        compare(controller.compared, false);
        compare(controller.errorMessage, "");
        tryVerify(() => stickFixture.readRefusalOf(main) === "", 60000, "a cancelled one lets go");

        mouseClick(part(page, "compareAgainButton"));
        tryCompare(controller, "compared", true, 120000);
        compare(controller.nothingToDo, true, JSON.stringify(linesOf(controller)).substring(0, 1000));
        // The fixture's streaming tracks are no files, and are named.
        verify(headersOf(controller).every(header => header.startsWith("notCompared ")), headersOf(controller).join(", "));
        compare(part(page, "alikeText").visible, true);
        compare(part(page, "nothingToDo").visible, false, "not up to date with songs that were not compared");
        compare(part(page, "noNoteText").visible, false);
        compare(stickFixture.readRefusalOf(main), "");
        compare(controller.scanCurrent, controller.scanTotal, "the bar ends full");
        // Folded, and by the number of tracks.
        const only = linesOf(controller);
        compare(only.length, 1, "what is not compared starts folded");
        compare(only[0].folded, true);
        const shownHeader = Live.findByObjectName(part(page, "differenceList").itemAtIndex(0), "groupTitle");
        compare(shownHeader.text, "Not compared (" + page.countsText(only[0].counts) + ")");
        picture(page, "update-backup-stick-alike");
        mouseClick(part(page, "groupHeader_notCompared"));
        waitForRendering(page);
        const notes = linesOf(controller).slice(1);
        const manyNames = notes.findIndex(note => note.folded !== undefined);
        verify(manyNames >= 0, "one with many names");
        verify(notes.every((note, i) => (note.folded === true) === (note.count > 3)));
        compare(notes[manyNames].folded, true);
        compare(notes[manyNames].lines.length, 0, "its names wait to be opened");
        compare(notes[manyNames].counts.tracks + notes[manyNames].counts.playlists, notes[manyNames].count);
        verify(only[0].counts.tracks >= notes[manyNames].counts.tracks);
        const longRow = part(page, "differenceList").itemAtIndex(manyNames + 1);
        compare(Live.findByObjectName(longRow, "noteCount").text, page.countsText(notes[manyNames].counts));
        picture(page, "update-backup-stick-alike-open");
        mouseClick(Live.findByObjectName(longRow, "noteFold"));
        compare(linesOf(controller)[manyNames + 1].folded, false);
        compare(linesOf(controller)[manyNames + 1].lines.length, notes[manyNames].count);
        tryVerify(() => Live.findByObjectName(longRow, "rowLines").text.split("\n").length === notes[manyNames].count);
        mouseClick(Live.findByObjectName(longRow, "noteFold"));
        compare(linesOf(controller)[manyNames + 1].lines.length, 0);
        const fewNames = notes.findIndex(note => note.folded === undefined);
        if (fewNames >= 0) {
            const before = JSON.stringify(linesOf(controller));
            controller.toggleFold(fewNames + 1);
            compare(JSON.stringify(linesOf(controller)), before, "a short one has no fold");
        }

        // Two tracks the backup never had, then the update that noted it.
        // Under names no other library has.
        const loose = "(SELECT id FROM Track WHERE id NOT IN (SELECT trackId FROM PlaylistEntity) ORDER BY id LIMIT 1 OFFSET %1)";
        const listed = "(SELECT trackId FROM PlaylistEntity WHERE trackId IN (SELECT trackId FROM PerformanceData "
            + "WHERE length(beatData) > 60) GROUP BY trackId ORDER BY trackId LIMIT 1 OFFSET %1)";
        verify(stickFixture.changeEngineLibrary(backup, "DELETE FROM Track WHERE id IN (" + loose.arg(0) + ", " + loose.arg(1) + ");"
            + "DELETE FROM PlaylistEntity WHERE id = (SELECT min(id) FROM PlaylistEntity WHERE listId = 252);"));
        for (const i of [0, 1]) {
            const file = "Contents/brand-new-" + i + ".mp3";
            verify(stickFixture.changeEngineLibrary(main, "UPDATE Track SET path = '" + file + "', filename = 'brand-new-" + i
                + ".mp3', title = 'Brand New " + i + "' WHERE id = " + loose.arg(i) + ";"));
            verify(stickFixture.touchNew(main + "/Engine Library/" + file), "a file for it");
        }
        controllerFixture.setStickStrongIdAt(main, "AAAA-1111");
        controllerFixture.setStickStrongIdAt(backup, "BBBB-2222");
        compare(stickFixture.noteAnUpdate(main, "AAAA-1111", backup, "BBBB-2222"), "");
        verify(stickFixture.changeEngineLibrary(main,
            "UPDATE Track SET rating = 80 WHERE id = " + listed.arg(0) + ";"
            + "UPDATE Track SET title = 'Put Right' WHERE id = " + listed.arg(3) + ";"
            + "UPDATE Track SET genre = 'Techno' WHERE id = " + listed.arg(1) + ";"
            + "UPDATE PerformanceData SET beatData = NULL WHERE trackId = " + listed.arg(2) + ";"
            + "UPDATE PerformanceData SET quickCues = (SELECT quickCues FROM PerformanceData ORDER BY length(quickCues) DESC LIMIT 1) "
            + "WHERE trackId = " + listed.arg(6) + ";"
            + "DELETE FROM PlaylistEntity WHERE id = (SELECT min(id) FROM PlaylistEntity WHERE listId = 251);"
            + "DELETE FROM Track WHERE id = " + loose.arg(3) + ";"));
        verify(stickFixture.changeEngineLibrary(backup,
            "UPDATE Track SET comment = 'from the backup' WHERE id = " + listed.arg(5) + ";"));

        mouseClick(part(page, "compareAgainButton"));
        compare(controller.compared, false, "what was shown is gone while it reads again");
        tryCompare(controller, "compared", true, 120000);
        compare(controller.hasNote, true);
        compare(part(page, "noNoteText").visible, false);
        compare(part(page, "noteBanner").visible, false);
        // Short: Qt's own buffer for a failure's text is.
        const told = linesOf(controller).filter(line => line.kind === "row").map(line => line.group + ": " + line.title).join("; ");
        compare(headersOf(controller).join(", "),
                "newTracks 2, playlists 1, cues 1, details 2, removed 3, toldOnly 1, backupsOwn 1, notCompared 311", told);
        const own = linesOf(controller).filter(line => line.group === "backupsOwn" && line.kind === "row")[0];
        compare(own.about, "details");
        verify(own.lines.join(" ").indexOf("from the backup") >= 0, JSON.stringify(own));
        compare(own.libraries.join(), "engine");
        const named = linesOf(controller).filter(line => line.group === "toldOnly" && line.kind === "row");
        compare(named.length, 1);
        verify(named[0].lines[0].startsWith("Title: \"Put Right\" on the main stick, "), JSON.stringify(named));

        // A track's cover plays it, from the stick that has it.
        const fresh = Live.findByObjectName(part(page, "differenceList").itemAtIndex(1), "rowCover");
        compare(fresh.visible, true);
        coverDrawn(page, 1);
        const thumbnails = linesOf(controller).filter(line => line.about === "playlist").map(line => line.artwork);
        verify(thumbnails[0].startsWith("image://playlist-thumb/"), "a playlist's thumbnail: " + thumbnails[0]);
        fresh.playRequested();
        compare(player.loaded.length, 1);
        compare(player.loaded[0].format, "engine");
        compare(player.loaded[0].libraryPath, main + "/Engine Library");
        verify(slashed(player.loaded[0].filePath).startsWith(slashed(main) + "/"), player.loaded[0].filePath);
        verify(player.loaded[0].title.startsWith("Brand New"), player.loaded[0].title);
        const gone = linesOf(controller).filter(line => line.group === "removed" && line.about === "track")[0];
        compare(gone.play.onMain, false);
        verify(slashed(gone.play.filePath).startsWith(slashed(backup) + "/"), gone.play.filePath);
        compare(page.libraryPathOf(gone.play), backup + "/Engine Library");
        coverDrawn(page, 2);
        coverDrawn(page, 6);
        picture(page, "update-backup-stick-with-note");

        // Folding a group takes its rows away, and brings them back.
        const count = controller.rows.rowCount();
        const list = part(page, "differenceList");
        list.positionViewAtBeginning();
        waitForRendering(page);
        const header = part(page, "groupHeader_newTracks");
        compare(header.text, "New tracks");
        mouseClick(header);
        compare(controller.rows.rowCount(), count - 2);
        compare(linesOf(controller)[0].folded, true);
        waitForRendering(page);
        mouseClick(part(page, "groupHeader_newTracks"));
        compare(controller.rows.rowCount(), count);
        controller.toggleFold(1);
        compare(controller.rows.rowCount(), count, "a row is no header");

        // Another stick in its place before all was read.
        mouseClick(part(page, "compareAgainButton"));
        compare(controller.busy, true);
        controllerFixture.setStickStrongIdAt(backup, "CCCC-3333");
        tryCompare(controller, "busy", false, 120000);
        compare(controller.compared, false);
        compare(slashed(controller.errorMessage), "The stick at " + slashed(backup) + " was removed while it was being read. Compare again.");

        // The same two without a note to go by: it asks.
        mouseClick(part(page, "compareAgainButton"));
        tryCompare(controller, "compared", true, 120000);
        compare(controller.hasNote, false, "the note is of another stick");
        compare(part(page, "noNoteText").visible, true);
        verify(headersOf(controller)[0].startsWith("ask "), headersOf(controller).join(", "));
        for (const row of [1, 3, 4]) {
            coverDrawn(page, row);
        }
        picture(page, "update-backup-stick-no-note");
    }
}
