// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Browse Library after a Save with hot cue pads in it (#102), with the real
// controllers on a copy of a stick whose beats-*.mp3 play: the list stays
// where it stands, its rows, the details and the player show what was saved,
// and nothing but the saved rows is read again. Where that cannot be done
// the whole library is, as after any other save.
TestCase {
    id: testCase
    name: "BrowseKeepsPlaceAfterPadSave"
    width: 1200
    height: 420
    visible: true
    when: windowShown

    PlaybackController {
        id: realPlayback
        writePlaces: EditSessionRegistry.writePlaces
    }
    CuePadController {
        id: realPads
        player: realPlayback
    }
    AppSettingsController { id: realAppSettings }

    Component {
        id: stackComponent
        StackView {
            width: 1200
            height: 420
            initialItem: Item {}
        }
    }
    Component {
        id: browseComponent
        // The controllers here, as Main.qml has them.
        ScanPage {
            stickLabel: "TESTSTICK"
            playbackController: realPlayback
            appSettingsController: realAppSettings
            cuePadController: realPads
        }
    }
    Component {
        id: scanComponent
        ScanController {}
    }
    Component {
        id: spyComponent
        SignalSpy {}
    }

    readonly property string fixtureStick: {
        const url = Qt.resolvedUrl("../fixtures/cue-offsets/stick").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }
    readonly property string planted: "Keep my place"
    // Where the pads are set: a place with no cue near it.
    readonly property int pressedMs: 9030

    function init() {
        failOnWarning(/TypeError/);
        failOnWarning(/ReferenceError/);
        realAppSettings.lastPlaylistName = "";
    }
    function cleanup() {
        stickFixture.holdRowReads(false);
        realPlayback.stop();
        realPlayback.setQueue(null, "", "");
        EditSessionRegistry.discardAll();
        realAppSettings.lastPlaylistName = "";
    }

    function spyOn(target, signalName) {
        const spy = createTemporaryObject(spyComponent, testCase, {target: target, signalName: signalName});
        verify(spy.valid, signalName);
        return spy;
    }

    // A library read whole by a controller of its own, to the last stage.
    function readWhole(format, path) {
        const scan = createTemporaryObject(scanComponent, testCase);
        const over = spyOn(scan, "detailsPublished");
        scan.scan(format, path);
        tryCompare(over, "count", 1, 120000);
        compare(scan.errorMessage, "");
        return scan;
    }

    // The stick, with an Engine playlist long enough to scroll that has
    // three tracks that play in the middle of it.
    function copyStick() {
        const stick = stickFixture.wholeStickCopy(testCase.fixtureStick);
        verify(stick.length > 0, "the fixture must copy");
        const scan = readWhole("engine", stick + "/Engine Library");
        const others = [];
        const plays = {};
        const rows = scan.tracks.trackCount();
        for (let i = 0; i < rows; ++i) {
            const file = scan.tracks.trackAt(i).filePath;
            const name = file.substring(file.lastIndexOf("/") + 1);
            if (name.startsWith("beats-")) {
                plays[name] = file;
            } else if (file.length > 0) {
                others.push(file);
            }
        }
        verify(others.length >= 40, others.length + " other tracks");
        const middle = ["beats-D-lame-44100.mp3", "beats-B-lavc-44100.mp3", "beats-D-lame-48000.mp3"].map(name => plays[name]);
        verify(middle.every(file => file !== undefined), "the tracks that play");
        verify(stickFixture.plantEnginePlaylistOf(stick, [testCase.planted],
            others.slice(0, 25).concat(middle, others.slice(25, 40)), []), "the playlist is made");
        stickFixture.forgetCatalogs(stick);
        return stick;
    }

    // Browse Library on `stick`, the track that is to get a pad in the
    // middle of the list, open in the details and loaded in the player: in
    // the playlist for Engine, in a sorted search otherwise.
    function browse(stick, format, remember) {
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const stack = createTemporaryObject(stackComponent, testCase);
        // `format` last: it starts the scan, which reads the paths.
        const page = stack.push(browseComponent, {rekordboxPath: pioneer, enginePath: engine, format: format});
        const scan = findChild(page, "scanController");
        const lengths = spyOn(scan, "detailsPublished");
        tryCompare(stack, "busy", false);
        tryVerify(() => !scan.busy && !scan.cuesPending && scan.tracks.trackCount() > 0, 120000, "the stick is read");
        // The lengths, which come last, are in: nothing of this scan is
        // still to land.
        tryCompare(lengths, "count", 1, 120000);
        const search = findChild(page, "searchField");
        if (format === "engine") {
            page.selectPlaylist(scan.playlistNames.indexOf(testCase.planted) + 1, testCase.planted, remember === true);
            tryVerify(() => scan.tracks.trackCount() === 43, 10000, "the playlist is listed");
        } else {
            page.openSearch();
            search.text = "beats-";
            page.sortByField("title");
            tryVerify(() => scan.tracks.trackCount() < scan.totalTrackCount, 10000, "the search is made");
        }
        let at = -1;
        for (let i = 0; i < scan.tracks.trackCount(); ++i) {
            at = /beats-D-lame-44100\.mp3$/.test(scan.tracks.trackAt(i).filePath) ? i : at;
        }
        verify(at >= 0, "the track is listed");
        const list = findChild(page, "trackListView");
        waitForRendering(page);
        list.positionViewAtIndex(at, ListView.Center);
        tryVerify(() => list.itemAtIndex(at) !== null, 5000, "its row is made");
        const track = scan.tracks.trackAt(at);
        page.offerQueue();
        realPlayback.load(page.format, page.currentPath(), track.sourceId, track.filePath, track.title, track.artist, "",
                          track.cues, "", false);
        verify(page.openDetails(track));
        return {stick: stick, pioneer: pioneer, engine: engine, page: page, scan: scan, list: list, search: search, at: at,
                track: track, panel: findChild(page, "trackDetailPanel"),
                session: EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer))};
    }

    // A free pad of the track taken, not saved yet. Its number.
    function pressPad(t) {
        realPads.showTrack(t.page.format, t.page.currentPath(), t.track.sourceId, t.track.filePath, t.track.title);
        tryVerify(() => realPads.state !== "reading" && realPads.canEdit, 60000, "the pads are read");
        compare(realPads.state, "ready", realPads.statusText);
        const pad = realPads.pads.findIndex(p => p.state === "free") + 1;
        verify(pad > 0, "a free pad");
        tryVerify(() => realPlayback.cuePositionAt(testCase.pressedMs) !== undefined, 30000, "the place is known");
        verify(realPads.setAt(pad, testCase.pressedMs), realPads.message);
        verify(t.session.dirty, "staged on the page's session");
        return pad;
    }

    function save(t) {
        const finished = spyOn(t.session, "saveFinished");
        t.session.save();
        tryCompare(finished, "count", 1, 120000);
        compare(finished.signalArguments[0][0].error, "", JSON.stringify(finished.signalArguments[0][0]));
        compare(t.session.pendingCount, 0, "all of it is saved");
    }

    function onPad(cues, pad) {
        return cues.filter(cue => cue.kind === "hot" && cue.hotCueNumber === pad && !cue.isLoop);
    }
    function sameCues(is, wanted) {
        return is.length === wanted.length && is.every((cue, i) => {
            const other = wanted[i];
            return cue.kind === other.kind && cue.hotCueNumber === other.hotCueNumber && cue.isLoop === other.isLoop
                && cue.color === other.color && cue.comment === other.comment
                && Math.abs(cue.positionMs - other.positionMs) < 0.001 && Math.abs(cue.loopEndMs - other.loopEndMs) < 0.001;
        });
    }
    // Every row listed has the cues a whole read of the stick finds now.
    function listsWhatIsOnTheStick(t) {
        stickFixture.forgetCatalogs(t.stick);
        const now = readWhole(t.page.format, t.page.currentPath());
        const rows = t.scan.tracks.trackCount();
        verify(rows > 0);
        for (let i = 0; i < rows; ++i) {
            const row = t.scan.tracks.trackAt(i);
            const other = now.trackBySourceId(row.sourceId);
            compare(row.filePath, other.filePath, "row " + i + " is a track of the library shown");
            verify(sameCues(row.cues, other.cues), row.title + " has " + JSON.stringify(row.cues) + ", on the stick "
                   + JSON.stringify(other.cues));
        }
    }

    function test_theListStaysWhereItStands_data() {
        return [{tag: "an Engine playlist", format: "engine"},
                {tag: "a search in the DeviceLibrary", format: "rekordbox"},
                {tag: "a search in OneLibrary", format: "onelibrary"}];
    }
    function test_theListStaysWhereItStands(data) {
        const t = browse(copyStick(), data.format);
        const pad = pressPad(t);
        tryCompare(t.list.itemAtIndex(t.at), "cuesUnsaved", true);
        const contentY = t.list.contentY;
        if (data.format === "engine") {
            verify(contentY > t.list.originY + 100, "the list is scrolled: " + contentY);
        }
        const before = [];
        let nextId = "";
        for (let i = 0; i < t.scan.tracks.trackCount(); ++i) {
            const row = t.scan.tracks.trackAt(i);
            before.push(row.sourceId);
            // Of the beats-* files only the MP3s are on the stick.
            if (i > t.at && nextId === "" && /beats-[^/]*\.mp3$/.test(row.filePath)) {
                nextId = row.sourceId;
            }
        }
        verify(nextId !== "" && realPlayback.hasNext, "there is a next track");
        let whole = 0;
        let queueLost = 0;
        const countWhole = () => { whole += t.scan.busy ? 1 : 0; };
        const countLost = () => { queueLost += realPlayback.hasNext ? 0 : 1; };
        t.scan.busyChanged.connect(countWhole);
        realPlayback.queueChanged.connect(countLost);
        const published = spyOn(t.scan, "tracksPublished");

        save(t);
        tryVerify(() => published.count > 0 && !t.scan.busy && !t.scan.cuesPending, 60000, "the list is up to date");
        wait(300);
        t.scan.busyChanged.disconnect(countWhole);
        realPlayback.queueChanged.disconnect(countLost);

        // The place.
        if (data.format === "engine") {
            compare(t.page.shownPlaylist, testCase.planted, "the playlist stays open");
            compare(t.page.selectedPlaylistIndex, t.scan.playlistNames.indexOf(testCase.planted) + 1, "picked in the sidebar");
        } else {
            compare(t.search.text, "beats-", "the search stays");
            compare(t.page.sortField, "title", "and the order");
        }
        const after = [];
        for (let i = 0; i < t.scan.tracks.trackCount(); ++i) {
            after.push(t.scan.tracks.trackAt(i).sourceId);
        }
        compare(after, before, "the same rows in the same order");
        fuzzyCompare(t.list.contentY, contentY, 0.5, "the list has not moved");
        compare(queueLost, 0, "the player had its queue all the time");
        compare(whole, 0, "the library is not read whole");

        // What was saved.
        const row = t.list.itemAtIndex(t.at);
        verify(row !== null, "the row is still in sight");
        compare(row.cuesUnsaved, false, "the dot is gone");
        compare(row.sourceId, t.track.sourceId);
        compare(onPad(row.cues, pad).length, 1, "the row has the new cue");
        const label = findChild(row, "cueCountLabel");
        compare(label.text, String(t.scan.tracks.trackAt(t.at).cueCount), "and its number of cues");
        verify(Number(label.text) > t.track.cueCount, label.text + " after " + t.track.cueCount);
        verify(t.page.trackPanelOpen, "the details stay open");
        compare(t.panel.trackSourceId, t.track.sourceId, "on the track");
        verify(sameCues(t.panel.trackCues, row.cues), "with its new cues");
        compare(t.panel.pendingPads.length, 0, "and nothing unsaved");
        listsWhatIsOnTheStick(t);

        // On to the next track of this list.
        realPlayback.next();
        tryCompare(realPlayback, "currentSourceId", nextId, 30000);
        compare(realPlayback.currentFormat, data.format);
        tryCompare(t.panel, "trackSourceId", nextId, 5000, "the details follow the player");
        realPlayback.stop();
    }

    // A search made after the pad was set hides the row: the details, which
    // are still open on it, get its cues all the same.
    function test_theDetailsOfATrackTheSearchHides() {
        const t = browse(copyStick(), "engine");
        const pad = pressPad(t);
        t.page.openSearch();
        t.search.text = "beats-B-lavc";
        tryVerify(() => t.scan.tracks.indexOfSourceId(t.track.sourceId) < 0, 5000, "the search hides it");
        const published = spyOn(t.scan, "tracksPublished");
        save(t);
        tryVerify(() => published.count > 0 && !t.scan.busy, 60000, "read again");
        compare(t.search.text, "beats-B-lavc");
        compare(onPad(t.panel.trackCues, pad).length, 1, "the details have the new cue");
    }

    // A rating saved with the pad: Browse reads the library for the rating,
    // once, and both show.
    function test_aRatingInTheSameSave() {
        const t = browse(copyStick(), "engine", true);
        const pad = pressPad(t);
        const stars = t.track.rating === 4 ? 2 : 4;
        let refused = "";
        tryVerify(() => {
            refused = t.page.trackEditController.rateTrack(t.pioneer, t.engine, t.track.filePath, t.track.title,
                                                          t.track.rating > 0 ? t.track.rating : -1, stars);
            return refused === "";
        }, 60000, "the rating is staged");
        tryCompare(t.session, "pendingCount", 2);
        let whole = 0;
        const countWhole = () => { whole += t.scan.busy ? 1 : 0; };
        t.scan.busyChanged.connect(countWhole);
        const listed = spyOn(t.scan, "detailsPublished");
        save(t);
        tryCompare(listed, "count", 1, 120000);
        tryVerify(() => !t.scan.busy && !t.scan.cuesPending, 60000);
        // Whatever was still to be read by itself has been.
        wait(1500);
        t.scan.busyChanged.disconnect(countWhole);
        compare(whole, 1, "the library is read once");
        compare(t.page.shownPlaylist, testCase.planted, "the playlist is open");
        const row = t.scan.tracks.trackAt(t.scan.tracks.indexOfSourceId(t.track.sourceId));
        compare(row.rating, stars, "the rating shows");
        compare(onPad(row.cues, pad).length, 1, "and the cue");
        listsWhatIsOnTheStick(t);
    }

    // The library is changed for another while the saved rows are read:
    // what was read for the old one is dropped. The hold also shows that
    // the read is not the window's thread's: that would stand still here.
    function test_aLateAnswerIsDropped() {
        const t = browse(copyStick(), "engine");
        pressPad(t);
        stickFixture.holdRowReads(true);
        save(t);
        tryVerify(() => stickFixture.rowReadsHeld() === 1, 60000, "the rows are being read");
        const listed = spyOn(t.scan, "detailsPublished");
        t.page.format = "rekordbox";
        tryCompare(listed, "count", 1, 120000);
        tryVerify(() => !t.scan.busy && !t.scan.cuesPending, 60000, "the other library is listed");
        const late = spyOn(t.scan, "tracksPublished");
        const failed = spyOn(t.scan, "rowsNotRead");
        stickFixture.holdRowReads(false);
        wait(1500);
        compare(late.count, 0, "the late answer changes nothing");
        compare(failed.count, 0, "and is not a failure");
        listsWhatIsOnTheStick(t);
    }

    // Cues that cannot be read are not made up: the library is read whole,
    // which says of the row what there is to say.
    function test_cuesThatDoNotReadAreReadWhole() {
        const t = browse(copyStick(), "rekordbox");
        pressPad(t);
        stickFixture.holdRowReads(true);
        save(t);
        tryVerify(() => stickFixture.rowReadsHeld() === 1, 60000, "the rows are being read");
        verify(stickFixture.damageAnalysisFile(t.pioneer, t.track.sourceId), "its cues do not read any more");
        const failed = spyOn(t.scan, "rowsNotRead");
        const listed = spyOn(t.scan, "detailsPublished");
        stickFixture.holdRowReads(false);
        tryCompare(failed, "count", 1, 60000);
        tryCompare(listed, "count", 1, 120000);
        tryVerify(() => !t.scan.busy && !t.scan.cuesPending, 60000, "read whole");
        listsWhatIsOnTheStick(t);
    }

    // Asked for while a scan reads, whose own answer may be older than the
    // save: read when it is over.
    function test_rowsWaitForAScan() {
        const stick = copyStick();
        const file = readWhole("rekordbox", stick + "/PIONEER").trackBySourceId("102").filePath;
        verify(file.length > 0, "a track");
        stickFixture.forgetCatalogs(stick);
        const scan = createTemporaryObject(scanComponent, testCase);
        const published = spyOn(scan, "tracksPublished");
        const over = spyOn(scan, "detailsPublished");
        const failed = spyOn(scan, "rowsNotRead");
        stickFixture.holdRowReads(true);
        scan.scan("rekordbox", stick + "/PIONEER");
        scan.readRowsAgain([file]);
        tryVerify(() => stickFixture.rowReadsHeld() === 1, 120000, "the rows are read");
        compare(over.count, 1, "after all of the scan");
        const before = published.count;
        stickFixture.holdRowReads(false);
        tryCompare(published, "count", before + 1, 60000);
        compare(published.signalArguments[before][0], true, "the rows change where they stand");
        compare(failed.count, 0);

        // A file the list does not have: said, so that it is read whole.
        scan.readRowsAgain([stick + "/Contents/nowhere.mp3"]);
        tryCompare(failed, "count", 1, 60000);
        // Cues read under the other MP3 timing do not go with these.
        const timing = realAppSettings.correctMp3CueTiming;
        realAppSettings.correctMp3CueTiming = !timing;
        scan.readRowsAgain([file]);
        realAppSettings.correctMp3CueTiming = timing;
        compare(failed.count, 2, "nor under another MP3 timing setting");
    }
}
