// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import "PixelScale.js" as PixelScale
import "WheelStep.js" as WheelStep

// Beat Grids & Waveforms' rows and their popups: row waveforms, the
// comparison lanes, zoom covers, screenshots. The page's checkboxes and
// saves are in tst_BeatGridsWaveformsPage.qml (split 2026-12-20: one file of
// 63 cases took 118 s to 221 s per style lane).
TestCase {
    id: testCase
    name: "BeatGridsWaveformsRows"
    width: 1100
    height: 820
    visible: true
    when: windowShown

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

    Component {
        id: pageComponent
        BeatGridsWaveformsPage {
            width: 1080
            height: 800
            stickLabel: "TESTSHARK"
        }
    }

    function init() {
        failOnWarning(/TypeError/);
        failOnWarning(/ReferenceError/);
        failOnWarning(/Cannot read property/);
        failOnWarning(/Unable to assign/);
    }

    // The page's playlist combo last opened (openPicker()), so clickOn()
    // can shut it before a click elsewhere.
    property var openedPicker: null

    // A restore hold a test took (test_rowsReadDuringARestoreOntoAnotherStick),
    // let go of here also when the test fails half way.
    property string heldRestoreRoot: ""

    function cleanup() {
        if (testCase.heldRestoreRoot.length > 0) {
            controllerFixture.releaseStickJob(testCase.heldRestoreRoot);
            testCase.heldRestoreRoot = "";
        }
        testCase.openedPicker = null;
        EditSessionRegistry.discardAll();
        SystemFontMetrics.generalPointSizeOverride = 0;
    }

    // A page on a stick copy, with no session left over from an earlier
    // test (one filesystem, one library id for every copy).
    function openOn(stick, properties) {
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
    function rowWaveformOf(delegate) {
        const view = findChild(delegate, "rowSourceWaveform");
        verify(view !== null, "the row has a waveform slot");
        return view;
    }
    function columnsKey(analysis) {
        if (!analysis || analysis.ready !== true || !analysis.columns) {
            return "";
        }
        return Array.from(new Uint8Array(analysis.columns)).join(",");
    }

    Component {
        id: opacityRecorder
        Connections {
            property var seen: []
            function onOpacityChanged() {
                seen.push(target.opacity);
            }
        }
    }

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
    Component {
        id: signalSpyComponent
        SignalSpy {}
    }

    function fileUrlNames(url, path, what) {
        verify(url.startsWith("file:///"), what + " is a file URL: " + url);
        compare(decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1")), path, what);
    }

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

    Component {
        id: detailPanelComponent
        TrackDetailPanel { width: 460; height: 700 }
    }

    function test_rowWaveformAndItsPopup() {
        const stick = t73();
        verify(stickFixture.removeRekordboxBeatGridFile(stick, b02), "B02's analysis file is taken off");
        const o = openOn(stick, {playbackController: realPlayback});
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);

        const withRow = delegateInView(o.page, b01);
        const withView = rowWaveformOf(withRow);
        tryVerify(() => withView.visible, 30000, "B01's waveform is drawn");
        compare(withView.trackId, b01);
        verify(withView.byteColumns > 0, "with rekordbox's columns");
        compare(withView.gridStyle, "lines");
        verify(withView.beatTicks.length > 0, "and its beat grid's lines: " + withView.beatTicks.length);
        verify(withView.trackDurationMs > 0, "over the track's length");
        compare(withView.pointerShape, Qt.PointingHandCursor, "a hand: there is a file to play");

        const withoutRow = delegateInView(o.page, b02);
        const withoutView = rowWaveformOf(withoutRow);
        tryVerify(() => o.c.rowAnalysis(b02).ready === true, 30000, "B02's analysis is read");
        verify(waitForPolish(o.page.Window.window));
        compare(withoutView.visible, false, "no waveform for a track rekordbox has not analysed");
        compare(withoutView.opensZoom, false);
        compare(withoutView.pointerShape, Qt.ArrowCursor, "and no hand");

        // The rows keep one shape, and the waveform fits beside the text.
        compare(withRow.height, withoutRow.height, "a row with a waveform is as tall as one without");
        const slot = withView.parent;
        const textColumn = findChild(withRow, "rowTitle").parent.parent;
        verify(slot.height <= textColumn.height,
               "the waveform (" + slot.height + ") is no taller than the row's text (" + textColumn.height + ")");

        // A click on B02's empty slot opens nothing.
        const popup = findChild(o.page, "waveformZoomPopup");
        verify(popup !== null, "the page has one popup");
        clickOn(withoutView.parent);
        compare(popup.visible, false, "nothing to open on a row without a waveform");
        compare(o.c.isTicked(b02), false);

        // A click on B01's opens the popup with B01 in the player.
        compare(o.c.isTicked(b01), false);
        const box = findChild(withRow, "selectCheckBox");
        clickOn(withView);
        tryCompare(popup, "opened", true, 10000, "the zoomed popup opens");
        compare(realPlayback.currentFormat, "rekordbox");
        compare(realPlayback.currentSourceId, b01, "with the clicked row's track");
        compare(realPlayback.currentLibraryPath, stick + "/PIONEER");
        compare(findChild(popup, "zoomTitle").text, row(o.c, b01).title);
        compare(o.c.isTicked(b01), false, "the click ticks nothing");
        compare(box.checked, false, "and the row's box stays as it was");
        popup.close();
        tryCompare(popup, "visible", false);
        realPlayback.stop();
    }

    // A restore is a write only on the stick it writes (#342): restoring
    // onto another stick, this page's rows are read and drawn as usual,
    // where before every stick's rows waited for the restore to end.
    function test_rowsReadDuringARestoreOntoAnotherStick() {
        const other = controllerFixture.jobStick("JOBRW");
        verify(other.length > 0, "the other stick is made");
        verify(controllerFixture.holdStickJob(other, "restore"), "the restore onto the other stick has its hold");
        testCase.heldRestoreRoot = other;
        verify(EditSessionRegistry.anyWriting, "a write for the window");
        const o = openOn(t73());
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);
        const view = rowWaveformOf(delegateInView(o.page, b01));
        tryVerify(() => o.c.rowAnalysis(b01).ready === true, 30000, "B01's analysis is read beside the restore");
        tryVerify(() => view.visible && view.byteColumns > 0, 30000, "and its waveform drawn");
    }

    // A restore onto the page's own stick still holds its rows back
    // (#342): nothing is read while the stick is being written, and the
    // rows are read once the restore is over.
    function test_rowsWaitForARestoreOntoTheirOwnStick() {
        const stick = t73();
        verify(controllerFixture.holdStickJob(stick, "restore"), "the restore onto the page's stick has its hold");
        testCase.heldRestoreRoot = stick;
        const o = openOn(stick);
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);
        const view = rowWaveformOf(delegateInView(o.page, b01));
        wait(1500);
        compare(o.c.rowAnalysis(b01).ready, false, "B01's analysis waits for the restore");
        controllerFixture.releaseStickJob(stick);
        testCase.heldRestoreRoot = "";
        tryVerify(() => o.c.rowAnalysis(b01).ready === true, 30000, "and is read once it is over");
        tryVerify(() => view.visible && view.byteColumns > 0, 30000, "and its waveform drawn");
    }

    function test_rowStateBlendsInAfterChecking() {
        const o = openOn(t73());
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);
        const badge = findChild(delegateInView(o.page, b01), "stateBadge");
        verify(badge !== null);
        compare(badge.visible, true, "B01's state is worked out");
        // Exactly 1, not tryCompare's "within 0.00001": the first blend in
        // can still be finishing, and its last step to 1 would be recorded
        // first (seen on macOS).
        tryVerify(() => badge.opacity === 1, 5000, "B01's first blend in is over");

        const recorder = createTemporaryObject(opacityRecorder, testCase, {target: badge});
        o.c.replaceEngineEdits = true;
        compare(row(o.c, b01).pending, true, "worked out again");
        tryCompare(badge, "visible", false, 5000, "Checking, meanwhile");
        waitSettled(o.c, "worked out again");
        compare(badge.visible, true, "the state is back");
        tryCompare(badge, "opacity", 1, 5000, "and ends fully drawn");
        // From nothing up: where the animation starts is certain, how
        // many steps a loaded machine gives it in between is not.
        verify(recorder.seen.length >= 2 && recorder.seen[0] < 0.5,
               "it got there by blending in from nothing: " + JSON.stringify(recorder.seen));

        showPlaylist(o.page, "");
        waitSettled(o.c);
        const again = findChild(delegateInView(o.page, b01), "stateBadge");
        verify(again !== badge, "every row is built anew");
        compare(again.visible, true);
        compare(again.opacity, 1, "not blended in again");
    }

    function test_rowWaveformBlendsIn() {
        const o = openOn(t73());
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);
        const trackRow = delegateInView(o.page, b01);
        const view = rowWaveformOf(trackRow);
        tryVerify(() => view.visible, 30000, "B01's waveform is drawn");
        tryCompare(view, "opacity", 1, 5000, "and fully");

        trackRow.analysis = ({ready: false});
        compare(view.visible, false, "no answer, no waveform");
        tryCompare(view, "opacity", 0, 5000);

        const recorder = createTemporaryObject(opacityRecorder, testCase, {target: view});
        trackRow.takeAnalysis();
        compare(view.visible, true, "the answer is back");
        tryCompare(view, "opacity", 1, 5000, "the waveform ends fully drawn");
        verify(recorder.seen.some(value => value > 0 && value < 1),
               "it got there by blending in: " + JSON.stringify(recorder.seen));
    }

    function test_engineLaneWithoutItsFileOpensNothing() {
        const stick = t73();
        const o = openOn(stick, {playbackController: realPlayback});
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);
        const file = o.c.engineZoomTrack(b04).filePath;
        verify(file.length > 0 && stickFixture.fileExists(file), "B04's file: " + file);
        verify(stickFixture.moveFile(file, file + ".gone"), "B04's file is taken off");

        const open = delegateInView(o.page, b04);
        clickOn(findChild(open, "rowTitle"));
        compare(open.expanded, true);
        const engine = findChild(open, "comparisonEngine");
        tryVerify(() => engine.byteColumns > 0, 30000, "Engine's waveform is drawn");
        compare(open.engineSide.playable, false);
        compare(engine.opensZoom, false, "but there is nothing to play");
        compare(engine.pointerShape, Qt.ArrowCursor, "and no hand");
    }

    function test_aRowBuiltAgainShowsItsWaveformAtOnce() {
        const o = openOn(t73());
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);
        const first = rowWaveformOf(delegateInView(o.page, b01));
        tryVerify(() => first.visible, 30000, "B01's waveform is drawn");
        tryCompare(first, "opacity", 1, 5000);

        // Every row's waveform is watched from the moment the list makes
        // the row, before it has taken anything.
        const list = findChild(o.page, "trackList");
        const watcher = createTemporaryObject(rowWatcher, testCase, {target: list.contentItem});
        showPlaylist(o.page, "");
        waitSettled(o.c);
        const trackRow = delegateInView(o.page, b01);
        const again = rowWaveformOf(trackRow);
        verify(again !== first, "every row is built anew");
        compare(again.visible, true, "B01's waveform, read before, is there");
        compare(again.opacity, 1);
        const at = watcher.views.indexOf(again);
        verify(at >= 0, "B01's new row was watched from its making");
        const seen = watcher.recorders[at].seen;
        verify(!seen.some(value => value > 0 && value < 1),
               "shown at once, not blended in: " + JSON.stringify(seen));
    }

    function test_thePopupFromARowHasEveryLane() {
        const o = openOn(t73(), {playbackController: realPlayback});
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);
        const view = rowWaveformOf(delegateInView(o.page, b04));
        tryVerify(() => view.opensZoom, 30000);
        const popup = findChild(o.page, "waveformZoomPopup");
        try {
            lanesOfAPopupFromARow(popup, view);
        } finally {
            popup.close();
            realPlayback.stop();
        }
    }
    function test_aLateReadLandsOnItsOwnTrackOnly() {
        const o = openOnT73NewOnly();
        compare(o.c.rowAnalysis(b01).ready, false, "B01 is not read yet");
        const list = findChild(o.page, "trackList");
        const ready = createTemporaryObject(signalSpyComponent, testCase,
                                            {target: o.c, signalName: "rowAnalysisReady"});
        // Built at once, B01 first, so its read starts first; then another
        // playlist before anything has landed.
        const reads = o.c.rowAnalysisReads;
        o.c.shownPlaylist = "T73 Renamed";
        verify(trackDelegate(o.page, b01) !== null, "B01's row is built at once");
        compare(o.c.rowAnalysisReads, reads + 1, "one read at a time: B01's");
        compare(ready.count, 0, "and nothing has landed yet");
        const leftEarly = [];
        for (let i = 1; i < o.c.tracks.count; ++i) {
            leftEarly.push(o.c.tracks.get(i).rekordboxId);
        }
        verify(leftEarly.length > 0);
        o.c.shownPlaylist = "T73 Order";
        compare(o.c.tracks.get(0).rekordboxId, b07, "B07 is first in T73 Order");
        const b07Row = trackDelegate(o.page, b07);
        verify(b07Row !== null, "B07's row is built at once, where B01's was");
        // What B07's row draws the moment B01's read lands (the rows take
        // an answer before this handler runs: they connected first).
        let atB01 = null;
        const onReady = (id) => {
            if (id === b01 && atB01 === null) {
                atB01 = {id: b07Row.analysisId, columns: columnsKey(b07Row.analysis)};
            }
        };
        o.c.rowAnalysisReady.connect(onReady);

        tryVerify(() => {
            for (let i = 0; i < ready.count; ++i) {
                if (ready.signalArguments[i][0] === b01) {
                    return true;
                }
            }
            return false;
        }, 30000, "B01's read lands after its row has gone");
        o.c.rowAnalysisReady.disconnect(onReady);
        verify(atB01 !== null);
        verify(columnsKey(o.c.rowAnalysis(b01)).length > 0, "B01 has a waveform");
        verify(atB01.columns !== columnsKey(o.c.rowAnalysis(b01)), "B01's columns never land on B07's row");
        verify(atB01.id !== b01, "nor is B07's row said to draw B01's");
        tryVerify(() => o.c.rowAnalysis(b07).ready === true, 30000, "B07's is read for its row");
        verify(waitForPolish(o.page.Window.window));
        const first = delegateInView(o.page, b07);
        const view = rowWaveformOf(first);
        tryVerify(() => view.visible, 10000, "B07's row draws its waveform");
        compare(view.trackId, b07, "B07's row draws B07's analysis");
        compare(columnsKey(first.analysis), columnsKey(o.c.rowAnalysis(b07)), "B07's columns");
        verify(columnsKey(first.analysis) !== columnsKey(o.c.rowAnalysis(b01)), "not B01's");
        for (let i = 0; i < list.contentItem.children.length; ++i) {
            const item = list.contentItem.children[i];
            if (item.analysisId !== undefined && item.analysisId.length > 0) {
                compare(item.analysisId, item.rekordboxId, item.objectName + " draws its own track's");
            }
        }
        for (const id of leftEarly) {
            if (o.c.tracks.indexOf(id) < 0) {
                compare(o.c.rowAnalysis(id).ready, false, "T73 Renamed's " + id + " left before its turn: never read");
            }
        }
    }

    function test_noRowReadWhileWriting() {
        const o = openOnT73NewOnly();
        compare(o.c.rowAnalysis(b07).ready, false, "B07 is not read yet");
        o.c.setTicked(n1, true);
        waitSettled(o.c);
        clickOn(findChild(o.page, "stageButton"));
        const session = EditSessionRegistry.sessionFor(o.libraryId);
        let reads = -1;
        let asked = false;
        const saved = finished(session, () => {
            session.save();
            verify(EditSessionRegistry.anyWriting, "the save is writing");
            reads = o.c.rowAnalysisReads;
            // B07 is in no row shown: asked for as a row would.
            o.c.requestRowAnalysis(b07);
            asked = true;
            compare(o.c.rowAnalysisReads, reads, "no read starts while the library is written");
        }, "the copy");
        verify(asked);
        compare(saved.error, "", JSON.stringify(saved));
        tryVerify(() => o.c.rowAnalysis(b07).ready === true, 30000, "read once the write is over");
        verify(o.c.rowAnalysisReads > reads);
        o.c.releaseRowAnalysis(b07);
    }

    function test_anOpenedRowComparesRekordboxWithEngine() {
        const o = openOn(t73());
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);

        const row = delegateInView(o.page, b04);
        compare(row.expanded, false);
        compare(findChild(row, "analysisComparison").visible, false, "closed, no comparison");
        compare(o.c.engineAnalysis(b04).ready, false, "and nothing of Engine's read for it");
        clickOn(findChild(row, "rowTitle"));
        compare(row.expanded, true, "a click opens the row");
        compare(o.c.isTicked(b04), false, "and ticks nothing");
        const comparison = findChild(row, "analysisComparison");
        tryVerify(() => comparison.visible, 5000, "the open row shows the comparison");

        const rekordbox = findChild(row, "comparisonRekordbox");
        const engine = findChild(row, "comparisonEngine");
        tryVerify(() => o.c.engineAnalysis(b04).ready === true, 30000, "Engine's side is read");
        tryVerify(() => rekordbox.byteColumns > 0 && engine.byteColumns > 0, 30000, "both waveforms are drawn");
        verify(rekordbox.beatTicks.length > 0, "rekordbox's grid");
        verify(engine.beatTicks.length > 0, "Engine's grid: the player analysed B04");
        compare(rekordbox.trackDurationMs, engine.trackDurationMs, "on one time axis");
        compare(rekordbox.width, engine.width);
        const e = o.c.engineAnalysis(b04);
        compare(e.hasEngineTrack, true);
        compare(e.hasGrid, true);
        verify(e.bpm > 60 && e.bpm < 200, "a tempo: " + e.bpm);
        // B04 is an MP3 with a 25 ms lead-in: Engine's grid is on the
        // player's timeline, rekordbox's is put there before comparing, so
        // only the tempo differs (the player analysed 108.00 BPM, rekordbox
        // 107.91), not the place of the beats.
        verify(e.rekordboxShiftMs < -20, "the lead-in moves rekordbox's side: " + e.rekordboxShiftMs);
        compare(o.c.rowGridFacts(b04).shiftMs, e.rekordboxShiftMs);
        compare(rekordbox.columnStartMs, e.rekordboxShiftMs, "its waveform moved with it");
        tryCompare(findChild(row, "comparisonSummary"), "text", "Engine's tempo is 0.09 BPM faster.");

        // Another row opened closes this one; B01 has no grid of Engine's.
        const other = delegateInView(o.page, b01);
        clickOn(findChild(other, "rowTitle"));
        compare(other.expanded, true);
        compare(row.expanded, false, "one row open at a time");
        tryVerify(() => o.c.engineAnalysis(b01).ready === true, 30000);
        compare(o.c.engineAnalysis(b01).hasEngineTrack, true);
        compare(o.c.engineAnalysis(b01).hasGrid, false, "the player never analysed B01");
        tryCompare(findChild(other, "comparisonSummary"), "text", "Engine has no beat grid for this track yet.");

        // Clicked again, it closes.
        clickOn(findChild(other, "rowTitle"));
        compare(other.expanded, false);
        compare(o.page.openTrackId, "");
    }

    function test_theComparisonLanesOpenTheirOwnSide() {
        const o = openOn(t73(), {playbackController: realPlayback});
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);
        const open = delegateInView(o.page, b04);
        clickOn(findChild(open, "rowTitle"));
        compare(open.expanded, true);
        const rekordbox = findChild(open, "comparisonRekordbox");
        const engine = findChild(open, "comparisonEngine");
        tryVerify(() => rekordbox.opensZoom && engine.opensZoom, 30000, "both lanes can be opened");
        // The open row, taller now, scrolled to the top of the list (with
        // larger fonts it can be taller than the list), both lanes in it.
        const list = findChild(o.page, "trackList");
        list.positionViewAtIndex(o.page.controller.tracks.indexOf(b04), ListView.Beginning);
        verify(waitForPolish(o.page.Window.window));
        tryVerify(() => [rekordbox, engine].every((lane) => {
            const top = lane.mapToItem(list, 0, 0).y;
            return top >= 0 && top + lane.height <= list.height;
        }), 5000, "both lanes are in view");
        compare(rekordbox.pointerShape, Qt.PointingHandCursor);
        compare(engine.pointerShape, Qt.PointingHandCursor);
        const popup = findChild(o.page, "waveformZoomPopup");

        clickOn(rekordbox);
        tryCompare(popup, "opened", true, 10000, "rekordbox's lane opens the popup");
        compare(realPlayback.currentFormat, "rekordbox");
        compare(realPlayback.currentSourceId, b04);
        popup.close();
        tryCompare(popup, "visible", false);

        clickOn(engine);
        tryCompare(popup, "opened", true, 10000, "Engine's lane opens the popup");
        compare(realPlayback.currentFormat, "engine", "with Engine's copy of the track");
        const engineTrack = o.c.engineZoomTrack(b04);
        compare(realPlayback.currentLibraryPath, engineTrack.libraryPath);
        compare(realPlayback.currentSourceId, engineTrack.sourceId);
        verify(realPlayback.currentLibraryPath.endsWith("/Engine Library"),
               "from the Engine DJ library: " + realPlayback.currentLibraryPath);
        verify(engineTrack.sourceId.length > 0, "Engine's own id");
        compare(findChild(popup, "zoomTitle").text, row(o.c, b04).title);
        popup.close();
        tryCompare(popup, "visible", false);
        realPlayback.stop();

        compare(open.expanded, true, "the row stays open");
        compare(o.c.isTicked(b04), false, "and nothing is ticked");
        compare(Object.keys(o.c.engineZoomTrack("no such track")).length, 0, "an unknown track opens nothing");
    }

    function test_zoomTracksCarryCoversAsFileUrls() {
        const stick = t73();
        const rekordboxCover = stick + "/Mörk Borg/a b.jpg";
        const engineCover = stick + "/Mörk Borg/Engine ö.png";
        catalogGate.artworkOnEveryRead(rekordboxCover, engineCover);
        try {
            const o = openOn(stick);
            const rekordbox = o.c.zoomTrack(b04);
            fileUrlNames(rekordbox.artworkPath, rekordboxCover, "rekordbox's cover");
            fileUrlNames(rekordbox.fallbackArtworkPath, engineCover, "and Engine's as its fallback");
            const engine = o.c.engineZoomTrack(b04);
            verify(engine.sourceId.length > 0, "Engine has the track");
            fileUrlNames(engine.artworkPath, engineCover, "Engine's cover");
            fileUrlNames(engine.fallbackArtworkPath, rekordboxCover, "and rekordbox's as its fallback");
        } finally {
            catalogGate.restore();
        }
    }

    function test_zoomTracksWithoutCoversStayEmpty() {
        const o = openOn(t73());
        for (const track of [o.c.zoomTrack(b04), o.c.engineZoomTrack(b04)]) {
            compare(track.artworkPath, "", track.format + ": no cover is no URL");
            compare(track.fallbackArtworkPath, "", track.format + ": nor a fallback");
        }
    }

    function test_aRowBuiltOpenStillCompares() {
        const o = openOn(t73());
        o.page.openTrackId = b04;
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);
        const row = delegateInView(o.page, b04);
        compare(row.expanded, true, "built open");
        tryVerify(() => o.c.engineAnalysis(b04).ready === true, 30000, "Engine's side is asked for and read");
        tryCompare(findChild(row, "comparisonSummary"), "text", "Engine's tempo is 0.09 BPM faster.");
    }

    function test_theComparisonInWords() {
        const o = openOn(t73());
        const p = o.page;
        const grid = (bpm, downbeat) => ({ready: true, hasGrid: true, bpm: bpm, firstDownbeatMs: downbeat});
        const engine = (bpm, downbeat) => Object.assign(grid(bpm, downbeat), {hasEngineTrack: true});
        compare(p.comparisonText(true, grid(128, 100), engine(128, 100)), "The two beat grids agree.");
        compare(p.comparisonText(true, grid(128, 100), engine(128, 100.4)), "The two beat grids agree.",
                "under a millisecond is the same place");
        compare(p.comparisonText(true, grid(128, 100), engine(128, 112)), "Engine's beats fall 12 ms later.");
        compare(p.comparisonText(true, grid(128, 100), engine(128, 88)), "Engine's beats fall 12 ms earlier.");
        // A whole bar apart is the same lines in the same places.
        compare(p.comparisonText(true, grid(120, 100), engine(120, 2100)), "The two beat grids agree.");
        // One beat apart: the same lines, the bars counted from another one.
        compare(p.comparisonText(true, grid(120, 100), engine(120, 600)), "Engine's bars start on another beat.");
        compare(p.comparisonText(true, grid(128, 100), engine(128.5, 100)), "Engine's tempo is 0.50 BPM faster.");
        compare(p.comparisonText(true, grid(128, 100), engine(127.9, 110)),
                "Engine's tempo is 0.10 BPM slower; Engine's beats fall 10 ms later.");
        compare(p.comparisonText(true, grid(128, 100), {ready: true, hasEngineTrack: true, hasGrid: false}),
                "Engine has no beat grid for this track yet.");
        compare(p.comparisonText(true, {ready: true, hasGrid: false}, engine(128, 100)),
                "rekordbox has no beat grid for this track; Engine has one.");
        compare(p.comparisonText(true, grid(128, 100), {ready: true, hasEngineTrack: false}),
                "Not in the Engine DJ library yet: there is nothing to compare with.");
        compare(p.comparisonText(false, grid(128, 100), {ready: false}),
                "Not in the Engine DJ library yet: there is nothing to compare with.");
        compare(p.comparisonText(true, grid(128, 100), {ready: false}), "Reading both analyses...");
        compare(p.comparisonText(true, grid(128, 100), {ready: true, readFailed: true}),
                "Engine's analysis of this track could not be read. Is the stick still there?");
        compare(p.comparisonText(true, grid(128, 100), Object.assign(engine(128.5, 112), {shiftUnknown: true})),
                "Engine's tempo is 0.50 BPM faster; where the beats fall is not compared: "
                + "this MP3's lead-in could not be read.");
        compare(p.comparisonText(true, grid(128, 100), Object.assign(engine(128, 112), {shiftUnknown: true})),
                "Where the beats fall is not compared: this MP3's lead-in could not be read.");
    }

    function test_selectAllAndSelectNoneButtons() {
        const o = openOn(t73());
        waitSettled(o.c);
        const all = findChild(o.page, "selectAllButton");
        const none = findChild(o.page, "selectNoneButton");
        verify(all !== null && all.visible, "a Select All button");
        verify(none !== null && none.visible, "a Select None button");
        compare(all.text, "Select All");
        compare(none.text, "Select None");
        const stage = findChild(o.page, "stageButton");
        compare(all.parent.objectName, "selectButtons", "among the selection helpers");
        compare(none.parent, all.parent);
        compare(all.enabled, true);
        compare(none.enabled, false, "nothing ticked: nothing to untick");

        // A playlist shown: its rows, and only those.
        showPlaylist(o.page, "T73 Renamed");
        clickOn(all);
        compare(o.c.tickedCount, 5);
        for (let i = 0; i < o.c.tracks.count; ++i) {
            compare(o.c.tracks.get(i).ticked, true, "row " + i + " is ticked");
        }
        compare(o.c.isTicked(b07), false, "a track of another playlist stays as it was");
        compare(all.enabled, false, "every row ticked: nothing more to tick");
        compare(none.enabled, true);
        clickOn(none);
        compare(o.c.tickedCount, 0);
        for (let i = 0; i < o.c.tracks.count; ++i) {
            compare(o.c.tracks.get(i).ticked, false, "row " + i + " is unticked");
        }
        compare(none.enabled, false);
        compare(all.enabled, true);

        // Every track, then staged: neither changes a tick.
        showPlaylist(o.page, "");
        clickOn(all);
        compare(o.c.tickedCount, 11);
        compare(playlistRow(o.page, "").checkState, Qt.Checked, "the same as All tracks' box");
        waitSettled(o.c);
        verify(stage.enabled);
        clickOn(stage);
        verify(o.c.stagedCount > 0, "staged");
        compare(all.enabled, false, "staged: Select All waits for the save");
        compare(none.enabled, false, "staged: Select None waits for the save");
        clickOn(stage);
        compare(o.c.stagedCount, 0);
        compare(none.enabled, true, "unstaged: ticks can change again");
        clickOn(none);
        compare(o.c.tickedCount, 0);
    }

    function test_selectAllAfterTheStickIsReadAgain() {
        const stick = t73();
        const db = stick + "/Engine Library/Database2/m.db";
        verify(stickFixture.copyFile(db, db + ".all"));
        compare(stickFixture.removeEngineTracks(stick, [1, 2]), 2, "B07 and B08 leave the Engine library");
        const o = openOn(stick);
        waitSettled(o.c);
        const all = findChild(o.page, "selectAllButton");
        compare(o.c.shownPlaylist, "");
        clickOn(all);
        compare(o.c.tickedCount, 9, "every track that can be ticked");
        compare(all.enabled, false, "nothing more to tick");
        const revision = o.c.tickRevision;

        verify(stickFixture.copyFile(db + ".all", db), "B07 and B08 are back");
        o.c.load(o.page.rekordboxPath, o.page.enginePath);
        tryVerify(() => o.c.loaded && !o.c.loading, 120000, "the libraries are read again");
        waitSettled(o.c);
        compare(o.c.matchedCount, 11);
        compare(o.c.tickRevision, revision, "no tick moved");
        compare(o.c.tickedCount, 9);
        compare(all.enabled, true, "two more tracks to tick");
        clickOn(all);
        compare(o.c.tickedCount, 11);
    }

    function test_theEngineLaneHasEnginesLook() {
        const o = openOn(t73());
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);
        const row = delegateInView(o.page, b04);
        clickOn(findChild(row, "rowTitle"));
        compare(row.expanded, true);
        const rekordbox = findChild(row, "comparisonRekordbox");
        const engine = findChild(row, "comparisonEngine");
        tryVerify(() => rekordbox.byteColumns > 0 && engine.byteColumns > 0, 30000, "both waveforms are drawn");
        compare(engine.look, "engine");
        compare(engine.unplayedOpacity, 1, "at full strength, as the popup draws Engine");
        // The fixture's analysis files have no 3Band data: rekordbox's Blue.
        compare(rekordbox.look, "rekordbox-blue", "rekordbox's lane");
        compare(findChild(row, "rowSourceWaveform").look, "rekordbox-blue", "the row's own waveform is rekordbox's");
    }

    function test_thePopupSwitchesBetweenTheSides() {
        const o = openOn(t73(), {playbackController: realPlayback});
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);
        const open = delegateInView(o.page, b04);
        clickOn(findChild(open, "rowTitle"));
        compare(open.expanded, true);
        const rekordbox = findChild(open, "comparisonRekordbox");
        const engine = findChild(open, "comparisonEngine");
        tryVerify(() => rekordbox.opensZoom && engine.opensZoom, 30000, "both lanes can be opened");
        const list = findChild(o.page, "trackList");
        list.positionViewAtIndex(o.page.controller.tracks.indexOf(b04), ListView.Beginning);
        verify(waitForPolish(o.page.Window.window));
        const popup = findChild(o.page, "waveformZoomPopup");
        const box = findChild(popup, "zoomSideBox");
        verify(box !== null, "the popup has a side box");

        clickOn(engine);
        tryCompare(popup, "opened", true, 10000);
        compare(realPlayback.currentFormat, "engine");
        compare(popup.look, "engine", "opened from Engine's lane: Engine's look");
        compare(box.visible, true, "both sides of the track: the box is shown");
        compare(box.currentText, "Engine DJ");
        tryVerify(() => popup.sides.length === 2 && popup.sides[0].available && popup.sides[1].available,
                  30000, "both sides have something to show");
        tryVerify(() => popup.lengthKnown, 10000, "the Engine copy's length");
        realPlayback.seek(30000);
        tryVerify(() => Math.abs(realPlayback.position - 30000) < 50, 5000);
        const span = popup.shownSpanMs;

        box.activated(0);
        compare(realPlayback.currentFormat, "rekordbox", "rekordbox's copy loaded");
        compare(realPlayback.currentSourceId, b04);
        compare(popup.look, "rekordbox-blue", "in rekordbox's look");
        compare(box.currentText, "rekordbox");
        tryVerify(() => popup.lengthKnown && Math.abs(realPlayback.position - 30000) < 50, 10000,
                  "at the same place: " + realPlayback.position);
        verify(Math.abs(popup.shownSpanMs - span) < span * 0.01, "at the same zoom: " + popup.shownSpanMs + " " + span);
        popup.close();
        tryCompare(popup, "visible", false);

        clickOn(rekordbox);
        tryCompare(popup, "opened", true, 10000);
        compare(popup.look, "rekordbox-blue", "opened from rekordbox's lane: rekordbox's look");
        compare(box.currentText, "rekordbox");
        popup.close();
        tryCompare(popup, "visible", false);
        realPlayback.stop();
    }

    function test_theRowWaveformOpensBoth() {
        const o = openOn(t73(), {playbackController: realPlayback});
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);
        const withRow = delegateInView(o.page, b04);
        const view = rowWaveformOf(withRow);
        tryVerify(() => view.visible && view.opensZoom, 30000, "B04's waveform is drawn");
        const popup = findChild(o.page, "waveformZoomPopup");
        const box = findChild(popup, "zoomSideBox");
        clickOn(view);
        tryCompare(popup, "opened", true, 10000);
        compare(realPlayback.currentFormat, "rekordbox", "rekordbox's copy plays");
        tryCompare(popup, "showingBoth", true, 30000, "both sides, once both are read");
        compare(box.currentText, "Both");
        const area = findChild(popup, "zoomArea");
        const lanes = [];
        for (let i = 0; i < area.children.length; ++i) {
            if (area.children[i].objectName === "zoomLane") {
                lanes.push(area.children[i]);
            }
        }
        lanes.sort((x, y) => x.y - y.y);
        compare(lanes.length, 2);
        const tilesOf = (lane) => {
            const strip = findChild(lane, "waveformStrip");
            const out = [];
            for (let i = 0; i < strip.children.length; ++i) {
                if (strip.children[i].objectName === "zoomTile") {
                    out.push(strip.children[i]);
                }
            }
            return out;
        };
        tryVerify(() => tilesOf(lanes[0]).length > 0 && tilesOf(lanes[1]).length > 0, 10000);
        compare(tilesOf(lanes[0])[0].look, "rekordbox-blue");
        compare(tilesOf(lanes[1])[0].look, "engine");
        tryVerify(() => tilesOf(lanes[0]).some((t) => t.byteColumns > 0)
                  && tilesOf(lanes[1]).some((t) => t.byteColumns > 0), 10000, "both waveforms drawn");
        tryVerify(() => tilesOf(lanes[0]).some((t) => t.beatTicks.length > 0)
                  && tilesOf(lanes[1]).some((t) => t.beatTicks.length > 0), 10000, "both grids drawn");

        // Each lane at its own view's detail: rekordbox's analysis file's
        // and Engine's made from its audio, 150 columns a second, not the
        // rows' overview. rekordbox's copy is the one loaded: its lane is
        // the player's detail, and only Engine's is read for Both.
        tryVerify(() => popup.hasDetail && popup.sides[1].detailed === true, 30000, "both sides' detail is read");
        compare(popup.sides[0].detailed, false, "rekordbox's is the player's, not read again");
        const laneDetail = (lane) => {
            const tile = tilesOf(lane)[0];
            return {ms: tile.columnMs, bytes: tile.columnBytes ? tile.columnBytes.byteLength : 0};
        };
        tryVerify(() => laneDetail(lanes[0]).bytes === popup.detail.columns.byteLength
                  && laneDetail(lanes[1]).bytes === popup.sides[1].columns.byteLength, 5000, "the lanes draw it");
        const both = [laneDetail(lanes[0]), laneDetail(lanes[1])];
        for (const d of both) {
            verify(Math.abs(d.ms - 1000 / 150) < 0.01, "150 columns a second: " + d.ms);
        }

        // Both lanes put the same moment under the playhead line: the
        // waveforms and grids are drawn on one timeline. (Their bar
        // numbers differ by one on B04: Engine's own grid starts its bar 1
        // at 2.222 s, a bar after rekordbox's at 0 s.)
        const timeUnderLine = (lane) => {
            const strip = findChild(lane, "waveformStrip");
            const tile = tilesOf(lane).find((t) => strip.x + t.x <= popup.lineX
                                            && strip.x + t.x + t.width > popup.lineX);
            verify(tile !== undefined, "a tile under the line");
            return tile.viewStartMs + (popup.lineX - strip.x - tile.x) / popup.pxPerMs;
        };
        const sameTime = (why) => {
            const top = timeUnderLine(lanes[0]);
            const bottom = timeUnderLine(lanes[1]);
            verify(Math.abs(top - bottom) < 1e-6, why + ": " + top + " and " + bottom);
            verify(Math.abs(top - popup.centerMs) <= 1 / popup.pxPerMs, why + ": the playhead's "
                   + popup.centerMs + ", drawn at " + top);
        };
        sameTime("opened");
        popup.zoomBy(2, popup.lineX);
        sameTime("zoomed");
        popup.scrollBy(300);
        sameTime("scrolled");
        popup.follow();
        realPlayback.seek(30000);
        tryVerify(() => Math.abs(realPlayback.position - 30000) < 50, 5000);
        sameTime("seeked");

        // The single views draw the same detail.
        box.activated(0);
        compare(popup.showingBoth, false);
        tryVerify(() => popup.hasDetail, 10000, "rekordbox's own detail");
        compare(popup.detail.columns.byteLength, both[0].bytes, "rekordbox: the same columns as in Both");
        verify(Math.abs(popup.detail.msPerColumn - both[0].ms) < 0.01, "at the same step");
        box.activated(1);
        tryCompare(realPlayback, "currentFormat", "engine");
        tryVerify(() => popup.hasDetail && popup.look === "engine", 30000, "Engine's own detail");
        compare(popup.detail.columns.byteLength, both[1].bytes, "Engine: the same columns as in Both");
        verify(Math.abs(popup.detail.msPerColumn - both[1].ms) < 0.01, "at the same step");
        popup.close();
        tryCompare(popup, "visible", false);
        realPlayback.stop();
    }

    function test_bothLetsGoWhenThePlayerMovesOn() {
        const o = openOn(t73(), {playbackController: realPlayback});
        const popup = openBoth(o);
        const reads = o.c.zoomDetailReads();
        const next = o.c.zoomTrack(b01);
        realPlayback.load(next.format, next.libraryPath, next.sourceId, next.filePath, next.title, next.artist,
                          next.artworkPath, next.cues, next.fallbackArtworkPath, false);
        compare(realPlayback.currentSourceId, b01);
        compare(popup.loadedSide, -1);
        compare(popup.showingBoth, false, "Both stops with B04 gone from the player");
        compare(popup.lanes.length, 1, "one lane, the player's");
        compare(findChild(popup, "zoomSideBox").visible, false);
        tryVerify(() => popup.hasDetail, 10000, "B01's own detail");
        compare(findChild(popup, "zoomTitle").text, row(o.c, b01).title);
        wait(500);
        compare(o.c.zoomDetailReads(), reads, "no read of B04 starts");
        popup.close();
        tryCompare(popup, "visible", false);
        realPlayback.stop();
    }

    function test_closingStopsTheZoomRead() {
        const o = openOn(t73(), {playbackController: realPlayback});
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);
        const popup = findChild(o.page, "waveformZoomPopup");
        // At once, so that it is closed before the save is over.
        popup.enter = null;
        popup.exit = null;
        const reads = o.c.zoomDetailReads();
        saveWhile(o, () => {
            o.page.openZoom(b04, "both");
            compare(popup.visible, true);
            compare(o.c.zoomDetailReads(), reads, "held while the save writes");
            popup.close();
            compare(popup.visible, false);
        });
        wait(1000);
        compare(o.c.zoomDetailReads(), reads, "closed: nothing is read once the save is over");
        compare(o.c.zoomDetail(b04).ready, false);
        realPlayback.stop();
    }

    function test_bothIsReadAgainAfterAWrite() {
        const o = openOn(t73(), {playbackController: realPlayback});
        const popup = openBoth(o);
        const reads = o.c.zoomDetailReads();
        saveWhile(o, () => {});
        tryVerify(() => o.c.zoomDetailReads() > reads, 10000, "Engine's side is read again after the save");
        tryVerify(() => popup.sides[1].detailed === true, 30000);
        popup.close();
        tryCompare(popup, "visible", false);
        realPlayback.stop();
    }

    function test_bothLanesKeepEachSidesTimeline() {
        const o = openOn(t73(), {playbackController: realPlayback});
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);
        const open = delegateInView(o.page, b04);
        clickOn(findChild(open, "rowTitle"));
        const engine = findChild(open, "comparisonEngine");
        tryVerify(() => engine.opensZoom, 30000, "Engine's lane can be opened");
        findChild(o.page, "trackList").positionViewAtIndex(o.c.tracks.indexOf(b04), ListView.Beginning);
        verify(waitForPolish(o.page.Window.window));
        const popup = findChild(o.page, "waveformZoomPopup");
        const box = findChild(popup, "zoomSideBox");
        const nearestBeat = (ticks, ms) => ticks.reduce(
            (best, t) => Math.abs(t.timeMs - ms) < Math.abs(best - ms) ? t.timeMs : best, Infinity);
        const settle = () => {
            realPlayback.seek(30000);
            tryVerify(() => popup.lengthKnown && Math.abs(realPlayback.position - 30000) < 50, 10000);
        };

        // Engine's single view, then Both: rekordbox's lane from the page.
        clickOn(engine);
        tryCompare(popup, "opened", true, 10000);
        compare(realPlayback.currentFormat, "engine");
        tryVerify(() => popup.hasDetail, 30000, "Engine's own detail");
        settle();
        const engineStart = popup.detail.startMs || 0;
        compare(engineStart, 0, "Engine's own view does not move its waveform");
        compare(o.c.zoomDetail(b04).ready, false, "one view: the page reads nothing, the player decoded the file");
        tryVerify(() => popup.ticks.length > 0, 10000);
        const engineBeat = nearestBeat(popup.ticks, 30000);
        box.activated(2);
        tryVerify(() => popup.showingBoth && popup.sides[0].detailed === true, 30000, "rekordbox's detail is read");
        compare(o.c.zoomDetail(b04).engineRead, false, "Both reads rekordbox's side only: Engine's file is not decoded twice");
        const shift = popup.sides[0].startMs;
        verify(shift < -20, "the lead-in moves rekordbox's side: " + shift);
        compare(popup.lanes[0].startMs, shift, "rekordbox's lane is drawn from the page's read, moved by it");
        compare(popup.lanes[1].startMs, engineStart, "Engine's lane where its own view draws it");
        tryVerify(() => popup.lanes[0].ticks.length > 0, 10000);
        const rekordboxBeatInBoth = nearestBeat(popup.lanes[0].ticks, 30000);
        compare(nearestBeat(popup.lanes[1].ticks, 30000), engineBeat, "Engine's beats where its own view has them");

        // rekordbox's single view: the same offset and the same beat.
        box.activated(0);
        tryCompare(realPlayback, "currentFormat", "rekordbox");
        tryVerify(() => popup.hasDetail && popup.look === "rekordbox-blue", 30000, "rekordbox's own detail");
        settle();
        verify(Math.abs(popup.detail.startMs - shift) < 1e-6,
               "rekordbox's own view moves its waveform as its lane in Both did: " + popup.detail.startMs + " and " + shift);
        tryVerify(() => popup.ticks.length > 0, 10000);
        verify(Math.abs(nearestBeat(popup.ticks, 30000) - rekordboxBeatInBoth) < 0.5,
               "and its beats: " + nearestBeat(popup.ticks, 30000) + " and " + rekordboxBeatInBoth);

        // Both again, rekordbox loaded: Engine's lane now from the page.
        box.activated(2);
        tryVerify(() => popup.showingBoth && popup.sides[1].detailed === true, 30000, "Engine's detail is read");
        compare(popup.lanes[1].startMs, engineStart, "Engine's lane from the page's read is not moved");
        compare(popup.lanes[0].startMs, shift, "rekordbox's lane, the player's own now, is where it was");
        compare(nearestBeat(popup.lanes[1].ticks, 30000), engineBeat);
        popup.close();
        tryCompare(popup, "visible", false);
        realPlayback.stop();
    }

    function test_aRowPlaysFromItsCover() {
        const o = openOn(t73(), {playbackController: realPlayback});
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);
        // The preview's bar fades out and gives back its room: the rows
        // move up meanwhile.
        tryVerify(() => !findChild(o.page, "previewProgress").visible, 5000, "the bar is gone");
        const item = delegateInView(o.page, b01);
        tryVerify(() => o.c.rowAnalysis(b01).ready === true, 30000, "B01 is read");
        const key = findChild(item, "rowPlayButton");
        verify(key !== null, "the row has a play key");
        mouseMove(o.page, 1, 1);
        compare(key.visible, false, "hidden until the row is hovered");
        const cover = findChild(item, "rowArtwork");
        mouseMove(cover, cover.width / 2, cover.height / 2);
        tryCompare(key, "visible", true);
        compare(key.enabled, true, "B01 has its file on the stick");
        wait(500);
        waitForRendering(o.page);
        if (screenshotDir) {
            grabImage(o.page).save(screenshotDir + "/BeatGridsWaveformsPage-cover-play.png");
        }
        mouseClick(key);
        tryCompare(realPlayback, "currentSourceId", b01);
        compare(realPlayback.currentFormat, "rekordbox");
        compare(realPlayback.currentLibraryPath, o.page.rekordboxPath);
        tryCompare(realPlayback, "playing", true);
        compare(o.c.isTicked(b01), false, "the click ticks nothing");
        compare(item.expanded, false, "and opens nothing");
        mouseMove(o.page, 1, 1);
        verify(key.visible, "shown while it is the track playing");
        compare(key.text, "Pause");
        mouseClick(key);
        tryCompare(realPlayback, "playing", false);
        realPlayback.stop();
    }

    function test_rowWaveformsScreenshot() {
        const o = openOn(t73(), {playbackController: realPlayback});
        showPlaylist(o.page, "T73 Renamed");
        o.c.setTicked(b01, true);
        o.c.setTicked(b04, true);
        waitSettled(o.c);
        for (const id of [b01, b04, b12]) {
            tryVerify(() => o.c.rowAnalysis(id).ready === true, 30000, id + " is read");
        }
        verify(waitForPolish(o.page.Window.window));
        tryVerify(() => rowWaveformOf(trackDelegate(o.page, b01)).visible, 10000);
        waitForRendering(o.page);
        if (screenshotDir) {
            grabImage(o.page).save(screenshotDir + "/BeatGridsWaveformsPage-row-waveforms.png");
        }
    }

    function test_openRowScreenshot() {
        const o = openOn(t73(), {playbackController: realPlayback});
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);
        const row = delegateInView(o.page, b04);
        clickOn(findChild(row, "rowTitle"));
        compare(row.expanded, true);
        const rekordbox = findChild(row, "comparisonRekordbox");
        const engine = findChild(row, "comparisonEngine");
        tryVerify(() => rekordbox.byteColumns > 0 && engine.byteColumns > 0, 30000, "both waveforms are drawn");
        tryVerify(() => o.c.engineAnalysis(b04).ready === true, 30000);
        findChild(o.page, "trackList").positionViewAtIndex(o.c.tracks.indexOf(b04), ListView.Beginning);
        verify(waitForPolish(o.page.Window.window));
        wait(300);
        waitForRendering(o.page);
        if (screenshotDir) {
            grabImage(o.page).save(screenshotDir + "/BeatGridsWaveformsPage-open-row.png");
        }
    }

    function test_popupScreenshots() {
        const o = openOn(t73(), {playbackController: realPlayback});
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);
        const open = delegateInView(o.page, b04);
        clickOn(findChild(open, "rowTitle"));
        const rekordbox = findChild(open, "comparisonRekordbox");
        const engine = findChild(open, "comparisonEngine");
        tryVerify(() => rekordbox.opensZoom && engine.opensZoom, 30000, "both lanes can be opened");
        const list = findChild(o.page, "trackList");
        list.positionViewAtIndex(o.page.controller.tracks.indexOf(b04), ListView.Beginning);
        verify(waitForPolish(o.page.Window.window));
        const popup = findChild(o.page, "waveformZoomPopup");
        const rowView = rowWaveformOf(open);
        for (const [lane, name] of [[engine, "engine"], [rekordbox, "rekordbox"], [rowView, "both"]]) {
            clickOn(lane);
            tryCompare(popup, "opened", true, 10000);
            tryVerify(() => popup.lengthKnown && popup.hasDetail, 30000, name + "'s detail");
            if (name === "both") {
                tryVerify(() => popup.showingBoth && popup.lanes.length === 2 && popup.lanes.every(
                              (l) => !!l.columns && Math.abs(l.columnMs - 1000 / 150) < 0.01), 30000,
                          "both sides' detail");
            }
            realPlayback.seek(30000);
            tryVerify(() => Math.abs(realPlayback.position - 30000) < 50, 5000);
            wait(300);
            waitForRendering(o.page);
            if (screenshotDir) {
                grabImage(testCase).save(screenshotDir + "/BeatGridsWaveformsPage-popup-" + name + ".png");
            }
            popup.close();
            tryCompare(popup, "visible", false);
        }
        realPlayback.stop();
    }

    function test_theRowWaveformsMarkTheDamagedTrack() {
        const stick = t73();
        const o = openOn(stick, {playbackController: realPlayback});
        showPlaylist(o.page, "T73 Renamed");
        waitSettled(o.c);
        const row = delegateInView(o.page, b04);
        const sourceView = rowWaveformOf(row);
        // Before anything is said, no marks.
        compare(sourceView.damageRemark, "");
        compare(sourceView.damageAtMs, -1);

        // The ledger says B04's file is damaged at 1:42, and that Engine
        // has its own grid back of that decode (as a restore leaves it):
        // a save would have written it, so the rows are told to ask again,
        // as Main.qml does.
        const rb = o.c.zoomTrack(b04);
        verify(rb.filePath.length > stick.length, "the row names its file");
        verify(stickFixture.writeAnalysisLedger(stick, [
            {path: rb.filePath.substring(stick.length), damagedAudio: "d102000", engineGrid: false},
        ]));
        DamagedAudioMarks.refresh();
        tryCompare(sourceView, "damageRemark", "Audio damaged at 1:42: the beat grid after it may be off.", 10000,
                   "the row waveform's sentence");
        tryCompare(sourceView, "damageAtMs", 102000, 10000, "the marker's time");
        if (screenshotDir) {
            waitForRendering(o.page);
            grabImage(o.page).save(screenshotDir + "/BeatGridsWaveformsPage-damage-row.png");
        }

        // Opened: rekordbox's lane is marked (its library still holds
        // Seabass's grid), Engine's is not (it has its own back).
        clickOn(findChild(row, "rowTitle"));
        compare(row.expanded, true);
        const rekordbox = findChild(row, "comparisonRekordbox");
        const engine = findChild(row, "comparisonEngine");
        tryVerify(() => o.c.engineAnalysis(b04).ready === true, 30000, "Engine's side is read");
        tryCompare(rekordbox, "damageRemark", "Audio damaged at 1:42: the beat grid after it may be off.", 10000,
                   "rekordbox's lane is marked");
        tryCompare(rekordbox, "damageAtMs", 102000, 10000);
        tryCompare(engine, "damageRemark", "", 10000, "Engine has its own grid back: no mark on its lane");
        compare(engine.damageAtMs, -1);
        if (screenshotDir) {
            waitForRendering(o.page);
            grabImage(o.page).save(screenshotDir + "/BeatGridsWaveformsPage-damage-open.png");
        }
    }
    function test_theBrowsePanesControllerOnlyPairs() {
        const stick = t73();
        const panel = createTemporaryObject(detailPanelComponent, testCase, {
            addCueController: {statusMessage: "", errorMessage: "", busy: false},
            playbackController: realPlayback,
            rekordboxPath: stick + "/PIONEER",
            enginePath: stick + "/Engine Library",
            format: "rekordbox",
            libraryPath: stick + "/PIONEER",
        });
        verify(panel !== null);
        panel.readStick();
        const c = panel.stick;
        verify(c !== null && c !== undefined, "the pane made its controller");
        compare(c.pairingOnly, true);
        tryVerify(() => c.loaded && !c.loading, 120000, "the stick is read " + c.errorMessage);
        compare(c.errorMessage, "");
        // Give a preview the turns of the event loop it would need.
        wait(300);
        compare(c.previewBusy, false, "no preview runs");
        compare(c.previewTotal, 0, "none was started");
        compare(c.tracks.count, 0, "no rows are built");

        // A save (the page's own, or another's) asks no preview either.
        c.grids = false;
        c.grids = true;
        wait(300);
        compare(c.previewBusy, false);
        compare(c.previewTotal, 0);

        // The pairing, on the same read: B04 is in both libraries.
        const engineId = c.engineZoomTrack(b04).sourceId;
        verify(engineId.length > 0, "B04 has an Engine row");
        compare(c.rekordboxIdFor("rekordbox", b04), b04);
        compare(c.rekordboxIdFor("engine", engineId), b04, "Engine's id gives rekordbox's");
        compare(c.rekordboxIdFor("rekordbox", "no-such-track"), "", "not in rekordbox");
        compare(c.rekordboxIdFor("engine", "no-such-track"), "", "not in Engine");
        compare(c.rekordboxIdFor("onelibrary", b04), "", "another format");
        compare(c.rekordboxIdFor("rekordbox", ""), "");
    }

    // #397, as Sebastian did it: a track playing, the popup opened from
    // its waveform in Browse's details pane, then Engine DJ's waveform
    // picked in the popup's box. The player goes on from the same place,
    // never from the start; and back to rekordbox's the same way. Also
    // with the stick read before the zoom (a second zoom).
    Component {
        id: originalViewStub
        QtObject {
            property bool available: true
            property string why: ""
            property string note: ""
            property string library: "rekordbox"
            property bool nowIsSeabass: true
            property var detail: ({})
            function request(format, libraryPath, sourceId, filePath) {}
            function release() {}
            function beatTicksAt(durationMs, widthPx, shift) { return []; }
        }
    }
    function test_theDetailsPanesPopupSwitchKeepsThePlace_data() {
        return [{tag: "the first zoom", readFirst: false, experimental: false},
                {tag: "the stick read already", readFirst: true, experimental: false},
                {tag: "Experimental, an original kept", readFirst: true, experimental: true}];
    }
    function test_theDetailsPanesPopupSwitchKeepsThePlace(data) {
        const stick = t73();
        const panel = createTemporaryObject(detailPanelComponent, testCase, {
            addCueController: {statusMessage: "", errorMessage: "", busy: false},
            playbackController: realPlayback,
            rekordboxPath: stick + "/PIONEER",
            enginePath: stick + "/Engine Library",
            format: "rekordbox",
            libraryPath: stick + "/PIONEER",
        });
        verify(panel !== null);
        if (data.experimental) {
            // Experimental's Now / Original: rekordbox's copy has an
            // original kept, offered as a third, view-only side.
            panel.appSettingsController = {experimentalFeaturesEnabled: true, keyNotation: "camelot",
                                           waveformZoomBars: 0};
            panel.originalAnalysisView = createTemporaryObject(originalViewStub, testCase);
        }
        panel.readStick();
        const c = panel.stick;
        tryVerify(() => c.loaded && !c.loading, 120000, "the stick is read " + c.errorMessage);
        const rekordbox = c.zoomTrack(b04);
        const engine = c.engineZoomTrack(b04);
        verify((engine.filePath || "").length > 0, "B04 has Engine's copy");
        // The fixture's audio is only the files' first bytes: a minute
        // that plays, in place of each copy's file.
        verify(artworkFixture.writeBeatWav(rekordbox.filePath, 60, 120));
        if (engine.filePath !== rekordbox.filePath) {
            verify(artworkFixture.writeBeatWav(engine.filePath, 60, 120));
        }
        if (!data.readFirst) {
            // As on the first zoom: the pane has not read the stick yet.
            panel.stickAskedKey = "";
            panel.stickReadKey = "";
        }
        // Played from Browse's list, as Browse loads it.
        realPlayback.load("rekordbox", stick + "/PIONEER", b04, rekordbox.filePath, rekordbox.title, rekordbox.artist,
                          "", [], "", true);
        tryVerify(() => realPlayback.duration > 0 && realPlayback.playing, 10000, "playing rekordbox's copy");
        realPlayback.seek(40000);
        tryVerify(() => realPlayback.position >= 40000 && realPlayback.position < 41000, 5000, "seeked");
        panel.showFor({sourceId: b04, title: rekordbox.title, artist: rekordbox.artist, cues: [],
                       durationSeconds: 60, playlistNames: [], streamingSource: "", filePath: rekordbox.filePath});
        waitForPolish(testCase.Window.window);
        const view = findChild(panel, "trackDetailPanelWaveform");
        tryVerify(() => view.opensZoom, 10000, "the pane's waveform opens the popup");
        mouseClick(view, view.width / 2, view.height / 2);
        const popup = findChild(panel, "waveformZoomPopup");
        tryCompare(popup, "opened", true);
        tryVerify(() => popup.sides.length >= 2 && popup.sideChoices[1].available === true, 30000,
                  "Engine DJ's side is offered: " + JSON.stringify(popup.sideChoices));
        compare(popup.sides.length, data.experimental ? 3 : 2, "the box's sides");
        verify(realPlayback.playing, "still playing once open");
        verify(realPlayback.position >= 40000 && realPlayback.position < 43000,
               "opening moved nothing: " + realPlayback.position);
        const box = findChild(popup.contentItem, "zoomSideBox");
        for (const side of [1, 0]) {
            const before = realPlayback.position;
            // Picked with the mouse, as in the app.
            box.popup.open();
            tryCompare(box.popup, "opened", true);
            const entry = findChild(box.popup.contentItem, "zoomSideEntry_" + side);
            verify(entry !== null && entry.enabled, "the entry for side " + side);
            mouseClick(entry);
            tryCompare(realPlayback, "currentFormat", side === 1 ? "engine" : "rekordbox", 5000,
                       "that side's copy is loaded");
            tryVerify(() => popup.pendingSideMs < 0 && popup.lengthKnown, 10000, "the switch has finished");
            tryVerify(() => realPlayback.playing, 5000, "playing on after the switch to " + side);
            wait(300);
            verify(realPlayback.position >= before - 100 && realPlayback.position < before + 2500,
                   "at the same place after the switch to " + side + ": " + realPlayback.position + ", was " + before);
        }
        popup.close();
        realPlayback.stop();
    }

    function test_theBeatGridsPagesControllerStillPreviews() {
        const o = openOn(t73());
        compare(o.c.pairingOnly, false);
        waitSettled(o.c);
        verify(o.c.tracks.count > 0);
    }

    function test_selectOnlyWithConflictRows() {
        const stick = t73();
        const spare = stickFixture.plantPlaylist(stick, "Spare", ["rekordbox", "onelibrary", "engine"], 4);
        stickFixture.plantPlaylist(stick, "Lists Apart", ["rekordbox", "onelibrary", "engine"], 2);
        verify(stickFixture.addOneLibraryRow(stick, "Lists Apart", spare[2]));
        verify(stickFixture.addRekordboxRow(stick, "Lists Apart", spare[3]));
        const o = openOn(stick);
        waitSettled(o.c);
        o.c.shownPlaylist = "Lists Apart";
        waitSettled(o.c);
        // An option changed clears the states; the conflict rows get none.
        o.c.grids = false;
        waitSettled(o.c);
        o.c.grids = true;
        waitSettled(o.c);
        const kind = o.c.selectionCount("unedited") > 0 ? "unedited" : "unanalysed";
        verify(o.c.selectionCount(kind) > 0, "something to select");
        // The rows are the two both list, then the one only OneLibrary
        // lists and the one only export.pdb lists.
        compare(o.c.tracks.count, 4);
        const c2 = o.c.tracks.get(2).rekordboxId;
        const c3 = o.c.tracks.get(3).rekordboxId;
        verify(o.c.tracks.get(2).conflict, "row 2 is in conflict");
        verify(o.c.tracks.get(3).conflict, "row 3 is in conflict");
        o.c.selectOnly(kind);
        compare(o.c.tickedCount, o.c.selectionCount(kind));
        compare(o.c.isTicked(c2), false);
        compare(o.c.isTicked(c3), false);

        // A conflict row ticked in another playlist is unticked by it.
        o.c.shownPlaylist = "Spare";
        waitSettled(o.c);
        // c2 must be of the kind, or the old code left it alone anyway.
        compare(o.c.selectionCount(kind), 4, "every Spare row, c2 too, is of the kind");
        o.c.setTicked(c2, true);
        compare(o.c.isTicked(c2), true);
        o.c.shownPlaylist = "Lists Apart";
        waitSettled(o.c);
        o.c.selectOnly(kind);
        compare(o.c.isTicked(c2), false, "Select only unticks the conflict row");
        compare(o.c.isTicked(c3), false);
    }
}
