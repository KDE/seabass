// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "NarrowWindow.js" as NarrowWindow
import "PixelScale.js" as PixelScale
import "WheelStep.js" as WheelStep

// Sync's Beat Grids & Waveforms page with the real controller, on scratch
// copies of two fixtures:
//
// - TESTSHARK after the Prime Go+ (tests/fixtures/testshark_t73,
//   m-after-R1b.db, put together as tests/assemble_t73_stick.cmake does):
//   11 tracks in both libraries, 5 analysed by a player (B04, B11, N1, N2,
//   N3), 6 not; rekordbox has a grid and a colour waveform for every one,
//   and the audio heads give each file's rate, so the 6 can be completed.
//   Playlists "T73 Renamed" (B01 to B04, B12), "T73 Order" (B07, B11, B12,
//   B08) and "T73 Folder/T73 New" (N1 to N3): B12 is in two. The numbers
//   are the command line's cli_copy_analysis_* tests' on the same stick.
// - the anonymized library: 1161 tracks in both, 188 analysed, no
//   three-band or colour waveform in its export.
//
// Ids below are rekordbox's (the page ticks rekordbox tracks).
TestCase {
    id: testCase
    name: "BeatGridsWaveformsPage"
    width: 1100
    height: 820
    visible: true
    when: windowShown

    // The window's one message card (#546): a page says what it did to the
    // nearest sayDone above it, here as Main.qml's window does.
    ToastHost {
        id: toastHost
        objectName: "toastHost"
        anchors.fill: parent
        z: 2000
    }
    function sayDone(text, options) {
        toastHost.say(text, options);
    }

    // rekordbox ids on the TESTSHARK stick.
    readonly property string b01: "9"     // not analysed
    readonly property string b02: "10"    // not analysed
    readonly property string b04: "12"    // analysed
    readonly property string b07: "1"     // not analysed
    readonly property string b12: "6"     // not analysed, in two playlists
    readonly property string n1: "13"     // analysed

    // The player a row's waveform loads its track into, as Main.qml hands
    // the page one; a test that opens the zoomed popup passes it.
    // Bound as Main.qml binds the app's one player: nothing is read
    // from a library while it is being written (see tst_CleanupPage).
    PlaybackController {
        id: realPlayback
        writePlaces: EditSessionRegistry.writePlaces
    }

    function fixture(name) {
        const url = Qt.resolvedUrl("../fixtures/" + name).toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }
    function t73() {
        const stick = stickFixture.t73StickCopy(fixture("testshark_t73"), "m-after-R1b.db");
        verify(stick.length > 0, "the TESTSHARK stick must assemble");
        return stick;
    }

    Component { id: addCueComponent; AddCueController {} }
    Component {
        id: stackComponent
        StackView {
            width: 1080
            height: 800
            initialItem: Item {}
        }
    }
    Component {
        id: pageComponent
        BeatGridsWaveformsPage {
            width: 1080
            height: 800
            stickLabel: "TESTSHARK"
        }
    }

    function init() {
        toastHost.clear();
        failOnWarning(/TypeError/);
        failOnWarning(/ReferenceError/);
        failOnWarning(/Cannot read property/);
        failOnWarning(/Unable to assign/);
    }

    // The page's playlist combo last opened (openPicker()), so clickOn()
    // can shut it before a click elsewhere.
    property var openedPicker: null

    function cleanup() {
        testCase.openedPicker = null;
        EditSessionRegistry.discardAll();
        SystemFontMetrics.generalPointSizeOverride = 0;
    }

    // A page on a stick copy, with no session left over from an earlier
    // test (one filesystem, one library id for every copy).
    // `created` is handed the page before its libraries are read.
    function openOn(stick, properties, created) {
        const libraryId = EditSessionRegistry.libraryIdForPath(stick + "/PIONEER");
        verify(libraryId.length > 0);
        if (EditSessionRegistry.hasSession(libraryId)) {
            EditSessionRegistry.closeSession(libraryId);
        }
        const page = createTemporaryObject(pageComponent, testCase, Object.assign({
            rekordboxPath: stick + "/PIONEER",
            enginePath: stick + "/Engine Library",
        }, properties || {}));
        verify(page !== null, "the page must instantiate");
        if (created) {
            created(page);
        }
        tryVerify(() => page.controller.loaded && !page.controller.loading, 120000, "the libraries are read");
        compare(page.controller.errorMessage, "");
        return {page: page, c: page.controller, libraryId: libraryId};
    }

    // Every row shown and every ticked track has its state.
    function settled(c) {
        if (c.loading || c.previewBusy || c.tickedPendingCount > 0) {
            return false;
        }
        for (let i = 0; i < c.tracks.count; ++i) {
            if (c.tracks.get(i).pending) {
                return false;
            }
        }
        return true;
    }
    function waitSettled(c, why) {
        tryVerify(() => settled(c), 120000, (why || "every state is worked out") + " " + JSON.stringify({
            loading: c.loading, previewBusy: c.previewBusy, pending: c.tickedPendingCount,
            error: c.errorMessage, first: c.tracks.count > 0 ? c.tracks.get(0) : null}));
    }

    function row(c, id) {
        const i = c.tracks.indexOf(id);
        verify(i >= 0, "track " + id + " is listed");
        return c.tracks.get(i);
    }

    // A click where the item is drawn once the page is laid out. The page
    // lays itself out again when its read lands (the header grows with the
    // options it then shows, and the lists move down under it), and that
    // waits for the next polish: a position read before it is where the
    // item was, and on a loaded Mac the click landed on nothing there,
    // the box ticking no track.
    //
    // The item and every layout above it, not the whole window: the
    // layouts that move it are its ancestors, while the window also holds
    // the saved toast, whose countdown mark asks for a polish every frame
    // for its six seconds. Waiting on the window then timed out after a
    // save whenever frames came slowly (a loaded suite, CI), with nothing
    // under the click still moving.
    function clickOn(item) {
        verify(item !== null, "something to click");
        const ancestors = [];
        for (let p = item; p !== null && p !== undefined; p = p.parent) {
            ancestors.push(p);
        }
        // A combo left open after ticking playlists in it is shut first,
        // as a user does, when the click is for something outside it.
        if (testCase.openedPicker !== null && testCase.openedPicker.popup.visible
                && ancestors.indexOf(testCase.openedPicker.popup.contentItem) < 0) {
            testCase.openedPicker.popup.close();
            tryVerify(() => !testCase.openedPicker.popup.visible, 5000, "the playlist combo closes");
        }
        // Until none of them is waiting, and the item has stayed where it
        // is over two looks (a sibling's polish can change its size and
        // move the item without any ancestor waiting yet): a parent's
        // polish may move a child and ask for its polish in turn.
        let last = "";
        tryVerify(() => {
            if (!ancestors.every((p) => !isPolishScheduled(p))) {
                last = "";
                return false;
            }
            const at = item.mapToItem(null, 0, 0);
            const here = at.x + "," + at.y + "," + item.width + "," + item.height;
            const still = here === last;
            last = here;
            return still;
        }, 5000, "the page is laid out before the click");
        mouseClick(item);
    }

    // The "Playlist:" combo (#115), opened.
    function openPicker(page) {
        const picker = findChild(page, "playlistPicker");
        verify(picker !== null, "the page has a playlist combo");
        testCase.openedPicker = picker;
        if (!picker.popup.opened) {
            clickOn(picker);
            tryVerify(() => picker.popup.opened, 5000, "the playlist combo opens");
        }
        return picker;
    }
    function closePicker(page) {
        const picker = findChild(page, "playlistPicker");
        if (picker.popup.visible) {
            picker.popup.close();
            tryVerify(() => !picker.popup.visible, 5000, "the playlist combo closes");
        }
    }
    // A playlist's row in the open combo ("All tracks" for ""), and its box.
    function playlistRow(page, name) {
        const list = openPicker(page).popup.contentItem;
        const wanted = name.length === 0 ? "All tracks" : name;
        // The popup builds its rows once it is open: on a loaded machine
        // that is later than the caller.
        let found = null;
        tryVerify(() => {
            for (let i = 0; i < list.count; ++i) {
                const item = list.itemAtIndex(i);
                if (item !== null && item.name === wanted) {
                    found = item;
                    return true;
                }
            }
            return false;
        }, 30000, "no playlist row " + wanted);
        return found;
    }
    function clickPlaylistBox(page, name) {
        const box = findChild(playlistRow(page, name), "playlistRowCheck");
        verify(box !== null && box.visible, "the playlist row has a box");
        clickOn(box);
    }
    function showPlaylist(page, name) {
        const picker = findChild(page, "playlistPicker");
        clickOn(findChild(playlistRow(page, name), "pickerRowName"));
        tryVerify(() => !picker.popup.visible, 5000, "picking a playlist closes the combo");
        compare(page.controller.shownPlaylist, name);
    }
    // A track's row delegate, built because it is in view.
    function trackDelegate(page, id) {
        const list = findChild(page, "trackList");
        for (let i = 0; i < list.contentItem.children.length; ++i) {
            const item = list.contentItem.children[i];
            if (item.objectName === "trackRow_" + id) {
                return item;
            }
        }
        return null;
    }
    // The same row, scrolled into view first and waited for. A row the
    // list built ahead of the view (its cache) is no row to click on, and
    // with taller rows (macOS's fonts) or a shorter window one asked for
    // may not be built at all.
    function delegateInView(page, id) {
        const list = findChild(page, "trackList");
        const index = page.controller.tracks.indexOf(id);
        verify(index >= 0, "track " + id + " is listed");
        list.positionViewAtIndex(index, ListView.Contain);
        verify(waitForPolish(page.Window.window));
        let found = null;
        tryVerify(() => {
            found = trackDelegate(page, id);
            if (found === null) {
                return false;
            }
            const top = found.mapToItem(list, 0, 0).y;
            return top >= 0 && top + found.height <= list.height;
        }, 5000, "track " + id + "'s row is in view");
        return found;
    }
    // The row's one label, or null where it shows none.
    function shownBadge(delegate) {
        const badge = findChild(delegate, "stateBadge");
        return badge !== null && badge.visible ? badge.label : null;
    }
    // Every row one shape, whatever its state says: the same height, the
    // label on the title's line right after the title, and clear of the
    // tempo.
    function verifyRowsAlike(page, ids, why) {
        let height = -1;
        for (const id of ids) {
            const delegate = delegateInView(page, id);
            if (height < 0) {
                height = delegate.height;
            }
            compare(delegate.height, height, why + ": " + id + " is as tall as the first row");
            const badge = findChild(delegate, "stateBadge");
            const title = findChild(delegate, "rowTitle");
            verify(badge.visible, why + ": " + id + " shows its label");
            const middle = (item) => item.mapToItem(delegate, 0, item.height / 2).y;
            verify(Math.abs(middle(badge) - middle(title)) <= 1, why + ": " + id + "'s label is on the title's line");
            verify(badge.mapToItem(delegate, 0, 0).x >= title.mapToItem(delegate, title.width, 0).x,
                   why + ": " + id + "'s label follows the title");
            const bpm = findChild(delegate, "bpmLabel");
            verify(badge.mapToItem(delegate, badge.width, 0).x <= bpm.mapToItem(delegate, 0, 0).x,
                   why + ": " + id + "'s " + badge.label + " stops before the tempo");
        }
    }
    // A box's words a gap from Theme's scale off the box itself.
    function verifyBoxLabelGap(page, name) {
        const box = findChild(page, name);
        const indicator = findChild(box, "seabassCheckIndicator");
        const label = box.contentItem;
        const boxRight = indicator.mapToItem(page, indicator.width, 0).x;
        const textLeft = label.mapToItem(page, label.leftPadding, 0).x;
        verify(textLeft - boxRight >= Theme.tightSpacing,
               name + ": its words start " + (textLeft - boxRight) + " px after the box, under " + Theme.tightSpacing);
    }

    // A click on Save once the window's card is out of its way: a save
    // just said rises in the lower right corner and steps above the Save
    // button (#546), and a click while it is still on its way would land
    // on the card.
    function clickSave(save) {
        const card = toastHost.cardItem;
        tryVerify(() => {
            if (!card.visible) {
                return true;
            }
            const c = card.mapToItem(null, 0, 0, card.width, card.height);
            const b = save.mapToItem(null, 0, 0, save.width, save.height);
            return c.y + c.height <= b.y || c.y >= b.y + b.height || c.x + c.width <= b.x || c.x >= b.x + b.width;
        }, 3000, "the card steps out of the Save button's way");
        mouseClick(save);
    }

    function finished(session, run, what) {
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        run();
        tryVerify(() => summary !== null, 300000, (what || "the save") + " finishes");
        session.saveFinished.disconnect(done);
        return summary;
    }

    // Nothing is copied that the user did not choose: nothing ticked, the
    // action off, the parts both on, the player's waveforms replaced and
    // its hand-edited grids not.
    // #397: the popup opened on one copy of the track while the player
    // has its other copy (a click on Engine DJ's lane while rekordbox's
    // plays): the player goes on from the same place, playing if it
    // played, never from the start. Both keeps the copy the player has.
    function test_openingOnTheOtherCopyKeepsThePlace_data() {
        return [{tag: "Engine DJ's lane, playing", loaded: "rekordbox", view: "engine", plays: true},
                {tag: "Engine DJ's lane, paused", loaded: "rekordbox", view: "engine", plays: false},
                {tag: "rekordbox's lane, playing", loaded: "engine", view: "rekordbox", plays: true},
                {tag: "both, Engine DJ's copy playing", loaded: "engine", view: "both", plays: true}];
    }
    function test_openingOnTheOtherCopyKeepsThePlace(data) {
        const stick = t73();
        const o = openOn(stick, {playbackController: realPlayback});
        waitSettled(o.c);
        let id = "";
        for (let i = 0; i < o.c.tracks.count && id === ""; ++i) {
            const r = o.c.tracks.get(i);
            const e = o.c.engineZoomTrack(r.rekordboxId);
            if (e && e.filePath) {
                id = r.rekordboxId;
            }
        }
        verify(id !== "", "a track both libraries have");
        const rekordbox = o.c.zoomTrack(id);
        const engine = o.c.engineZoomTrack(id);
        // Written over only in this test's stick copy, never the fixture.
        // By where they are, not by spelling: on Windows the rows' paths
        // have backslashes.
        const inTheCopy = path => path.replace(/\\/g, "/").startsWith(stick + "/");
        verify(inTheCopy(rekordbox.filePath) && inTheCopy(engine.filePath),
               "the copies' files are in the stick copy: " + rekordbox.filePath + ", " + engine.filePath);
        // The fixture's audio is only the files' first bytes: a minute
        // that plays, in place of each copy's file.
        verify(artworkFixture.writeBeatWav(rekordbox.filePath, 60, 120));
        if (engine.filePath !== rekordbox.filePath) {
            verify(artworkFixture.writeBeatWav(engine.filePath, 60, 120));
        }
        const t = data.loaded === "engine" ? engine : rekordbox;
        realPlayback.load(t.format, t.libraryPath, t.sourceId, t.filePath, t.title, t.artist, "", [], "", data.plays);
        tryVerify(() => realPlayback.duration > 0 && realPlayback.playing === data.plays, 10000, "the copy is loaded");
        realPlayback.seek(40000);
        tryVerify(() => realPlayback.position >= 39900 && realPlayback.position < 41000, 5000, "seeked");
        o.page.openZoom(id, data.view);
        const popup = findChild(o.page, "waveformZoomPopup");
        verify(popup !== null);
        tryCompare(popup, "opened", true);
        compare(realPlayback.currentFormat, data.view === "both" ? data.loaded : data.view, "the copy in the player");
        tryVerify(() => popup.pendingSideMs < 0 && popup.lengthKnown, 10000, "the switch has finished");
        tryVerify(() => realPlayback.playing === data.plays, 5000, data.plays ? "playing on" : "still paused");
        verify(realPlayback.position >= 39900 && realPlayback.position < 43000,
               "at the same place: " + realPlayback.position);
        popup.close();
        realPlayback.stop();
    }

    function test_nothingTickedAtFirstAndTheActionIsOff() {
        const o = openOn(t73());
        waitSettled(o.c);
        compare(o.c.totalTrackCount, 11);
        compare(o.c.matchedCount, 11);
        compare(JSON.stringify(o.c.playlistNames), JSON.stringify(["T73 Folder/T73 New", "T73 Order", "T73 Renamed"]));
        compare(o.c.tickedCount, 0);
        for (let i = 0; i < o.c.tracks.count; ++i) {
            compare(o.c.tracks.get(i).ticked, false, "row " + i + " starts unticked");
        }
        compare(o.c.grids, true);
        compare(o.c.waveforms, true);
        compare(o.c.replaceEngineEdits, false);
        compare(o.c.replacePlayerWaveforms, true, "rekordbox's waveform replaces the player's by default");
        compare(findChild(o.page, "gridsCheckBox").checked, true);
        compare(findChild(o.page, "waveformsCheckBox").checked, true);
        compare(findChild(o.page, "overwriteCheckBox").checked, false);
        const button = findChild(o.page, "stageButton");
        compare(button.text, "Stage Selected");
        compare(button.enabled, false, "nothing ticked: nothing to stage");
        compare(o.c.canStage, false);
        compare(findChild(o.page, "summaryLabel").text,
                "Nothing is ticked. Tick a playlist or tracks to copy their beat grids and waveforms.");
        compare(playlistRow(o.page, "T73 Renamed").checkState, Qt.Unchecked);
        compare(playlistRow(o.page, "").checkState, Qt.Unchecked);
        for (const name of ["errorLabel", "engineTooOldLabel", "readOnlyLabel", "ledgerWarningLabel",
                            "nothingMatchedLabel", "noPlaylistsLabel", "notInEngineLabel"]) {
            compare(findChild(o.page, name).visible, false, name + " says nothing here");
        }
    }

    // Ticking a playlist's box ticks its tracks, and the summary counts
    // what the controller's previews say of them: 5 grids and 5 waveforms,
    // 4 of the 5 completed (B04 is analysed already).
    // The header explains in one paragraph; the orange experimental note
    // under it is gone (the badge beside the title says it).
    function test_noExperimentalNote() {
        const o = openOn(t73());
        compare(findChild(o.page, "experimentalLabel"), null, "no note");
        verify(findChild(o.page, "introLabel").visible, "the intro stays");
    }

    function test_tickingAPlaylistTicksItsTracks() {
        const o = openOn(t73());
        waitSettled(o.c);
        compare(playlistRow(o.page, "T73 Renamed").checkTooltip,
                "No tracks of this playlist are ticked. Click to tick them all.");
        compare(playlistRow(o.page, "").checkTooltip, "No tracks are ticked. Click to tick them all.");
        clickPlaylistBox(o.page, "T73 Renamed");
        compare(o.c.tickedCount, 5);
        compare(playlistRow(o.page, "T73 Renamed").checkState, Qt.Checked);
        compare(playlistRow(o.page, "").checkState, Qt.PartiallyChecked, "All tracks: some of it");
        compare(playlistRow(o.page, "T73 Order").checkState, Qt.PartiallyChecked, "B12 is in T73 Order too");
        compare(playlistRow(o.page, "T73 Folder/T73 New").checkState, Qt.Unchecked);
        // Each box says in words what it shows.
        compare(playlistRow(o.page, "T73 Renamed").checkTooltip,
                "All tracks of this playlist are ticked. Click to untick them all.");
        compare(playlistRow(o.page, "").checkTooltip, "Some tracks are ticked. Click to tick them all.");
        compare(playlistRow(o.page, "T73 Order").checkTooltip,
                "Some tracks of this playlist are ticked. Click to tick them all.");
        compare(playlistRow(o.page, "T73 Folder/T73 New").checkTooltip,
                "No tracks of this playlist are ticked. Click to tick them all.");
        for (const id of [b01, b02, b04, b12]) {
            compare(row(o.c, id).ticked, true, id + " is ticked");
        }
        compare(row(o.c, b07).ticked, false);
        waitSettled(o.c);
        compare(o.c.gridsToCopy, 5);
        compare(o.c.waveformsToCopy, 5, "B04's waveform goes with its grid");
        compare(o.c.tracksToComplete, 4);
        compare(o.c.tracksToWrite, 5);
        compare(o.c.leftAloneCount, 0);
        compare(findChild(o.page, "summaryLabel").text,
                "5 tracks ticked: 5 beat grids and 5 waveforms to copy, 4 tracks then load without analysis.");
        compare(findChild(o.page, "leftAloneLabel").visible, false, "nothing of the player's kept");
        verify(findChild(o.page, "stageButton").enabled, "something to stage");

        // And off again, all of it.
        clickPlaylistBox(o.page, "T73 Renamed");
        compare(o.c.tickedCount, 0);
        compare(playlistRow(o.page, "").checkState, Qt.Unchecked);
        compare(findChild(o.page, "stageButton").enabled, false);
    }

    // The playlists are picked from a "Playlist:" combo, as on Sync Cue
    // Points and Clean Up Duplicates, with a box per playlist inside it
    // (#115): no column of playlists beside the tracks, which take the
    // page's whole width. The combo shows the playlist listed; a box ticks
    // its playlist's tracks and leaves the combo open for the next; the
    // label beside the closed combo counts the playlists ticked.
    function test_playlistsArePickedFromACombo() {
        const o = openOn(t73());
        waitSettled(o.c);
        verify(waitForPolish(o.page.Window.window));
        compare(findChild(o.page, "playlistList"), null, "no playlist column");
        const body = findChild(o.page, "pageBody");
        const list = findChild(o.page, "trackList");
        compare(list.mapToItem(body, 0, 0).x, 0, "the tracks start on the page's left line");
        compare(list.width, body.width, "and take its whole width");
        const picker = findChild(o.page, "playlistPicker");
        compare(findChild(o.page.header, "playlistPicker"), picker, "the combo is in the header");
        compare(picker.displayText, "All tracks");
        const ticked = findChild(o.page, "tickedPlaylistsLabel");
        compare(ticked.text, "");

        // Every row of the combo has its box, its count and its state.
        const rows = ["", "T73 Folder/T73 New", "T73 Order", "T73 Renamed"];
        for (const name of rows) {
            const row = playlistRow(o.page, name);
            const box = findChild(row, "playlistRowCheck");
            verify(box.visible && box.enabled, (name || "All tracks") + " has a box to tick");
            compare(row.checkState, Qt.Unchecked);
        }
        clickPlaylistBox(o.page, "T73 Renamed");
        compare(o.c.tickedCount, 5);
        verify(picker.popup.visible, "a box leaves the combo open, for the next playlist");
        compare(findChild(playlistRow(o.page, "T73 Renamed"), "playlistRowCheck").checkState, Qt.Checked,
                "the box shows its playlist ticked");
        compare(playlistRow(o.page, "T73 Order").checkState, Qt.PartiallyChecked, "B12 is in T73 Order too");
        compare(findChild(playlistRow(o.page, "T73 Order"), "playlistRowCheck").checkState, Qt.PartiallyChecked);
        compare(playlistRow(o.page, "").checkState, Qt.PartiallyChecked);
        compare(o.c.shownPlaylist, "", "a box does not change the playlist listed");
        clickPlaylistBox(o.page, "T73 Folder/T73 New");
        compare(o.c.tickedCount, 8);
        closePicker(o.page);
        compare(ticked.text, "2 playlists ticked, 1 in part");

        // A name picks the playlist listed, and the closed combo says it.
        showPlaylist(o.page, "T73 Order");
        compare(picker.displayText, "T73 Order");
        compare(o.c.tracks.count, 4);
        compare(playlistRow(o.page, "T73 Order").checkState, Qt.PartiallyChecked);
        closePicker(o.page);
        // Select All ticks the playlist listed, as its box does.
        clickOn(findChild(o.page, "selectAllButton"));
        compare(o.c.tickedCount, 11, "B07, B08 and B11 too: every track");
        compare(ticked.text, "3 playlists ticked");
        clickOn(findChild(o.page, "selectNoneButton"));
        compare(ticked.text, "");
        showPlaylist(o.page, "");
        compare(picker.displayText, "All tracks");
        compare(o.c.tracks.count, 11);

        // Staged, the boxes wait for the save; the names still pick.
        clickPlaylistBox(o.page, "T73 Renamed");
        waitSettled(o.c);
        clickOn(findChild(o.page, "stageButton"));
        verify(o.c.stagedCount > 0);
        verify(!findChild(playlistRow(o.page, "T73 Renamed"), "playlistRowCheck").enabled, "staged: no box ticks");
        compare(findChild(playlistRow(o.page, "T73 Renamed"), "playlistRowCheck").ToolTip.text,
                "Unstage to change what is copied", "and a box that is off says why");
        showPlaylist(o.page, "T73 Renamed");
        if (screenshotDir) {
            openPicker(o.page);
            wait(300);
            waitForRendering(o.page);
            grabImage(o.page).save(screenshotDir + "/BeatGridsWaveformsPage-playlist-combo.png");
            closePicker(o.page);
        }
    }

    // A tick is the track's, not the row's: B12 ticked in one playlist is
    // ticked in the other, and survives switching between them.
    function test_aTrackInTwoPlaylistsIsOneTrack() {
        const o = openOn(t73());
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);
        compare(o.c.tracks.count, 5);
        verify(waitForPolish(o.page.Window.window));
        const delegate = delegateInView(o.page, b12);
        clickOn(findChild(delegate, "selectCheckBox"));
        compare(o.c.tickedCount, 1);
        compare(row(o.c, b12).ticked, true);

        showPlaylist(o.page, "T73 Order");
        compare(o.c.tracks.count, 4);
        compare(row(o.c, b12).ticked, true, "ticked in the other playlist too");
        compare(playlistRow(o.page, "T73 Order").checkState, Qt.PartiallyChecked);
        compare(playlistRow(o.page, "T73 Renamed").checkState, Qt.PartiallyChecked);
        o.c.setTicked(b12, false);
        showPlaylist(o.page, "T73 Renamed");
        compare(row(o.c, b12).ticked, false, "and unticked in both");
        compare(o.c.tickedCount, 0);
    }

    // A grid and its waveform go together whatever is ticked above: a
    // locked row keeps its waveform with Beat Grids unticked too, and says
    // it is the lock; so does a row rekordbox has no grid for. The box for
    // locked grids, ticked and then greyed out with Beat Grids, decides
    // nothing while it cannot be changed.
    function test_theWaveformStaysWithAKeptGridWithoutBeatGridsToo() {
        const stick = t73();
        verify(stickFixture.removeRekordboxBeatGridFile(stick, b04), "B04's grid file is taken off");
        compare(stickFixture.lockAnalysedEngineBeatGrids(stick), 5, "the 5 analysed rows are locked");
        const o = openOn(stick);
        waitSettled(o.c);
        o.c.replaceEngineEdits = true;
        waitSettled(o.c);
        compare(row(o.c, n1).waveformState, "Replaces Engine's", "asked for: the lock is written over");
        o.c.grids = false;
        waitSettled(o.c);
        compare(row(o.c, n1).gridState, "Not chosen");
        compare(row(o.c, n1).waveformState, "Stays with the grid", "no grid is written, so the lock keeps its waveform");
        verify(row(o.c, n1).waveformTip.indexOf("is locked on the player") > 0, row(o.c, n1).waveformTip);
        compare(row(o.c, b04).waveformState, "Stays with the grid", "rekordbox has no grid for it");
        compare(row(o.c, b01).waveformState, "Left for the player", "not analysed: only completed with both");
        o.c.replaceEngineEdits = false;
        o.c.grids = true;
        waitSettled(o.c);
        compare(row(o.c, n1).waveformState, "Stays with the grid");

        // Not locked, and no grid in rekordbox: said as that.
        const plain = t73();
        verify(stickFixture.removeRekordboxBeatGridFile(plain, b04), "B04's grid file is taken off");
        const p = openOn(plain);
        waitSettled(p.c);
        p.c.grids = false;
        waitSettled(p.c);
        compare(row(p.c, b04).waveformState, "Stays with the grid");
        verify(row(p.c, b04).waveformTip.indexOf("has no counterpart in rekordbox") > 0, row(p.c, b04).waveformTip);
        compare(row(p.c, n1).waveformState, "Replaces Engine's", "an unlocked, unmoved grid keeps nothing back");
    }

    // What each kind of row reads, in the model and on screen: analysed,
    // not analysed, no beat grid in rekordbox (its .DAT taken off), locked
    // on the player.
    function test_perTrackStates() {
        const stick = t73();
        verify(stickFixture.removeRekordboxBeatGridFile(stick, b04), "B04's grid file is taken off");
        verify(stickFixture.removeRekordboxBeatGridFile(stick, b02), "B02's grid file is taken off");
        compare(stickFixture.lockAnalysedEngineBeatGrids(stick), 5, "the 5 analysed rows are locked");
        const o = openOn(stick);
        waitSettled(o.c);
        // N1: analysed, locked.
        compare(row(o.c, n1).gridState, "Locked on the player");
        compare(row(o.c, n1).waveformState, "Stays with the grid", "the player's waveform stays with its grid");
        compare(row(o.c, n1).note, "");
        // B01: not analysed, completed from rekordbox.
        compare(row(o.c, b01).gridState, "New");
        compare(row(o.c, b01).waveformState, "New");
        compare(row(o.c, b01).note, "", "the two columns say it: no note repeating them");
        // B04: analysed, no grid in rekordbox: Engine's grid stays, and
        // its waveform with it.
        compare(row(o.c, b04).gridState, "No beat grid in rekordbox");
        compare(row(o.c, b04).waveformState, "Stays with the grid");
        // B02: not analysed and no grid: cannot be completed.
        compare(row(o.c, b02).gridState, "No beat grid in rekordbox");
        compare(row(o.c, b02).waveformState, "Left for the player");
        compare(row(o.c, b02).note, "Not analysed by the player yet: rekordbox has no beat grid to complete it with");

        // On screen, the delegate says the same.
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);
        verify(waitForPolish(o.page.Window.window));
        compare(shownBadge(trackDelegate(o.page, b01)), "New", "one label for the grid and the waveform");
        compare(findChild(trackDelegate(o.page, b01), "rowNote").visible, false, "and no line of notes");
        compare(shownBadge(trackDelegate(o.page, b02)), "Left for the player");
        verify(findChild(trackDelegate(o.page, b02), "stateBadge").tooltipText.indexOf(
                   "rekordbox has no beat grid to complete it with") >= 0, "the reason on hover");
        compare(shownBadge(trackDelegate(o.page, b04)), "No beat grid in rekordbox", "the waveform follows the grid");
        compare(findChild(trackDelegate(o.page, b04), "bpmLabel").text, "108 BPM");
        // The longest states the page shows, beside the shortest, at its
        // widest and at its narrowest: one shape, the badges in one column.
        verifyRowsAlike(o.page, [b01, b02, b04, b12], "wide");
        o.page.width = 720;
        verify(waitForPolish(o.page.Window.window));
        verifyRowsAlike(o.page, [b01, b02, b04, b12], "720 px");
        o.page.width = 1080;
        verify(waitForPolish(o.page.Window.window));

        // Ticked, the ones that would change nothing are said and grouped.
        clickPlaylistBox(o.page, "T73 Renamed");
        waitSettled(o.c);
        compare(o.c.tracksToWrite, 3, "B01, B03, B12 completed");
        compare(o.c.leftAloneCount, 2);
        compare(findChild(o.page, "leftAloneLabel").text,
                "2 ticked tracks are left alone: 1 left for the player, 1 no beat grid in rekordbox.");
    }

    // The box that replaces grids set on the player: off, a locked grid is
    // left; on, the states are worked out again and it is replaced.
    function test_alsoReplaceBox() {
        const stick = t73();
        compare(stickFixture.lockAnalysedEngineBeatGrids(stick), 5);
        const o = openOn(stick);
        clickPlaylistBox(o.page, "");
        compare(o.c.tickedCount, 11);
        waitSettled(o.c);
        compare(row(o.c, n1).gridState, "Locked on the player");
        compare(o.c.gridsToCopy, 6, "only the 6 rows the player has not analysed");
        compare(o.c.waveformsToCopy, 6, "the 5 locked rows keep their waveform with their grid");
        compare(row(o.c, n1).waveformState, "Stays with the grid");
        compare(o.c.leftAloneCount, 5, "locked: nothing to copy");

        const box = findChild(o.page, "overwriteCheckBox");
        compare(box.checked, false, "off by default");
        clickOn(box);
        compare(o.c.replaceEngineEdits, true);
        compare(o.c.replacePlayerWaveforms, true, "the player's waveforms are replaced either way");
        compare(row(o.c, n1).pending, true, "worked out again");
        waitSettled(o.c);
        compare(row(o.c, n1).gridState, "Replaces Engine's");
        compare(row(o.c, n1).waveformState, "Replaces Engine's", "the waveform goes with the grid");
        compare(o.c.gridsToCopy, 11);
        compare(o.c.waveformsToCopy, 11);

        clickOn(box);
        compare(o.c.replaceEngineEdits, false);
        waitSettled(o.c);
        compare(row(o.c, n1).gridState, "Locked on the player", "and back");
        compare(o.c.gridsToCopy, 6);
        compare(o.c.waveformsToCopy, 6);
    }

    // Select Unedited ticks every listed track but the ones whose grid is
    // locked or moved on the player; Select Unanalysed every one Engine
    // holds no grid or waveform for. Each ticks exactly those and unticks
    // the rest of the list, and is off where it would change nothing.
    function test_selectUneditedAndUnanalysed() {
        const stick = t73();
        compare(stickFixture.lockOneAnalysedEngineBeatGrid(stick), 1);
        const o = openOn(stick);
        waitSettled(o.c);
        const unedited = findChild(o.page, "selectUneditedButton");
        const unanalysed = findChild(o.page, "selectUnanalysedButton");
        compare(unedited.text, "Select Unedited");
        compare(unedited.ToolTip.text, "Select all but hand-edited (locked) tracks");
        compare(unanalysed.text, "Select Unanalysed");
        compare(unanalysed.ToolTip.text, "Select all tracks that have no beat grid or waveform on Engine");
        compare(o.c.selectionCount("unedited"), 10);
        compare(o.c.selectionCount("unanalysed"), 6);
        verify(unedited.enabled && unanalysed.enabled);

        clickOn(unedited);
        compare(o.c.tickedCount, 10, "all but the locked one");
        const locked = [];
        for (let i = 0; i < o.c.tracks.count; ++i) {
            const r = o.c.tracks.get(i);
            if (!r.ticked) {
                locked.push(r.rekordboxId);
            }
        }
        compare(locked.length, 1);
        waitSettled(o.c);
        compare(row(o.c, locked[0]).gridState, "Locked on the player", "the one left out is the locked one");

        clickOn(unanalysed);
        compare(o.c.tickedCount, 6, "the others unticked");
        for (let i = 0; i < o.c.tracks.count; ++i) {
            const r = o.c.tracks.get(i);
            compare(r.ticked, r.gridState === "New", r.rekordboxId);
        }
        compare(unanalysed.enabled, true, "enabled while it has tracks to tick");

        // In a listed playlist, only its tracks.
        clickOn(findChild(o.page, "selectNoneButton"));
        showPlaylist(o.page, "T73 Renamed");
        closePicker(o.page);
        waitSettled(o.c);
        clickOn(unanalysed);
        compare(o.c.tickedCount, 4, "the playlist's 4 the player has not analysed");

        // Once every playlist has been shown, switching runs no preview:
        // the buttons still follow the playlist shown. Some step must turn
        // a button on or off, or the check could not fail.
        const names = ["", "T73 Folder/T73 New", "T73 Order", "T73 Renamed"];
        for (const name of names) {
            showPlaylist(o.page, name);
            closePicker(o.page);
            waitSettled(o.c);
        }
        let flips = 0;
        let before = null;
        for (const name of names.concat(names)) {
            showPlaylist(o.page, name);
            closePicker(o.page);
            for (const [button, kind] of [[unedited, "unedited"], [unanalysed, "unanalysed"]]) {
                const count = o.c.selectionCount(kind);
                verify(count >= 0, name + ": every preview is in");
                compare(button.enabled, count > 0, (name || "All tracks") + ": " + kind + " follows the playlist shown");
            }
            const now = unedited.enabled + "/" + unanalysed.enabled;
            flips += before !== null && now !== before ? 1 : 0;
            before = now;
        }
        verify(flips > 0, "a switch turned a button on or off");
    }

    // The player's waveform is replaced by default, beside the grid that
    // replaces Engine's (rekordbox's analysis holds more). The box is for
    // locked and hand-edited grids only: there to tick while "Beat Grids"
    // is, and off with it.
    function test_overwriteBoxIsForHandEditedGrids() {
        const o = openOn(t73());
        clickPlaylistBox(o.page, "T73 Renamed");
        waitSettled(o.c);
        const box = findChild(o.page, "overwriteCheckBox");
        compare(box.text, "Overwrite Locked (Hand-Edited) Beat Grids");
        compare(box.checked, false, "off by default");
        compare(box.enabled, true, "Beat Grids is ticked");
        compare(row(o.c, b04).gridState, "Replaces Engine's");
        compare(row(o.c, b04).waveformState, "Replaces Engine's", "the player's waveform goes with its grid");
        compare(row(o.c, b01).waveformState, "New", "a row the player has not analysed gets rekordbox's");
        compare(o.c.waveformsToCopy, 5);

        clickOn(findChild(o.page, "waveformsCheckBox"));
        compare(o.c.waveforms, false);
        compare(box.enabled, true, "still there for the grids");
        clickOn(findChild(o.page, "waveformsCheckBox"));
        clickOn(findChild(o.page, "gridsCheckBox"));
        compare(o.c.grids, false);
        compare(box.enabled, false, "off without beat grids");
        // Waveforms alone: what was asked for, the player's replaced too.
        waitSettled(o.c);
        compare(row(o.c, b04).waveformState, "Replaces Engine's");
        clickOn(findChild(o.page, "gridsCheckBox"));
        compare(box.enabled, true, "and back with them");
    }

    // The save writes a grid and its waveform together: B04, the one
    // analysed track ticked, gets rekordbox's grid and rekordbox's waveform
    // in place of the player's, and nothing else on the stick changes.
    function test_saveWritesTheWaveformWithTheGrid() {
        const stick = t73();
        const overviewsBefore = stickFixture.engineOverviewDigests(stick);
        const gridsBefore = stickFixture.engineBeatDataDigests(stick);
        const o = openOn(stick);
        o.c.setTicked(b04, true);
        waitSettled(o.c);
        compare(o.c.tracksToWrite, 1);
        compare(o.c.gridsToCopy, 1);
        compare(o.c.waveformsToCopy, 1);
        compare(findChild(o.page, "summaryLabel").text, "One track ticked: one beat grid and one waveform to copy.");
        compare(findChild(o.page, "leftAloneLabel").visible, false);

        clickOn(findChild(o.page, "stageButton"));
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        const saved = finished(session, () => session.save(), "the save");
        compare(saved.error, "", JSON.stringify(saved));
        compare(saved.written, 1);
        compare(o.c.lastSaveGrids, 1);
        compare(o.c.lastSaveWaveforms, 1);
        const changedIn = (before, after) => Object.keys(before).filter((id) => after[id] !== before[id]).length;
        compare(changedIn(overviewsBefore, stickFixture.engineOverviewDigests(stick)), 1, "B04's overview, and only that");
        compare(changedIn(gridsBefore, stickFixture.engineBeatDataDigests(stick)), 1, "B04's grid, and only that");
    }

    // A locked row keeps its grid and, with it, its waveform: the save
    // leaves every overview byte for byte.
    function test_saveLeavesTheWaveformOfALockedGrid() {
        const stick = t73();
        compare(stickFixture.lockAnalysedEngineBeatGrids(stick), 5);
        const overviewsBefore = stickFixture.engineOverviewDigests(stick);
        const o = openOn(stick);
        o.c.setTicked(b04, true);
        o.c.setTicked(b01, true);
        waitSettled(o.c);
        compare(row(o.c, b04).gridState, "Locked on the player");
        compare(row(o.c, b04).waveformState, "Stays with the grid");
        compare(o.c.waveformsToCopy, 1, "only B01's, which the player has not analysed");
        compare(findChild(o.page, "leftAloneLabel").text,
                "One ticked track is left alone: 1 locked on the player.");
        clickOn(findChild(o.page, "stageButton"));
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        const saved = finished(session, () => session.save(), "the save");
        compare(saved.error, "", JSON.stringify(saved));
        const after = stickFixture.engineOverviewDigests(stick);
        let changed = 0;
        for (const id in overviewsBefore) {
            changed += after[id] !== overviewsBefore[id] ? 1 : 0;
        }
        compare(changed, 1, "B01's overview only: B04's stays with its locked grid");
    }

    // A row the player has not analysed is completed with both parts or
    // not at all: with waveforms off it is left for the player, and says
    // why, in the row and in the summary.
    function test_waveformsOffLeavesUnanalysedRowsForThePlayer() {
        const o = openOn(t73());
        clickPlaylistBox(o.page, "T73 Renamed");
        waitSettled(o.c);
        clickOn(findChild(o.page, "waveformsCheckBox"));
        compare(o.c.waveforms, false);
        waitSettled(o.c);
        compare(row(o.c, b01).gridState, "Left for the player");
        compare(row(o.c, b01).waveformState, "Not chosen");
        compare(row(o.c, b01).note, "Not analysed by the player yet: only completed with both beat grids and waveforms");
        compare(row(o.c, b04).gridState, "Replaces Engine's", "an analysed row still gets its grid");
        compare(row(o.c, b04).waveformState, "Not chosen");
        compare(o.c.gridsToCopy, 1);
        compare(o.c.waveformsToCopy, 0);
        compare(o.c.tracksToComplete, 0);
        compare(o.c.leftAloneCount, 4);
        compare(findChild(o.page, "summaryLabel").text, "5 tracks ticked: one beat grid to copy.");
        compare(findChild(o.page, "leftAloneLabel").text, "4 ticked tracks are left alone: 4 left for the player.");

        clickOn(findChild(o.page, "gridsCheckBox"));
        compare(o.c.grids, false);
        compare(findChild(o.page, "summaryLabel").text, "Choose beat grids, waveforms or both.");
        compare(findChild(o.page, "stageButton").enabled, false);
    }

    // Stage and Save on TESTSHARK: the database really holds the grids,
    // overviews and completed rows, the overview files are there, the
    // ledger is written, the toast says what landed, the page then finds
    // everything already the same. Undo puts the database back byte for
    // byte and takes the new overview files and the ledger away.
    function test_stageSaveThenAlreadyTheSameThenUndo() {
        const stick = t73();
        const db = stick + "/Engine Library/Database2/m.db";
        const before = stickFixture.sha256(db);
        const rowsBefore = stickFixture.engineAnalysisRows(stick);
        compare(rowsBefore.analysed, 5);
        compare(rowsBefore.overviewFiles, 0);
        const o = openOn(stick);
        // Every waveform, the player's too, by default.
        compare(o.c.replacePlayerWaveforms, true);
        clickPlaylistBox(o.page, "");
        waitSettled(o.c);
        compare(o.c.tracksToWrite, 11);
        compare(o.c.waveformsToCopy, 11);
        compare(o.c.tracksToComplete, 6);
        compare(stickFixture.sha256(db), before, "the previews wrote nothing");

        const button = findChild(o.page, "stageButton");
        verify(button.enabled);
        clickOn(button);
        compare(o.c.stagedCount, 11, "one change per track");
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        compare(session.pendingCount, 11);
        compare(session.editorOwner, "beat-grids");
        compare(button.text, "Unstage");
        compare(findChild(o.page, "stagedNote").visible, true);
        compare(findChild(o.page, "waveformsCheckBox").enabled, false, "what to copy waits for the save");
        compare(playlistRow(o.page, "").checkEnabled, false, "and so do the ticks");
        compare(stickFixture.sha256(db), before, "staging wrote nothing");

        const saved = finished(session, () => session.save(), "the save");
        compare(saved.error, "", JSON.stringify(saved));
        compare(saved.written, 11, JSON.stringify(saved));
        compare(saved.total, 11);
        compare(saved.skipped, 0);
        compare(saved.unit, "tracks");

        // What landed, read from the stick.
        const after = stickFixture.engineAnalysisRows(stick);
        compare(after.rows, 11);
        compare(after.analysed, 11, "the 6 unanalysed rows are completed");
        compare(after.gridsSet, 11);
        compare(after.overviews, 11);
        compare(after.overviewFiles, 11, "an overview file for every row");
        compare(after.matchingFiles, 11, "each over its row's own length");
        compare(stickFixture.keptEngineAnalyses(stick), 5, "the 5 analyses of the player kept first");
        const ledger = stickFixture.readText(stick + "/Seabass/beat-grids.tsv");
        const lines = ledger.split("\n").filter(line => line.length > 0);
        compare(lines[0], "seabass-beat-grids\t1");
        compare(lines.length, 1 + 11, "the ledger records every grid written");

        // The toast says what landed, counted from the changes that did.
        compare(o.c.lastSaveGrids, 11);
        compare(o.c.lastSaveWaveforms, 11);
        compare(o.c.lastSaveCompleted, 6);
        compare(o.c.lastSaveTracks, 11);
        const toast = toastHost;
        tryVerify(() => toast.showing, 5000, "the save is said with the toast");
        compare(toast.text, "11 beat grids and 11 waveforms copied, 6 tracks now load without analysis");
        compare(o.c.stagedCount, 0);

        // A second look finds it all there.
        waitSettled(o.c, "worked out again after the save");
        compare(o.c.tickedCount, 11, "the ticks stay");
        compare(o.c.tracksToWrite, 0);
        compare(o.c.leftAloneCount, 11);
        compare(findChild(o.page, "leftAloneLabel").text, "11 ticked tracks are left alone: 11 already the same.");
        for (const id of [b01, b04, n1]) {
            compare(row(o.c, id).gridState, "Already the same", id);
            compare(row(o.c, id).waveformState, "Already the same", id);
        }
        compare(button.text, "Stage Selected");
        compare(button.enabled, false, "nothing left to copy: the action is off");

        // Undo Last Save: the database back byte for byte, the files the
        // save made gone, the ledger with them.
        const undo = findChild(o.page, "undoLastSaveButton");
        tryVerify(() => undo.visible && undo.enabled, 5000);
        // The save's progress is modal, and a style's exit transition keeps
        // it over the page for a moment: the press goes in once it is gone.
        tryVerify(() => !findChild(o.page, "writeProgressDialog").visible, 10000, "the save's progress is gone");
        const undone = finished(session, () => clickOn(undo), "the undo");
        compare(undone.error, "", JSON.stringify(undone));
        // Said as every page says it (#98), not as the summary's "1 undo
        // steps written".
        tryVerify(() => toast.showing && toast.text === "Changes undone.", 5000, toast.text);
        compare(stickFixture.sha256(db), before, "m.db is as it was");
        const restored = stickFixture.engineAnalysisRows(stick);
        compare(restored.analysed, 5);
        compare(restored.overviewFiles, 0, "the overview files the save made are gone");
        compare(stickFixture.fileExists(stick + "/Seabass/beat-grids.tsv"), false, "and the ledger it made");
        compare(stickFixture.keptEngineAnalyses(stick), 0, "and the kept analyses it made");
        waitSettled(o.c, "worked out again after the undo");
        compare(o.c.tracksToWrite, 11);
        compare(row(o.c, b01).gridState, "New");
    }

    // The Save press after the last answer runs on the bar (#371): the
    // batch is all this page's, so no dialog over the page, and how it
    // ended is the bar's line, not the page's toast as well.
    function test_saveRunsOnBar() {
        const stick = t73();
        const o = openOn(stick);
        clickPlaylistBox(o.page, "");
        waitSettled(o.c);
        clickOn(findChild(o.page, "stageButton"));
        compare(o.c.stagedCount, 11);
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        compare(findChild(o.page, "saveOverlay").backgroundTag, "beat-grids", "the batch is all this page's");
        const save = findChild(o.page, "saveButton");
        tryVerify(() => save.visible && save.enabled, 5000, "Save is offered");
        const saved = finished(session, () => clickSave(save), "the save");
        compare(saved.passive, true, JSON.stringify(saved));
        compare(saved.backgroundTag, "beat-grids");
        compare(findChild(o.page, "writeProgressDialog").visible, false, "no modal dialog over the page");
        const line = EditSessionRegistry.backgroundResults.find(r => r.libraryId === o.libraryId) || null;
        verify(line !== null, "its line is on the bar");
        compare(line.kind, "whole", line.text);
        compare(line.text, "11 tracks given rekordbox's analysis on USB Stick TESTSHARK.");
        wait(300);
        compare(toastHost.showing, false, "the page does not say it again");
        EditSessionRegistry.dismissBackgroundResult(line.id);
    }

    // While the page's own save runs in the background the rows' waveforms
    // are not read from the stick it writes; they are once it is done.
    function test_rowsWaitDuringOwnSave() {
        const stick = t73();
        const o = openOn(stick);
        let ready = 0;
        const count = () => { ++ready; };
        o.c.rowAnalysisReady.connect(count);
        try {
            verify(stickFixture.holdBackgroundSave(stick, "beat-grids"), "a save of the page's stick in the background");
            o.c.requestRowAnalysis(b01);
            wait(1000);
            compare(ready, 0, "no read while it writes");
        } finally {
            stickFixture.releaseAllBackgroundSaves();
        }
        tryVerify(() => ready > 0, 30000, "read once it is done");
        o.c.rowAnalysisReady.disconnect(count);
        for (const l of EditSessionRegistry.backgroundResults) {
            EditSessionRegistry.dismissBackgroundResult(l.id);
        }
    }

    // Restore Engine's Analysis and Let the Player Analyse Again save on
    // the bar too, each said as what it does, not as a copy (#371 review 8).
    function test_theEngineActionsSaveOnBarInTheirWords_data() {
        return [{tag: "restore", button: "restoreButton", action: "restore", backgroundTag: "beat-grids-restore",
                 text: "3 tracks given back Engine's analysis on USB Stick TESTSHARK."},
                {tag: "let the player analyse", button: "letPlayerAnalyseButton", action: "letPlayerAnalyse",
                 backgroundTag: "beat-grids-reanalyse",
                 text: "3 tracks left for the player to analyse on USB Stick TESTSHARK."}];
    }
    function test_theEngineActionsSaveOnBarInTheirWords(data) {
        const stick = t73();
        const o = openOn(stick);
        const session = copyT73New(o);
        clickOn(findChild(o.page, data.button));
        compare(o.c.stagedAction, data.action);
        compare(findChild(o.page, "saveOverlay").backgroundTag, data.backgroundTag, "tagged as what is staged");
        const save = findChild(o.page, "saveButton");
        tryVerify(() => save.visible && save.enabled, 5000, "Save is offered");
        const saved = finished(session, () => clickSave(save), "the save");
        compare(saved.passive, true, JSON.stringify(saved));
        compare(saved.backgroundTag, data.backgroundTag);
        const line = EditSessionRegistry.backgroundResults.find(r => r.libraryId === o.libraryId) || null;
        verify(line !== null, "its line is on the bar");
        compare(line.text, data.text);
        compare(line.page, "Beat Grids & Waveforms");
        EditSessionRegistry.dismissBackgroundResult(line.id);
    }

    // The page's batch put on the bar, the page left, the save cancelled
    // or failed: the page opened again takes its rest back (#371 review
    // 8), its action, its ticks and Unstage, so nothing new mixes in.
    function stageForReopen(o, action) {
        if (action === "copy") {
            clickPlaylistBox(o.page, "");
            waitSettled(o.c);
            clickOn(findChild(o.page, "stageButton"));
            return 11;
        }
        copyT73New(o);
        clickOn(findChild(o.page, action === "restore" ? "restoreButton" : "letPlayerAnalyseButton"));
        return 3;
    }
    function test_aReopenedPageTakesBackItsRest_data() {
        const rows = [];
        for (const action of ["copy", "restore", "letPlayerAnalyse"]) {
            for (const how of ["cancelled", "failed"]) {
                rows.push({tag: action + ", " + how, action: action, how: how});
            }
        }
        return rows;
    }
    function test_aReopenedPageTakesBackItsRest(data) {
        const stick = t73();
        const o = openOn(stick);
        const staged = stageForReopen(o, data.action);
        compare(o.c.stagedCount, staged);
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        const save = findChild(o.page, "saveButton");
        tryVerify(() => save.visible && save.enabled, 5000, "Save is offered");
        const db = stick + "/Engine Library/Database2/m.db";
        verify(stickFixture.holdTheSaveAtItsStart(stick), "the save waits before it writes");
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        try {
            clickSave(save);
            verify(session.writing && session.writingPassively, "on the bar");
            if (data.how === "cancelled") {
                session.cancelWrite();
            } else {
                verify(stickFixture.moveFile(db, db + ".away"), "m.db is not there for the save");
            }
        } finally {
            stickFixture.letTheSaveStart(stick);
        }
        tryVerify(() => summary !== null, 300000, "the save ends");
        session.saveFinished.disconnect(done);
        if (data.how === "failed") {
            verify(stickFixture.moveFile(db + ".away", db), "m.db back");
            verify(summary.error.length > 0, JSON.stringify(summary));
        } else {
            verify(summary.cancelled, JSON.stringify(summary));
        }
        compare(session.pendingCount, staged, "the rest is still staged");
        o.page.destroy();
        wait(0);

        const page = createTemporaryObject(pageComponent, testCase, {
            rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        tryVerify(() => page.controller.loaded && !page.controller.loading, 120000, "the libraries are read");
        const c = page.controller;
        compare(c.stagedCount, staged, "the page knows its rest");
        compare(c.stagedAction, data.action);
        compare(c.tickedCount, staged, "and its ticks");
        compare(findChild(page, "stageButton").text, "Unstage");
        clickOn(findChild(page, "stageButton"));
        compare(session.pendingCount, 0, "Unstage takes it out");
        compare(c.stagedCount, 0);
        for (const l of EditSessionRegistry.backgroundResults) {
            EditSessionRegistry.dismissBackgroundResult(l.id);
        }
    }

    // The rest taken back keeps the options it was staged with, for the
    // boxes and the summary: Waveforms off stays off (#371 review).
    function test_aReopenedPageShowsTheOptionsItsRestHas() {
        const stick = t73();
        const o = openOn(stick);
        clickPlaylistBox(o.page, "T73 Renamed");
        waitSettled(o.c);
        clickOn(findChild(o.page, "waveformsCheckBox"));
        compare(o.c.waveforms, false);
        waitSettled(o.c);
        clickOn(findChild(o.page, "stageButton"));
        compare(o.c.stagedCount, 1, "one beat grid to copy");
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        const save = findChild(o.page, "saveButton");
        tryVerify(() => save.visible && save.enabled, 5000, "Save is offered");
        verify(stickFixture.holdTheSaveAtItsStart(stick), "the save waits before it writes");
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        try {
            clickSave(save);
            session.cancelWrite();
        } finally {
            stickFixture.letTheSaveStart(stick);
        }
        tryVerify(() => summary !== null, 300000, "the save ends");
        session.saveFinished.disconnect(done);
        compare(session.pendingCount, 1, "the rest is still staged");
        o.page.destroy();
        wait(0);

        const page = createTemporaryObject(pageComponent, testCase, {
            rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        tryVerify(() => page.controller.loaded && !page.controller.loading, 120000, "the libraries are read");
        const c = page.controller;
        compare(c.stagedCount, 1);
        compare(c.waveforms, false, "Waveforms as the rest was staged");
        compare(c.grids, true);
        compare(c.replaceEngineEdits, false);
        compare(findChild(page, "waveformsCheckBox").checked, false, "and its box");
        waitSettled(c);
        compare(c.waveformsToCopy, 0, "no waveform to copy is promised");
        compare(c.gridsToCopy, 1);
        verify(findChild(page, "summaryLabel").text.indexOf("waveform") < 0, findChild(page, "summaryLabel").text);
        clickOn(findChild(page, "stageButton"));
        compare(session.pendingCount, 0);
        for (const l of EditSessionRegistry.backgroundResults) {
            EditSessionRegistry.dismissBackgroundResult(l.id);
        }
    }

    // Opened again while its save still runs: no row or preview read
    // starts before the save ends, and once it ends whole nothing is
    // staged on the page.
    function test_aPageOpenedDuringItsSaveWaitsAndEndsClean() {
        const stick = t73();
        const o = openOn(stick);
        clickPlaylistBox(o.page, "");
        waitSettled(o.c);
        clickOn(findChild(o.page, "stageButton"));
        compare(o.c.stagedCount, 11);
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        const save = findChild(o.page, "saveButton");
        tryVerify(() => save.visible && save.enabled, 5000, "Save is offered");
        verify(stickFixture.holdTheSaveAtItsStart(stick), "the save waits before it writes");
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        let page = null;
        let reads = -1;
        try {
            clickSave(save);
            verify(session.writing && session.writingPassively, "on the bar");
            o.page.destroy();
            wait(0);
            page = createTemporaryObject(pageComponent, testCase, {
                rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
            tryVerify(() => page.controller.loaded && !page.controller.loading, 120000, "the libraries are read");
            const c = page.controller;
            compare(c.stagedCount, 11, "it knows the save running is its own");
            reads = c.rowAnalysisReads;
            for (let i = 0; i < c.tracks.count; ++i) {
                c.requestRowAnalysis(c.tracks.get(i).rekordboxId);
            }
            wait(1000);
            compare(c.rowAnalysisReads, reads, "no row read while the save runs");
            compare(c.previewBusy, false, "no preview read while the save runs");
            verify(session.writing, "still running");
        } finally {
            stickFixture.letTheSaveStart(stick);
        }
        tryVerify(() => summary !== null, 300000, "the save ends");
        session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.written, 11);
        tryCompare(page.controller, "stagedCount", 0, 5000, "nothing staged after a whole save");
        compare(session.pendingCount, 0);
        waitSettled(page.controller, "worked out once the save is done");
        tryVerify(() => page.controller.rowAnalysisReads > reads, 30000, "the rows are read once it is done");
        for (const l of EditSessionRegistry.backgroundResults) {
            EditSessionRegistry.dismissBackgroundResult(l.id);
        }
    }

    // What another page staged on the stick is never taken as this page's.
    function test_aReopenedPageLeavesAnotherPagesChanges() {
        const stick = t73();
        const libraryId = EditSessionRegistry.libraryIdForPath(stick + "/PIONEER");
        if (EditSessionRegistry.hasSession(libraryId)) {
            EditSessionRegistry.closeSession(libraryId);
        }
        const addCue = createTemporaryObject(addCueComponent, testCase);
        addCue.addCue("rekordbox", stick + "/PIONEER", b01, 1000, "hot", 2, "", "", false, 0, "A track");
        compare(addCue.errorMessage, "", "precondition: a cue staged as Browse stages it");
        const page = createTemporaryObject(pageComponent, testCase, {
            rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        tryVerify(() => page.controller.loaded && !page.controller.loading, 120000, "the libraries are read");
        compare(EditSessionRegistry.sessionFor(libraryId).pendingCount, 1);
        compare(page.controller.stagedCount, 0, "Browse's cue is not the page's");
        compare(page.controller.tickedCount, 0);
        EditSessionRegistry.sessionFor(libraryId).discard();
    }

    // Another page's batch on this stick keeps the modal save here.
    function test_anotherPagesBatchStaysModal() {
        const stick = t73();
        const libraryId = EditSessionRegistry.libraryIdForPath(stick + "/PIONEER");
        if (EditSessionRegistry.hasSession(libraryId)) {
            EditSessionRegistry.closeSession(libraryId);
        }
        const addCue = createTemporaryObject(addCueComponent, testCase);
        addCue.addCue("rekordbox", stick + "/PIONEER", b01, 1000, "hot", 2, "", "", false, 0, "A track");
        compare(addCue.errorMessage, "", "precondition: a cue staged as Browse stages it");
        const page = createTemporaryObject(pageComponent, testCase, {
            rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"});
        tryVerify(() => page.controller.loaded && !page.controller.loading, 120000, "the libraries are read");
        const session = EditSessionRegistry.sessionFor(libraryId);
        verify(session.pendingCount > 0 && session.editorOwner !== "beat-grids", session.editorOwner);
        compare(page.ownBatchStaged, false);
        compare(findChild(page, "saveOverlay").backgroundTag, "", "not tagged as this page's");
        const save = findChild(page, "saveButton");
        tryVerify(() => save.visible && save.enabled, 5000);
        const saved = finished(session, () => clickSave(save), "the save");
        compare(saved.passive, false, "the save ran in the modal dialog");
        compare(saved.backgroundTag, "");
        compare(EditSessionRegistry.backgroundResults.find(r => r.libraryId === libraryId) || null, null,
                "no line on the bar");
    }

    // Leaving the page while its save runs: the page goes at once, the
    // save goes on and ends on the bar.
    function test_leaveDuringOwnSave() {
        const stick = t73();
        const libraryId = EditSessionRegistry.libraryIdForPath(stick + "/PIONEER");
        if (EditSessionRegistry.hasSession(libraryId)) {
            EditSessionRegistry.closeSession(libraryId);
        }
        const view = createTemporaryObject(stackComponent, testCase);
        const page = view.push(pageComponent, {rekordboxPath: stick + "/PIONEER", enginePath: stick + "/Engine Library"},
                               StackView.Immediate);
        tryVerify(() => page.controller.loaded && !page.controller.loading, 120000, "the libraries are read");
        clickPlaylistBox(page, "");
        waitSettled(page.controller);
        clickOn(findChild(page, "stageButton"));
        compare(page.controller.stagedCount, 11);
        const session = EditSessionRegistry.sessionFor(libraryId);
        const save = findChild(page, "saveButton");
        tryVerify(() => save.visible && save.enabled, 5000);
        verify(stickFixture.holdTheSaveAtItsStart(stick), "the save waits before it writes");
        let depthAtEnd = -1;
        const atEnd = () => {
            depthAtEnd = view.depth;
            session.saveFinished.disconnect(atEnd);
        };
        session.saveFinished.connect(atEnd);
        try {
            clickSave(save);
            verify(session.writing, "precondition: the save runs");
            mouseClick(findChild(page, "backButton"));
            compare(view.depth, 1, "the page goes at once, the save still running");
            verify(session.writing, "and the save goes on without it");
        } finally {
            stickFixture.letTheSaveStart(stick);
        }
        const lineFor = () => EditSessionRegistry.backgroundResults.find(r => r.libraryId === libraryId) || null;
        tryVerify(() => lineFor() !== null, 300000, "the save ends, said on the bar");
        compare(depthAtEnd, 1, "it ended after the page had gone");
        compare(lineFor().kind, "whole", lineFor().text);
        EditSessionRegistry.dismissBackgroundResult(lineFor().id);
    }

    // The preview is not worked out while a save writes the page's stick:
    // the playlist picked meanwhile is worked out once it is done.
    function test_previewWaitsDuringASave() {
        // Opened on T73 New: only its three rows are worked out.
        const o = openOnT73NewOnly();
        const stick = o.page.rekordboxPath.replace(/\/PIONEER$/, "");
        try {
            verify(stickFixture.holdBackgroundSave(stick, "beat-grids"), "a save of the page's stick in the background");
            showPlaylist(o.page, "");
            wait(1000);
            compare(o.c.previewBusy, false, "no preview read while it writes");
            let pending = 0;
            for (let i = 0; i < o.c.tracks.count; ++i) {
                pending += o.c.tracks.get(i).pending ? 1 : 0;
            }
            verify(pending > 0, "the picked playlist waits to be worked out");
        } finally {
            stickFixture.releaseAllBackgroundSaves();
        }
        waitSettled(o.c, "worked out once the save is done");
        compare(o.c.shownPlaylist, "");
        for (const l of EditSessionRegistry.backgroundResults) {
            EditSessionRegistry.dismissBackgroundResult(l.id);
        }
    }

    // Copies T73 New's three rows (all analysed by a player), so their
    // analysis is kept, and leaves them ticked.
    function copyT73New(o) {
        clickPlaylistBox(o.page, "T73 Folder/T73 New");
        waitSettled(o.c);
        compare(o.c.tracksToWrite, 3);
        compare(o.c.keptTickedCount, 0, "nothing kept before a copy");
        compare(findChild(o.page, "restoreButton").enabled, false, "nothing to restore yet");
        compare(findChild(o.page, "letPlayerAnalyseButton").enabled, true, "three analysed rows");
        clickOn(findChild(o.page, "stageButton"));
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        const saved = finished(session, () => session.save(), "the copy");
        compare(saved.error, "", JSON.stringify(saved));
        compare(saved.written, 3);
        waitSettled(o.c, "worked out again after the copy");
        tryVerify(() => !findChild(o.page, "writeProgressDialog").visible, 10000, "the save's progress is gone");
        return session;
    }

    // An Engine cue point that rekordbox's grid would put off the beat: the
    // waveform is copied, the grid is left, and the page says of which
    // track and why (#430).
    function test_gridLeftOutForEngineCuePoints() {
        const stick = t73();
        // On a beat of Engine's grid, which rekordbox's has since left.
        verify(artworkFixture.setOnlyHotCue(stick + "/Engine Library", 13, 1000.0));
        verify(stickFixture.shiftRekordboxBeatGrid(stick, n1, 100));
        const o = openOn(stick);
        clickPlaylistBox(o.page, "T73 Folder/T73 New");
        waitSettled(o.c);
        compare(o.c.tracksToWrite, 3, "the track's waveform still goes over");
        compare(row(o.c, n1).state, "Beat grid left out, waveform replaces Engine's");
        compare(findChild(o.page, "leftAloneLabel").text,
                "Beat grid left out for \"T73 N1 Click 48k 120\": Engine's cue points would be off its beats. "
                + "Engine keeps its beat grid, and its cue points stay as they are.");
        showPlaylist(o.page, "T73 Folder/T73 New");
        tryVerify(() => trackDelegate(o.page, n1) !== null, 5000, "the row is on screen");
        if (screenshotDir) {
            grabImage(o.page).save(screenshotDir + "/BeatGridsWaveformsPage-grid-left-out.png");
        }
    }

    // Restore Engine's Analysis: the kept note on each row, the count, one
    // change per track, the analysis back and the entries gone; Undo puts
    // the copy back, entries and all.
    function test_restoreEngineAnalysisThenUndo() {
        const stick = t73();
        const db = stick + "/Engine Library/Database2/m.db";
        const original = stickFixture.sha256(db);
        const o = openOn(stick);
        const session = copyT73New(o);
        compare(stickFixture.keptEngineAnalyses(stick), 3);
        const copied = stickFixture.sha256(db);
        verify(copied !== original);
        compare(row(o.c, n1).note, "Engine's analysis kept", "the row says its analysis is kept");
        compare(o.c.keptTickedCount, 3);
        compare(o.c.restorableCount, 3);
        compare(findChild(o.page, "engineAnalysisLabel").text,
                "Engine's own analysis is kept for 3 ticked tracks, ready to be put back.");
        showPlaylist(o.page, "T73 Folder/T73 New");
        tryVerify(() => trackDelegate(o.page, n1) !== null
                  && findChild(trackDelegate(o.page, n1), "stateBadge").tooltipText.indexOf("Engine's analysis kept") >= 0,
                  5000,
                  "and on screen");
        if (screenshotDir) {
            grabImage(o.page).save(screenshotDir + "/BeatGridsWaveformsPage-kept.png");
        }

        const restore = findChild(o.page, "restoreButton");
        compare(restore.text, "Restore Engine's Analysis");
        verify(restore.enabled);
        clickOn(restore);
        compare(o.c.stagedCount, 3, "one change per track");
        compare(o.c.stagedAction, "restore");
        compare(session.pendingCount, 3);
        compare(restore.enabled, false, "staged: the actions wait");
        compare(findChild(o.page, "letPlayerAnalyseButton").enabled, false);
        compare(findChild(o.page, "stageButton").text, "Unstage");
        compare(stickFixture.sha256(db), copied, "staging wrote nothing");
        const saved = finished(session, () => session.save(), "the restore");
        compare(saved.error, "", JSON.stringify(saved));
        compare(saved.written, 3);
        compare(o.c.lastSaveRestored, 3);
        const toast = toastHost;
        tryVerify(() => toast.showing && toast.text === "Engine's analysis restored for 3 tracks", 5000, toast.text);
        compare(stickFixture.keptEngineAnalyses(stick), 0, "the kept entries are used up");
        compare(stickFixture.engineAnalysisRows(stick).overviewFiles, 0, "the player had no overview files");
        waitSettled(o.c, "worked out again after the restore");
        compare(row(o.c, n1).note, "", "nothing kept any more");
        compare(row(o.c, n1).gridState, "Replaces Engine's", "the player's own grid again");
        compare(o.c.keptTickedCount, 0);

        // Undo: the copy as it was, the kept entries back.
        const undo = findChild(o.page, "undoLastSaveButton");
        tryVerify(() => undo.visible && undo.enabled, 5000);
        tryVerify(() => !findChild(o.page, "writeProgressDialog").visible, 10000, "the save's progress is gone");
        const undone = finished(session, () => clickOn(undo), "the undo");
        compare(undone.error, "", JSON.stringify(undone));
        compare(stickFixture.sha256(db), copied, "m.db is the copy's again");
        compare(stickFixture.keptEngineAnalyses(stick), 3, "the kept analyses are back");
        waitSettled(o.c, "worked out again after the undo");
        compare(row(o.c, n1).note, "Engine's analysis kept");
        compare(o.c.restorableCount, 3);
    }

    // The first beat of the copy's grid on row `id` at least 25 ms off
    // every beat the player's grid had (`playerBeats`).
    function beatOffThePlayers(stick, id, playerBeats) {
        const copied = stickFixture.engineBeatsMs(stick, id);
        for (const beat of copied) {
            if (beat < 5000)
                continue;
            const off = playerBeats.every(p => Math.abs(p - beat) > 25);
            if (off)
                return beat;
        }
        return -1;
    }

    function test_restoreEngineAnalysisLeavesAGridUnderACue() {
        const stick = t73();
        const db = stick + "/Engine Library/Database2/m.db";
        const playerBeats = stickFixture.engineBeatsMs(stick, parseInt(n1));
        verify(playerBeats.length > 1, "the player's grid reads");
        // rekordbox's grid, the one the copy puts on the row, a fifth of a
        // beat later than the player's: T73's grids agree otherwise. The
        // row's cue points first replaced by one off both grids, so the copy
        // writes the grid (#430 leaves it under a cue on the player's beat).
        verify(artworkFixture.setOnlyHotCue(stick + "/Engine Library", parseInt(n1), 250.0));
        verify(stickFixture.shiftRekordboxBeatGrid(stick, n1, 100));
        const o = openOn(stick);
        const session = copyT73New(o);
        const beat = beatOffThePlayers(stick, parseInt(n1), playerBeats);
        verify(beat > 0, "the copy moved a beat of n1's grid");
        verify(artworkFixture.setOnlyHotCue(stick + "/Engine Library", parseInt(n1), beat));
        o.c.load(o.page.rekordboxPath, o.page.enginePath);
        tryVerify(() => o.c.loaded && !o.c.loading, 120000, "the libraries are read again");
        waitSettled(o.c, "worked out again with the cue");
        compare(row(o.c, n1).note,
                "Engine's analysis kept: putting it back would move the beat under 1 cue point set on today's grid",
                "the row says the grid stays, and why");
        compare(o.c.restorableCount, 2, "the other two still go back");
        const restore = findChild(o.page, "restoreButton");
        clickOn(restore);
        compare(o.c.stagedCount, 2, "Restore Engine's Analysis stages the two that go back");
        const before = stickFixture.sha256(db);
        const saved = finished(session, () => session.save(), "the restore");
        compare(saved.error, "", JSON.stringify(saved));
        compare(saved.written, 2);
        compare(stickFixture.keptEngineAnalyses(stick), 1, "n1's kept entry stays");
        waitSettled(o.c, "worked out again after the restore");
        verify(row(o.c, n1).note.indexOf("would move the beat under 1 cue point") >= 0, row(o.c, n1).note);

        // "Restore the grid anyway": that row's own control, never Select All.
        // The save's card is let go first (the pointer resting on it holds
        // it): a click on it only sends it away, and it may cover this row.
        const toast = toastHost;
        mouseMove(o.page, 2, 2);
        tryCompare(toast.cardItem, "visible", false, 15000);
        const anyway = findChild(delegateInView(o.page, n1), "restoreAnywayButton");
        verify(anyway && anyway.visible, "the row offers to restore the grid anyway");
        compare(anyway.text, "Restore the grid anyway");
        clickOn(anyway);
        compare(o.c.stagedCount, 1);
        const again = finished(session, () => session.save(), "the restore anyway");
        compare(again.error, "", JSON.stringify(again));
        compare(stickFixture.keptEngineAnalyses(stick), 0);
    }

    // Let the Player Analyse Again: the rows read as unanalysed after it,
    // their kept analysis stays.
    function test_letThePlayerAnalyseAgain() {
        const stick = t73();
        const o = openOn(stick);
        const session = copyT73New(o);
        const button = findChild(o.page, "letPlayerAnalyseButton");
        compare(button.text, "Let the Player Analyse Again");
        compare(o.c.analysedTickedCount, 3);
        clickOn(button);
        compare(o.c.stagedCount, 3);
        compare(o.c.stagedAction, "letPlayerAnalyse");
        const saved = finished(session, () => session.save(), "marking");
        compare(saved.error, "", JSON.stringify(saved));
        compare(saved.written, 3);
        compare(o.c.lastSaveMarked, 3);
        const toast = toastHost;
        tryVerify(() => toast.showing && toast.text === "3 tracks left for the player to analyse", 5000, toast.text);
        compare(stickFixture.engineAnalysisRows(stick).analysed, 2, "B04 and B11 only");
        compare(stickFixture.keptEngineAnalyses(stick), 3, "what is kept stays");
        waitSettled(o.c, "worked out again");
        // As for a track the player has not analysed: completed from rekordbox.
        compare(row(o.c, n1).gridState, "New");
        compare(row(o.c, n1).waveformState, "New");
        compare(row(o.c, n1).note, "Engine's analysis kept");
        compare(o.c.analysedTickedCount, 0);
        compare(button.enabled, false, "nothing analysed left to mark");
        compare(o.c.restorableCount, 3, "and it can still be put back");
    }

    // #633: beat grids locked on the player are left out and counted; the
    // box under the actions includes them by their number, and only for the
    // tracks it was ticked for. Their analysis is kept first.
    function test_letThePlayerAnalyseAgainLeavesLockedGrids() {
        const stick = t73();
        compare(stickFixture.lockAnalysedEngineBeatGrids(stick), 5);
        const o = openOn(stick);
        clickPlaylistBox(o.page, "T73 Folder/T73 New");
        waitSettled(o.c);
        const button = findChild(o.page, "letPlayerAnalyseButton");
        const box = findChild(o.page, "includeEditedCheckBox");
        const label = findChild(o.page, "engineAnalysisLabel");
        compare(o.c.editedTickedCount, 3);
        compare(o.c.analysedTickedCount, 0);
        compare(button.enabled, false, "nothing but locked grids: nothing to do unasked");
        compare(box.visible, true);
        compare(box.checked, false, "off by default");
        compare(box.text, "Also Analyse Again 3 Tracks with Locked (Hand-Edited) Beat Grids");
        compare(label.text, "Let the Player Analyse Again leaves 3 ticked tracks alone: their beat grid is locked or "
                + "moved on the player.");
        compare(o.c.engineAnalysisTip, "What was analysed or moved on the player is kept on the stick first, and can be "
                + "put back until the player has analysed the track.");
        verify(waitForPolish(o.page.Window.window));
        compare(box.mapToItem(o.page, 0, 0).x, Theme.pageMargin, "on the page's left line");
        clickOn(box);
        compare(o.c.includeEditedGrids, true);
        compare(button.enabled, true);
        compare(label.text, "Let the Player Analyse Again includes 3 ticked tracks whose beat grid is locked or moved on "
                + "the player.");

        // More locked tracks ticked: the answer was for three.
        clickPlaylistBox(o.page, "T73 Renamed");
        waitSettled(o.c);
        verify(o.c.editedTickedCount > 3, "more of them: " + o.c.editedTickedCount);
        compare(o.c.includeEditedGrids, false, "asked again for another number");
        clickPlaylistBox(o.page, "T73 Renamed");
        waitSettled(o.c);
        compare(o.c.editedTickedCount, 3);
        compare(box.checked, false);
        clickOn(box);

        clickOn(button);
        compare(o.c.stagedCount, 3);
        compare(box.enabled, false, "staged: the choice waits");
        compare(box.checked, true, "and says what is staged");
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        const saved = finished(session, () => session.save(), "marking");
        compare(saved.error, "", JSON.stringify(saved));
        compare(saved.written, 3);
        compare(stickFixture.engineAnalysisRows(stick).analysed, 2, "B04 and B11 only");
        compare(stickFixture.keptEngineAnalyses(stick), 3, "each analysis kept first");
        waitSettled(o.c, "worked out again");
        compare(o.c.restorableCount, 3, "and can be put back");
        compare(box.visible, false, "none left to include");
    }

    // #633: grids Seabass copied, locked on the player since. The page and
    // the summary say they are not kept; what was kept at the copy stays.
    function test_aLockedCopyOfRekordboxsGridIsSaidNotToBeKept() {
        const stick = t73();
        const o = openOn(stick);
        const session = copyT73New(o);
        // Every analysed row, of which T73 New's three are ticked.
        compare(stickFixture.lockAnalysedEngineBeatGrids(stick), 5);
        o.c.load(o.page.rekordboxPath, o.page.enginePath);
        tryVerify(() => o.c.loaded && !o.c.loading, 120000, "the libraries are read again");
        waitSettled(o.c);
        compare(o.c.tickedCount, 3, "the ticks stay");
        compare(o.c.editedTickedCount, 3);
        const label = findChild(o.page, "engineAnalysisLabel");
        verify(label.text.endsWith(" Not kept for putting back: 3 beat grids Seabass wrote."), label.text);
        verify(label.text.split(". ").length <= 4, "four sentences at most: " + label.text);
        verify(o.c.engineAnalysisTip.indexOf("copy it from rekordbox again") > 0, o.c.engineAnalysisTip);
        verify(o.c.engineAnalysisTip.indexOf("is kept on the stick first") < 0, o.c.engineAnalysisTip);
        clickOn(findChild(o.page, "includeEditedCheckBox"));
        clickOn(findChild(o.page, "letPlayerAnalyseButton"));
        compare(o.c.stagedCount, 3);
        const saved = finished(session, () => session.save(), "marking");
        compare(saved.error, "", JSON.stringify(saved));
        compare(saved.written, 3);
        const notes = String(saved.notes);
        verify(notes.indexOf("3 tracks are left for the player to analyse whose beat grids Seabass wrote") >= 0, notes);
        compare(notes.split("Seabass wrote").length, 2, "said once for all three: " + notes);
        compare(stickFixture.keptEngineAnalyses(stick), 3, "the player's own from before the copy stay");
    }

    // #633: copied, then the grid of N1 moved on the player, then copied
    // again, which leaves that grid and writes N1's waveform. The page says
    // its grid is kept, and it is: analysed again and restored, N1 has it.
    function test_aGridMovedBeforeAWaveformCopyIsKept() {
        const stick = t73();
        const o = openOn(stick);
        const session = copyT73New(o);
        const save = (button, count, what) => {
            clickOn(findChild(o.page, button));
            compare(o.c.stagedCount, count, what);
            const saved = finished(session, () => session.save(), what);
            compare(saved.error, "", JSON.stringify(saved));
            compare(saved.written, count, JSON.stringify(saved));
            waitSettled(o.c, "worked out again after " + what);
            tryVerify(() => !findChild(o.page, "writeProgressDialog").visible, 10000, "the save's progress is gone");
            return saved;
        };
        const moved = stickFixture.moveEngineGridAndDropOverviewFile(stick, 13);
        // A grid begins before the track does; -1 says it could not be moved.
        verify(moved !== -1, "N1's grid is moved, and its overview file gone: " + moved);
        o.c.load(o.page.rekordboxPath, o.page.enginePath);
        tryVerify(() => o.c.loaded && !o.c.loading, 120000, "the libraries are read again");
        waitSettled(o.c);
        compare(o.c.tracksToWrite, 1, "N1's waveform only");
        save("stageButton", 1, "the second copy");
        compare(stickFixture.engineGridStart(stick, 13), moved, "the moved grid is left");
        compare(o.c.restorableCount, 3, "all three can be put back");
        // As an older Seabass recorded it: Restore does not offer N1.
        verify(stickFixture.forgetMovedGridInKept(stick, "Contents/Seabass Test/T73/T73-N1-click-48k-120bpm.flac"));
        o.c.load(o.page.rekordboxPath, o.page.enginePath);
        tryVerify(() => o.c.loaded && !o.c.loading, 120000, "the libraries are read once more");
        waitSettled(o.c);
        compare(o.c.restorableCount, 2, "N1's grid was moved on the player");
        verify(findChild(o.page, "engineAnalysisLabel").text.indexOf(
                   "2 can be put back, the rest changed on the player since.") > 0,
               findChild(o.page, "engineAnalysisLabel").text);
        compare(o.c.editedTickedCount, 1);
        compare(findChild(o.page, "engineAnalysisLabel").text.indexOf("Not kept"), -1);
        verify(o.c.engineAnalysisTip.indexOf("is kept on the stick first") > 0, o.c.engineAnalysisTip);
        clickOn(findChild(o.page, "includeEditedCheckBox"));
        const marked = save("letPlayerAnalyseButton", 3, "the marking");
        compare(String(marked.notes).indexOf("not kept"), -1, marked.notes);
        save("restoreButton", 3, "the restore");
        compare(stickFixture.engineGridStart(stick, 13), moved, "the grid the DJ moved is back");
    }

    // #633: locked in a player between staging and saving. The save reads
    // the rows again, leaves them alone and names them.
    function test_aGridLockedAfterStagingIsLeftAlone() {
        const stick = t73();
        const o = openOn(stick);
        for (let i = 0; i < o.c.tracks.count; ++i) {
            o.c.setTicked(o.c.tracks.get(i).rekordboxId, true);
        }
        waitSettled(o.c);
        compare(o.c.editedTickedCount, 0);
        compare(findChild(o.page, "includeEditedCheckBox").visible, false, "no such grid, no box");
        clickOn(findChild(o.page, "letPlayerAnalyseButton"));
        compare(o.c.stagedCount, 5, "every analysed track");
        compare(stickFixture.lockAnalysedEngineBeatGrids(stick), 5);
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        const saved = finished(session, () => session.save(), "marking");
        compare(saved.error, "", JSON.stringify(saved));
        compare(saved.skipped, 5, JSON.stringify(saved));
        const notes = String(saved.notes);
        compare(notes.split("left alone").length, 2, "one note for all five: " + notes);
        verify(notes.indexOf("5 tracks were left alone") >= 0 && notes.indexOf(" and 2 more. ") > 0, notes);
        compare(stickFixture.engineAnalysisRows(stick).analysed, 5, "every analysis is still there");
        compare(stickFixture.keptEngineAnalyses(stick), 0);
    }

    // A rekordbox track with no Engine row: the row says so, and the page
    // asks for the libraries to be synced first, with a link to Sync.
    function test_tracksNotInTheEngineLibrary() {
        const stick = t73();
        compare(stickFixture.removeEngineTracks(stick, [1, 2]), 2, "B07 and B08 leave the Engine library");
        const o = openOn(stick);
        waitSettled(o.c);
        compare(o.c.matchedCount, 9);
        compare(o.c.notInEngineShown, 2);
        const label = findChild(o.page, "notInEngineLabel");
        compare(label.visible, true);
        compare(label.text, "2 tracks here are not in the Engine DJ library yet, so nothing can be copied to them. "
                + "Sync the libraries first with <a href=\"sync\">Sync after rekordbox Export</a>, which also copies "
                + "their beat grids and waveforms as it adds them when both are switched on in Preferences, or come "
                + "back here once the libraries are in step.");
        compare(row(o.c, b07).matched, false);
        compare(row(o.c, b07).note, "Not in the Engine DJ library yet: sync the libraries first");
        o.c.setTicked(b07, true);
        compare(o.c.tickedCount, 0, "it cannot be ticked");
        let asked = null;
        o.page.rekordboxExportSyncRequested.connect((stickLabel, rekordboxPath) => { asked = [stickLabel, rekordboxPath]; });
        label.linkActivated("sync");
        compare(JSON.stringify(asked), JSON.stringify(["TESTSHARK", stick + "/PIONEER"]), "the link asks for Sync");
        verify(waitForPolish(o.page.Window.window));
        if (screenshotDir) {
            grabImage(o.page).save(screenshotDir + "/BeatGridsWaveformsPage-not-in-engine.png");
        }
        showPlaylist(o.page, "T73 Order");
        compare(o.c.notInEngineShown, 2, "B07 and B08 are in T73 Order");
        showPlaylist(o.page, "T73 Folder/T73 New");
        compare(o.c.notInEngineShown, 0);
        compare(label.visible, false, "a list with none says nothing");
        showPlaylist(o.page, "T73 Renamed");
        verify(waitForPolish(o.page.Window.window));
        compare(o.c.notInEngineText, "");
    }

    // A stick whose export.pdb and OneLibrary list one playlist apart, as
    // rekordbox left WHALESHARK2's (#338): the page shows the playlist as
    // OneLibrary lists it, which is what the players read, then what only
    // export.pdb lists. Every track the two list apart is a conflict in
    // that playlist: nothing is copied from its row there, whichever list
    // is right. Where the two agree, the same track is copied as ever.
    function test_aPlaylistTheTwoCatalogsListApart() {
        const stick = t73();
        const both = stickFixture.plantPlaylist(stick, "Lists Apart", ["rekordbox", "onelibrary", "engine"], 2);
        compare(both.length, 2);
        // The same first two, then two more.
        const spare = stickFixture.plantPlaylist(stick, "Spare", ["rekordbox", "onelibrary", "engine"], 4);
        compare(spare.length, 4);
        verify(stickFixture.addOneLibraryRow(stick, "Lists Apart", spare[2]), "only OneLibrary lists a third");
        verify(stickFixture.addRekordboxRow(stick, "Lists Apart", spare[3]), "only export.pdb lists a fourth");
        const fresh = stickFixture.addOneLibraryOnlyRow(stick, "Lists Apart", spare[0], "/Contents/Fresh/01 Fresh.mp3");
        verify(fresh.length > 0, "OneLibrary lists first a file export.pdb has no row for");
        const o = openOn(stick);
        waitSettled(o.c);
        // The playlist box counts the tracks All tracks lists, not the
        // OneLibrary-only rows only a playlist shows.
        compare(o.c.totalTrackCount, o.c.tracks.count, "All tracks counts the rows it lists");
        o.c.shownPlaylist = "Lists Apart";
        waitSettled(o.c);
        const rows = [];
        for (let i = 0; i < o.c.tracks.count; ++i) {
            rows.push(o.c.tracks.get(i));
        }
        compare(rows.length, 5, "OneLibrary's four in its order, then export.pdb's own: "
                + JSON.stringify(rows.map(r => [r.rekordboxId, r.title])));
        compare(o.c.playlistTrackCounts["Lists Apart"], 5);
        compare(rows[0].rekordboxId, "onelibrary:" + fresh, "the fresh copy is OneLibrary's row");
        for (const i of [1, 2]) {
            compare(rows[i].conflict, false, "row " + i + " is listed by both");
            compare(rows[i].matched, true);
        }
        for (const i of [0, 3, 4]) {
            const r = rows[i];
            compare(r.conflict, true, "row " + i + " is listed by one catalog only");
            compare(r.state, "Lists differ");
            compare(r.stateTone, "warn");
            compare(r.note, "rekordbox's two lists on this stick do not agree on this track. Export the playlist "
                    + "from rekordbox again, then copy.");
            compare(r.stateTip, r.note);
            // Row 0 has no Engine match, which refuses it as well; the
            // other two are matched, so the conflict alone refuses them.
            if (i !== 0) {
                compare(r.matched, true, "row " + i);
            }
            o.c.setTicked(r.rekordboxId, true);
        }
        compare(rows[0].matched, false, "export.pdb has no row of the fresh copy");
        compare(rows[3].matched, true);
        compare(rows[4].matched, true);
        compare(o.c.tickedCount, 0, "no conflict is ticked");
        compare(o.c.notInEngineShown, 0, "a conflict is not said to be missing from Engine");
        clickPlaylistBox(o.page, "Lists Apart");
        compare(o.c.tickedCount, 2, "the box ticks the two both list");
        for (const i of [1, 2]) {
            compare(row(o.c, rows[i].rekordboxId).ticked, true);
        }
        // In Spare both list the same four: no conflict, and the box
        // ticks all four.
        o.c.shownPlaylist = "Spare";
        waitSettled(o.c);
        compare(o.c.tracks.count, 4);
        for (let i = 0; i < o.c.tracks.count; ++i) {
            compare(o.c.tracks.get(i).conflict, false, "Spare row " + i);
        }
        o.c.setPlaylistTicked("Spare", true);
        compare(o.c.tickedCount, 4, "the box ticks all of Spare");
        // Back in Lists Apart, the two conflict rows Spare ticked show a
        // box that can untick them, and once unticked one that is off.
        o.c.shownPlaylist = "Lists Apart";
        waitSettled(o.c);
        const ticked3 = rows[3].rekordboxId;
        const ticked4 = rows[4].rekordboxId;
        compare(row(o.c, ticked3).conflict, true);
        compare(row(o.c, ticked3).ticked, true, "ticked in Spare");
        const box3 = findChild(delegateInView(o.page, ticked3), "selectCheckBox");
        compare(box3.enabled, true, "a ticked conflict row's box can untick it");
        clickOn(box3);
        compare(row(o.c, ticked3).ticked, false, "a conflict row can be unticked");
        compare(o.c.tickedCount, 3);
        o.c.setTicked(ticked3, true);
        compare(row(o.c, ticked3).ticked, false, "and not ticked again");
        compare(o.c.tickedCount, 3);
        compare(findChild(delegateInView(o.page, ticked3), "selectCheckBox").enabled, false,
                "an unticked conflict row's box is off");
        compare(findChild(delegateInView(o.page, rows[1].rekordboxId), "selectCheckBox").enabled, true,
                "a row both list keeps its box");
        // Unticking the playlist's box clears its conflict rows too, so the
        // box never reads Unchecked beside a ticked row.
        compare(row(o.c, ticked4).ticked, true);
        o.c.setPlaylistTicked("Lists Apart", false);
        compare(row(o.c, ticked4).ticked, false);
        compare(o.c.tickedCount, 0);
        compare(o.c.playlistCheckState("Lists Apart"), Qt.Unchecked);
        o.c.setPlaylistTicked("Spare", true);
        compare(o.c.tickedCount, 4);
        // All tracks shows export.pdb's tracks, none in conflict: the
        // fresh copy is shown in its playlist only.
        o.c.shownPlaylist = "";
        waitSettled(o.c);
        for (let i = 0; i < o.c.tracks.count; ++i) {
            const r = o.c.tracks.get(i);
            compare(r.conflict, false, "All tracks row " + r.title);
            verify(r.rekordboxId !== "onelibrary:" + fresh, "the fresh copy is not in All tracks");
        }
    }

    // export.pdb with two track rows of one file, the playlist naming the
    // second: OneLibrary's entry of the file maps to that row, so the
    // playlist lists the file once, in no conflict (#338).
    function test_aFileWithTwoRekordboxRowsIsListedOnce() {
        const stick = t73();
        const files = stickFixture.plantPlaylist(stick, "Twice", ["rekordbox", "onelibrary", "engine"], 2);
        compare(files.length, 2);
        verify(stickFixture.duplicateRekordboxRowInPlaylist(stick, "Twice", files[0]), "a second row for the first file");
        const o = openOn(stick);
        waitSettled(o.c);
        o.c.shownPlaylist = "Twice";
        waitSettled(o.c);
        const titles = [];
        for (let i = 0; i < o.c.tracks.count; ++i) {
            titles.push([o.c.tracks.get(i).rekordboxId, o.c.tracks.get(i).title, o.c.tracks.get(i).conflict]);
        }
        compare(o.c.tracks.count, 2, "each file once: " + JSON.stringify(titles));
        compare(o.c.playlistTrackCounts["Twice"], 2);
        for (let i = 0; i < o.c.tracks.count; ++i) {
            compare(o.c.tracks.get(i).conflict, false, "row " + i);
        }
    }

    // What is staged holds no copy of rekordbox's analysis: the save reads
    // it again, and a track whose analysis changed in rekordbox since the
    // preview is skipped, saying so, never written with what the page did
    // not show.
    function test_aSaveWritesOnlyWhatThePreviewShowed() {
        const stick = t73();
        const o = openOn(stick);
        clickPlaylistBox(o.page, "T73 Folder/T73 New");
        waitSettled(o.c);
        compare(o.c.tracksToWrite, 3);
        clickOn(findChild(o.page, "stageButton"));
        compare(o.c.stagedCount, 3);
        verify(stickFixture.removeRekordboxBeatGridFile(stick, n1), "N1's beat grid leaves rekordbox's export");
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        const saved = finished(session, () => session.save(), "the copy");
        compare(saved.error, "", JSON.stringify(saved));
        compare(saved.skipped, 1, "N1 is skipped: " + JSON.stringify(saved));
        compare(stickFixture.keptEngineAnalyses(stick), 2, "and its row untouched, nothing kept of it");
        compare(o.c.lastSaveTracks, 2);
    }

    // Back from Sync after Rekordbox Export, whose save put the missing
    // tracks into the Engine library: the page reads the libraries again
    // when it is in front again (reloadIfStale(), StackView.onActivated),
    // and keeps the ticks of the tracks that can still be ticked. Without
    // another page's save it reads nothing again.
    function test_backFromAnotherPagesSaveReadsAgain() {
        const stick = t73();
        const db = stick + "/Engine Library/Database2/m.db";
        verify(stickFixture.copyFile(db, db + ".all"));
        compare(stickFixture.removeEngineTracks(stick, [1, 2]), 2, "B07 and B08 leave the Engine library");
        const o = openOn(stick);
        waitSettled(o.c);
        compare(o.c.notInEngineShown, 2);
        o.c.setTicked(b04, true);
        o.c.setTicked(b12, true);
        compare(o.c.tickedCount, 2);
        o.c.reloadIfStale();
        compare(o.c.loading, false, "nothing saved meanwhile: nothing read again");

        // Another page's save: the rows are back in the Engine library.
        verify(stickFixture.moveFile(db + ".all", db));
        verify(stickFixture.touch(db));
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        session.saveFinished({written: 2, total: 2, unit: "tracks", verb: "synced", cancelled: false, error: "",
                              skipped: 0});
        waitSettled(o.c);
        compare(o.c.notInEngineShown, 2, "not read again behind another page");
        o.c.reloadIfStale();
        tryVerify(() => o.c.loaded && !o.c.loading && o.c.notInEngineShown === 0, 120000,
                  "read again: every track is in both libraries " + o.c.notInEngineShown);
        compare(o.c.matchedCount, 11);
        compare(row(o.c, b07).matched, true);
        compare(o.c.tickedCount, 2, "the ticks stay");
        verify(o.c.isTicked(b04) && o.c.isTicked(b12));
        waitSettled(o.c);
        compare(findChild(o.page, "notInEngineLabel").visible, false);
    }

    // A lost ledger: the ticked tracks already the same go into the next
    // copy's record with the ones it copies, as the command line records
    // them, so the grids Seabass wrote are not taken for the player's.
    function test_aLostLedgerLearnsTheTracksAlreadyTheSame() {
        const stick = t73();
        const o = openOn(stick);
        copyT73New(o);
        const ledgerFile = stick + "/Seabass/beat-grids.tsv";
        const ledgerLines = () => stickFixture.readText(ledgerFile).split("\n").filter(line => line.length > 0);
        compare(ledgerLines().length, 1 + 3);
        verify(stickFixture.moveFile(ledgerFile, ledgerFile + ".lost"));
        verify(o.c.ledgerWarning.length === 0, "a missing ledger is no warning");
        clickPlaylistBox(o.page, "");
        waitSettled(o.c);
        compare(o.c.tickedCount, 11);
        compare(o.c.tracksToWrite, 8, "the 3 copied before are already the same");
        clickOn(findChild(o.page, "stageButton"));
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        const saved = finished(session, () => session.save(), "the copy");
        compare(saved.error, "", JSON.stringify(saved));
        compare(saved.written, 8);
        compare(ledgerLines().length, 1 + 11, "the record has the 8 copied and the 3 already the same");
    }

    // One left line at the narrowest width the page is laid out for, the
    // title and the row's marks never on top of each other, and a picture
    // of it with a playlist shown and some tracks ticked.
    function test_layoutAtTheNarrowestWidth() {
        const o = openOn(t73(), {width: 720, height: 760});
        showPlaylist(o.page, "T73 Renamed");
        o.c.setTicked(b01, true);
        o.c.setTicked(b04, true);
        o.c.setTicked(b12, true);
        waitSettled(o.c);
        verify(waitForPolish(o.page.Window.window), "the page is laid out");
        const body = findChild(o.page, "pageBody");
        const left = body.mapToItem(o.page, 0, 0).x;
        compare(left, Theme.pageMargin);
        for (const name of ["introLabel", "trackList", "breadcrumb"]) {
            compare(findChild(o.page, name).mapToItem(o.page, 0, 0).x, left, name + " is on the page's left line");
        }
        const box = findChild(findChild(o.page, "gridsCheckBox"), "seabassCheckIndicator");
        compare(box.mapToItem(o.page, 0, 0).x, left, "the first box itself is on the left line");
        for (const name of ["gridsCheckBox", "waveformsCheckBox", "overwriteCheckBox"]) {
            verifyBoxLabelGap(o.page, name);
        }
        verifyRowsAlike(o.page, [b01, b02, b04, b12], "720 px, three ticked");

        const list = findChild(o.page, "trackList");
        for (const id of [b01, b02, b04, b12]) {
            const delegate = delegateInView(o.page, id);
            const title = findChild(delegate, "rowTitle");
            const bpm = findChild(delegate, "bpmLabel");
            const titleRight = title.mapToItem(delegate, title.width, 0).x;
            verify(titleRight <= bpm.mapToItem(delegate, 0, 0).x,
                   id + ": the title (to " + titleRight + ") stops before the tempo");
            const badge = findChild(delegate, "stateBadge");
            verify(badge.mapToItem(delegate, badge.width, 0).x <= bpm.mapToItem(delegate, 0, 0).x,
                   id + ": the label stops before the tempo");
            verify(delegate.mapToItem(list, delegate.width, 0).x <= list.width, id + ": the row fits the list");
        }
        if (screenshotDir) {
            grabImage(o.page).save(screenshotDir + "/BeatGridsWaveformsPage.png");
        }

        // At the narrowest width the three boxes still share one line, each
        // whole and inside the page.
        const options = findChild(o.page, "optionsRow");
        const names = ["gridsCheckBox", "waveformsCheckBox", "overwriteCheckBox"];
        const first = findChild(o.page, names[0]);
        for (let i = 1; i < names.length; ++i) {
            const box = findChild(o.page, names[i]);
            compare(box.y, first.y, names[i] + " is on the first box's line");
            verify(box.x + box.width <= options.width, names[i] + " fits the page");
            verifyBoxLabelGap(o.page, names[i]);
        }
    }

    // The state badges are bounded by their row's title column (`room`,
    // the Flow they sit in), and their widths in turn are part of what
    // that column asks the row for: a loop, if the row gave the column
    // less when it asked for less. It does not, and this says so: at the
    // narrowest width, on a Mac-sized font, each change of the page's
    // width moves `room` at most once, `room` is the title column's
    // width as the row laid it out, and nothing moves afterwards.
    // The anonymized library: its export has no waveform for the analysed
    // rows, and the preview of every track is timed for the report.
    function test_anonymizedLibraryHasNoWaveforms() {
        const stick = stickFixture.stickCopy(fixture("anonymized_library"));
        verify(stick.length > 0);
        const o = openOn(stick);
        compare(o.c.matchedCount, 1161);
        const started = Date.now();
        waitSettled(o.c, "every track of All tracks is worked out");
        console.log("Beat Grids & Waveforms: preview of " + o.c.tracks.count + " tracks took "
                    + (Date.now() - started) + " ms");
        let analysed = 0;
        let keptForCues = 0;
        for (let i = 0; i < o.c.tracks.count; ++i) {
            const r = o.c.tracks.get(i);
            if (r.matched && r.gridState === "Replaces Engine's") {
                ++analysed;
                compare(r.waveformState, "No waveform in rekordbox", r.title);
            } else if (r.matched && r.gridState === "Beat grid left out") {
                ++keptForCues;
            }
        }
        // Three of the 188 analysed have cue points their new grid would strand.
        compare(analysed, 185);
        compare(keptForCues, 3);
    }

    // What the preview's bar did, noted as it happens: the work can begin
    // and end between two looks of the test.
    function watchBar(bar) {
        const words = findChild(bar, "currentItemLabel");
        const seen = {worked: false, shown: false, opacityWhenDone: -1, words: words};
        seen.again = () => {
            seen.worked = bar.active;
            seen.shown = words.visible;
            seen.opacityWhenDone = -1;
        };
        words.visibleChanged.connect(() => seen.shown = seen.shown || words.visible);
        bar.activeChanged.connect(() => {
            if (bar.active) {
                seen.worked = true;
                seen.shown = seen.shown || words.visible;
            } else {
                Qt.callLater(() => seen.opacityWhenDone = bar.opacity);
            }
        });
        seen.again();
        return seen;
    }

    // While the page works through the tracks, its bar says what it does
    // (#135): it converts rekordbox's waveforms and beat grids, to see what
    // syncing them would change. Only a preview runs under this bar (a
    // save has its own dialog), so it never says it is writing.
    function test_theProgressSaysWhatThePageDoes() {
        const stick = stickFixture.stickCopy(fixture("anonymized_library"));
        verify(stick.length > 0);
        let bar = null;
        let seen = null;
        const o = openOn(stick, {}, page => {
            bar = findChild(page, "previewProgress");
            verify(bar !== null);
            seen = watchBar(bar);
        });
        tryVerify(() => seen.worked && seen.shown, 30000, "the bar and its words show while the tracks are worked out");
        if (screenshotDir) {
            grabImage(o.page).save(screenshotDir + "/BeatGridsWaveformsPage-progress.png");
        }
        const wanted = "Converting waveform and beat grid data to check what syncing would change...";
        const words = seen.words;
        compare(words.text, wanted);
        verify(!/copying|writ|saving/i.test(words.text), "a preview never reads as a write: " + words.text);
        waitSettled(o.c);

        // With one of the two parts ticked, the words name only that one.
        // Each box change works the tracks out again, under the same bar.
        seen.again();
        clickOn(findChild(o.page, "gridsCheckBox"));
        compare(o.c.grids, false);
        tryVerify(() => seen.worked && seen.shown, 30000, "the tracks are worked out again");
        compare(words.text, "Converting waveform data to check what syncing would change...");
        waitSettled(o.c);
        clickOn(findChild(o.page, "gridsCheckBox"));
        seen.again();
        clickOn(findChild(o.page, "waveformsCheckBox"));
        compare(o.c.grids, true);
        compare(o.c.waveforms, false);
        tryVerify(() => seen.worked && seen.shown, 30000, "the tracks are worked out again");
        compare(words.text, "Converting beat grid data to check what syncing would change...");
        // Done, it fades out rather than vanishing.
        tryVerify(() => !bar.active, 30000, "the preview is done");
        tryVerify(() => seen.opacityWhenDone >= 0, 30000, "its opacity right then is noted");
        verify(seen.opacityWhenDone > 0, "still fading: " + seen.opacityWhenDone);
        tryVerify(() => !bar.visible, 10000, "then gone");
        waitSettled(o.c);
    }

    // Scrolling the tracks folds the header's explanation away (the
    // intro and the experimental note) and keeps what is used: the boxes,
    // the summary and its buttons. Back at the top of the list it unfolds
    // (#134; ScrollCollapse, as Clean Up Duplicates and Sync after
    // Rekordbox Export do).
    function test_scrollingFoldsTheIntro() {
        const o = openOn(t73(), {height: 560});
        waitSettled(o.c);
        verify(waitForPolish(o.page.Window.window));
        const list = findChild(o.page, "trackList");
        verify(list.contentHeight > list.height, "the tracks overflow the list: something to scroll");
        const intro = findChild(o.page.header, "introLabel");
        const details = findChild(o.page.header, "headerDetails");
        verify(intro.visible, "the intro shows before any scroll");
        const fullHeader = o.page.header.height;
        // A wheel step at a time, each waited for on the scrolled
        // distance (see tst_RekordboxExportSyncPage's
        // test_scrollingFoldsTheHeader).
        for (let i = 0; i < 10 && (details === null || details.visible); ++i) {
            WheelStep.wheelStep(testCase, list, -120);
        }
        if (screenshotDir) {
            wait(300);
            waitForRendering(o.page);
            grabImage(o.page).save(screenshotDir + "/BeatGridsWaveformsPage-scrolled.png");
        }
        verify(details !== null, "the explanation is one block that folds");
        tryVerify(() => !details.visible, 2000, "scrolling folds the intro away");
        compare(intro.visible, false);
        verify(o.page.header.height <= fullHeader - intro.implicitHeight,
               "folded " + o.page.header.height + ", was " + fullHeader);
        compare(findChild(o.page.header, "summaryRow").visible, false,
                "nothing ticked: the summary's row is gone, gap and all");
        for (const name of ["breadcrumb", "optionsRow", "stageButton", "selectAllButton", "playlistPicker",
                            "summaryLabel"]) {
            const control = findChild(o.page.header, name);
            verify(control.visible, name + " stays");
            const top = control.mapToItem(o.page, 0, 0).y;
            verify(top >= 0 && top + control.height <= o.page.header.height + 0.5,
                   name + " is inside the folded header");
        }
        // The crumb's gap is the one-row header's, folded too.
        const crumb = findChild(o.page.header, "crumbRow");
        const controls = findChild(o.page.header, "controlsRow");
        compare(controls.mapToItem(o.page, 0, 0).y - crumb.mapToItem(o.page, 0, crumb.height).y, Theme.crumbGap,
                "the boxes' row sits the crumb's gap under it");

        list.positionViewAtBeginning();
        tryCompare(o.page.header, "height", fullHeader, 2000, "the header unfolds at the top");
        verify(details.visible && intro.visible);
        verify(findChild(o.page.header, "summaryLabel").visible, "what is ticked shows all along");
    }

    // The boxes, the playlist and the buttons on the ticks share one row
    // where they fit: the boxes on the page's left line, the actions on its
    // right. Where they do not, the actions go onto a line of their own
    // under the boxes, on the left line.
    function test_theControlsShareOneRow() {
        const o = openOn(t73(), {width: 1600});
        waitSettled(o.c);
        verify(waitForPolish(o.page.Window.window));
        const row = findChild(o.page.header, "controlsRow");
        compare(row.oneLine, true, "1600 px: one row");
        const middle = item => item.mapToItem(o.page, 0, item.height / 2).y;
        const grids = findChild(o.page.header, "gridsCheckBox");
        for (const name of ["playlistPicker", "stageButton"]) {
            const item = findChild(o.page.header, name);
            verify(Math.abs(middle(item) - middle(grids)) <= 1, name + " is on the boxes' row");
            verify(item.mapToItem(o.page, 0, 0).x > grids.mapToItem(o.page, grids.width, 0).x,
                   name + " is right of the boxes");
        }
        const stage = findChild(o.page.header, "stageButton");
        compare(stage.mapToItem(o.page, stage.width, 0).x, o.page.width - Theme.pageMargin,
                "the actions end on the page's right line");
        compare(findChild(o.page, "overwriteCheckBox").text, "Overwrite Locked (Hand-Edited) Beat Grids");
        // The selection helpers on a line of their own under the controls,
        // the first one's words on the page's left line.
        const helpers = findChild(o.page.header, "selectButtons");
        verify(helpers.mapToItem(o.page, 0, 0).y >= row.mapToItem(o.page, 0, row.height).y, "under the controls");
        const all = findChild(o.page.header, "selectAllButton");
        compare(all.mapToItem(o.page, all.leftPadding, 0).x, Theme.pageMargin, "Select All's words on the left line");
        for (const name of ["selectUneditedButton", "selectUnanalysedButton", "selectNoneButton"]) {
            const b = findChild(o.page.header, name);
            compare(b.parent, helpers, name + " among them");
            verify(b.flat, name + " is a helper, flat");
        }
        if (screenshotDir) {
            grabImage(o.page).save(screenshotDir + "/BeatGridsWaveformsPage-one-row.png");
        }

        o.page.width = 720;
        verify(waitForPolish(o.page.Window.window));
        compare(row.oneLine, false, "720 px: the actions on a line of their own");
        const options = findChild(o.page.header, "optionsRow");
        const actions = findChild(o.page.header, "actionsRow");
        verify(actions.mapToItem(o.page, 0, 0).y >= options.mapToItem(o.page, 0, options.height).y,
               "the actions are under the boxes");
        compare(actions.mapToItem(o.page, 0, 0).x, Theme.pageMargin, "on the page's left line");
        verify(actions.mapToItem(o.page, actions.width, 0).x <= o.page.width - Theme.pageMargin + 0.5,
               "and inside the page");
        // Stage in the same place as on a wide page: at the right line.
        const stageNarrow = findChild(o.page.header, "stageButton");
        compare(stageNarrow.mapToItem(o.page, stageNarrow.width, 0).x, o.page.width - Theme.pageMargin,
                "Stage ends on the page's right line");
    }

    // #616: in a narrow window the helpers go onto more lines and what is
    // ticked below them, all of it inside the page. One page for all the
    // widths: each stick costs seconds.
    function test_theControlsFitANarrowWindow() {
        const o = openOn(t73());
        clickPlaylistBox(o.page, "T73 Renamed");
        clickPlaylistBox(o.page, "T73 Folder/T73 New");
        closePicker(o.page);
        waitSettled(o.c);
        const ticked = ["introLabel", "gridsCheckBox", "waveformsCheckBox", "overwriteCheckBox", "playlistPicker",
                        "stageButton", "selectAllButton", "selectUneditedButton", "selectUnanalysedButton",
                        "selectNoneButton", "summaryLabel", "tickedPlaylistsLabel", "engineAnalysisLabel",
                        "restoreButton", "letPlayerAnalyseButton"];
        const row = findChild(o.page.header, "selectRow");
        for (const staged of [false, true]) {
            const names = staged ? ticked.concat(["stagedNote"]) : ticked;
            if (staged) {
                clickOn(findChild(o.page, "stageButton"));
                verify(o.c.stagedCount > 0);
            }
            for (const data of NarrowWindow.windows()) {
                const when = data.tag + (staged ? ", staged" : "");
                NarrowWindow.show(testCase, o.page, SystemFontMetrics, data);
                compare(NarrowWindow.settledProblems(testCase, o.page, names, Theme.pageMargin,
                                                     row.fits ? ["summaryLabel"] : []), "", when);
                if (data.width < 620) {
                    compare(row.fits, false, when + ": what is ticked is below the helpers");
                }
                if (!row.fits) {
                    const all = findChild(o.page.header, "selectAllButton");
                    compare(all.mapToItem(o.page, all.leftPadding, 0).x, Theme.pageMargin, when + ": Select All's words");
                    for (const name of ["summaryLabel", "tickedPlaylistsLabel"]) {
                        compare(findChild(o.page.header, name).mapToItem(o.page, 0, 0).x, Theme.pageMargin, when + ": " + name);
                    }
                }
                if (data.width < 620 && screenshotDir) {
                    grabImage(o.page).save(screenshotDir + "/BeatGridsWaveformsPage-narrow-" + data.width
                                           + (data.points > 0 ? "-large" : "") + (staged ? "-staged" : "") + ".png");
                }
            }
        }
    }

    // The grey notes in the header say rather than offer: scrolling the
    // tracks folds them away with the explanation, and leaves the actions
    // beside them.
    function test_scrollingFoldsTheNotes() {
        const o = openOn(t73(), {height: 560});
        copyT73New(o);
        showPlaylist(o.page, "");
        waitSettled(o.c);
        // Waited for by what it shows, not by an idle layout: the save's
        // toast is still animating, and on a slow runner (Tumbleweed,
        // 2026-11-25) the page was not idle within waitForPolish's 5 s.
        const label = findChild(o.page.header, "engineAnalysisLabel");
        const restore = findChild(o.page.header, "restoreButton");
        tryVerify(() => label.visible && label.height > 0 && label.text.length > 0, 10000,
                  "the note shows before any scroll");
        verify(restore.visible);
        const list = findChild(o.page, "trackList");
        const details = findChild(o.page.header, "headerDetails");
        for (let i = 0; i < 10 && details.visible; ++i) {
            WheelStep.wheelStep(testCase, list, -120);
        }
        tryVerify(() => !details.visible, 2000, "scrolling folds the intro away");
        // The fold's end is a binding, the heights are the layout's: it
        // gives the note its folded height at its next pass, which under
        // load came after the check (#169, 0.17 px read for 0). Waited
        // for by the value, as above, not by an idle layout.
        tryCompare(label, "height", 0, 2000, "the note folds with it");
        compare(label.opacity, 0);
        compare(findChild(o.page.header, "leftAloneLabel").visible, false);
        verify(restore.visible, "the actions stay");
        tryVerify(() => {
            const top = restore.mapToItem(o.page, 0, 0).y;
            return top >= 0 && top + restore.height <= o.page.header.height + 0.5;
        }, 2000, "inside the folded header");

        list.positionViewAtBeginning();
        tryVerify(() => details.visible && label.height > 0 && label.opacity === 1, 2000, "the note unfolds at the top");
    }

    // The edge states, each with its own sentence.
    function test_engine1xLibrary() {
        const stick = t73();
        // Engine 1.x keeps m.db at the library's root.
        verify(stickFixture.moveFile(stick + "/Engine Library/Database2/m.db", stick + "/Engine Library/m.db"));
        const o = openOn(stick);
        compare(o.c.engineTooOld, true);
        compare(findChild(o.page, "engineTooOldLabel").visible, true);
        compare(findChild(o.page, "playlistPicker").visible, false, "nothing to tick");
        compare(findChild(o.page, "trackList").visible, false);
        compare(findChild(o.page, "optionsRow").visible, false);
        compare(findChild(o.page, "summaryRow").visible, false);
    }

    function test_unreadableLedgerIsSaid() {
        const stick = t73();
        verify(stickFixture.makeDirectory(stick + "/Seabass"));
        verify(stickFixture.writeText(stick + "/Seabass/beat-grids.tsv", "not a ledger\n"));
        const o = openOn(stick);
        waitSettled(o.c);
        const label = findChild(o.page, "ledgerWarningLabel");
        compare(label.visible, true);
        verify(label.text.indexOf("Seabass's record of the beat grids it copied before cannot be read") === 0,
               label.text);
    }

    function test_readOnlyStickTicksNothing() {
        const o = openOn(t73(), {stickReadOnly: true});
        waitSettled(o.c);
        compare(findChild(o.page, "readOnlyLabel").visible, true);
        compare(playlistRow(o.page, "T73 Renamed").checkEnabled, false);
        compare(findChild(o.page, "gridsCheckBox").enabled, false);
        o.c.setPlaylistTicked("T73 Renamed", true);
        waitSettled(o.c);
        compare(findChild(o.page, "stageButton").enabled, false, "a read-only stick takes no copy");
        compare(findChild(playlistRow(o.page, "T73 Renamed"), "playlistRowCheck").ToolTip.text,
                "This stick is mounted read-only", "a playlist's box says why it is off");
    }

    // Each thing that turns a playlist's box off has its own sentence; a
    // playlist with nothing to tick says so first, staged or not, since
    // unstaging would not change it.
    function test_aPlaylistBoxSaysWhyItIsOff() {
        const o = openOn(t73());
        waitSettled(o.c);
        const nothing = "Nothing here to copy: only tracks in the Engine DJ library can be ticked";
        compare(o.page.boxOffReason(0, false, "", false, false), nothing);
        compare(o.page.boxOffReason(0, false, "", true, false), nothing, "staged, still nothing here");
        compare(o.page.boxOffReason(0, true, "Sync Cue Points", true, true), nothing);
        compare(o.page.boxOffReason(3, true, "", true, false), "Saving changes: wait until it is done");
        compare(o.page.boxOffReason(3, false, "Sync Cue Points", false, false),
                "Unsaved changes on Sync Cue Points for this stick: save or discard them there first");
        compare(o.page.boxOffReason(3, false, "", true, false), "Unstage to change what is copied");
        compare(o.page.boxOffReason(3, false, "", false, true), "This stick is mounted read-only");
        compare(o.page.boxOffReason(3, false, "", false, false), "", "nothing turns it off: its own words");
        // Wired to the page: a box on, then off with a batch staged.
        const box = () => findChild(playlistRow(o.page, "T73 Renamed"), "playlistRowCheck");
        compare(box().ToolTip.text, "No tracks of this playlist are ticked. Click to tick them all.");
        clickPlaylistBox(o.page, "T73 Renamed");
        waitSettled(o.c);
        closePicker(o.page);
        clickOn(findChild(o.page, "stageButton"));
        verify(o.c.stagedCount > 0);
        compare(box().ToolTip.text, "Unstage to change what is copied");
        closePicker(o.page);
        clickOn(findChild(o.page, "stageButton"));
        compare(o.c.stagedCount, 0);
    }

    // ---- the rows' waveforms ---------------------------------------------

    function rowWaveformOf(delegate) {
        const view = findChild(delegate, "rowSourceWaveform");
        verify(view !== null, "the row has a waveform slot");
        return view;
    }
    // A waveform's columns as a string, to tell one track's from another's.
    function columnsKey(analysis) {
        if (!analysis || analysis.ready !== true || !analysis.columns) {
            return "";
        }
        return Array.from(new Uint8Array(analysis.columns)).join(",");
    }

    // A row shows rekordbox's waveform with its beat grid as lines; a row
    // whose track rekordbox has no analysis of (its .DAT taken off) shows
    // none and offers no click. The waveform is lower than the row's text,
    // so the row is no taller for it. A click on it opens the zoomed
    // popup with that track loaded, and ticks nothing.
    Component {
        id: opacityRecorder
        Connections {
            property var seen: []
            function onOpacityChanged() {
                seen.push(target.opacity);
            }
        }
    }

    // Puts an opacityRecorder on every row waveform the list makes.
    Component {
        id: rowWatcher
        Connections {
            property var views: []
            property var recorders: []
            function onChildrenChanged() {
                for (const child of target.children) {
                    const view = testCase.findChild(child, "rowSourceWaveform");
                    if (view !== null && views.indexOf(view) < 0) {
                        views.push(view);
                        recorders.push(testCase.createTemporaryObject(opacityRecorder, testCase, {target: view}));
                    }
                }
            }
        }
    }

    // A row's state is blended in when its check comes back, not switched
    // on, as its waveform is: an option changed puts the rows back to
    // "Checking", and the state that then arrives passes through values in
    // between. A row built with its state worked out shows it at once.
    // A row's waveform is blended in when its read comes back, not
    // switched on: on its way to fully drawn it passes through values in
    // between. The row's answer is taken away and handed back, which is
    // what a read coming back does.
    // Engine's waveform opens only where Engine's audio file is on the
    // stick, as rekordbox's does: no hand, no popup, for a file gone.
    // A row built again for a track whose waveform was read before (the
    // list built anew, a row scrolled back to) shows it at once: the fade
    // is for an answer arriving, not one already there.
    // The popup opened from a row, with the real player loading the track
    // as it opens (its length and detail arriving after): every tile in
    // view has its ruler lane on screen, opened and at every zoom
    // (Sebastian's screenshot 2026-11-21, a tile without its lane).
    function verifyPopupLanes(popup, why) {
        const a = findChild(popup.contentItem, "zoomArea");
        const s = findChild(popup.contentItem, "waveformStrip");
        const image = grabImage(testCase);
        const lane = popup.laneHeight;
        verify(lane >= 12, why + ": a lane, " + lane);
        const level = (x, y) => {
            const p = a.mapToItem(null, x, y);
            const q = testCase.mapFromItem(null, p.x, p.y);
            const c = PixelScale.pixel(image, testCase, q.x, q.y);
            return c.r + c.g + c.b;
        };
        const median = (values) => values.sort((x, y) => x - y)[Math.floor(values.length / 2)];
        let checked = 0;
        for (let i = 0; i < s.children.length; ++i) {
            const tile = s.children[i];
            if (tile.objectName !== "zoomTile") {
                continue;
            }
            // Only the track's own stretch has a lane: not before 0:00.
            const from = Math.max(0, Math.ceil(popup.stripX + tile.x), Math.ceil(popup.stripX));
            const to = Math.min(a.width, Math.floor(popup.stripX + tile.x + tile.width),
                                Math.floor(popup.stripX + popup.durationMs * popup.pxPerMs));
            if (to - from < 64) {
                continue;
            }
            const laneRow = [];
            const bandRow = [];
            for (let x = from + 1; x < to - 1; ++x) {
                laneRow.push(level(x, Math.round(lane / 2)));
                bandRow.push(level(x, lane + 2));
            }
            // The ground is the text colour faintly over the background:
            // lighter on a dark theme, darker on a light one.
            verify(tile.beatTicks.length > 0, why + ": tile " + tile.tile + " has its beat marks");
            const ground = Math.abs(median(laneRow) - median(bandRow));
            verify(ground > 0.06, why + ": tile " + tile.tile + " (x " + from + " to " + to
                   + ") has its lane's ground, " + ground.toFixed(3));
            ++checked;
        }
        verify(checked > 0, why + ": tiles in view");
    }
    function o_window() { return testCase.Window.window; }
    function lanesOfAPopupFromARow(popup, view) {
        clickOn(view);
        tryCompare(popup, "opened", true, 10000);
        tryVerify(() => popup.durationMs > 0, 10000);
        wait(800);
        verifyPopupLanes(popup, "opened");
        for (const level of [0.1, 0.3, 0.5, 0.7, 0.9, 0.6, 0.2]) {
            popup.zoomToLevel(level);
            waitForPolish(o_window());
            wait(400);
            verifyPopupLanes(popup, "level " + level);
        }
        popup.close();
        tryCompare(popup, "visible", false);
    }

    // A row's read is the track's it was asked for and lands on that row
    // only: B01's read, under way when its row is replaced by another
    // playlist's B07 in the same place, is kept for B01 and never drawn on
    // B07's row. The other rows of the playlist left before their turn are
    // never read.
    // A page with T73 New shown and only its three rows read. Every track
    // is listed at first, and its row read: the libraries are read again
    // with only T73 New shown, which forgets what was read.
    function openOnT73NewOnly() {
        const o = openOn(t73());
        waitSettled(o.c);
        showPlaylist(o.page, "T73 Folder/T73 New");
        o.c.load(o.page.rekordboxPath, o.page.enginePath);
        tryVerify(() => o.c.loaded && !o.c.loading, 120000, "the libraries are read again");
        waitSettled(o.c);
        compare(o.c.shownPlaylist, "T73 Folder/T73 New");
        for (let i = 0; i < o.c.tracks.count; ++i) {
            const id = o.c.tracks.get(i).rekordboxId;
            tryVerify(() => o.c.rowAnalysis(id).ready === true, 30000, id + " is read");
        }
        return o;
    }
    // Nothing is read for a row while a library is being written: a row
    // that asks then waits, and is read once the write is over.
    Component {
        id: signalSpyComponent
        SignalSpy {}
    }

    // ---- an opened row: rekordbox against Engine ---------------------------

    // A click on a row opens it, and the open row shows rekordbox's
    // waveform and grid over Engine's, and what differs in words. B04 was
    // analysed by the player, so Engine has a grid of its own to compare;
    // B01 was not. One row is open at a time, and Engine's side is read
    // only for the open one.
    // Each of the open row's waveforms opens the zoomed popup with its own
    // side's copy of the track: rekordbox's lane rekordbox's, Engine's lane
    // Engine's (its library, its track id, its file). Neither click closes
    // the row or ticks it.
    // The zoomed popup loads its track into the player, whose bar takes
    // artworkPath and fallbackArtworkPath as URLs: a bare path is
    // resolved against the page's qrc: base and the cover stays empty
    // (macOS: "qrc:/Volumes/<stick>/PIONEER/Artwork/..."). Both sides, each
    // with its own cover first and the other's as the fallback; paths with
    // a space and a non-ASCII letter; no cover stays empty.
    function fileUrlNames(url, path, what) {
        verify(url.startsWith("file:///"), what + " is a file URL: " + url);
        compare(decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1")), path, what);
    }

    // A delegate built for the row that is already open (scrolled back
    // into view, or the list built again after a read) starts expanded:
    // it still asks for Engine's side and shows the comparison.
    // What the summary says, for each way two grids can differ.
    // Select All beside Stage Selected ticks every row the list shows, as
    // the playlist's own box does; Select None unticks every ticked track.
    // Each is off where it would do nothing, and both are off while a
    // batch is staged, as the row boxes are.
    // Select All follows what can be ticked when the stick is read again,
    // also when no tick moves: two tracks back in the Engine library make
    // it worth pressing again.
    // The open row draws Engine's side as Engine does, in Engine's
    // colours; rekordbox's side and the row's small waveform keep
    // rekordbox's look.
    // The popup opens in the look of the side it was opened from, and a
    // box in it switches to the other side's copy of the track at the
    // same zoom and place (#131).
    // The row's own waveform opens the popup on both sides at once,
    // rekordbox's over Engine's, each in its own look and in step (#131).
    // Opens the popup on B04's both sides from its row's own waveform,
    // and waits for Engine's side to be read for it.
    function openBoth(o) {
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);
        const view = rowWaveformOf(delegateInView(o.page, b04));
        tryVerify(() => view.visible && view.opensZoom, 30000, "B04's waveform is drawn");
        const popup = findChild(o.page, "waveformZoomPopup");
        clickOn(view);
        tryCompare(popup, "opened", true, 10000);
        tryVerify(() => popup.showingBoth && popup.sides[1].detailed === true, 30000, "Engine's side is read");
        return popup;
    }
    // Stages B04's copy and saves it, running `during` while the save
    // writes.
    function saveWhile(o, during) {
        o.c.setTicked(b04, true);
        waitSettled(o.c);
        verify(o.c.canStage, "something to stage");
        o.c.stage();
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        const saved = finished(session, () => {
            session.save();
            verify(EditSessionRegistry.anyWriting, "the save is writing");
            during();
        }, "the copy");
        compare(saved.error, "", JSON.stringify(saved));
    }

    // The player going on to another track (the queue's next) while Both
    // shows B04: the popup follows the player as one view, and no read of
    // B04 starts for it.
    // Closing the popup stops its read: opened and closed while a save
    // holds the read back, nothing is read once the save is over.
    // What was read for Both is read again once a write has ended, while
    // the popup stays open.
    // Each lane of Both is on the timeline its own single view draws it
    // on. B04 is an MP3 with a 25 ms lead-in: rekordbox's waveform and grid
    // move by it onto the player's timeline, Engine's do not move. Each
    // lane is drawn from what the page read while the other side is
    // loaded, and compared with that side's own view.
    // A row's cover plays its track (#133): the key shows over the cover
    // while the row is hovered, a click plays rekordbox's copy, and it
    // stays as a pause key while that is the track playing.
    // A picture of the rows with their waveforms, at the page's usual width.
    // A picture of an open row: rekordbox's lane over Engine's.
    // Pictures of the popup opened from each side of an open row.
    // A row's waveforms mark where the track's audio is damaged (#197):
    // the small row waveform and, opened, both comparison lanes, each
    // asked of the stick's ledger for its own side's file, as the cover's
    // patch is. A track whose Engine row has its own grid back shows
    // nothing on Engine's lane.
    // ---- The Browse pane's pairing-only controller --------------------

    Component {
        id: detailPanelComponent
        TrackDetailPanel { width: 460; height: 700 }
    }

    // The Damaged badges on the page's waveforms (#366) are wired to the
    // page's own repair controller: the row waveform's badge and the open
    // row's lane badge are there, ask that controller, and show once the
    // damaged track's check has landed. With the badges deleted from the
    // page this test fails on the missing badge.
    function test_theDamagedBadgesAreWiredToThePagesRepairer() {
        const stick = t73();
        const pioneer = stick + "/PIONEER";
        const ids = stickFixture.rekordboxTrackIds(pioneer, 2);
        verify(ids.length === 2, "two track ids");
        verify(stickFixture.damageAnalysisFile(pioneer, ids[0], ".DAT"), "the first track's .DAT is damaged, so no waveform is drawn for it");
        const o = openOn(stick);
        waitSettled(o.c);
        const repairer = findChild(o.page, "damagedRepairer");
        verify(repairer !== null, "the page has its repair controller");

        const id = ids[0];
        verify(o.c.tracks.indexOf(id) >= 0, "the damaged track is listed");
        const row = delegateInView(o.page, id);
        const rowBadge = findChild(row, "rowWaveformDamagedBadge");
        verify(rowBadge !== null, "the row's waveform carries its Damaged badge");
        compare(rowBadge.repairer, repairer, "wired to the page's repair controller");
        tryVerify(() => rowBadge.visible, 60000, "the badge shows on the page's row waveform once its check lands");
        compare(rowBadge.damageState, "damaged");

        // The open row's rekordbox lane carries the same badge, wired the same.
        clickOn(findChild(row, "rowTitle"));
        compare(row.expanded, true, "the row opens");
        const laneBadge = findChild(row, "rekordboxLaneDamagedBadge");
        verify(laneBadge !== null, "the lane carries its Damaged badge");
        compare(laneBadge.repairer, repairer, "wired to the page's repair controller too");
        tryVerify(() => laneBadge.visible, 60000, "the badge shows on the lane");
        compare(laneBadge.damageState, "damaged");
    }

    // The badge's repair is read on the page (#366 review): while it runs
    // the page says so, a refusal is shown with what happened and why, and
    // a run that lands says its outcome. With the page's Connections to its
    // repairer deleted this test fails on the popup that never opens.
    function test_theRepairIsSaidWhileItRunsWhenItFailsAndWhenItLands() {
        const o = openOn(t73(), {appSettingsController: {experimentalFeaturesEnabled: true, keyNotation: "camelot"}});
        waitSettled(o.c);
        const repairer = findChild(o.page, "damagedRepairer");
        verify(repairer !== null);
        compare(repairer.experimentalEnabled, true, "experimental on, so the repair may stage");

        // A repair that fails: a file no library on the stick lists. The run
        // starts and is said in the body while it runs, then the refusal is
        // shown, headed as what did not happen.
        verify(repairer.analyseTrackAgain(o.page.rekordboxPath, o.page.enginePath, "/not/on/the/stick.mp3"),
               "the repair starts");
        const progressRow = findChild(o.page, "repairProgressRow");
        verify(progressRow !== null, "the page has its repair progress row");
        tryVerify(() => repairer.busy, 10000, "the repair runs");
        tryVerify(() => progressRow.visible, 5000, "and the page says it is running");
        const message = findChild(o.page, "repairMessage");
        verify(message !== null, "the page has its repair message popup");
        tryVerify(() => repairer.errorMessage.length > 0, 120000, "the repair is refused");
        tryVerify(() => message.opened, 5000, "the refusal is shown on the page");
        compare(message.title, "Not analysed again", "headed as what did not happen");
        verify(message.headline.indexOf("no library") >= 0 && message.headline.indexOf("analyse again") >= 0,
               "what happened and why: " + message.headline);
        findChild(message, "acceptButton").clicked();
        tryVerify(() => !message.opened, 5000, "closed with OK");

        // A repair that runs to its end: a real track of the stick asked for,
        // and the outcome dialog on the page says what came of it, with the
        // reason for what was left as it is (the fixture's audio is cut down,
        // so its rows describe another size than the files have).
        const track = o.c.zoomTrack(b04);
        verify(track.filePath && track.filePath.length > 0, "B04's file on the stick");
        verify(repairer.analyseTrackAgain(o.page.rekordboxPath, o.page.enginePath, track.filePath),
               "the repair starts");
        const result = findChild(o.page, "repairResultDialog");
        verify(result !== null, "the page has its repair result dialog");
        tryVerify(() => result.opened, 300000, "the outcome is shown");
        const name = track.filePath.split(/[\\/]/).pop();
        compare(result.headline, "\"" + name + "\" could not be analysed again.");
        verify(result.detailText.indexOf("another size") >= 0,
               "what happened and why, in the outcome: " + result.detailText);
        findChild(result, "repairResultOkButton").clicked();
        tryVerify(() => !result.opened, 5000);
    }
}
