// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The track details' rating stars and comment (#105), with the real
// TrackEditController on a copy of tests/fixtures/one_stick_two_catalogs:
// the stars stage, the current star clears, the comment edits in place
// (hover shows the edit button, Enter stages, Escape does not), the field
// never takes more than export.pdb's row can hold, by typing or pasting,
// ASCII or not; staged values survive showing another track; Save writes
// them, and the stick read again has them.
//
// With SEABASS_SCREENSHOT_DIR set it also saves the pane idle, hovered,
// editing and staged.
TestCase {
    id: testCase
    name: "TrackEditing"
    // Room for the whole page (the page tests put Browse here).
    width: 1100
    height: 900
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

    readonly property string fixtureRoot: {
        const url = Qt.resolvedUrl("../fixtures/one_stick_two_catalogs").toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    Component {
        id: panelComponent
        TrackDetailPanel {
            width: 500
            height: 880
            addCueController: ({statusMessage: "", errorMessage: "", busy: false, pendingRevision: 0})
            playbackController: ({waveformFor: function() { return []; },
                                  beatTicksFor: function() { return []; },
                                  cuesOnGridTimeline: (format, path, cues) => cues})
            format: "rekordbox"
        }
    }
    Component {
        id: plainPanelComponent
        // As panelComponent, as the page makes it: nothing set.
        TrackDetailPanel {
            width: 500
            height: 880
            addCueController: ({statusMessage: "", errorMessage: "", busy: false, pendingRevision: 0})
            playbackController: ({waveformFor: function() { return []; },
                                  beatTicksFor: function() { return []; },
                                  cuesOnGridTimeline: (format, path, cues) => cues})
            format: "rekordbox"
        }
    }
    Component {
        id: controllerComponent
        TrackEditController {}
    }
    Component {
        id: scanComponent
        ScanController {}
    }
    // Bound as Main.qml binds the app's one player: nothing is read
    // from a library while it is being written (see tst_CleanupPage).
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
        toastHost.clear();
        failOnWarning(/TypeError/);
        failOnWarning(/ReferenceError/);
    }
    property string lastPlaylistBefore: ""
    // The row size the settings had, put back after every test (the stars
    // tests set their own).
    readonly property int savedRowSize: realAppSettings.trackRowSize
    function cleanup() {
        EditSessionRegistry.discardAll();
        realPlayback.stop();
        realAppSettings.trackRowSize = savedRowSize;
    }

    // A fresh stick, its rekordbox tracks read, and a pane over it.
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
        const controller = createTemporaryObject(controllerComponent, testCase);
        const panel = createTemporaryObject(panelComponent, testCase, {
            trackEditController: controller, rekordboxPath: stick + "/PIONEER",
            enginePath: stick + "/Engine Library", libraryPath: stick + "/PIONEER"});
        verify(panel !== null);
        return {stick: stick, scan: scan, controller: controller, panel: panel,
                session: EditSessionRegistry.sessionFor(libraryId)};
    }

    function tracks(env) {
        const out = [];
        for (let i = 0; i < env.scan.tracks.trackCount(); ++i) {
            out.push(env.scan.tracks.trackAt(i));
        }
        return out;
    }

    // Shows `track` and waits for its comment limit.
    function show(env, track) {
        env.panel.showFor(track);
        tryVerify(() => env.panel.commentLimit.known === true, 30000, "the comment limit is read");
        waitForPolish(testCase.Window.window);
    }

    // Stages another rating for `track` with a click on a star of the
    // page's panel. The star is clicked where it is laid out, and the click
    // is seen to have staged the rating: a save with nothing staged never
    // reports, and a wait for it says nothing about a click that missed
    // (the nightly lane, 2026-11-22, two minutes into "the save finished").
    function clickStarOnThePage(panel, track, session) {
        waitForPolish(testCase.Window.window);
        const star = findChild(panel, "ratingStar" + (track.rating === 2 ? 3 : 2));
        tryVerify(() => star !== null && star.visible && star.enabled, 30000, "the stars are there and editable");
        const staged = session.pendingCount;
        mouseClick(star);
        tryVerify(() => session.pendingCount === staged + 1, 30000, "the click staged the rating");
    }

    // A track with a comment whose export.pdb row takes another one (#108:
    // the row is rebuilt and moved, so its room is far beyond any comment
    // typed here), shown.
    function commented(env) {
        // One the catalogs agree on: in the fixture most do not, export.pdb
        // having no comment where OneLibrary and Engine have one.
        let found = undefined;
        for (const t of tracks(env)) {
            if (t.filePath && t.comment.length > 0) {
                show(env, t);
                if (env.panel.commentLimit.commentsDiffer === false) {
                    found = t;
                    break;
                }
            }
        }
        verify(found !== undefined, "the fixture has a track with a comment all its catalogs hold");
        verify(env.panel.commentLimit.limited && env.panel.commentLimit.units > 1000,
               "export.pdb's row takes a long comment: " + JSON.stringify(env.panel.commentLimit));
        return found;
    }

    // Holds the shown track's editor to `units` (ASCII only, or UTF-16),
    // as a limit from export.pdb would: the editor's rules for a limit,
    // tested where typing to the real one (about 1,800) would take minutes.
    function holdTo(env, units, asciiOnly) {
        const editor = findChild(env.panel, "trackCommentEditor");
        // A binding, as the panel's own is: the editor still follows each
        // new limit the controller reads, with only the size held.
        editor.limit = Qt.binding(() => Object.assign({}, env.panel.commentLimit,
                                                      {limited: true, units: units, asciiOnly: asciiOnly, reason: "held for the test"}));
        return units;
    }

    function shot(item, name) {
        if (typeof screenshotDir !== "undefined" && screenshotDir && screenshotDir.length > 0) {
            waitForRendering(item);
            grabImage(item).save(screenshotDir + "/" + name + ".png");
        }
    }

    function paste(field, text) {
        clipboardSource.text = text;
        clipboardSource.selectAll();
        clipboardSource.copy();
        field.forceActiveFocus();
        field.paste();
    }

    // Keyboard edits: what a user does, so the field's own edit handling
    // runs (a programmatic remove() would bypass it).
    function deleteFromStart(field, count) {
        field.cursorPosition = 0;
        for (let i = 0; i < count; ++i) {
            keyClick(Qt.Key_Delete);
        }
    }
    function clearField(field) {
        field.selectAll();
        keyClick(Qt.Key_Delete);
    }

    // The comment's edit button shows while the pointer is over the editor
    // (a HoverHandler). A move to where the pointer already is, or a pane
    // laid out again under it, brings no hover: the pointer is taken off
    // and put back until the button is there. The move aims at the button
    // itself, and the wait is on the hover state, not a fixed sleep: under
    // load the move is handled late and a sleep races it (#183).
    function hoverForEditButton(editor) {
        const button = findChild(editor, "commentEditButton");
        verify(button !== null);
        tryVerify(() => {
            mouseMove(testCase, 1, 1);
            mouseMove(button, button.width / 2, button.height / 2);
            return button.opacity === 1;
        }, 30000, "hovering shows the edit button");
        return button;
    }

    function beginEditing(env) {
        const editor = findChild(env.panel, "trackCommentEditor");
        const button = hoverForEditButton(editor);
        mouseClick(button);
        const field = findChild(editor, "commentField");
        tryCompare(field, "visible", true);
        verify(field.activeFocus, "the field takes the keyboard");
        return field;
    }

    function test_1_starsStageAndTheCurrentStarClears() {
        const env = setUp();
        const track = tracks(env).find(t => t.filePath && t.rating <= 0);
        verify(track !== undefined, "an unrated track");
        show(env, track);
        shot(env.panel, "rating-comment-idle");
        const star3 = findChild(env.panel, "ratingStar3");
        verify(star3 !== null && star3.visible && star3.enabled, "the stars are there and editable");
        compare(star3.Accessible.name, "Rate 3 stars");
        mouseClick(star3);
        verify(env.controller.hasStagedRating(track.filePath), "a click stages the rating");
        compare(env.panel.shownRating, 3);
        verify(findChild(env.panel, "ratingPendingMark").visible, "the staged rating is marked");
        compare(env.session.pendingCount, 1);
        // The current star again: no stars, which is the stick's value,
        // so nothing is left staged.
        mouseClick(star3);
        verify(!env.controller.hasStagedRating(track.filePath), "staging the original value takes the change back");
        compare(env.session.pendingCount, 0);
        // By keyboard: Tab to a star, Space.
        const star5 = findChild(env.panel, "ratingStar5");
        star5.forceActiveFocus(Qt.TabFocusReason);
        keyClick(Qt.Key_Space);
        compare(env.controller.stagedRating(track.filePath), 5, "a star is pressed from the keyboard");
        // The undo button takes it back, once the layout has made room
        // for it.
        waitForPolish(testCase.Window.window);
        const undo = findChild(env.panel, "ratingPendingMarkUndo");
        verify(undo.visible && undo.width > 0);
        mouseClick(undo);
        verify(!env.controller.hasStagedRating(track.filePath));
        compare(env.session.pendingCount, 0);
    }

    // Comment editing is on in the app (#108); switched off, the comment
    // is shown and not edited, with no edit button, while its stars still
    // stage.
    function test_0_theCommentIsReadOnlyWhenSwitchedOff() {
        const plain = createTemporaryObject(plainPanelComponent, testCase);
        verify(plain !== null);
        compare(plain.commentEditingEnabled, true, "on as the page makes it");
        const env = setUp();
        env.panel.commentEditingEnabled = false;
        const track = tracks(env).find(t => t.filePath && t.comment.length > 0);
        verify(track !== undefined, "a track with a comment");
        show(env, track);
        const editor = findChild(env.panel, "trackCommentEditor");
        verify(editor.visible, "the comment is shown");
        compare(editor.editable, false, "but not editable");
        compare(editor.canEdit, false);
        mouseMove(testCase, 1, 1);
        mouseMove(editor, 10, editor.height / 2);
        const button = findChild(editor, "commentEditButton");
        verify(button !== null);
        // A negative check proves something only once the move has been
        // handled, so wait on the hover handler's own state rather than a
        // blind sleep, then hold the pointer there and check the button
        // stays hidden across a short window: a single check at once can
        // pass with the hover never delivered (#183).
        const hover = findChild(editor, "commentHover");
        tryVerify(() => hover.hovered === true, 30000, "the pointer's hover is handled");
        for (let i = 0; i < 6; ++i) {
            wait(50);
            verify(!button.visible, "and offers no edit button, even on hover");
        }
        const star = findChild(env.panel, "ratingStar" + (track.rating === 2 ? 3 : 2));
        verify(star.enabled, "the rating can still be set");
        mouseClick(star);
        verify(env.controller.hasStagedRating(track.filePath));
    }

    function test_2_commentEditsInPlace() {
        const env = setUp();
        const track = commented(env);
        const editor = findChild(env.panel, "trackCommentEditor");
        const button = findChild(editor, "commentEditButton");
        mouseMove(env.panel, 2, 2);
        tryCompare(button, "opacity", 0, 2000, "the edit button is hidden until hovered");
        hoverForEditButton(editor);
        shot(env.panel, "rating-comment-hovered");
        // Escape: nothing staged, the text as it was.
        let field = beginEditing(env);
        field.selectAll();
        keyClick(Qt.Key_X);
        keyClick(Qt.Key_Escape);
        tryCompare(field, "visible", false);
        verify(!env.controller.hasStagedComment(track.filePath), "Escape stages nothing");
        compare(findChild(editor, "commentText").text, track.comment);
        // A click on the text edits too; Enter stages.
        mouseClick(findChild(editor, "commentText"));
        field = findChild(editor, "commentField");
        tryCompare(field, "visible", true);
        field.selectAll();
        keyClick(Qt.Key_N);
        keyClick(Qt.Key_E);
        keyClick(Qt.Key_W);
        shot(env.panel, "rating-comment-editing");
        keyClick(Qt.Key_Return);
        tryCompare(field, "visible", false);
        verify(env.controller.hasStagedComment(track.filePath), "Enter stages");
        compare(env.controller.stagedComment(track.filePath), "new");
        compare(findChild(editor, "commentText").text, "new");
        verify(findChild(env.panel, "commentPendingMark").visible, "marked as unsaved");
        // Staged values survive another track shown, and come back.
        const other = tracks(env).find(t => t.filePath && t.filePath !== track.filePath);
        const stars = track.rating === 2 ? 3 : 2;
        mouseClick(findChild(env.panel, "ratingStar" + stars));
        show(env, other);
        compare(findChild(editor, "commentText").text, other.comment.length > 0 ? other.comment
            : env.panel.commentLimit.limited && env.panel.commentLimit.units === 0 ? "No comment" : "Add a comment");
        verify(!findChild(env.panel, "commentPendingMark").visible);
        show(env, track);
        compare(findChild(editor, "commentText").text, "new");
        compare(env.panel.shownRating, stars);
        shot(env.panel, "rating-comment-staged");
        // The original text again takes the change back.
        field = beginEditing(env);
        field.selectAll();
        paste(field, track.comment);
        keyClick(Qt.Key_Return);
        verify(!env.controller.hasStagedComment(track.filePath), "the original value unstages");
    }

    // The field holds no more than export.pdb's row can: typing stops,
    // and a paste is cut, at the limit; a character an ASCII field cannot
    // hold is not taken; near the limit a counter says how near.
    function test_3_asciiFieldIsHeldToTheLimit() {
        const env = setUp();
        const track = commented(env);
        const units = holdTo(env, 12, true);
        const field = beginEditing(env);
        field.selectAll();
        keyClick(Qt.Key_Delete);
        compare(field.text, "");
        const counter = findChild(env.panel, "commentCounter");
        verify(!counter.visible, "no counter far from the limit");
        for (let i = 0; i < units + 5; ++i) {
            keyClick(Qt.Key_A);
        }
        compare(field.text.length, units, "typing stops at the limit");
        verify(counter.visible);
        compare(counter.text, units + " of " + units);
        // A paste in the middle is cut to what fits: nothing, here.
        field.cursorPosition = 2;
        paste(field, "XYZ");
        compare(field.text, "a".repeat(units));
        // With room for three, three of five.
        deleteFromStart(field, 3);
        field.cursorPosition = 0;
        paste(field, "VWXYZ");
        compare(field.text, "VWX" + "a".repeat(units - 3), "a paste is cut where it stops fitting");
        // Non-ASCII: not taken by an ASCII field, typed or pasted; a paste
        // keeps what comes before it.
        clearField(field);
        paste(field, "Café au lait");
        compare(field.text, "Caf", "cut at the first character the field cannot hold");
        keyClick(Qt.Key_Return);
        compare(env.controller.stagedComment(track.filePath), "Caf");
        // At the limit exactly, it stages and saves.
        const at = beginEditing(env);
        at.selectAll();
        paste(at, "L".repeat(units));
        compare(at.text, "L".repeat(units));
        keyClick(Qt.Key_Return);
        compare(env.controller.stagedComment(track.filePath), "L".repeat(units));
        compare(env.controller.errorMessage, "");
    }

    function test_4_utf16FieldCountsUnits() {
        const env = setUp();
        const track = commented(env);
        const units = holdTo(env, 8, false);
        const field = beginEditing(env);
        field.selectAll();
        keyClick(Qt.Key_Delete);
        paste(field, "é".repeat(units + 3));
        compare(field.text, "é".repeat(units), "accented letters fit a UTF-16 field, one unit each");
        // An emoji is two units: with one unit left it does not fit, and
        // is not cut in half.
        deleteFromStart(field, 1);
        field.cursorPosition = field.text.length;
        paste(field, "🎶");
        compare(field.text.length, units - 1, "half an emoji is never kept");
        deleteFromStart(field, 1);
        field.cursorPosition = field.text.length;
        paste(field, "🎶");
        compare(field.text.length, units, "with two units free it fits");
        keyClick(Qt.Key_Return);
        compare(env.controller.stagedComment(track.filePath), "é".repeat(units - 2) + "🎶");
    }

    // Save writes both, the pane keeps showing them, and the stick read
    // again has them.
    function test_5_saveWritesAndTheRescanShowsIt() {
        const env = setUp();
        const track = commented(env);
        const stars = track.rating === 4 ? 2 : 4;
        mouseClick(findChild(env.panel, "ratingStar" + stars));
        const field = beginEditing(env);
        field.selectAll();
        paste(field, "saved");
        keyClick(Qt.Key_Return);
        compare(env.session.pendingCount, 2);
        let summary = null;
        const done = (result) => { summary = result; };
        env.session.saveFinished.connect(done);
        env.session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        env.session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.written, 2, JSON.stringify(summary));
        verify(!env.controller.hasStagedRating(track.filePath) && !env.controller.hasStagedComment(track.filePath));
        compare(env.panel.shownRating, stars, "the pane shows the saved rating");
        compare(env.panel.shownComment, "saved");
        verify(!findChild(env.panel, "ratingPendingMark").visible);

        env.scan.scan("rekordbox", env.stick + "/PIONEER");
        tryVerify(() => !env.scan.busy && env.scan.tracks.trackCount() > 0, 120000, "the rescan finishes");
        const again = tracks(env).find(t => t.filePath === track.filePath);
        verify(again !== undefined);
        compare(again.rating, stars, "export.pdb has the rating");
        compare(again.comment, "saved", "and the comment");
        show(env, again);
        compare(env.panel.shownRating, stars);
        compare(findChild(env.panel, "commentText").text, "saved");
    }

    // An edit open on track A when B is shown (the pane follows a row
    // clicked, a track played, or the player moving on: each calls
    // showFor()) is staged for A, with A's text, and B is left alone.
    function test_6_switchingTracksMidEditStagesForTheTrackEdited() {
        const env = setUp();
        const a = commented(env);
        const b = tracks(env).find(t => t.filePath && t.filePath !== a.filePath);
        const field = beginEditing(env);
        clearField(field);
        keyClick(Qt.Key_Z);
        keyClick(Qt.Key_Z);
        env.panel.showFor(b);
        compare(env.controller.stagedComment(a.filePath), "zz", "the text typed is A's");
        verify(env.controller.hasStagedComment(a.filePath));
        verify(!env.controller.hasStagedComment(b.filePath), "B is untouched");
        verify(!findChild(env.panel, "trackCommentEditor").editing, "the edit ended with A");
        tryVerify(() => env.panel.commentLimit.known === true, 30000);
    }

    // While the stick is being read nothing can be rated or typed, and the
    // pane says so quietly; when the read answers, both can. The read is
    // held back by the controller's test seam, so the state is one this
    // test makes rather than one it hopes to catch.
    function test_6b_nothingIsEditableWhileTheStickIsRead() {
        const env = setUp();
        const a = commented(env);
        env.controller.holdIndexForTesting = true;
        env.controller.invalidate();
        compare(env.panel.commentLimit.known, false);
        compare(env.panel.commentLimit.reading, true);
        const editor = findChild(env.panel, "trackCommentEditor");
        verify(!editor.canEdit, "no comment edit while the stick is read");
        verify(!findChild(env.panel, "ratingStar3").enabled, "nor a rating");
        compare(findChild(env.panel, "trackRatingEditor").opacity, 0.5, "the stars are dimmed");
        mouseClick(findChild(env.panel, "ratingStar3"));
        verify(!env.controller.hasStagedRating(a.filePath), "a click stages nothing");
        env.controller.holdIndexForTesting = false;
        tryVerify(() => env.panel.commentLimit.known === true, 30000, "the read answers");
        verify(editor.canEdit);
        verify(findChild(env.panel, "ratingStar3").enabled);
    }

    // A comment typed for A that cannot be staged when the pane turns to
    // B (here: the stick is being read again, after another save) is not
    // lost without a word: the pane moves on and one line names A. The
    // line goes with the next track shown.
    function test_6c_aCommentThatCannotBeStagedOnASwitchIsNamed() {
        const env = setUp();
        const a = commented(env);
        const tracksNow = tracks(env);
        const b = tracksNow.find(t => t.filePath && t.filePath !== a.filePath);
        const c = tracksNow.find(t => t.filePath && t.filePath !== a.filePath && t.filePath !== b.filePath);
        const field = beginEditing(env);
        clearField(field);
        keyClick(Qt.Key_Q);
        env.controller.holdIndexForTesting = true;
        env.controller.invalidate();
        env.panel.showFor(b);
        verify(!env.controller.hasStagedComment(a.filePath));
        compare(env.controller.errorMessage, "The comment typed for \"" + a.title + "\" was not staged. "
                + "Seabass is still reading the stick.",
                "one plain line naming the track, no advice to try again for text that is gone");
        verify(findChild(env.panel, "trackEditError").visible);
        env.controller.holdIndexForTesting = false;
        env.panel.showFor(c);
        compare(env.controller.errorMessage, "", "and goes with the next track shown");
    }

    // Rate, Save, rate again, without showing the track again: the stick is
    // read again after the save, and the track can be edited once it is.
    function test_6d_theTrackShownCanBeEditedAgainAfterASave() {
        const env = setUp();
        const a = commented(env);
        const first = a.rating === 3 ? 2 : 3;
        mouseClick(findChild(env.panel, "ratingStar" + first));
        verify(env.controller.hasStagedRating(a.filePath));
        let summary = null;
        const done = (result) => { summary = result; };
        env.session.saveFinished.connect(done);
        env.session.save();
        tryVerify(() => summary !== null, 120000);
        env.session.saveFinished.disconnect(done);
        compare(summary.error, "");
        compare(env.panel.shownRating, first);
        tryVerify(() => env.panel.commentLimit.known === true, 30000, "the stick is read again");
        mouseClick(findChild(env.panel, "ratingStar4"));
        compare(env.controller.errorMessage, "");
        verify(env.controller.hasStagedRating(a.filePath), "the second rating stages");
        compare(env.controller.stagedRating(a.filePath), 4);
    }


    // The same on the page: a row clicked (TrackDragArea, which takes no
    // focus) and a track played while A's comment is open.
    function test_7_onThePageARowClickedOrPlayedEndsTheEditForA() {
        const env = setUp();
        const a = commented(env);
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 880, stickLabel: "TESTSTICK", rekordboxPath: env.stick + "/PIONEER",
            enginePath: env.stick + "/Engine Library", playbackController: realPlayback,
            appSettingsController: realAppSettings});
        verify(page !== null);
        const list = findChild(page, "trackListView");
        tryVerify(() => list.count > 1, 120000, "the page lists the stick");
        const panel = findChild(page, "trackDetailPanel");
        panel.commentEditingEnabled = true;
        for (const how of ["row", "play"]) {
            page.playRow(a);
            realPlayback.stop();
            tryVerify(() => panel.commentLimit.known === true, 30000);
            const editor = findChild(panel, "trackCommentEditor");
            const button = hoverForEditButton(editor);
            mouseClick(button);
            const field = findChild(editor, "commentField");
            tryCompare(field, "visible", true);
            clearField(field);
            keyClick(how === "row" ? Qt.Key_R : Qt.Key_P);
            let other = null;
            for (let i = 0; i < list.count && other === null; ++i) {
                const item = list.itemAtIndex(i);
                if (item !== null && item.filePath !== a.filePath) {
                    other = item;
                }
            }
            verify(other !== null);
            if (how === "row") {
                openRowDetails(other);
            } else {
                page.playRow(other);
                realPlayback.stop();
            }
            compare(panel.trackFilePath, other.filePath, "the pane shows the other track");
            const editsController = page.trackEditController;
            compare(editsController.stagedComment(a.filePath), how === "row" ? "r" : "p");
            verify(!editsController.hasStagedComment(other.filePath), "the other track is untouched");
        }
    }

    // A comment that cannot be staged keeps the pane on its track, with the
    // text in its field, and says so; the selection goes to the row clicked.
    // Text that can be staged is, and the pane follows.
    function test_7_aRefusedCommentKeepsThePaneOnItsTrack() {
        const env = setUp();
        const a = commented(env);
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 880, stickLabel: "TESTSTICK", rekordboxPath: env.stick + "/PIONEER",
            enginePath: env.stick + "/Engine Library", playbackController: realPlayback,
            appSettingsController: realAppSettings});
        verify(page !== null);
        const list = findChild(page, "trackListView");
        tryVerify(() => list.count > 1, 120000, "the page lists the stick");
        const tracks = findChild(page, "scanController").tracks;
        const panel = findChild(page, "trackDetailPanel");
        panel.commentEditingEnabled = true;
        verify(page.openDetails(a));
        tryVerify(() => panel.commentLimit.known === true, 30000);
        const editor = findChild(panel, "trackCommentEditor");
        const stages = editor.commitFn;
        editor.commitFn = () => false;
        editor.reasonFn = () => "The stick takes no such text.";
        mouseClick(hoverForEditButton(editor));
        const field = findChild(editor, "commentField");
        tryCompare(field, "visible", true);
        clearField(field);
        keyClick(Qt.Key_R);
        compare(field.text, "r");
        let other = null;
        for (let i = 0; i < list.count && other === null; ++i) {
            const item = list.itemAtIndex(i);
            if (item !== null && item.height > 0 && item.filePath !== a.filePath) {
                other = item;
            }
        }
        verify(other !== null);

        mouseClick(other, 200, other.height / 2);
        const message = findChild(page, "playlistEditMessage");
        tryCompare(message, "opened", true);
        compare(message.title, "Track details stay on this track");
        compare(message.headline, "The text you typed for \"" + a.title + "\" could not be staged. The stick takes no such "
                + "text. It is still in its field: correct it, or press Escape to drop it.");
        compare(panel.trackFilePath, a.filePath, "the pane stays");
        compare(editor.editing, true);
        compare(field.text, "r", "with the text in its field");
        compare(tracks.isSelected(other.sourceId), true, "the selection moves all the same");
        message.close();
        tryCompare(message, "visible", false);

        // Playing, too, leaves it where it is.
        page.playRow(other);
        tryCompare(message, "opened", true);
        compare(realPlayback.currentSourceId, other.sourceId, "and plays");
        realPlayback.stop();
        compare(panel.trackFilePath, a.filePath);
        message.close();
        tryCompare(message, "visible", false);

        editor.commitFn = stages;
        mouseClick(other, 200, other.height / 2);
        compare(panel.trackFilePath, other.filePath, "taken: the pane follows");
        compare(page.trackEditController.stagedComment(a.filePath), "r");
    }

    // A save started while the comment is open writes the comment too:
    // by the Save shortcut on the page, and by the session's save().
    function test_8_aSaveStagesTheOpenEditFirst() {
        const env = setUp();
        const a = commented(env);
        let field = beginEditing(env);
        clearField(field);
        keyClick(Qt.Key_S);
        let summary = null;
        const done = (result) => { summary = result; };
        env.session.saveFinished.connect(done);
        env.session.save();
        tryVerify(() => summary !== null, 120000);
        env.session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.written, 1, "the open edit was staged and written");
        compare(env.panel.shownComment, "s");
        verify(!findChild(env.panel, "trackCommentEditor").editing);

        // The shortcut, on the page.
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 880, stickLabel: "TESTSTICK", rekordboxPath: env.stick + "/PIONEER",
            enginePath: env.stick + "/Engine Library", playbackController: realPlayback,
            appSettingsController: realAppSettings});
        const list = findChild(page, "trackListView");
        tryVerify(() => list.count > 1, 120000);
        const panel = findChild(page, "trackDetailPanel");
        panel.commentEditingEnabled = true;
        page.playRow(a);
        realPlayback.stop();
        tryVerify(() => panel.commentLimit.known === true, 30000);
        // Something staged first, so the Save button and its shortcut are
        // there.
        clickStarOnThePage(panel, a, EditSessionRegistry.sessionFor(
            EditSessionRegistry.libraryIdForPath(env.stick + "/PIONEER")));
        const editor = findChild(panel, "trackCommentEditor");
        mouseClick(hoverForEditButton(editor));
        field = findChild(editor, "commentField");
        tryCompare(field, "visible", true);
        verify(field.activeFocus);
        clearField(field);
        keyClick(Qt.Key_K);
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(env.stick + "/PIONEER"));
        summary = null;
        session.saveFinished.connect(done);
        keySequence(StandardKey.Save);
        tryVerify(() => summary !== null, 120000, "the shortcut saved");
        session.saveFinished.disconnect(done);
        compare(summary.written, 2, "rating and the open comment: " + JSON.stringify(summary));
        compare(panel.shownComment, "k");
    }

    // A comment that does not fit export.pdb as shown (the Engine or
    // OneLibrary one, longer) can be shortened: deleting always works,
    // only growth past the limit is refused.
    function test_9_aCommentTooLongCanBeShortened() {
        const env = setUp();
        const a = commented(env);
        const units = env.panel.commentLimit.units;
        const longer = Object.assign({}, a);
        longer.comment = "w".repeat(units + 6);
        env.panel.showFor(longer);
        tryVerify(() => env.panel.commentLimit.known === true, 30000);
        const field = beginEditing(env);
        field.cursorPosition = field.text.length;
        keyClick(Qt.Key_Backspace);
        compare(field.text.length, units + 5, "a deletion is taken though the text is still too long");
        keyClick(Qt.Key_X);
        compare(field.text.length, units + 5, "growth is not");
        for (let i = 0; i < 5; ++i) {
            keyClick(Qt.Key_Backspace);
        }
        compare(field.text.length, units);
        keyClick(Qt.Key_Return);
        compare(env.controller.stagedComment(a.filePath), "w".repeat(units));
    }

    // Opening the field and leaving it stages nothing, whatever the
    // comment holds: a line break the one-line field cannot show, or
    // trailing spaces.
    function test_10_anUntouchedFieldStagesNothing() {
        const env = setUp();
        const a = commented(env);
        for (const comment of ["line one\nline two", "trailing  "]) {
            const shown = Object.assign({}, a);
            shown.comment = comment;
            env.panel.showFor(shown);
            tryVerify(() => env.panel.commentLimit.known === true, 30000);
            const field = beginEditing(env);
            keyClick(Qt.Key_Return);
            tryCompare(field, "visible", false);
            verify(!env.controller.hasStagedComment(a.filePath), "nothing staged for " + JSON.stringify(comment));
            compare(env.session.pendingCount, 0);
            // And by focus leaving it.
            beginEditing(env);
            findChild(env.panel, "ratingStar1").forceActiveFocus();
            verify(!env.controller.hasStagedComment(a.filePath));
        }
    }

    // A catalog that cannot be read: one plain sentence naming it, no
    // path or error text; another track shown does not read the stick
    // again, "Read Again" does.
    function test_11_aFailedReadSaysWhichCatalogInASentence() {
        const env = setUp();
        const a = tracks(env).find(t => t.filePath);
        const b = tracks(env).find(t => t.filePath && t.filePath !== a.filePath);
        verify(stickFixture.writeText(env.stick + "/Engine Library/Database2/m.db", "not a database"),
               "Engine's database replaced by something unreadable");
        env.controller.invalidate();
        env.panel.showFor(a);
        tryVerify(() => env.panel.commentLimit.failed === true, 30000, "the read fails");
        const line = findChild(env.panel, "trackEditRefusal");
        verify(line.visible);
        compare(line.text, "Seabass could not read the Engine library on this stick, so nothing can be changed here.");
        const builds = env.controller.indexBuildsForTesting;
        env.panel.showFor(b);
        wait(200);
        compare(env.controller.indexBuildsForTesting, builds, "another track shown does not read the stick again");
        const again = findChild(env.panel, "readStickAgainButton");
        verify(again.visible);
        mouseClick(again);
        compare(env.controller.indexBuildsForTesting, builds + 1, "Read Again does");
        tryVerify(() => env.panel.commentLimit.failed === true, 30000);
    }

    // With comment editing switched off, a track with no comment
    // has no comment block, and the rating's own notes still show: the
    // failed read in a sentence and Read Again, outside that block.
    function test_11b_theNotesShowWithoutACommentBlock() {
        const env = setUp();
        env.panel.commentEditingEnabled = false;
        const a = tracks(env).find(t => t.filePath && t.comment.length === 0);
        verify(a !== undefined, "a track with no comment");
        verify(stickFixture.writeText(env.stick + "/Engine Library/Database2/m.db", "not a database"),
               "Engine's database replaced by something unreadable");
        env.controller.invalidate();
        env.panel.showFor(a);
        tryVerify(() => env.panel.commentLimit.failed === true, 30000, "the read fails");
        verify(!findChild(env.panel, "trackCommentEditor").visible, "no comment block for a track without one");
        tryVerify(() => findChild(env.panel, "trackEditRefusal").visible, 2000, "the failed read is said");
        verify(findChild(env.panel, "readStickAgainButton").visible, "and Read Again offered");
        verify(findChild(env.panel, "ratingStar2").visible, "beside the stars");
    }

    // One read of the stick per save, though the page reads its list again
    // after it; none for switching the catalog shown.
    function test_12_oneReadPerSaveAndNoneForAFormatToggle() {
        const env = setUp();
        const a = commented(env);
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 880, stickLabel: "TESTSTICK", rekordboxPath: env.stick + "/PIONEER",
            enginePath: env.stick + "/Engine Library", playbackController: realPlayback,
            appSettingsController: realAppSettings});
        const list = findChild(page, "trackListView");
        tryVerify(() => list.count > 1, 120000);
        const panel = findChild(page, "trackDetailPanel");
        panel.commentEditingEnabled = true;
        page.playRow(a);
        realPlayback.stop();
        tryVerify(() => panel.commentLimit.known === true, 30000);
        const controller = page.trackEditController;
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(env.stick + "/PIONEER"));
        clickStarOnThePage(panel, a, session);
        const before = controller.indexBuildsForTesting;
        let summary = null;
        const done = (result) => { summary = result; };
        session.saveFinished.connect(done);
        session.save();
        tryVerify(() => summary !== null, 120000);
        session.saveFinished.disconnect(done);
        compare(summary.error, "");
        tryVerify(() => panel.commentLimit.known === true, 30000, "read again after the save");
        tryVerify(() => list.count > 1, 120000, "and the list read again");
        wait(500);
        compare(controller.indexBuildsForTesting, before + 1, "one read for the save");
        page.format = "onelibrary";
        tryVerify(() => list.count > 1, 120000);
        page.format = "rekordbox";
        tryVerify(() => list.count > 1, 120000);
        wait(500);
        compare(controller.indexBuildsForTesting, before + 1, "none for the catalog shown changing");
    }

    // A track whose export.pdb row has no room for a comment (95 of the
    // fixture's 100) takes one, long and accented (#108): staged, saved,
    // and read back from the stick.
    function test_13_aCommentIsAddedWhereExportPdbHadNoRoom() {
        const env = setUp();
        const track = tracks(env).find(t => t.filePath && t.comment.length === 0);
        verify(track !== undefined, "a track with no comment");
        show(env, track);
        const limit = env.panel.commentLimit;
        verify(limit.limited && limit.units > 1000 && !limit.asciiOnly, JSON.stringify(limit));
        const text = "Gr\u00fc\u00dfe aus K\u00f6ln " + "x".repeat(280) + " \ud83c\udfb6";
        const field = beginEditing(env);
        clearField(field);
        paste(field, text);
        compare(field.text, text, "taken whole");
        keyClick(Qt.Key_Return);
        compare(env.controller.stagedComment(track.filePath), text);
        let summary = null;
        const done = (result) => { summary = result; };
        env.session.saveFinished.connect(done);
        env.session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        env.session.saveFinished.disconnect(done);
        compare(summary.error, "", JSON.stringify(summary));
        env.scan.scan("rekordbox", env.stick + "/PIONEER");
        tryVerify(() => !env.scan.busy && env.scan.tracks.trackCount() > 0, 120000, "the rescan finishes");
        const again = tracks(env).find(t => t.filePath === track.filePath);
        verify(again !== undefined);
        compare(again.comment, text, "the stick has the comment");
    }

    // ---- the rows' own stars (Browse, Large and up) -------------------

    // A page over a fresh stick copy at the Large row size, the stick's
    // index read (by showing a track in the details), and the rows listed.
    function starsPage() {
        const env = setUp();
        realAppSettings.trackRowSize = 3;
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 880, stickLabel: "TESTSTICK", rekordboxPath: env.stick + "/PIONEER",
            enginePath: env.stick + "/Engine Library", playbackController: realPlayback,
            appSettingsController: realAppSettings});
        verify(page !== null);
        const list = findChild(page, "trackListView");
        tryVerify(() => list.count > 1, 120000, "the page lists the stick");
        waitForPolish(page);
        return {env: env, page: page, list: list, panel: findChild(page, "trackDetailPanel"),
                controller: page.trackEditController};
    }

    // The row's details, by the arrow at its end.
    function openRowDetails(row) {
        verify(waitForPolish(row.Window.window), "the rows are laid out");
        const arrow = findChild(row, "trackRowDetailsButton");
        verify(arrow.enabled && arrow.width > 0, "the row's arrow can be clicked");
        mouseClick(arrow);
    }

    // The laid out row for the track, once the list has made it.
    function rowFor(t, filePath) {
        let row = null;
        tryVerify(() => {
            for (let i = 0; i < t.list.count; ++i) {
                const item = t.list.itemAtIndex(i);
                if (item !== null && item.filePath === filePath && item.height > 0) {
                    row = item;
                    return true;
                }
            }
            return false;
        }, 30000, "the row of " + filePath + " is laid out");
        return row;
    }

    // Row stars lit as "yellow" (warnIcon or the pending colour), by number.
    function litStars(row) {
        const out = [];
        for (let n = 1; n <= 5; ++n) {
            const star = findChild(row, "rowStar" + n);
            verify(star !== null, "star " + n);
            if (star.opacity === 1) {
                out.push(n);
            }
        }
        return out;
    }

    // The item is where it stays: a panel opening moves the list, and a
    // click lands where the item was when the click was sent.
    function atRest(item) {
        let last = null;
        tryVerify(() => {
            const at = item.mapToItem(null, 0, 0);
            const same = last !== null && last.x === at.x && last.y === at.y;
            last = at;
            return same;
        }, 30000, "the item has stopped moving");
    }

    // The pointer away from every star: a star under it previews, so the
    // stars show what is staged only once it has gone.
    function moveOff(t, row) {
        mouseMove(row, 2, 2);
        tryVerify(() => findChild(row, "rowStars").hoveredStar === 0, 30000, "no star is hovered");
    }

    // Clicks star `n` of the row, where it is laid out.
    function clickRowStar(row, n) {
        const star = findChild(row, "rowStar" + n);
        verify(star !== null, "star " + n);
        atRest(star);
        mouseClick(star);
    }

    // The stick's index is read with the details closed (a details pane
    // narrows the list, and the stars need a column of 340 px).
    function readIndexOf(t, track) {
        t.controller.lookUpTrack(t.env.stick + "/PIONEER", t.env.stick + "/Engine Library", track.filePath);
        tryVerify(() => t.controller.commentLimit.known === true, 30000, "the index is read");
    }

    function test_15_aRowStarStagesLikeThePanelAndTheTwoAgree() {
        const t = starsPage();
        const all = tracks(t.env).filter(x => x.filePath && x.rating <= 0);
        verify(all.length >= 3, "three unrated tracks");
        const b = all[1];
        const c = all[2];
        readIndexOf(t, all[0]);
        const rowB = rowFor(t, b.filePath);
        clickRowStar(rowB, 4);
        tryVerify(() => t.controller.hasStagedRating(b.filePath), 30000, "the click staged the rating");
        compare(t.controller.stagedRating(b.filePath), 4);
        compare(t.page.trackPanelOpen, false, "a star click does not open the row");
        compare(findChild(t.page, "scanController").tracks.selectedCount, 0, "nor select it");
        moveOff(t, rowB);
        compare(litStars(rowB).length, 4, "the row shows it");
        compare(String(findChild(rowB, "rowStar1").color), String(Theme.warnText), "with the pending colour");
        // The current star again clears it, as in the panel.
        clickRowStar(rowB, 4);
        tryVerify(() => !t.controller.hasStagedRating(b.filePath), 30000, "the current star takes the rating back");
        moveOff(t, rowB);
        compare(litStars(rowB).length, 0);
        // The pointer stays over the star it clicked: the row shows the
        // rating gone, not the preview of the star under the pointer.
        clickRowStar(rowB, 4);
        tryVerify(() => t.controller.hasStagedRating(b.filePath), 30000, "staged for the next step");
        const star4 = findChild(rowB, "rowStar4");
        mouseMove(star4, star4.width / 2, star4.height / 2);
        tryVerify(() => findChild(rowB, "rowStars").hoveredStar === 4, 30000, "the pointer is on star 4");
        mouseClick(star4);
        tryVerify(() => !t.controller.hasStagedRating(b.filePath), 30000, "clicked away with the pointer still there");
        tryCompare(findChild(rowB, "rowStars"), "hoveredStar", 0);
        compare(litStars(rowB).length, 0, "no star stays lit under the pointer");
        clickRowStar(rowB, 4);
        tryVerify(() => t.controller.hasStagedRating(b.filePath), 30000, "staged again");
        // The panel on B shows the row's rating, with the pending mark.
        t.page.openDetails(rowB);
        tryCompare(t.panel, "shownRating", 4);
        verify(findChild(t.panel, "ratingPendingMark").visible);
        // Both ways: the panel changes C, and the row follows.
        const rowC = rowFor(t, c.filePath);
        t.page.openDetails(rowC);
        waitForPolish(t.page);
        verify(t.page.browseTier >= 1, "the rows still have their stars beside the details");
        tryCompare(t.panel, "trackFilePath", c.filePath);
        tryVerify(() => findChild(t.panel, "ratingStar2").visible && findChild(t.panel, "ratingStar2").enabled, 30000, "the panel's stars are editable");
        atRest(findChild(t.panel, "ratingStar2"));
        mouseClick(findChild(t.panel, "ratingStar2"));
        tryCompare(t.panel, "shownRating", 2);
        const starsC = findChild(rowFor(t, c.filePath), "rowStars");
        verify(starsC !== null, "the stars of C");
        tryCompare(starsC, "shown", 2);
        compare(starsC.pending, true);
        compare(EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(t.env.stick + "/PIONEER")).pendingCount, 2);
    }

    // A star clicked, then another, then the first again: each click says
    // what it says, the row shows it, and the panel on the same track
    // follows. (The row once kept showing the first value when it was
    // staged again as another, so the next click on the first star took
    // its rating back instead of staging it.)
    function test_15b_starsClickedInTurnAreStagedInTurn() {
        const t = starsPage();
        const b = tracks(t.env).filter(x => x.filePath && x.rating <= 0)[1];
        readIndexOf(t, b);
        const rowB = rowFor(t, b.filePath);
        t.page.openDetails(rowB);
        tryCompare(t.panel, "trackFilePath", b.filePath);
        waitForPolish(t.page);
        verify(t.page.browseTier >= 1, "the rows keep their stars beside the details");
        const stars = findChild(rowFor(t, b.filePath), "rowStars");
        const step = (n, expect) => {
            clickRowStar(rowFor(t, b.filePath), n);
            tryVerify(() => t.controller.hasStagedRating(b.filePath) === (expect > 0), 30000, "staged: " + expect);
            if (expect > 0) {
                compare(t.controller.stagedRating(b.filePath), expect);
            }
            tryCompare(stars, "shown", expect > 0 ? expect : -1);
            tryCompare(t.panel, "shownRating", expect > 0 ? expect : -1);
        };
        step(3, 3);
        step(4, 4);
        step(3, 3);
        step(3, 0);
    }

    function test_16_aStarClickDoesNotSelectOrOpenTheRow() {
        const t = starsPage();
        const a = tracks(t.env).find(x => x.filePath && x.rating <= 0);
        readIndexOf(t, a);
        compare(t.page.trackPanelOpen, false);
        const row = rowFor(t, a.filePath);
        const current = t.list.currentIndex;
        const hadTrack = realPlayback.hasTrack;
        const loaded = realPlayback.currentFilePath;
        moveOff(t, row);
        clickRowStar(row, 5);
        tryVerify(() => t.controller.hasStagedRating(a.filePath), 30000);
        compare(t.page.trackPanelOpen, false, "the details stay closed");
        compare(t.list.currentIndex, current, "nothing became the current row");
        compare(findChild(t.page, "scanController").tracks.selectedCount, 0, "and nothing is selected");
        compare(realPlayback.playing, false, "nothing plays");
        compare(realPlayback.hasTrack, hadTrack, "nothing was loaded");
        compare(realPlayback.currentFilePath, loaded);
        compare(t.page.dragging, false, "no drag began");
        compare(t.panel.trackFilePath, "", "no track is shown in the details");
    }

    // The pointer over a star shows what a click would do, and nothing
    // staged: the stars show the staged value again when it has gone.
    function test_16b_aStarUnderThePointerPreviews() {
        const t = starsPage();
        const a = tracks(t.env).find(x => x.filePath && x.rating <= 0);
        readIndexOf(t, a);
        const row = rowFor(t, a.filePath);
        const stars = findChild(row, "rowStars");
        const star4 = findChild(row, "rowStar4");
        atRest(star4);
        mouseMove(star4, star4.width / 2, star4.height / 2);
        tryVerify(() => litStars(row).length === 4, 30000, "four stars preview");
        compare(String(findChild(row, "rowStar1").color), String(Theme.warnIcon), "in the preview colour");
        compare(stars.shown, -1, "nothing is staged by looking");
        compare(t.controller.hasStagedRating(a.filePath), false);
        moveOff(t, row);
        compare(litStars(row).length, 0, "the preview goes with the pointer");
        // The click staged it, and after the pointer is moved off the
        // row shows the staged value (a click does not leave a preview).
        clickRowStar(row, 2);
        tryVerify(() => t.controller.hasStagedRating(a.filePath), 30000);
        moveOff(t, row);
        compare(litStars(row).length, 2, "the staged value shows once the pointer has gone");
    }

    // A click before the stick's index is read is not lost, and does not
    // turn the details to its track: it lands once the read is done, the
    // pane on the other track stays as it was.
    function test_17_aClickBeforeTheIndexIsReadLandsAfterwardsAndLeavesTheDetailsAlone() {
        const t = starsPage();
        const all = tracks(t.env).filter(x => x.filePath && x.rating <= 0);
        const a = all[0];
        const b = all[1];
        t.controller.holdIndexForTesting = true;
        const rowA = rowFor(t, a.filePath);
        t.page.openDetails(rowA);
        tryCompare(t.panel, "trackFilePath", a.filePath);
        waitForPolish(t.page);
        verify(t.page.browseTier >= 1, "the rows keep their stars beside the details");
        compare(t.controller.indexReading, true, "the stick is being read");
        t.controller.noteDroppedComment("Another Track");
        const said = t.controller.errorMessage;
        verify(said.length > 0, "the pane has an error text");
        clickRowStar(rowFor(t, b.filePath), 4);
        compare(t.controller.hasStagedRating(b.filePath), false, "nothing can be staged before the read");
        compare(t.controller.errorMessage, said, "the click did not touch the pane's error");
        compare(t.controller.commentLimit.filePath, a.filePath, "the pane still shows the first track");
        compare(findChild(rowFor(t, b.filePath), "rowStars").refusal, "", "no stale refusal on the row");
        t.controller.holdIndexForTesting = false;
        tryVerify(() => t.controller.hasStagedRating(b.filePath), 30000, "the click landed once the stick was read");
        compare(t.controller.stagedRating(b.filePath), 4, "with the value clicked");
        compare(t.panel.trackFilePath, a.filePath, "the details are still on the first track");
        compare(t.controller.commentLimit.filePath, a.filePath);
        tryCompare(t.panel, "trackEditable", true);
        compare(t.panel.readingStick, false, "the pane is not left reading the stick");
        compare(t.controller.errorMessage, said, "the pane's error text is as it was");
        moveOff(t, rowFor(t, b.filePath));
        compare(findChild(rowFor(t, b.filePath), "rowStars").refusal, "", "no refusal on the row");
        compare(litStars(rowFor(t, b.filePath)).length, 4);
    }

    // What a refused rating says stays with the row: it is not text for
    // the details of another track. The page is given a controller that
    // refuses every rating, the way the real one answers a stick it cannot
    // edit.
    Component {
        id: refusingController
        QtObject {
            property int pendingRevision: 0
            property string errorMessage: ""
            property bool indexReading: false
            property var commentLimit: ({filePath: "", known: true, reading: false, failed: false, editable: true,
                                         refusal: "", limited: false, units: 0, asciiOnly: false, reason: ""})
            function hasStagedRating() { return false; }
            function hasStagedComment() { return false; }
            function stagedRating() { return -1; }
            function stagedComment() { return ""; }
            function lookUpTrack() { errorMessage = ""; }
            function readIndex() {}
            function clearError() { errorMessage = ""; }
            function noteDroppedComment() {}
            function invalidate() {}
            // The old way: the refusal lands in errorMessage.
            function setRating() { errorMessage = "This rating cannot be changed: refused for the test."; return false; }
            function rateTrack() { return "This rating cannot be changed: refused for the test."; }
        }
    }

    function test_18_aRefusedRowClickStaysWithTheRow() {
        const t = starsPage();
        const all = tracks(t.env).filter(x => x.filePath && x.rating <= 0);
        const refuser = createTemporaryObject(refusingController, testCase);
        t.page.trackEditController = refuser;
        const rowA = rowFor(t, all[0].filePath);
        t.page.openDetails(rowA);
        tryCompare(t.panel, "trackFilePath", all[0].filePath);
        waitForPolish(t.page);
        verify(t.page.browseTier >= 1, "the rows keep their stars beside the details");
        const rowB = rowFor(t, all[1].filePath);
        const stars = findChild(rowB, "rowStars");
        tryVerify(() => stars.editable, 30000, "the row can be clicked");
        clickRowStar(rowB, 2);
        tryVerify(() => stars.refusal.length > 0, 30000, "the row has the refusal");
        verify(stars.refusal.indexOf("refused for the test") >= 0);
        compare(refuser.errorMessage, "", "the controller's error is not set");
        compare(findChild(t.panel, "trackEditError").visible, false, "the pane of the other track says nothing");
    }

    // An edit staged again after a save left it alone (#425): the panel
    // says what the stick holds beside it, and only then. When the
    // controller stages again is tests/track_edit_controller_test.cpp's.
    Component {
        id: stagedAgainController
        QtObject {
            property int pendingRevision: 0
            property string ratingNow: ""
            property string commentNow: ""
            property string errorMessage: ""
            property bool indexReading: false
            property var commentLimit: ({filePath: "", known: true, reading: false, failed: false, editable: true,
                                         refusal: "", limited: false, units: 0, asciiOnly: false, reason: ""})
            function hasStagedRating() { return true; }
            function hasStagedComment() { return true; }
            function stagedRating() { return 4; }
            function stagedComment() { return "mine"; }
            function stickRatingNow() { return ratingNow; }
            function stickCommentNow() { return commentNow; }
            function lookUpTrack() {}
            function readIndex() {}
            function clearError() {}
            function noteDroppedComment() {}
            function invalidate() {}
        }
    }

    function test_18c_anEditStagedAgainShowsWhatTheStickHolds() {
        const env = setUp();
        const stub = createTemporaryObject(stagedAgainController, testCase);
        env.panel.trackEditController = stub;
        env.panel.showFor(tracks(env).find(t => t.filePath));
        const rating = findChild(env.panel, "ratingOnStick");
        const comment = findChild(env.panel, "commentOnStick");
        verify(rating !== null && comment !== null);
        compare(rating.visible, false, "an edit the user just made has nothing beside it");
        compare(comment.visible, false);
        stub.ratingNow = "On the stick now: 2 stars";
        stub.commentNow = "On the stick now: theirs";
        stub.pendingRevision++;
        tryCompare(rating, "visible", true);
        compare(rating.text, "On the stick now: 2 stars");
        tryCompare(comment, "visible", true);
        compare(comment.text, "On the stick now: theirs");
        waitForPolish(testCase.Window.window);
        verify(rating.width > 0 && rating.contentWidth <= rating.width, "it fits the panel");
        compare(env.panel.shownRating, 4, "the stars show the user's own");
        shot(env.panel, "rating-comment-staged-again");
    }

    // The page says what was staged again: in the save's summary while it
    // is open, line for line, else over the list, all of it at once.
    function test_18d_thePageSaysWhatWasStagedAgain() {
        const t = starsPage();
        const host = findChild(t.page, "editHost");
        const summary = findChild(host, "summaryDialog");
        const toast = toastHost;
        verify(host !== null && summary !== null && toast !== null);
        summary.show({written: 1, total: 3, skipped: 2, leftAlone: 2, leftAloneNoted: 2, unit: "tracks", verb: "written",
                      cancelled: false, error: "", notes: "A was left alone.\nB was left alone."});
        tryCompare(summary, "opened", true);
        t.controller.stagedAgain(["A was left alone.", "B was left alone."], ["A is staged again.", "B is staged again."]);
        compare(summary.notes, "A is staged again.\nB is staged again.");
        compare(toast.showing, false, "not said twice");
        summary.close();
        tryCompare(summary, "visible", false);

        t.controller.stagedAgain(["A was left alone.", ""], ["A is <b>staged</b> again.", "B is staged again."]);
        compare(toast.showing, true);
        compare(toast.kind, "warning", "what was left alone did not happen (#546)");
        compare(toast.text, "A is <b>staged</b> again.\nB is staged again.", "both in one, neither replaced");
        const label = findChild(toast.cardItem, "toastTitle");
        compare(label.textFormat, Text.PlainText, "what the stick's comment holds is only text");
        compare(label.lineCount, 2);
        // A second warning waits for the first (one queue, #546).
        t.controller.stagedAgain(["", "", "", "", ""], ["A.", "B.", "C.", "D.", "E."]);
        compare(toast.text, "A is <b>staged</b> again.\nB is staged again.", "the first stays up");
        compare(toast.queue.length, 1, "the second waits");
        toast.dismiss();
        compare(toast.text, "A.\nB.\nC.\n2 more were left alone. Their track details show what the stick has now, and what is staged again.");
        toast.dismiss();
        t.controller.stagedAgain([""], ["Long ".repeat(50)]);
        compare(toast.duration, 15000, "a long text stays longer");
        toast.dismiss();
    }

    // Leaving with the save that runs reaches the controller, which then
    // stages nothing again.
    // Without the binding loop that Qt 6.8 found there.
    function test_18e_leavingWithTheSaveIsToldToTheController() {
        failOnWarning(/Binding loop/);
        const t = starsPage();
        const pioneer = t.env.stick + "/PIONEER";
        const engine = t.env.stick + "/Engine Library";
        const track = tracks(t.env).find(x => x.filePath && x.rating !== 4);
        t.controller.readIndex(pioneer, engine);
        tryVerify(() => t.controller.rateTrack(pioneer, engine, track.filePath, "T", track.rating, 4) === "", 30000,
                  "the rating is staged");
        compare(t.controller.leavingAfterSave, false);
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        let left = 0;
        session.save();
        findChild(t.page, "editHost").requestLeave(() => { left++; });
        compare(left, 0, "the save runs first");
        compare(t.controller.leavingAfterSave, true);
        tryVerify(() => left === 1, 120000, "left once it is done");
        compare(t.controller.leavingAfterSave, false, "and it is over");
    }

    // The real controller's side of it: rateTrack leaves errorMessage
    // alone, whatever it refuses.
    function test_18b_rateTrackKeepsTheControllersErrorText() {
        const t = starsPage();
        t.controller.noteDroppedComment("Some Track");
        const said = t.controller.errorMessage;
        verify(said.length > 0);
        const refusal = t.controller.rateTrack(t.env.stick + "/PIONEER", t.env.stick + "/Engine Library",
                                               "Contents/none.mp3", "None", -1, 9);
        verify(refusal.length > 0, "a rating of 9 stars is refused, with its words");
        compare(t.controller.errorMessage, said, "the pane's error text is as it was");
    }

    function test_19_withoutAControllerTheStarsAreInert() {
        const t = starsPage();
        t.page.trackEditController = ({});
        tryVerify(() => t.list.itemAtIndex(0) !== null && t.list.itemAtIndex(0).height > 0, 30000, "the first row is laid out");
        const row = t.list.itemAtIndex(0);
        const area = findChild(row, "rowStarsArea");
        verify(area !== null, "the stars have a mouse area");
        compare(area.enabled, false, "inert");
        compare(area.cursorShape, Qt.ArrowCursor, "no pointing hand");
        verify(findChild(row, "rowStar3").visible, "the stars are shown");
        compare(t.page.trackPanelOpen, false);
    }

    // A click made while the stick is read, a save landing meanwhile: the
    // read it waited for goes stale, and with no track shown in the
    // details nothing asks for another. The controller reads again by
    // itself, and the click lands once, on its own track and with its own
    // value.
    function test_17b_aClickWaitingForAStaleReadIsNotLeftStuck() {
        const t = starsPage();
        const all = tracks(t.env).filter(x => x.filePath && x.rating <= 0);
        const b = all[1];
        const c = all[2];
        t.controller.holdIndexForTesting = true;
        compare(t.controller.indexReading, true);
        clickRowStar(rowFor(t, b.filePath), 4);
        compare(t.controller.hasStagedRating(b.filePath), false, "nothing is staged before the read");
        tryVerify(() => t.controller.indexHeldForTesting, 30000, "the read has finished and is held back");
        // The save: the index is dropped; no track is shown, and the
        // controller reads it again by itself.
        t.controller.invalidate();
        t.controller.holdIndexForTesting = false;
        tryVerify(() => t.controller.hasStagedRating(b.filePath), 30000, "the click landed after the controller read again");
        compare(t.controller.stagedRating(b.filePath), 4, "with its own value");
        compare(t.controller.hasStagedRating(c.filePath), false, "and on no other track");
        compare(EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(t.env.stick + "/PIONEER")).pendingCount, 1);
        compare(findChild(rowFor(t, b.filePath), "rowStars").queued, 0, "no click is left waiting");
    }

    // The read the click waited for fails: the row says so, in words
    // that say what happened, why and what to do, and shows them under
    // the pointer although its stars can no longer be clicked.
    function test_17c_aClickWhoseReadFailsIsAnsweredOnTheRow() {
        const t = starsPage();
        const b = tracks(t.env).filter(x => x.filePath && x.rating <= 0)[1];
        verify(stickFixture.writeText(t.env.stick + "/Engine Library/Database2/m.db", "not a database"),
               "Engine's database replaced by something unreadable");
        const row = rowFor(t, b.filePath);
        const stars = findChild(row, "rowStars");
        clickRowStar(row, 3);
        tryVerify(() => stars.shownRefusal.length > 0, 30000, "the row has an answer");
        const said = stars.shownRefusal;
        compare(t.controller.hasStagedRating(b.filePath), false, "nothing was staged");
        verify(said.indexOf("The rating was not changed.") === 0, "what happened: " + said);
        verify(said.indexOf("Seabass could not read the Engine library on this stick.") > 0, "why: " + said);
        verify(said.indexOf("Open the track's details and choose Read Again to try once more.") > 0, "what to do next: " + said);
        verify(said.indexOf("nothing can be changed") < 0, "no contradiction: " + said);
        verify(said.indexOf("\u2014") < 0 && said.indexOf("--") < 0, "no dashes");
        tryVerify(() => !stars.editable, 30000, "the stars cannot be clicked any more");
        const star = findChild(row, "rowStar2");
        atRest(star);
        mouseMove(star, star.width / 2, star.height / 2);
        tryVerify(() => stars.ToolTip.visible, 30000, "the answer is shown under the pointer");
        compare(stars.ToolTip.text, said, "the tooltip says it");
        // A row never clicked says the same under its disabled stars.
        const other = tracks(t.env).filter(x => x.filePath && x.filePath !== b.filePath)[0];
        compare(findChild(rowFor(t, other.filePath), "rowStars").shownRefusal, said, "an unclicked row says it too");
        // The controller leaves the failed state (not through Read Again:
        // here it is asked for the page's stick without the broken
        // catalog, whose path is changed): the row no longer says the
        // stick could not be read.
        t.controller.lookUpTrack(t.env.stick + "/PIONEER", "", b.filePath);
        tryVerify(() => t.controller.commentLimit.failed !== true && !t.controller.indexReading, 30000, "the read works again");
        compare(stars.shownRefusal, "", "the failure text is gone with the failed state");
        compare(stars.ToolTip.text.indexOf("could not read"), -1, "the tooltip does not say it either");
    }

    // The click waits for the read, and the page moves to another stick
    // meanwhile: the click is dropped, not applied to the new stick.
    function test_17d_aWaitingClickIsDroppedWhenThePageMovedToAnotherStick() {
        const t = starsPage();
        const b = tracks(t.env).filter(x => x.filePath && x.rating <= 0)[1];
        t.controller.holdIndexForTesting = true;
        const stars = findChild(rowFor(t, b.filePath), "rowStars");
        clickRowStar(rowFor(t, b.filePath), 4);
        compare(stars.queued, 4, "the click waits");
        t.page.enginePath = "";
        t.controller.holdIndexForTesting = false;
        tryCompare(stars, "queued", 0, 30000, "the click was answered");
        compare(t.controller.hasStagedRating(b.filePath), false, "and not applied to the other stick");
        compare(stars.shownRefusal, "", "silently");
    }

    // Below Large the stars are not built at all.
    function test_20_theStarsAreOnlyBuiltAtLargeAndUp() {
        const t = starsPage();
        tryVerify(() => t.list.itemAtIndex(0) !== null && t.list.itemAtIndex(0).height > 0, 30000);
        verify(findChild(t.list.itemAtIndex(0), "rowStars") !== null, "stars at Large");
        realAppSettings.trackRowSize = 1;
        tryVerify(() => findChild(t.list.itemAtIndex(0), "rowStars") === null, 30000, "no stars item at Small");
        compare(findChild(t.list.itemAtIndex(0), "rowStarsLoader").active, false);
    }

    // The genre's edit button and field (#370), as the comment's.
    function beginGenreEditing(env) {
        const editor = findChild(env.panel, "trackGenreEditor");
        verify(editor !== null && editor.visible, "the genre is offered for editing");
        const button = findChild(editor, "genreEditButton");
        verify(button !== null);
        tryVerify(() => {
            mouseMove(testCase, 1, 1);
            mouseMove(button, button.width / 2, button.height / 2);
            return button.opacity === 1;
        }, 30000, "hovering shows the genre's edit button");
        mouseClick(button);
        const field = findChild(editor, "genreField");
        tryCompare(field, "visible", true);
        verify(field.activeFocus, "the field takes the keyboard");
        return field;
    }

    function saveAll(env) {
        let summary = null;
        const done = (result) => { summary = result; };
        env.session.saveFinished.connect(done);
        env.session.save();
        tryVerify(() => summary !== null, 120000, "the save finishes");
        env.session.saveFinished.disconnect(done);
        return summary;
    }

    // The genre edits in place, is staged and saved exactly as typed, and
    // the pane shows the saved genre without touching the comment shown.
    // Then the stick's own genres are offered for what is typed: its
    // spelling of a genre typed in other capitals is offered, never put in
    // its place, and taken only when clicked. An empty genre clears.
    function test_21_theGenreEditsInPlaceAndSavesAsTyped() {
        const env = setUp();
        const track = tracks(env).find(t => t.filePath);
        show(env, track);
        const editor = findChild(env.panel, "trackGenreEditor");
        const pencil = findChild(editor, "genreEditButton");
        tryVerify(() => {
            mouseMove(testCase, 1, 1);
            mouseMove(pencil, pencil.width / 2, pencil.height / 2);
            return pencil.opacity === 1;
        }, 30000);
        shot(env.panel, "370-genre-1-pencil-hover");
        let field = beginGenreEditing(env);
        field.selectAll();
        paste(field, "Zz Typed Genre");
        keyClick(Qt.Key_Return);
        tryCompare(field, "visible", false);
        compare(env.controller.stagedGenre(track.filePath), "Zz Typed Genre");
        compare(findChild(editor, "genreText").text, "Zz Typed Genre");
        verify(findChild(env.panel, "genrePendingMark").visible, "marked as unsaved");
        const commentBefore = env.panel.trackComment;
        const summary = saveAll(env);
        compare(summary.error, "", JSON.stringify(summary));
        verify(!env.controller.hasStagedGenre(track.filePath));
        compare(env.panel.trackGenre, "Zz Typed Genre", "the pane shows the saved genre");
        compare(env.panel.trackComment, commentBefore, "and leaves the comment shown alone");

        env.scan.scan("rekordbox", env.stick + "/PIONEER");
        tryVerify(() => !env.scan.busy && env.scan.tracks.trackCount() > 0, 120000, "the rescan finishes");
        const again = tracks(env).find(t => t.filePath === track.filePath);
        compare(again.genre, "Zz Typed Genre", "export.pdb has the genre");

        // Another track: the saved genre is offered, its spelling too.
        const other = tracks(env).find(t => t.filePath && t.filePath !== track.filePath);
        show(env, other);
        field = beginGenreEditing(env);
        field.selectAll();
        paste(field, "zz typed GENRE");
        const spelling = findChild(editor, "genreSpelling");
        tryVerify(() => spelling.visible, 5000, "the stick's spelling is offered");
        verify(spelling.text.indexOf("Zz Typed Genre") >= 0, spelling.text);
        // Offered once, by the button: the list under it leaves the same
        // name out.
        for (let i = 0; i < 6; ++i) {
            const offered = findChild(editor, "genreSuggestion" + i);
            verify(offered === null || !offered.visible || offered.text !== "Zz Typed Genre",
                   "the stick's spelling is not suggested again under its Use button");
        }
        compare(field.text, "zz typed GENRE", "never swapped in");
        shot(env.panel, "370-genre-3-stick-spells");
        keyClick(Qt.Key_Return);
        tryCompare(field, "visible", false);
        compare(env.controller.stagedGenre(other.filePath), "zz typed GENRE", "staged exactly as typed");
        // Clicked, the stick's spelling is taken.
        field = beginGenreEditing(env);
        field.selectAll();
        paste(field, "zz typed GENRE");
        const use = findChild(editor, "genreSpellingButton");
        tryVerify(() => use.visible, 5000);
        // Laid out under the field first: a click before that lands on
        // whatever the grid had there.
        waitForPolish(testCase.Window.window);
        mouseClick(use);
        compare(field.text, "Zz Typed Genre");
        keyClick(Qt.Key_Return);
        tryCompare(field, "visible", false);
        compare(env.controller.stagedGenre(other.filePath), "Zz Typed Genre");
        // Tab away with the pointer resting on the suggestions (R3-N3):
        // the edit ends all the same.
        field = beginGenreEditing(env);
        field.selectAll();
        paste(field, "zz");
        const resting = findChild(editor, "genreSuggestion0");
        tryVerify(() => resting !== null && resting.visible, 5000);
        waitForPolish(testCase.Window.window);
        shot(env.panel, "370-genre-2-editing-suggestions");
        mouseMove(resting, resting.width / 2, resting.height / 2);
        keyClick(Qt.Key_Tab);
        tryCompare(field, "visible", false, 5000, "the edit ends");
        compare(env.controller.stagedGenre(other.filePath), "zz");
        // Empty: no genre, staged as a change for a track that had one.
        show(env, again);
        field = beginGenreEditing(env);
        clearField(field);
        keyClick(Qt.Key_Return);
        tryCompare(field, "visible", false);
        verify(env.controller.hasStagedGenre(again.filePath), "clearing is an edit");
        compare(env.controller.stagedGenre(again.filePath), "");
    }

    // Past the cap: a counter says so, and Enter is refused where the
    // pane says every refusal, before any Save, with the field left open
    // to shorten it.
    function test_22_aGenrePastTheCapIsRefusedBeforeSave() {
        const env = setUp();
        const track = tracks(env).find(t => t.filePath);
        show(env, track);
        const editor = findChild(env.panel, "trackGenreEditor");
        const field = beginGenreEditing(env);
        field.selectAll();
        paste(field, "g".repeat(256));
        compare(field.text.length, 256, "the field itself caps nothing");
        const counter = findChild(editor, "genreCounter");
        verify(counter.visible);
        compare(counter.text, "256 of 255");
        // A blank at the end is cleaned before the cap (R3-N2): counted
        // as the cap counts.
        field.selectAll();
        paste(field, "g".repeat(255) + " ");
        compare(counter.text, "255 of 255");
        field.selectAll();
        paste(field, "g".repeat(256));
        keyClick(Qt.Key_Return);
        verify(field.visible, "the field stays open");
        verify(!env.controller.hasStagedGenre(track.filePath), "nothing staged");
        const error = findChild(env.panel, "trackEditError");
        tryVerify(() => error.visible, 5000);
        verify(error.text.indexOf("at most 255") >= 0, error.text);
        field.cursorPosition = field.text.length;
        keyClick(Qt.Key_Backspace);
        keyClick(Qt.Key_Return);
        tryCompare(field, "visible", false);
        compare(env.controller.stagedGenre(track.filePath), "g".repeat(255));
    }

    // A genre Seabass cannot read: export.pdb's genres row damaged after
    // the scan. Shown as such, never as no genre, and not offered for
    // editing; the note says why and what to do. The rating stays
    // editable.
    function test_23_aGenreThatCannotBeReadIsShownSoAndNotEdited() {
        const env = setUp();
        const track = tracks(env).find(t => t.filePath);
        verify(stickFixture.setRekordboxGenre(env.stick, Number(track.sourceId), "Zzbroken", true),
               "the genres row is damaged");
        show(env, track);
        const editor = findChild(env.panel, "trackGenreEditor");
        compare(env.panel.commentLimit.genreReadable, false);
        compare(findChild(editor, "genreText").text, "Cannot be read");
        verify(!findChild(editor, "genreEditButton").visible, "no edit button");
        mouseClick(findChild(editor, "genreText"));
        verify(!findChild(editor, "genreField").visible, "a click does not edit it");
        const note = findChild(env.panel, "genreUnreadableNote");
        verify(note.visible);
        compare(note.text, "This genre can't be changed: Seabass can't read it in export.pdb. "
                + "Set it in rekordbox and export the stick again.");
        verify(env.panel.trackEditable, "the rating is still editable");
        shot(env.panel, "370-genre-4-cannot-be-read");
    }

    // A genre still open in its field when a save starts is staged and
    // written first; one open when another track is shown is staged for
    // the track it was typed for.
    function test_24_anOpenGenreEditIsStagedBeforeASaveOrASwitch() {
        const env = setUp();
        const all = tracks(env).filter(t => t.filePath);
        show(env, all[0]);
        let field = beginGenreEditing(env);
        clearField(field);
        paste(field, "Zz Open");
        const summary = saveAll(env);
        compare(summary.error, "", JSON.stringify(summary));
        compare(summary.written, 1, "the open genre was staged and written");
        compare(env.panel.trackGenre, "Zz Open");
        verify(!findChild(env.panel, "trackGenreEditor").editing);
        tryVerify(() => env.panel.commentLimit.known === true, 30000, "the stick is read again");
        field = beginGenreEditing(env);
        clearField(field);
        paste(field, "Zz Switched");
        show(env, all[1]);
        compare(env.controller.stagedGenre(all[0].filePath), "Zz Switched", "staged for the track typed for");
        verify(!env.controller.hasStagedGenre(all[1].filePath));
    }
}
