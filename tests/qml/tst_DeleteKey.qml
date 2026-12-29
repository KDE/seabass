// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The Delete key on Browse's selected tracks (#564): it asks, an answer can
// be remembered, and where there is no playlist to take a track out of it
// offers the delete from the stick alone, never one action in place of the
// other. The page with the fixture's tracks and a playlist controller that
// writes down what it is asked.
TestCase {
    id: testCase
    name: "DeleteKey"
    width: 1000
    height: 700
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

    PlaybackController { id: realPlayback }
    AppSettingsController { id: realAppSettings }
    Component {
        id: pageComponent
        ScanPage {}
    }
    Component {
        id: fakeEditsComponent
        QtObject {
            id: fake
            property int pendingRevision: 0
            property string errorMessage: ""
            property var newPlaylists: []
            property var pendingAdditions: ({})
            property var pendingRemovals: ({})
            property var pendingMoves: ({})
            property var calls: []
            property var chosen: []
            // The files staged to leave the playlist.
            property var leaving: []
            // Those of them that leave it in another library only.
            property var elsewhere: []
            // The stick could not be read: deleteTrack() stages nothing.
            property bool refuses: false
            signal pendingChanged()
            signal deleteTrackPlanned(var plan)
            // Put into what planDeleteTracks() says.
            property var nextPlan: ({})
            signal deleteTracksPlanned(var plan)
            // The stick is being read for a question.
            property bool preparing: false
            function preparesDeleteQuestion() { return preparing; }
            function planDeleteTracks(rekordboxPath, enginePath, tracks, asked) {
                calls.push("plan " + tracks.length);
                deleteTracksPlanned(Object.assign({asked: asked, tracks: tracks.map(track => Object.assign({named: ["P"]}, track)),
                                                   leftOut: [], libraries: ["DeviceLibrary", "Engine DJ"], playlists: ["P"],
                                                   megabytes: 30, sizesUnknown: 0, twins: 0, doubles: 0}, nextPlan));
                return true;
            }
            function deleteTracks(rekordboxPath, enginePath, tracks) {
                calls.push("delete " + tracks.length + (tracks.every(track => track.named[0] === "P") ? "" : " without the playlists"));
                chosen = chosen.concat(tracks.map(track => track.filePath));
                ++fake.pendingRevision;
                fake.pendingChanged();
                return true;
            }
            function removeTracksFromPlaylist(rekordboxPath, enginePath, playlist, tracks, titles) {
                calls.push("remove " + tracks.length + " from " + playlist);
                if (refuses) {
                    return true;  // as the real one: refused after the look
                }
                leaving = leaving.concat(tracks.map(track => track.filePath));
                ++fake.pendingRevision;
                fake.pendingChanged();
                return true;
            }
            function keepTracksOutOfPlaylist(playlist, tracks) { calls.push("keep out " + tracks.length); }
            function planDeleteTrack(rekordboxPath, enginePath, filePath, title) {
                calls.push("plan");
                deleteTrackPlanned({filePath: filePath, title: title, libraries: ["rekordbox"], playlists: [],
                                    named: [], megabytes: 3});
                return true;
            }
            function deleteTrack(rekordboxPath, enginePath, filePath, title, named) {
                calls.push("delete");
                if (refuses) {
                    fake.errorMessage = "The stick could not be read. Plug it in again, then try once more.";
                    return false;
                }
                chosen = chosen.concat([filePath]);
                ++fake.pendingRevision;
                fake.pendingChanged();
                return true;
            }
            function isTrackChosenForDelete(filePath) { return chosen.indexOf(filePath) >= 0; }
            function isTrackDeleteStaged(filePath) { return chosen.indexOf(filePath) >= 0; }
            function isRemovalStaged(playlist, filePath) { return leaving.indexOf(filePath) >= 0; }
            function leavesPlaylist(playlist, filePath) {
                return leaving.indexOf(filePath) >= 0 && elsewhere.indexOf(filePath) < 0;
            }
            function isAdditionStaged(playlist, filePath) { return false; }
            function isPlaylistStaged(playlist) { return false; }
            function isNewPlaylistStaged(name) { return false; }
        }
    }

    property string lastPlaylistBefore: ""
    function init() {
        toastHost.clear();
        testCase.lastPlaylistBefore = realAppSettings.lastPlaylistName;
        realAppSettings.lastPlaylistName = "";
        verify("deleteKeyAction" in realAppSettings, "the answer can be remembered");
        realAppSettings.deleteKeyAction = "ask";
    }
    function cleanup() {
        realPlayback.stop();
        realAppSettings.lastPlaylistName = testCase.lastPlaylistBefore;
        if ("deleteKeyAction" in realAppSettings) {
            realAppSettings.deleteKeyAction = "ask";
        }
        browseFixture.restore();
        mouseMove(testCase, testCase.width - 1, testCase.height - 1);
    }

    function makePage(inPlaylist) {
        browseFixture.holdCues(8, true, true);
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1000, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: "/nonexistent/TESTSTICK/PIONEER", enginePath: "/nonexistent/TESTSTICK/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings});
        page.playlistSidebarOpen = false;
        const edits = createTemporaryObject(fakeEditsComponent, testCase);
        page.playlistEditController = edits;
        const controller = findChild(page, "scanController");
        const t = {page: page, controller: controller, tracks: controller.tracks, edits: edits,
                   list: findChild(page, "trackListView"), keyDialog: findChild(page, "deleteKeyDialog"),
                   deleteDialog: findChild(page, "deleteTrackDialog"),
                   severalDialog: findChild(page, "deleteTracksDialog"), message: findChild(page, "playlistEditMessage"),
                   toast: toastHost};
        verify(t.keyDialog !== null, "the key has a question");
        tryCompare(t.list, "count", 8, 30000);
        browseFixture.releaseCues();
        tryCompare(controller, "cuesPending", false, 30000);
        if (inPlaylist) {
            page.selectPlaylist(controller.playlistNames.indexOf("Held Playlist") + 1, "Held Playlist", false);
            tryCompare(t.list, "count", 8);
        }
        return t;
    }
    // Closed, and faded out too: until then it still takes the next click.
    function closeMessage(t) {
        t.message.close();
        tryCompare(t.message, "visible", false);
    }
    // What a deletion said stays on the window's card for seconds: a click
    // on it would only send it away, and its time line, drawn anew in every
    // frame, keeps the window from being laid out for good.
    function clickRow(t, index, modifiers) {
        t.toast.dismiss();
        tryCompare(t.toast.cardItem, "visible", false);
        verify(waitForPolish(t.page.Window.window), "laid out");
        tryVerify(() => t.list.itemAtIndex(index) !== null && t.list.itemAtIndex(index).height > 0, 5000);
        const row = t.list.itemAtIndex(index);
        mouseClick(row, 200, row.height / 2, Qt.LeftButton, modifiers ?? Qt.NoModifier);
        compare(t.list.activeFocus, true);
    }
    function answer(dialog, buttonName) {
        tryCompare(dialog, "opened", true);
        const button = findChild(dialog, buttonName);
        verify(button !== null && button.enabled, buttonName);
        button.clicked();
        tryCompare(dialog, "visible", false);
    }
    // The same selection once more: a second click so soon would be a double
    // click.
    function pressAgain(t) {
        t.page.focusTrackList();
        keyClick(Qt.Key_Delete);
    }
    function calls(t) {
        return t.edits.calls.join("; ");
    }

    function test_inAPlaylistItAsks() {
        const t = makePage(true);
        clickRow(t, 0);
        clickRow(t, 2, Qt.ShiftModifier);
        keyClick(Qt.Key_Delete);
        tryCompare(t.keyDialog, "opened", true);
        compare(calls(t), "", "asked first");
        compare(t.keyDialog.headline, "Take these 3 tracks out of \"Held Playlist\", or delete them from the stick?");
        answer(t.keyDialog, "deleteKeyFromStickButton");
        tryCompare(t.severalDialog, "opened", true);
        compare(calls(t), "plan 3", "asked once more, with the numbers");
        answer(t.severalDialog, "deleteTracksCancelButton");
        compare(calls(t), "plan 3", "nothing is staged");
        t.edits.calls = [];
        compare(calls(t), "");
        compare(t.tracks.selectedCount, 3);
        pressAgain(t);
        answer(t.keyDialog, "deleteKeyRemoveButton");
        compare(calls(t), "remove 3 from Held Playlist");
        compare(realAppSettings.deleteKeyAction, "ask", "not remembered unless ticked");
    }

    function test_theAnswerIsRemembered() {
        const t = makePage(true);
        clickRow(t, 1);
        keyClick(Qt.Key_Delete);
        tryCompare(t.keyDialog, "opened", true);
        compare(t.keyDialog.dontAskVisible, true);
        t.keyDialog.dontAskChecked = true;
        answer(t.keyDialog, "deleteKeyCancelButton");
        compare(realAppSettings.deleteKeyAction, "ask", "Cancel is no answer to remember");
        pressAgain(t);
        tryCompare(t.keyDialog, "opened", true);
        compare(t.keyDialog.dontAskChecked, false, "ticked afresh each time");
        t.keyDialog.dontAskChecked = true;
        answer(t.keyDialog, "deleteKeyRemoveButton");
        compare(realAppSettings.deleteKeyAction, "remove");
        // It leaves already: nothing more to do, and it says so.
        pressAgain(t);
        compare(calls(t), "remove 1 from Held Playlist");
        compare(t.keyDialog.visible, false);
        tryCompare(t.message, "visible", true);
        verify(t.message.headline.indexOf("is taken out of \"Held Playlist\" when you Save") > 0, t.message.headline);
        closeMessage(t);
        clickRow(t, 3);
        keyClick(Qt.Key_Delete);
        compare(calls(t), "remove 1 from Held Playlist; remove 1 from Held Playlist", "another one, unasked");
        compare(t.toast.text, "", "nothing was left out");
    }

    // What leaves already is left to its removal, and that is said: in the
    // question, or where there is none, on the window's card.
    function test_someLeaveAlready() {
        const t = makePage(true);
        t.edits.leaving = [t.list.itemAtIndex(0).filePath, t.list.itemAtIndex(2).filePath];
        ++t.edits.pendingRevision;
        clickRow(t, 0);
        clickRow(t, 4, Qt.ShiftModifier);
        keyClick(Qt.Key_Delete);
        tryCompare(t.keyDialog, "opened", true);
        const said = "2 of the 5 selected tracks stay as they are: 2 leaving the playlist already.";
        compare(t.keyDialog.headline, "Take 3 of the 5 selected tracks out of \"Held Playlist\", or delete all 5 "
                + "from the stick?");
        verify(t.keyDialog.detailText.indexOf(said) === 0, t.keyDialog.detailText);
        // It acts on the playlist it asked about.
        t.page.shownPlaylist = "Another";
        answer(t.keyDialog, "deleteKeyRemoveButton");
        compare(calls(t), "remove 3 from Held Playlist");
        t.page.shownPlaylist = "Held Playlist";

        realAppSettings.deleteKeyAction = "remove";
        t.edits.calls = [];
        t.edits.leaving = t.edits.leaving.slice(0, 2);
        ++t.edits.pendingRevision;
        clickRow(t, 0);
        clickRow(t, 4, Qt.ShiftModifier);
        keyClick(Qt.Key_Delete);
        compare(calls(t), "remove 3 from Held Playlist");
        compare(t.toast.text, said);
    }

    // How many would be deleted is said too: not those that are already.
    function test_someAreDeletedAlready() {
        const t = makePage(true);
        const files = [0, 1, 2].map(i => t.list.itemAtIndex(i).filePath);
        t.edits.chosen = files.slice(0, 1);
        ++t.edits.pendingRevision;
        clickRow(t, 0);
        clickRow(t, 2, Qt.ShiftModifier);
        keyClick(Qt.Key_Delete);
        tryCompare(t.keyDialog, "opened", true);
        compare(t.keyDialog.headline, "Take these 3 tracks out of \"Held Playlist\", or delete 2 of them from the stick?");
        compare(findChild(t.keyDialog, "deleteKeyFromStickButton").enabled, true);
        answer(t.keyDialog, "deleteKeyCancelButton");

        t.edits.chosen = files;
        t.edits.leaving = files.slice(0, 1);
        ++t.edits.pendingRevision;
        pressAgain(t);
        tryCompare(t.keyDialog, "opened", true);
        compare(t.keyDialog.headline, "Take 2 of the 3 selected tracks out of \"Held Playlist\"?");
        compare(findChild(t.keyDialog, "deleteKeyFromStickButton").enabled, false, "none is left to delete");
        answer(t.keyDialog, "deleteKeyCancelButton");
        compare(calls(t), "");
    }

    // Refused after the look at the stick: what is left out is not said, now
    // or when something else is staged.
    function test_aRefusedRemovalSaysNothingOfTheRest() {
        const t = makePage(true);
        realAppSettings.deleteKeyAction = "remove";
        const file = t.list.itemAtIndex(1).filePath;
        t.edits.leaving = [t.list.itemAtIndex(0).filePath];
        ++t.edits.pendingRevision;
        t.edits.refuses = true;
        clickRow(t, 0);
        clickRow(t, 2, Qt.ShiftModifier);
        keyClick(Qt.Key_Delete);
        compare(calls(t), "remove 2 from Held Playlist");
        compare(t.toast.text, "", "not staged yet");
        t.edits.errorMessage = "The stick could not be read. Plug it in again, then try once more.";
        tryCompare(t.message, "visible", true);
        closeMessage(t);
        t.edits.leaving = t.edits.leaving.concat([file, t.list.itemAtIndex(2).filePath]);
        t.edits.pendingChanged();
        compare(t.toast.text, "");
    }

    // A move into a playlist the library shown does not have takes the track
    // out in the others only.
    function test_leavingInAnotherLibraryOnly() {
        const t = makePage(true);
        const files = [0, 1].map(i => t.list.itemAtIndex(i).filePath);
        t.edits.elsewhere = [files[0]];
        t.edits.leaving = files;
        ++t.edits.pendingRevision;
        clickRow(t, 0);
        keyClick(Qt.Key_Delete);
        tryCompare(t.message, "visible", true);
        verify(t.message.headline.indexOf("only in other libraries of the stick, not in the one shown here") > 0,
               t.message.headline);
        closeMessage(t);
        clickRow(t, 1, Qt.ShiftModifier);
        keyClick(Qt.Key_Delete);
        tryCompare(t.message, "visible", true);
        verify(t.message.headline.indexOf("but 1 of them only in other libraries of the stick") > 0, t.message.headline);
        closeMessage(t);
        clickRow(t, 3, Qt.ShiftModifier);
        keyClick(Qt.Key_Delete);
        tryCompare(t.keyDialog, "opened", true);
        verify(t.keyDialog.detailText.indexOf("2 of the 4 selected tracks stay as they are: 1 leaving the playlist in "
                                              + "other libraries already, 1 leaving the playlist already.") === 0,
               t.keyDialog.detailText);
        answer(t.keyDialog, "deleteKeyCancelButton");
        compare(calls(t), "");
    }

    // Some leave already, and nothing can be done about the rest.
    function test_someLeavingAndTheRestNotRemovable() {
        const t = makePage(true);
        const leaving = {sourceId: "a", filePath: "/x/a.mp3", playlistNames: ["Held Playlist"], pendingAddition: false};
        const waiting = {sourceId: "b", filePath: "/x/b.mp3", playlistNames: ["Held Playlist"], pendingAddition: false,
                         pendingImport: true, importChangeId: "c"};
        t.edits.leaving = [leaving.filePath];
        ++t.edits.pendingRevision;
        compare(t.page.nothingRemovableText([leaving, waiting]),
                "2 of the 2 selected tracks stay as they are: 1 leaving the playlist already, 1 waiting to be imported. "
                + "Open their menu to see what can be done with them.");
    }

    // The question would open under the card.
    function test_notDuringADrag() {
        const t = makePage(true);
        clickRow(t, 3);
        const keys = findChild(t.page, "trackSelectionKeys");
        const card = findChild(t.page, "trackDragItem");
        const row = t.list.itemAtIndex(1);
        mousePress(row, 200, row.height / 2, Qt.LeftButton);
        for (let i = 1; i <= 5; ++i) {
            mouseMove(row, 200 - 8 * i, row.height / 2, 0, Qt.LeftButton);
        }
        compare(card.dragging, true);
        const event = {key: Qt.Key_Delete, modifiers: Qt.NoModifier, isAutoRepeat: false, accepted: false};
        keys.press(event);
        compare(t.keyDialog.visible, false);
        keyClick(Qt.Key_Escape);
        compare(card.dragging, false);
        mouseRelease(row, 160, row.height / 2, Qt.LeftButton);
        compare(calls(t), "");
        compare(t.tracks.selectedCount, 1);
    }

    // Remembered, the delete still comes with its own question, stages only,
    // and says so.
    function test_deleteFromStickRemembered() {
        const t = makePage(true);
        realAppSettings.deleteKeyAction = "delete";
        clickRow(t, 1);
        const title = t.list.itemAtIndex(1).title;
        keyClick(Qt.Key_Delete);
        compare(t.keyDialog.visible, false);
        tryCompare(t.deleteDialog, "opened", true);
        compare(calls(t), "plan");
        answer(t.deleteDialog, "deleteTrackCancelButton");
        compare(calls(t), "plan");
        compare(t.toast.text, "");
        pressAgain(t);
        answer(t.deleteDialog, "deleteTrackButton");
        compare(calls(t), "plan; plan; delete");
        compare(t.toast.text, "\"" + title + "\" is deleted from the stick when you Save. Until then \"Keep on Stick\" "
                + "in its menu, or Discard, takes that back.");
        // Again: nothing more to do, and it says so.
        pressAgain(t);
        compare(calls(t), "plan; plan; delete");
        tryCompare(t.message, "visible", true);
        closeMessage(t);
        // Several: their own question, and said once they are staged.
        t.toast.text = "";
        clickRow(t, 3);
        clickRow(t, 4, Qt.ShiftModifier);
        keyClick(Qt.Key_Delete);
        compare(t.keyDialog.visible, false);
        answer(t.severalDialog, "deleteTracksButton");
        compare(calls(t), "plan; plan; delete; plan 2; delete 2");
        compare(t.toast.text, "2 tracks are deleted from the stick when you Save. Until then \"Keep\" in their menu, or "
                + "Discard, takes that back.");
        pressAgain(t);
        tryCompare(t.message, "visible", true);
        compare(calls(t), "plan; plan; delete; plan 2; delete 2", "they go already, and it says so");
        closeMessage(t);
    }

    function test_aRefusedDeleteSaysNoneIsStaged() {
        const t = makePage(true);
        realAppSettings.deleteKeyAction = "delete";
        t.edits.refuses = true;
        clickRow(t, 1);
        keyClick(Qt.Key_Delete);
        answer(t.deleteDialog, "deleteTrackButton");
        tryCompare(t.message, "visible", true);
        compare(t.toast.text, "");
        closeMessage(t);
        // Staged later by something else: not this one's to say.
        t.edits.chosen = [t.list.itemAtIndex(1).filePath];
        t.edits.pendingChanged();
        compare(t.toast.text, "");
    }

    // No playlist shown: only the delete, whatever is remembered.
    function test_inAllTracksOnlyTheDelete_data() {
        return [{tag: "ask", action: "ask"}, {tag: "remove", action: "remove"}, {tag: "delete", action: "delete"}];
    }
    function test_inAllTracksOnlyTheDelete(data) {
        const t = makePage(false);
        realAppSettings.deleteKeyAction = data.action;
        clickRow(t, 1);
        keyClick(Qt.Key_Delete);
        compare(t.keyDialog.visible, false, "nothing to choose between");
        tryCompare(t.deleteDialog, "opened", true);
        compare(calls(t), "plan");
        answer(t.deleteDialog, "deleteTrackCancelButton");
        compare(calls(t), "plan");
        clickRow(t, 3, Qt.ShiftModifier);
        keyClick(Qt.Key_Delete);
        tryCompare(t.severalDialog, "opened", true);
        compare(calls(t), "plan; plan 3");
        answer(t.severalDialog, "deleteTracksCancelButton");
        compare(calls(t), "plan; plan 3");
    }

    // A question open, or the stick read for one: the key asks no second,
    // which would take its place.
    function test_oneQuestionAtATime() {
        const t = makePage(false);
        clickRow(t, 0);
        clickRow(t, 2, Qt.ShiftModifier);
        t.edits.preparing = true;
        keyClick(Qt.Key_Delete);
        compare(calls(t), "", "while the first is prepared");
        t.edits.preparing = false;
        keyClick(Qt.Key_Delete);
        tryCompare(t.severalDialog, "opened", true);
        compare(calls(t), "plan 3");
        t.page.deleteSelected();
        compare(calls(t), "plan 3", "while it is open");
        answer(t.severalDialog, "deleteTracksCancelButton");
        tryCompare(t.severalDialog, "visible", false);
        clickRow(t, 1);
        keyClick(Qt.Key_Delete);
        compare(calls(t), "plan 3; plan", "answered: the next one");
        tryCompare(t.deleteDialog, "opened", true);
        answer(t.deleteDialog, "deleteTrackCancelButton");
    }

    // What the question about several says.
    function test_theQuestionAboutSeveral_data() {
        const end = "If rekordbox still has the tracks, its next export can bring them back. Nothing changes until you Save. "
            + "Then they are deleted in one go: Cancel keeps all of them or none, and Undo Last Save brings all of them back.";
        return [
            {tag: "all", plan: {}, headline: "Delete 3 tracks from this stick?",
             detail: "They are taken out of DeviceLibrary and Engine DJ and out of the playlist \"P\". "
                     + "Their files (30 MB) stay until you run Free Up Space. " + end},
            {tag: "seven playlists, a size unknown",
             plan: {playlists: ["A", "B", "C", "D", "E", "F", "G"], sizesUnknown: 1}, headline: "Delete 3 tracks from this stick?",
             detail: "They are taken out of DeviceLibrary and Engine DJ and out of 7 playlists: A, B, C, D, E and 2 more. "
                     + "Their files (at least 30 MB) stay until you run Free Up Space. " + end},
            {tag: "no playlist, no size, names alike, a file twice",
             plan: {playlists: [], megabytes: 0, sizesUnknown: 3, twins: 1, doubles: 1}, headline: "Delete 3 tracks from this stick?",
             detail: "They are taken out of DeviceLibrary and Engine DJ. Their files stay until you run Free Up Space. "
                     + "Free Up Space keeps one of the files for now: another track has almost the same file name. "
                     + "One more selected row is a file that is counted already. " + end},
            {tag: "Engine's playlists unread", plan: {engineUnread: "Not read, 100%1."}, headline: "Delete 3 tracks from this stick?",
             detail: "They are taken out of DeviceLibrary and Engine DJ and out of the playlist \"P\". Not read, 100%1. "
                     + "Their files (30 MB) stay until you run Free Up Space. " + end},
            {tag: "both of almost one name", plan: {twinsGoing: 2}, headline: "Delete 3 tracks from this stick?",
             detail: "They are taken out of DeviceLibrary and Engine DJ and out of the playlist \"P\". "
                     + "Their files (30 MB) stay until you run Free Up Space. "
                     + "Two of the files have almost the same name: both files go with Free Up Space. " + end},
            {tag: "one whose like was chosen before", plan: {twinsGoing: 1}, headline: "Delete 3 tracks from this stick?",
             detail: "They are taken out of DeviceLibrary and Engine DJ and out of the playlist \"P\". "
                     + "Their files (30 MB) stay until you run Free Up Space. One file has almost the same name as that of a "
                     + "track you chose to delete before: both files go with Free Up Space. " + end},
            {tag: "one left out", plan: {leftOut: [{title: "Odd %1", why: "a streaming track"}]},
             headline: "Delete 3 of the 4 selected tracks from this stick?",
             detail: "They are taken out of DeviceLibrary and Engine DJ and out of the playlist \"P\". "
                     + "Their files (30 MB) stay until you run Free Up Space. " + end
                     + "\n\nNot deleted:\n\"Odd %1\": a streaming track"},
        ];
    }
    function test_theQuestionAboutSeveral(data) {
        const t = makePage(false);
        t.edits.nextPlan = data.plan;
        clickRow(t, 0);
        clickRow(t, 2, Qt.ShiftModifier);
        keyClick(Qt.Key_Delete);
        tryCompare(t.severalDialog, "opened", true);
        compare(findChild(t.severalDialog, "deleteTracksHeadline").text, data.headline);
        compare(findChild(t.severalDialog, "deleteTracksDetail").text, data.detail);
        compare(findChild(t.severalDialog, "deleteTracksCancelButton").highlighted, true, "Return cancels");
        compare(findChild(t.severalDialog, "deleteTracksButton").highlighted, false);
        answer(t.severalDialog, "deleteTracksCancelButton");
    }

    // With much to say it stays in the window, its buttons in sight.
    function test_theQuestionFitsTheWindow_data() {
        return [{tag: "ten left out", count: 10}, {tag: "forty left out", count: 40}];
    }
    function test_theQuestionFitsTheWindow(data) {
        const t = makePage(false);
        t.page.width = 1080;
        t.page.height = 700;
        const leftOut = [];
        for (let i = 0; i < data.count; ++i) {
            leftOut.push({title: "A Track With Quite a Long Name, as They Are (Extended Club Mix) " + i,
                          why: "the stick may have another file of almost the same name"});
        }
        t.edits.nextPlan = {leftOut: leftOut, playlists: ["Aaaaaaaaaaaaaaaa", "Bbbbbbbbbbbbbbbbb", "Ccccccccccccccc", "D", "E", "F"],
                            twins: 2, doubles: 2};
        clickRow(t, 0);
        clickRow(t, 2, Qt.ShiftModifier);
        keyClick(Qt.Key_Delete);
        tryCompare(t.severalDialog, "opened", true);
        verify(waitForPolish(t.page.Window.window), "laid out");
        const text = findChild(t.severalDialog, "deleteTracksDetail").text;
        verify(text.indexOf("(Extended Club Mix) 9\"") > 0, "ten are named");
        compare(text.indexOf("(Extended Club Mix) 10\"") > 0, false);
        compare(text.endsWith("and 30 more"), data.count === 40);
        const height = Math.min(700, t.page.Window.window.height);
        verify(t.severalDialog.height <= height, "the dialog is " + t.severalDialog.height + " high");
        for (const name of ["deleteTracksButton", "deleteTracksCancelButton"]) {
            const button = findChild(t.severalDialog, name);
            const bottom = button.mapToItem(null, 0, button.height).y;
            verify(button.height > 0 && bottom <= height, name + " ends at " + bottom);
        }
        answer(t.severalDialog, "deleteTracksCancelButton");
    }

    // Those the page knows cannot go are named in the question, and not
    // asked about on the stick.
    function test_whatHasNoFileIsLeftOut() {
        const t = makePage(false);
        const track = (title, more) => Object.assign({sourceId: title, filePath: "/x/" + title + ".mp3", title: title,
                                                      streamingSource: ""}, more);
        t.page.askToDelete([track("Good"), track("Streamed", {filePath: "", streamingSource: "Tidal"}),
                            track("New", {pendingImport: true}), track("Take", {recording: true}),
                            track("Later", {awaitingRead: true})], false);
        tryCompare(t.severalDialog, "opened", true);
        compare(calls(t), "plan 1");
        compare(t.severalDialog.headline, "Delete 1 of the 5 selected tracks from this stick?");
        verify(t.severalDialog.detailText.endsWith("Not deleted:\n\"Streamed\": no file on the stick\n\"New\": not imported yet\n"
                                                   + "\"Take\": a recording, not a track of the library\n"
                                                   + "\"Later\": not read from the stick yet"), t.severalDialog.detailText);
        answer(t.severalDialog, "deleteTracksButton");
        compare(calls(t), "plan 1; delete 1");
        compare(t.toast.text, "", "not the key's: the rows show it");
    }

    // A search over a playlist: what it hides is not removed.
    function test_onlyWhatIsInSightIsRemoved() {
        const t = makePage(true);
        realAppSettings.deleteKeyAction = "remove";
        clickRow(t, 0);
        clickRow(t, 7, Qt.ShiftModifier);
        compare(t.tracks.selectedCount, 8);
        const title = t.list.itemAtIndex(2).title;
        findChild(t.page, "searchField").text = title;
        tryVerify(() => t.list.count < 8);
        const shown = t.list.count;
        verify(shown > 0);
        compare(t.tracks.selectedCount, shown);
        pressAgain(t);
        compare(calls(t), "remove " + shown + " from Held Playlist");
    }

    // Held down it counts once, and with a modifier it is another key.
    function test_heldDownItCountsOnce() {
        const t = makePage(true);
        realAppSettings.deleteKeyAction = "remove";
        clickRow(t, 1);
        const keys = findChild(t.page, "trackSelectionKeys");
        const press = (repeated, modifiers) => {
            const event = {key: Qt.Key_Delete, modifiers: modifiers, isAutoRepeat: repeated, accepted: false};
            keys.press(event);
            return event.accepted;
        };
        compare(press(false, Qt.NoModifier), true);
        compare(press(true, Qt.NoModifier), true, "taken, so nothing else acts on it");
        compare(press(true, Qt.NoModifier), true);
        compare(calls(t), "remove 1 from Held Playlist");
        compare(press(false, Qt.ShiftModifier), false);
        compare(press(false, Qt.ControlModifier), false);
        compare(calls(t), "remove 1 from Held Playlist");
        t.tracks.clearSelection();
        compare(press(false, Qt.NoModifier), false, "nothing selected");
        compare(calls(t), "remove 1 from Held Playlist");
    }

    // A Mac laptop's "delete" key sends Backspace: there it does what Delete
    // does, with the same guards. Elsewhere it does nothing in the list.
    function test_backspaceOnAMacOnly() {
        const t = makePage(true);
        realAppSettings.deleteKeyAction = "remove";
        const keys = findChild(t.page, "trackSelectionKeys");
        compare(keys.backspaceDeletes, Qt.platform.os === "osx");
        keys.backspaceDeletes = false;
        clickRow(t, 1);
        keyClick(Qt.Key_Backspace);
        compare(calls(t), "", "no function elsewhere");
        keys.backspaceDeletes = true;
        keyClick(Qt.Key_Backspace);
        compare(calls(t), "remove 1 from Held Playlist");
        const held = {key: Qt.Key_Backspace, modifiers: Qt.NoModifier, isAutoRepeat: true, accepted: false};
        keys.press(held);
        compare(held.accepted, true);
        compare(calls(t), "remove 1 from Held Playlist", "held down it counts once");
        const field = createTemporaryObject(fieldComponent, t.list.itemAtIndex(1), {width: 80, readOnly: true});
        field.forceActiveFocus();
        tryCompare(field, "activeFocus", true);
        keyClick(Qt.Key_Backspace);
        t.page.openSearch();
        tryCompare(findChild(t.page, "searchField"), "activeFocus", true);
        keyClick(Qt.Key_Backspace);
        compare(calls(t), "remove 1 from Held Playlist", "not while text is typed");
    }

    Component {
        id: fieldComponent
        TextField { text: "" }
    }
    function test_notWhileTextIsTyped() {
        const t = makePage(true);
        realAppSettings.deleteKeyAction = "remove";
        clickRow(t, 1);
        t.page.openSearch();
        const search = findChild(t.page, "searchField");
        tryCompare(search, "activeFocus", true);
        keyClick(Qt.Key_Delete);
        compare(calls(t), "", "the search field has the key");
        // A field in a row, as an inline name is: the list is behind it.
        const field = createTemporaryObject(fieldComponent, t.list.itemAtIndex(1), {width: 80});
        field.forceActiveFocus();
        tryCompare(field, "activeFocus", true);
        keyClick(Qt.Key_Delete);
        field.readOnly = true;
        keyClick(Qt.Key_Delete);
        compare(calls(t), "");
        compare(t.tracks.selectedCount, 1);
    }
}
