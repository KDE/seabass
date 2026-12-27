// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// One genre for many tracks at once (#370): "Set genre..." in a playlist's
// menu and in All tracks', with the real controllers on a copy of
// tests/fixtures/one_stick_two_catalogs where one track's genre cannot be
// read. Before OK the dialog says how many tracks get the genre, how many
// are left out and why; OK stages them exactly as typed; the menu's one
// item takes the whole batch back; All tracks' also says which genres are
// then on no track; past 255 characters OK stays off.
//
// With SEABASS_SCREENSHOT_DIR set it also saves the dialog's count and
// the menu's Undo.
TestCase {
    id: testCase
    name: "BrowseSetGenre"
    width: 1100
    height: 900
    visible: true
    when: windowShown

    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/one_stick_two_catalogs").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    Component {
        id: scanComponent
        ScanController {}
    }
    PlaybackController {
        id: realPlayback
        writePlaces: EditSessionRegistry.writePlaces
    }
    AppSettingsController { id: realAppSettings }
    Component {
        id: pageComponent
        ScanPage {}
    }
    // Puts text on the clipboard, for a paste.
    TextField {
        id: clipboardSource
        visible: false
    }

    function init() {
        failOnWarning(/TypeError/);
        failOnWarning(/ReferenceError/);
    }
    function cleanup() {
        EditSessionRegistry.discardAll();
        realPlayback.stop();
    }

    function shot(name) {
        if (typeof screenshotDir !== "undefined" && screenshotDir && screenshotDir.length > 0) {
            const content = testCase.Window.window.contentItem;
            waitForRendering(content);
            grabImage(content).save(screenshotDir + "/" + name + ".png");
        }
    }
    function paste(field, text) {
        clipboardSource.text = text;
        clipboardSource.selectAll();
        clipboardSource.copy();
        field.forceActiveFocus();
        field.selectAll();
        field.paste();
    }

    // A fresh stick whose first track's genre cannot be read, a playlist
    // holding that track and others, and the page over it.
    function setUp() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const libraryId = EditSessionRegistry.libraryIdForPath(stick + "/PIONEER");
        if (EditSessionRegistry.hasSession(libraryId)) {
            EditSessionRegistry.closeSession(libraryId);
        }
        const scan = createTemporaryObject(scanComponent, testCase);
        scan.scan("rekordbox", stick + "/PIONEER");
        tryVerify(() => !scan.busy && scan.tracks.trackCount() > 0, 120000, "the scan finishes");
        // A playlist with more than one track, one of them the broken one.
        let playlist = "";
        let rows = [];
        for (const name of scan.playlistNames) {
            const listed = scan.playlistTracks(name).filter(t => t.filePath);
            if (listed.length > rows.length) {
                playlist = name;
                rows = listed;
            }
        }
        verify(rows.length >= 3, "the fixture has a playlist of three tracks or more");
        const broken = rows[0];
        verify(stickFixture.danglingRekordboxGenre(stick, Number(broken.sourceId)), "one genre made unreadable");
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 900, stickLabel: "TESTSTICK", rekordboxPath: stick + "/PIONEER",
            enginePath: stick + "/Engine Library", playbackController: realPlayback,
            appSettingsController: realAppSettings});
        verify(page !== null);
        const list = findChild(page, "trackListView");
        tryVerify(() => list.count > 1, 120000, "the page lists the stick");
        return {stick: stick, page: page, playlist: playlist, rows: rows, broken: broken,
                controller: page.trackEditController,
                session: EditSessionRegistry.sessionFor(libraryId)};
    }

    function openPlaylistDialog(env) {
        env.page.openPlaylistMenu(env.playlist, null);
        const menu = findChild(env.page, "playlistMenu");
        tryCompare(menu, "opened", true);
        const item = findChild(env.page, "setPlaylistGenreItem");
        verify(item.visible && item.enabled, "Set genre... is offered");
        compare(item.text, "Set genre...");
        item.triggered();
        menu.close();
        const dialog = findChild(env.page, "setGenreDialog");
        tryCompare(dialog, "opened", true);
        return dialog;
    }

    // The playlist's: counted before OK, staged exactly as typed, the
    // unreadable one left out and said so, one Undo for the batch.
    function test_1_aPlaylistsTracksGetOneGenre() {
        const env = setUp();
        const dialog = openPlaylistDialog(env);
        const field = findChild(dialog, "setGenreField");
        const summary = findChild(dialog, "setGenreSummary");
        const ok = dialog.standardButton(Dialog.Ok);
        tryVerify(() => dialog.plan.known === true, 30000, "the stick is read");
        paste(field, "zz Batch GENRE");
        const changing = env.rows.length - 1;
        tryCompare(dialog.plan, "change", changing);
        compare(dialog.plan.unreadable, 1);
        compare(summary.text, changing + " tracks get the genre \u201Czz Batch GENRE\u201D. 1 is left out: Seabass "
                + "can't read its genre. Set it in rekordbox and export the stick again.");
        verify(ok.enabled, "OK is on");
        verify(summary.text.indexOf("\u2014") < 0 && summary.text.indexOf("--") < 0, "no dashes");
        compare(env.session.pendingCount, 0, "nothing is staged before OK");
        shot("370-batch-1-count-left-out");
        ok.clicked();
        tryCompare(dialog, "visible", false);
        for (const row of env.rows.slice(1)) {
            compare(env.controller.stagedGenre(row.filePath), "zz Batch GENRE", "staged exactly as typed");
        }
        verify(!env.controller.hasStagedGenre(env.broken.filePath), "the unreadable one is left out");

        // The menu's one item takes the whole batch back.
        env.page.openPlaylistMenu(env.playlist, null);
        const menu = findChild(env.page, "playlistMenu");
        tryCompare(menu, "opened", true);
        const back = findChild(env.page, "takeBackPlaylistGenreItem");
        verify(back.visible && back.enabled);
        compare(back.text, "Don't set the genre of the " + changing + " tracks");
        shot("370-batch-2-undo");
        back.triggered();
        menu.close();
        tryVerify(() => env.rows.every(row => !env.controller.hasStagedGenre(row.filePath)), 5000, "all taken back");
        compare(back.visible, false);
    }

    // Too long: said, OK off. Nothing to change: said, OK off.
    function test_2_tooLongOrNothingToChangeKeepsOkOff() {
        const env = setUp();
        const dialog = openPlaylistDialog(env);
        const field = findChild(dialog, "setGenreField");
        const summary = findChild(dialog, "setGenreSummary");
        const ok = dialog.standardButton(Dialog.Ok);
        tryVerify(() => dialog.plan.known === true, 30000, "the stick is read");
        paste(field, "g".repeat(256));
        tryCompare(dialog.plan, "tooLong", true);
        compare(summary.text, "A genre can be at most 255 characters long. Shorten it to set it.");
        verify(!ok.enabled, "OK is off");
        paste(field, "g".repeat(255));
        tryCompare(dialog.plan, "tooLong", false);
        verify(ok.enabled, "one at the cap can be set");
        ok.clicked();
        tryCompare(dialog, "opened", false);
        const again = openPlaylistDialog(env);
        tryVerify(() => again.plan.known === true, 30000);
        paste(findChild(again, "setGenreField"), "g".repeat(255));
        tryCompare(again.plan, "change", 0);
        verify(findChild(again, "setGenreSummary").text.startsWith("No track changes. "
               + (env.rows.length - 1) + " already have it."), findChild(again, "setGenreSummary").text);
        verify(!again.standardButton(Dialog.Ok).enabled, "nothing to change: OK is off");
        again.reject();
    }

    // All tracks': every track, and the genres then on no track named
    // before OK.
    function test_3_allTracksSaysWhichGenresGo() {
        const env = setUp();
        const list = findChild(env.page, "playlistList");
        list.fixedRowContextRequested("all", env.page);
        const menu = findChild(env.page, "allTracksMenu");
        tryCompare(menu, "opened", true);
        const item = findChild(env.page, "setAllTracksGenreItem");
        verify(item.visible && item.enabled);
        item.triggered();
        menu.close();
        const dialog = findChild(env.page, "setGenreDialog");
        tryCompare(dialog, "opened", true);
        verify(dialog.wholeLibrary);
        tryVerify(() => dialog.plan.known === true, 30000, "the stick is read");
        paste(findChild(dialog, "setGenreField"), "Zz Everything");
        tryVerify(() => dialog.plan.change > 0, 5000);
        verify(dialog.plan.genresGone > 0, "the fixture's genres go");
        const said = findChild(dialog, "setGenreSummary").text;
        verify(said.indexOf(dialog.plan.genresGone === 1 ? "1 genre is then on no other track Seabass lists: "
               : dialog.plan.genresGone + " genres are then on no other track Seabass lists: ") >= 0, said);
        verify(said.indexOf("1 is left out: Seabass can't read its genre.") >= 0, said);
        shot("370-batch-3-all-tracks");
        const changing = dialog.plan.change;
        dialog.standardButton(Dialog.Ok).clicked();
        tryCompare(dialog, "visible", false);
        list.fixedRowContextRequested("all", env.page);
        tryCompare(menu, "opened", true);
        const back = findChild(env.page, "takeBackAllTracksGenreItem");
        verify(back.visible);
        compare(back.text, "Don't set the genre of the " + changing + " tracks");
        back.triggered();
        menu.close();
        tryCompare(back, "visible", false);
    }

    // An empty field sets nothing (R4-S4): OK off and not the default,
    // Enter does nothing, and the dialog says what to do.
    function test_4_anEmptyFieldSetsNothing() {
        const env = setUp();
        const dialog = openPlaylistDialog(env);
        const field = findChild(dialog, "setGenreField");
        tryVerify(() => dialog.plan.known === true, 30000, "the stick is read");
        compare(field.text, "");
        verify(!dialog.standardButton(Dialog.Ok).enabled, "OK is off over an empty field");
        compare(findChild(dialog, "setGenreSummary").text,
                "Type the genre to set. Seabass does not take the genre off many tracks at once.");
        field.forceActiveFocus();
        keyClick(Qt.Key_Return);
        wait(50);
        verify(dialog.opened, "Enter does not accept");
        compare(env.session.pendingCount, 0, "nothing is staged");
        dialog.reject();
    }

    // The batch is the playlist's, not its shown path's (R4-S3): renamed
    // while it waits, its menu still takes the whole batch back.
    function test_5_aRenamedPlaylistStillTakesItsBatchBack() {
        const env = setUp();
        const dialog = openPlaylistDialog(env);
        tryVerify(() => dialog.plan.known === true, 30000, "the stick is read");
        paste(findChild(dialog, "setGenreField"), "Zz Renamed");
        tryVerify(() => dialog.plan.change > 0, 5000);
        const changing = dialog.plan.change;
        dialog.standardButton(Dialog.Ok).clicked();
        tryCompare(dialog, "visible", false);
        const titles = findChild(env.page, "playlistMenu").titles;
        verify(env.page.playlistEditController.renamePlaylist(env.page.rekordboxPath, env.page.enginePath,
                                                               env.playlist, "Zz Other Name", titles));
        const renamed = env.playlist.indexOf("/") >= 0
            ? env.playlist.slice(0, env.playlist.lastIndexOf("/") + 1) + "Zz Other Name" : "Zz Other Name";
        tryVerify(() => env.page.pendingRenames[renamed] !== undefined
                  || Object.values(env.page.pendingRenames).indexOf(renamed) >= 0
                  || Object.keys(env.page.pendingRenames).length > 0, 5000, "the rename is staged");
        env.page.openPlaylistMenu(renamed, null);
        const menu = findChild(env.page, "playlistMenu");
        tryCompare(menu, "opened", true);
        const back = findChild(env.page, "takeBackPlaylistGenreItem");
        verify(back.visible, "the renamed playlist's menu still has its batch");
        compare(back.text, "Don't set the genre of the " + changing + " tracks");
        back.triggered();
        menu.close();
        tryVerify(() => env.rows.every(row => !env.controller.hasStagedGenre(row.filePath)), 5000, "all taken back");
    }

    // Two rows with one name in the scan (R5-S3): the scan lists one row
    // per name and gives #324's twins names of their own, so the one way
    // left would be a new playlist made with the old name of one renamed
    // while its batch waits. That is refused: the stick has the name. The
    // renamed one keeps its batch, under its new name.
    function test_6_aNewPlaylistCannotTakeARenamedOnesOldName() {
        const env = setUp();
        const dialog = openPlaylistDialog(env);
        tryVerify(() => dialog.plan.known === true, 30000, "the stick is read");
        paste(findChild(dialog, "setGenreField"), "Zz Old Name");
        tryVerify(() => dialog.plan.change > 0, 5000);
        const changing = dialog.plan.change;
        dialog.standardButton(Dialog.Ok).clicked();
        tryCompare(dialog, "visible", false);
        const staged = env.session.pendingCount;
        const titles = findChild(env.page, "playlistMenu").titles;
        const editor = env.page.playlistEditController;
        verify(editor.renamePlaylist(env.page.rekordboxPath, env.page.enginePath, env.playlist, "Zz Bee", titles),
               editor.errorMessage);
        const sidebar = findChild(env.page, "playlistList");
        tryVerify(() => env.session.pendingCount === staged + 1, 30000, "the rename is staged: " + editor.errorMessage);
        tryVerify(() => sidebar.treeRows.some(r => r.path === "Zz Bee"), 5000, "the rename shows");
        const refused = createTemporaryObject(createRefusedSpy, testCase, {target: editor});
        verify(editor.createPlaylist(env.page.rekordboxPath, env.page.enginePath, env.playlist), editor.errorMessage);
        tryCompare(refused, "count", 1, 30000);
        verify(editor.errorMessage.startsWith("There is already a playlist or folder that reads \"" + env.playlist + "\""),
               editor.errorMessage);
        compare(env.session.pendingCount, staged + 1, "nothing more staged");
        verify(!sidebar.treeRows.some(r => r.path === env.playlist), "no row with the old name");
        env.page.openPlaylistMenu("Zz Bee", null);
        const menu = findChild(env.page, "playlistMenu");
        tryCompare(menu, "opened", true);
        compare(menu.genreBatch, "playlist:" + env.playlist);
        compare(findChild(env.page, "takeBackPlaylistGenreItem").text, "Don't set the genre of the " + changing + " tracks");
        menu.close();
    }
    Component {
        id: createRefusedSpy
        SignalSpy { signalName: "createRefused" }
    }

    // The menu's Undo while the stick is being read takes nothing back
    // and says so in the page, with no track pane open (R5-N1).
    function test_7_aTakeBackWhileTheStickIsReadSaysWhyInThePage() {
        const env = setUp();
        const dialog = openPlaylistDialog(env);
        tryVerify(() => dialog.plan.known === true, 30000, "the stick is read");
        paste(findChild(dialog, "setGenreField"), "Zz Unread");
        tryVerify(() => dialog.plan.change > 0, 5000);
        dialog.standardButton(Dialog.Ok).clicked();
        tryCompare(dialog, "visible", false);
        const staged = env.session.pendingCount;
        verify(staged > 0);
        env.controller.holdIndexForTesting = true;
        env.controller.invalidate();
        env.page.openPlaylistMenu(env.playlist, null);
        const menu = findChild(env.page, "playlistMenu");
        tryCompare(menu, "opened", true);
        const back = findChild(env.page, "takeBackPlaylistGenreItem");
        verify(back.visible && back.enabled);
        back.triggered();
        menu.close();
        const message = findChild(env.page, "playlistEditMessage");
        tryCompare(message, "visible", true);
        verify(message.headline.startsWith("The genres were not taken back: Seabass is still reading the stick."),
               message.headline);
        compare(message.title, "Not taken back");
        compare(env.session.pendingCount, staged, "nothing taken back");
        message.close();
        env.controller.holdIndexForTesting = false;
        tryVerify(() => !env.controller.indexReading, 30000, "the read answers");
    }
}
