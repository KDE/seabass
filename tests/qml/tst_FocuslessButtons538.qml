// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// #538: on macOS a click on a button takes no focus, so a comment or a
// genre typed just before Save, Back, another track or closing the window
// is still open in its field when the action runs. Here every Button and
// ToolButton of the page gets focusPolicy Qt.TabFocus (what macOS does),
// the text is typed, and the action is a mouse click. One case per cell:
// comment / genre x save / save with another change staged / back / another
// track / closing the window. What was typed must be staged afterwards (or,
// for the window, kept: the window must not close over it).
TestCase {
    id: testCase
    name: "FocuslessButtons538"
    width: 1200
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
        id: stackComponent
        StackView {
            width: 1200
            height: 900
            initialItem: Item {}
        }
    }
    Component {
        id: pageComponent
        ScanPage {}
    }

    property var windowToClose: null

    function init() {
        failOnWarning(/TypeError/);
        failOnWarning(/ReferenceError/);
        // The cases that open the app's own window leave this one inactive
        // on the Mac, and a Shortcut needs the active window.
        testCase.Window.window.requestActivate();
        tryVerify(() => testCase.Window.window.active, 5000, "the test window is active");
    }
    function cleanup() {
        EditSessionRegistry.discardAll();
        realPlayback.stop();
    }

    // Buttons that take no focus on a click, as on macOS.
    function focuslessButtons(item) {
        if (!item) {
            return;
        }
        // By what every button has: `instanceof AbstractButton` is true only
        // of an AbstractButton written as such, not of a Button or ToolButton.
        if (item.autoExclusive !== undefined && item.focusPolicy !== undefined) {
            item.focusPolicy = Qt.TabFocus;
        }
        for (let i = 0; i < item.children.length; ++i) {
            focuslessButtons(item.children[i]);
        }
        if (item.contentItem) {
            focuslessButtons(item.contentItem);
        }
    }
    function allFocusless(root) {
        focuslessButtons(root);
        focuslessButtons(Overlay.overlay);
    }

    function scanStick() {
        const stick = stickFixture.stickCopy(testCase.fixtureRoot);
        verify(stick.length > 0, "the fixture must copy");
        const libraryId = EditSessionRegistry.libraryIdForPath(stick + "/PIONEER");
        if (EditSessionRegistry.hasSession(libraryId)) {
            EditSessionRegistry.closeSession(libraryId);
        }
        const scan = createTemporaryObject(scanComponent, testCase);
        scan.scan("rekordbox", stick + "/PIONEER");
        tryVerify(() => !scan.busy && scan.tracks.trackCount() > 0, 120000, "the scan finishes");
        let rows = [];
        for (const name of scan.playlistNames) {
            const listed = scan.playlistTracks(name).filter(t => t.filePath);
            if (listed.length > rows.length) {
                rows = listed;
            }
        }
        verify(rows.length >= 3, "a playlist of three tracks or more");
        return {stick: stick, libraryId: libraryId, rows: rows};
    }
    function pageProps(env) {
        return {width: 1200, height: 900, stickLabel: "TESTSTICK", rekordboxPath: env.stick + "/PIONEER",
                enginePath: env.stick + "/Engine Library", playbackController: realPlayback,
                appSettingsController: realAppSettings};
    }

    // The page on a stack (Back pops it), the first track's details open.
    function openPage(window) {
        const env = scanStick();
        let stack = null;
        if (window) {
            const comp = Qt.createComponent("qrc:/qt/qml/SeabassGui/src/gui/qml/Main.qml");
            compare(comp.status, Component.Ready, comp.errorString());
            const w = createTemporaryObject(comp, null, {});
            verify(w !== null);
            env.window = w;
            w.width = 1300;
            w.height = 1000;
            w.show();
            tryVerify(() => w.visible, 30000, "the window is shown");
            stack = findChild(w, "stackView");
            env.page = stack.push(pageComponent, pageProps(env));
        } else {
            stack = createTemporaryObject(stackComponent, testCase);
            env.page = stack.push(pageComponent, pageProps(env));
        }
        env.stack = stack;
        verify(env.page !== null);
        const list = findChild(env.page, "trackListView");
        tryVerify(() => list.count > 1, 120000, "the page lists the stick");
        env.controller = env.page.trackEditController;
        env.session = EditSessionRegistry.sessionFor(env.libraryId);
        env.list = list;
        const laid = [];
        tryVerify(() => {
            laid.length = 0;
            for (let i = 0; i < list.count; ++i) {
                const item = list.itemAtIndex(i);
                if (item !== null && item.filePath && item.height > 0) {
                    laid.push(item);
                }
            }
            return laid.length >= 2;
        }, 30000, "two rows are laid out");
        env.rowA = laid[0];
        env.rowB = laid[1];
        env.rows = [{filePath: laid[0].filePath}, {filePath: laid[1].filePath}];
        verify(env.page.openDetails(env.rowA));
        env.panel = findChild(env.page, "trackDetailPanel");
        verify(env.panel !== null);
        tryVerify(() => env.panel.commentLimit.known === true, 60000, "the comment limit is read");
        // A StackView swallows every press while a page is sliding in, so a
        // quick scan (the Mac's) would lose the test's first click.
        tryVerify(() => !stack.busy, 5000, "the page has slid in");
        waitForPolish(testCase.Window.window);
        allFocusless(env.window ? env.window.contentItem : env.page);
        for (const name of ["saveButton", "closeTrackPanelButton"]) {
            compare(findChild(env.page, name).focusPolicy, Qt.TabFocus, name + " takes no focus on a click");
        }
        return env;
    }

    function rowFor(env, filePath) {
        let row = null;
        tryVerify(() => {
            for (let i = 0; i < env.list.count; ++i) {
                const item = env.list.itemAtIndex(i);
                if (item !== null && item.filePath === filePath && item.height > 0) {
                    row = item;
                    return true;
                }
            }
            return false;
        }, 30000, "the row of " + filePath + " is laid out");
        return row;
    }

    function hover(button) {
        tryVerify(() => {
            mouseMove(testCase, 1, 1);
            mouseMove(button, button.width / 2, button.height / 2);
            return button.opacity === 1;
        }, 30000, "hovering shows the edit button");
    }

    // Opens the comment's or the genre's field and types `text` into it,
    // without Enter.
    function typeInto(env, kind, text) {
        const editor = findChild(env.panel, kind === "comment" ? "trackCommentEditor" : "trackGenreEditor");
        verify(editor !== null && editor.visible, kind + " is offered for editing");
        const button = findChild(editor, kind === "comment" ? "commentEditButton" : "genreEditButton");
        if (env.window) {
            // The pencil's own click handler, without the hover dance (the
            // full window's layout has the pane elsewhere).
            editor.startEditing();
        } else {
            hover(button);
            mouseClick(button);
        }
        const field = findChild(editor, kind === "comment" ? "commentField" : "genreField");
        tryCompare(field, "visible", true);
        if (kind === "comment" && text.length > 200) {
            // The field itself never takes more than the catalogs can
            // store, so a too-long comment can only come from a field that
            // was opened under a looser limit than the controller's: open
            // it unlimited, the controller still refuses what it is given.
            editor.editLimit = ({known: true, editable: true, limited: false, units: 0, asciiOnly: false, reason: ""});
        }
        if (!field.activeFocus) {
            field.forceActiveFocus();
        }
        field.selectAll();
        if (env.window) {
            // The offscreen window is not the active one, so key events do
            // not arrive: insert through the field's own editing methods,
            // which raise textEdited like typing does.
            field.remove(0, field.length);
            field.insert(0, text);
        } else {
            keyClick(Qt.Key_Delete);
            for (const ch of text) {
                keyClick(ch);
            }
        }
        compare(field.text, text);
        return field;
    }
    function staged(env, kind, path) {
        return kind === "comment" ? env.controller.stagedComment(path) : env.controller.stagedGenre(path);
    }
    function hasStaged(env, kind, path) {
        return kind === "comment" ? env.controller.hasStagedComment(path) : env.controller.hasStagedGenre(path);
    }
    function clickButton(root, name) {
        const button = findChild(root, name);
        verify(button !== null && button.visible, name + " is on screen");
        verify(button.focusPolicy === Qt.TabFocus || button.focusPolicy === Qt.NoFocus, name + " takes no focus on a click");
        mouseClick(button);
    }

    function kinds() {
        return [{tag: "comment", kind: "comment"}, {tag: "genre", kind: "genre"}];
    }

    // Save with only the typed text open: is Save even offered, and does it
    // take the text?
    function test_save_data() { return kinds(); }
    function test_save(data) {
        const env = openPage(false);
        typeInto(env, data.kind, "zz typed before save");
        const save = findChild(env.page, "saveButton");
        verify(save !== null && save.visible, "Save is offered with the text only typed");
        mouseClick(save);
        tryVerify(() => hasStaged(env, data.kind, env.rows[0].filePath) || env.session.pendingCount > 0
                  || !env.session.dirty, 30000);
        verify(hasStaged(env, data.kind, env.rows[0].filePath) || env.session.writing || !env.session.dirty
               && staged(env, data.kind, env.rows[0].filePath) === "zz typed before save",
               "the text typed before Save is in the save");
    }

    // Save with another change already staged (so Save is offered).
    function test_saveWithOtherStaged_data() { return kinds(); }
    function test_saveWithOtherStaged(data) {
        const env = openPage(false);
        const other = data.kind === "comment" ? "genre" : "comment";
        const first = typeInto(env, other, "zz other staged");
        keyClick(Qt.Key_Return);
        tryVerify(() => hasStaged(env, other, env.rows[0].filePath), 10000, "the other change is staged");
        waitForPolish(testCase.Window.window);
        mouseMove(testCase, 1, 1);
        typeInto(env, data.kind, "zz typed before save");
        const save = findChild(env.page, "saveButton");
        verify(save !== null && save.visible, "Save is offered");
        const done = [];
        env.session.saveFinished.connect(r => done.push(r));
        mouseClick(save);
        tryVerify(() => done.length > 0, 120000, "the save finishes");
        // After the save nothing is staged; the text must be in the stick,
        // so read it back through a fresh scan.
        const scan = createTemporaryObject(scanComponent, testCase);
        scan.scan("rekordbox", env.stick + "/PIONEER");
        tryVerify(() => !scan.busy && scan.tracks.trackCount() > 0, 120000);
        let found = null;
        for (let i = 0; i < scan.tracks.trackCount(); ++i) {
            const t = scan.tracks.trackAt(i);
            if (t.filePath === env.rows[0].filePath) {
                found = t;
            }
        }
        verify(found !== null);
        const value = data.kind === "comment" ? found.comment : found.genre;
        compare(value, "zz typed before save", "the typed text reached the stick");
    }

    function storedText(scan, path, kind) {
        for (let i = 0; i < scan.tracks.trackCount(); ++i) {
            const t = scan.tracks.trackAt(i);
            if (t.filePath === path) {
                return kind === "comment" ? t.comment : t.genre;
            }
        }
        return null;
    }

    // Back with the text typed: the page must ask (the text is a change),
    // and stay until answered.
    function test_back_data() { return kinds(); }
    function test_back(data) {
        const env = openPage(false);
        typeInto(env, data.kind, "zz typed before back");
        clickButton(env.page, "backButton");
        const dialog = findChild(env.page, "unsavedDialog");
        verify(dialog !== null);
        tryVerify(() => dialog.opened, 5000, "Back asks about the typed text");
        compare(env.stack.depth, 2, "the page is still there");
        verify(hasStaged(env, data.kind, env.rows[0].filePath), "the text is staged");
    }

    // Another track with the text typed.
    function test_anotherTrack_data() { return kinds(); }
    function test_anotherTrack(data) {
        const env = openPage(false);
        typeInto(env, data.kind, "zz typed before other track");
        const path = env.rows[0].filePath;
        verify(env.page.openDetails(env.rowB));
        wait(200);
        verify(hasStaged(env, data.kind, path), "the text was staged for the first track");
        compare(staged(env, data.kind, path), "zz typed before other track");
    }

    function editorOf(env, kind) {
        return findChild(env.panel, kind === "comment" ? "trackCommentEditor" : "trackGenreEditor");
    }
    // The next track's details, after the ones the text was typed in closed.
    function verifyNextTrackIsClean(env, kind) {
        verify(env.page.openDetails(rowFor(env, env.rows[1].filePath)));
        compare(env.panel.trackFilePath, env.rows[1].filePath);
        waitForPolish(testCase.Window.window);
        compare(editorOf(env, kind).editing, false, "no field is open in the next track's details");
        compare(findChild(editorOf(env, kind), kind === "comment" ? "commentField" : "genreField").visible, false);
        verify(!hasStaged(env, kind, env.rows[1].filePath), "nothing went to the next track");
    }

    // The details closed by their X with the text typed.
    function test_closeDetails_data() { return kinds(); }
    function test_closeDetails(data) {
        const env = openPage(false);
        typeInto(env, data.kind, "zz typed before the x");
        clickButton(env.page, "closeTrackPanelButton");
        compare(env.page.trackPanelOpen, false);
        compare(staged(env, data.kind, env.rows[0].filePath), "zz typed before the x");
        verifyNextTrackIsClean(env, data.kind);
    }

    // The same with text that cannot be staged: the details stay, the text
    // in its field, and a message says why.
    function test_closeDetailsRefused_data() { return kinds(); }
    function test_closeDetailsRefused(data) {
        const env = openPage(false);
        const editor = editorOf(env, data.kind);
        const stages = editor.commitFn;
        editor.commitFn = () => false;
        editor.reasonFn = () => "The stick takes no such text.";
        const field = typeInto(env, data.kind, "zz refused");
        clickButton(env.page, "closeTrackPanelButton");
        const message = findChild(env.page, "playlistEditMessage");
        tryCompare(message, "opened", true);
        compare(message.title, "Track details stay open");
        verify(message.headline.indexOf("nothing was closed. The stick takes no such text.") >= 0, message.headline);
        compare(env.page.trackPanelOpen, true);
        compare(field.visible, true);
        compare(field.text, "zz refused", "the text is still in its field");
        message.close();
        tryCompare(message, "visible", false);
        editor.commitFn = stages;
        clickButton(env.page, "closeTrackPanelButton");
        compare(env.page.trackPanelOpen, false);
        compare(staged(env, data.kind, env.rows[0].filePath), "zz refused");
    }

    // The page's other ways to close them: the row's arrow, the row menu's
    // entry and another library. Refused first, then taken.
    function test_otherWaysToCloseDetails_data() {
        const rows = [];
        for (const how of ["arrow", "menu", "library"]) {
            for (const kind of kinds()) {
                rows.push({tag: how + ", " + kind.tag, how: how, kind: kind.kind});
            }
        }
        return rows;
    }
    function test_otherWaysToCloseDetails(data) {
        const env = openPage(false);
        const path = env.rows[0].filePath;
        const close = () => {
            waitForPolish(testCase.Window.window);
            if (data.how === "arrow") {
                mouseClick(findChild(rowFor(env, path), "trackRowDetailsButton"));
            } else if (data.how === "menu") {
                const menu = findChild(env.page, "trackMenu");
                env.page.openTrackMenu(rowFor(env, path), env.page);
                tryCompare(menu, "opened", true);
                const item = findChild(env.page, "trackDetailsItem");
                compare(item.text, "Close Track Details");
                item.triggered();
                menu.close();
                tryCompare(menu, "visible", false);
            } else {
                findChild(env.page, "librarySourceToggle").sourceRequested("engine");
            }
        };
        const editor = editorOf(env, data.kind);
        const stages = editor.commitFn;
        editor.commitFn = () => false;
        editor.reasonFn = () => "The stick takes no such text.";
        const field = typeInto(env, data.kind, "zz typed");
        close();
        const message = findChild(env.page, "playlistEditMessage");
        tryCompare(message, "opened", true);
        compare(message.title, "Track details stay open");
        compare(env.page.trackPanelOpen, true);
        compare(env.page.format, "rekordbox", "the library stays too");
        compare(field.text, "zz typed");
        compare(editor.editing, true);
        message.close();
        tryCompare(message, "visible", false);

        editor.commitFn = stages;
        close();
        compare(env.page.trackPanelOpen, false);
        compare(staged(env, data.kind, path), "zz typed", "staged for the track it was typed for");
        if (data.how === "library") {
            compare(env.page.format, "engine");
            tryCompare(findChild(env.page, "scanController"), "busy", false, 120000);
        } else {
            verifyNextTrackIsClean(env, data.kind);
        }
    }

    // The details hidden with the text typed, by whatever way: Save and
    // closing the window still know of it.
    function test_hiddenDetailsSave_data() { return kinds(); }
    function test_hiddenDetailsSave(data) {
        const env = openPage(false);
        typeInto(env, data.kind, "zz typed and hidden");
        env.page.trackPanelOpen = false;
        const save = findChild(env.page, "saveButton");
        tryVerify(() => save.visible, 5000, "Save is offered for it");
        waitForPolish(testCase.Window.window);
        const done = [];
        env.session.saveFinished.connect(r => done.push(r));
        mouseClick(save);
        tryVerify(() => done.length > 0, 120000, "the save finishes");
        const scan = createTemporaryObject(scanComponent, testCase);
        scan.scan("rekordbox", env.stick + "/PIONEER");
        tryVerify(() => !scan.busy && scan.tracks.trackCount() > 0, 120000);
        compare(storedText(scan, env.rows[0].filePath, data.kind), "zz typed and hidden");
    }
    function test_hiddenDetailsCloseWindow_data() { return kinds(); }
    function test_hiddenDetailsCloseWindow(data) {
        const env = openPage(true);
        typeInto(env, data.kind, "zz typed and hidden");
        env.page.trackPanelOpen = false;
        env.window.close();
        wait(300);
        verify(env.window.visible, "the window stayed open over the typed text");
        compare(staged(env, data.kind, env.rows[0].filePath), "zz typed and hidden");
    }

    // Ctrl+S with only the text typed: it is saved to the stick.
    function test_ctrlS_data() { return kinds(); }
    function test_ctrlS(data) {
        const env = openPage(false);
        typeInto(env, data.kind, "zz typed before ctrl s");
        const done = [];
        env.session.saveFinished.connect(r => done.push(r));
        keySequence(StandardKey.Save);
        tryVerify(() => done.length > 0, 60000, "Ctrl+S saves the typed text");
        const scan = createTemporaryObject(scanComponent, testCase);
        scan.scan("rekordbox", env.stick + "/PIONEER");
        tryVerify(() => !scan.busy && scan.tracks.trackCount() > 0, 120000);
        compare(storedText(scan, env.rows[0].filePath, data.kind), "zz typed before ctrl s");
    }

    // Closing the window with the text typed: the window must stay and ask,
    // and the text must be kept. Ctrl+Q reaches the same onClosing (the
    // window's close request), so this is the Ctrl+Q cell too.
    function test_closeWindow_data() { return kinds(); }
    function test_closeWindow(data) {
        const env = openPage(true);
        typeInto(env, data.kind, "zz typed before close");
        const path = env.rows[0].filePath;
        env.window.close();
        wait(300);
        verify(env.window.visible, "the window stayed open over the typed text");
        verify(hasStaged(env, data.kind, path), "the typed text is kept");
        compare(staged(env, data.kind, path), "zz typed before close");
        const dialog = findChild(env.window, "quitDialog");
        verify(dialog !== null && dialog.opened, "the quit question is asked");
    }

    // A field opened and left unchanged (or edited back to what it was)
    // offers no Save and asks nothing on Back.
    function test_unchanged_data() {
        return [{tag: "comment", kind: "comment", revert: false}, {tag: "genre", kind: "genre", revert: false},
                {tag: "comment reverted", kind: "comment", revert: true}, {tag: "genre reverted", kind: "genre", revert: true}];
    }
    function test_unchanged(data) {
        const env = openPage(false);
        const editor = findChild(env.panel, data.kind === "comment" ? "trackCommentEditor" : "trackGenreEditor");
        const button = findChild(editor, data.kind === "comment" ? "commentEditButton" : "genreEditButton");
        hover(button);
        mouseClick(button);
        const field = findChild(editor, data.kind === "comment" ? "commentField" : "genreField");
        tryCompare(field, "visible", true);
        if (data.revert) {
            field.insert(field.length, "x");
            field.remove(field.length - 1, field.length);
        }
        const save = findChild(env.page, "saveButton");
        verify(save === null || !save.visible, "Save is not offered for an unchanged field");
        clickButton(env.page, "backButton");
        wait(300);
        const dialog = findChild(env.page, "unsavedDialog");
        verify(dialog === null || !dialog.opened, "Back asks nothing");
        compare(env.stack.depth, 1, "Back left the page");
        verify(!env.session.dirty, "nothing was staged");
    }

    // Text the field cannot take: longer than a comment or a genre may be.
    function tooLong(kind) {
        return "y".repeat(kind === "comment" ? 5000 : 400);
    }
    function reasonOf(env) {
        const reason = env.controller.lastRefusal();
        verify(reason.length > 0, "the controller knows why it refused");
        return reason;
    }

    // Save with text the controller refuses: nothing is saved, the text is
    // still in its field, and the dialog says why (the controller's reason,
    // not a guess) and that nothing was saved. Escape drops the text and
    // Save then goes on without it.
    function test_saveRefused_data() { return kinds(); }
    function test_saveRefused(data) {
        const env = openPage(false);
        const other = data.kind === "comment" ? "genre" : "comment";
        typeInto(env, other, "zz other staged");
        keyClick(Qt.Key_Return);
        tryVerify(() => hasStaged(env, other, env.rows[0].filePath), 10000, "the other change is staged");
        waitForPolish(testCase.Window.window);
        mouseMove(testCase, 1, 1);
        const text = tooLong(data.kind);
        const field = typeInto(env, data.kind, text);
        const done = [];
        env.session.saveFinished.connect(r => done.push(r));
        mouseClick(findChild(env.page, "saveButton"));
        const dialog = findChild(env.page, "saveRefusedDialog");
        verify(dialog !== null, "the page has a dialog for a refused Save");
        tryVerify(() => dialog.opened, 10000, "Save says why it did not save");
        const reason = reasonOf(env);
        verify(dialog.headline.indexOf(reason) >= 0, "the dialog gives the controller's reason: " + dialog.headline);
        verify(dialog.headline.indexOf("nothing was saved") >= 0, "it says nothing was saved: " + dialog.headline);
        verify(dialog.headline.indexOf("for example") < 0, "it does not guess: " + dialog.headline);
        compare(done.length, 0, "nothing was saved");
        compare(field.text, text, "the text is still in its field");
        dialog.close();
        tryVerify(() => !dialog.opened);
        tryVerify(() => !dialog.visible, 5000, "the closing dialog has finished and no longer covers the page");
        field.forceActiveFocus();
        keyClick(Qt.Key_Escape);
        tryVerify(() => !field.visible, 5000, "Escape closes the field");
        mouseClick(findChild(env.page, "saveButton"));
        tryVerify(() => done.length > 0, 120000, "Save goes on without the text");
        verify(!dialog.opened, "no second refusal");
        const scan = createTemporaryObject(scanComponent, testCase);
        scan.scan("rekordbox", env.stick + "/PIONEER");
        tryVerify(() => !scan.busy && scan.tracks.trackCount() > 0, 120000);
        compare(storedText(scan, env.rows[0].filePath, other), "zz other staged");
        verify(storedText(scan, env.rows[0].filePath, data.kind) !== text, "the refused text was not saved");
    }

    // Closing the window over text the controller refuses: the window stays,
    // the text stays, the dialog gives the controller's reason and says
    // nothing was closed. After Escape the window closes.
    function test_closeRefused_data() { return kinds(); }
    function test_closeRefused(data) {
        const env = openPage(true);
        const text = tooLong(data.kind);
        const field = typeInto(env, data.kind, text);
        env.window.close();
        const dialog = findChild(env.window, "openEditsRefusedDialog");
        verify(dialog !== null);
        tryVerify(() => dialog.opened, 10000, "closing says why it did not close");
        verify(env.window.visible, "the window stayed open");
        const reason = reasonOf(env);
        verify(dialog.headline.indexOf(reason) >= 0, "the dialog gives the controller's reason: " + dialog.headline);
        verify(dialog.headline.indexOf("nothing was closed") >= 0, "it says nothing was closed: " + dialog.headline);
        verify(dialog.headline.indexOf("for example") < 0, "it does not guess: " + dialog.headline);
        compare(field.text, text, "the text is still in its field");
        dialog.close();
        tryVerify(() => !dialog.opened);
        // The offscreen window gets no key events: Escape is the field's
        // own handler, called.
        const editor = findChild(env.panel, data.kind === "comment" ? "trackCommentEditor" : "trackGenreEditor");
        editor.finish(false);
        env.window.close();
        tryVerify(() => !env.window.visible, 10000, "the window closes without the text");
    }
}
