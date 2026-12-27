// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// "Playlists found" (#461), on a stand-in for PlaylistImportModel with its
// roles, properties and setters: the rows, the clash question that holds
// Import with Playlists, the outside tracks and the notes under a row.
// Saves screenshots when SEABASS_SCREENSHOT_DIR is set.
TestCase {
    id: testCase
    name: "PlaylistImportDialog"
    width: 900
    height: 760
    visible: true
    when: windowShown

    Component {
        id: modelComponent
        ListModel {
            id: fake
            property int outsideCount: 0
            property real outsideBytes: 0
            property bool outsideTicked: false
            property string refusal: ""
            property var calls: []
            // Ready, as the section is: every ticked clash answered (with
            // none ticked, too: the dialog holds its button then).
            readonly property bool ready: {
                // Read again on each change through the setters.
                if (fake.revision < 0) {
                    return false;
                }
                for (let i = 0; i < fake.count; ++i) {
                    const row = fake.get(i);
                    if (row.ticked && row.clash && !row.alreadyOnStick && !row.nothingToAdd && row.answer === 0) {
                        return false;
                    }
                }
                return true;
            }
            property int revision: 0
            function setTicked(row, ticked) {
                calls.push(["setTicked", row, ticked]);
                fake.setProperty(row, "ticked", ticked);
                ++revision;
            }
            function setAnswer(row, answer) {
                calls.push(["setAnswer", row, answer]);
                fake.setProperty(row, "answer", answer);
                ++revision;
            }
            function setOutsideTicked(ticked) {
                calls.push(["setOutsideTicked", ticked]);
                outsideTicked = ticked;
            }
            function add(fields) {
                fake.append(Object.assign({name: "", wantedName: "", file: "", ticked: true, tickable: true, refusal: "",
                                           tracks: 0, outside: 0, problems: 0, clash: false, clashIsFolder: false,
                                           clashSpelledTwoWays: false,
                                           answer: 0, secondName: "", alreadyOnStick: false, nothingToAdd: false,
                                           notFound: 0, guessed: 0, guessedFiles: ""}, fields));
            }
        }
    }

    Component {
        id: dialogComponent
        PlaylistImportDialog {}
    }

    function makeDialog(rows, extra) {
        const model = createTemporaryObject(modelComponent, testCase);
        for (const row of rows) {
            model.add(row);
        }
        Object.assign(model, extra ?? {});
        const dialog = createTemporaryObject(dialogComponent, testCase, {importModel: model});
        dialog.open();
        tryCompare(dialog, "opened", true);
        waitForRendering(dialog.contentItem);
        return {dialog: dialog, model: model};
    }

    function rowsOf(dialog) {
        const found = [];
        const walk = item => {
            for (let i = 0; i < item.children.length; ++i) {
                const child = item.children[i];
                if (child.objectName === "playlistImportRow") {
                    found.push(child);
                }
                walk(child);
            }
        };
        walk(dialog.contentItem);
        return found;
    }

    function shoot(dialog, name) {
        if (screenshotDir) {
            waitForRendering(dialog.contentItem);
            grabImage(dialog.parent).save(screenshotDir + "/461-s5c-" + name + ".png");
        }
    }

    // No clash: every playlist ticked, its track count beside its name,
    // and Import with Playlists ready at once.
    function test_noClashIsReadyAtOnce() {
        const made = makeDialog([{name: "Warm up", wantedName: "Warm up", tracks: 24},
                                 {name: "Peak", wantedName: "Peak", tracks: 1}]);
        const dialog = made.dialog;
        compare(dialog.title, "Playlists found");
        verify(dialog.headline.indexOf("2 playlists") >= 0, dialog.headline);
        const rows = rowsOf(dialog);
        compare(rows.length, 2);
        compare(findChild(rows[0], "playlistImportTick").text, "Warm up, 24 tracks");
        compare(findChild(rows[1], "playlistImportTick").text, "Peak, 1 track");
        verify(findChild(rows[0], "playlistImportTick").checked);
        compare(findChild(rows[0], "playlistImportClash").visible, false);
        compare(findChild(rows[0], "playlistImportRowNote").visible, false);
        compare(findChild(dialog, "playlistImportOutside").visible, false);
        compare(findChild(dialog, "playlistImportWaits").visible, false);
        verify(findChild(dialog.footer, "playlistImportWithPlaylists").enabled);
        shoot(dialog, "no-clash");
        // Unticking says so to the model.
        mouseClick(findChild(rows[1], "playlistImportTick"));
        compare(made.model.calls[made.model.calls.length - 1], ["setTicked", 1, false]);
    }

    // A clash asks, with no answer given, and holds Import with Playlists
    // until it is answered; untick it and it holds nothing.
    function test_aClashAsksAndHoldsTheImport() {
        const made = makeDialog([{name: "Warm up", wantedName: "Warm up", tracks: 24},
                                 {name: "Set", wantedName: "Set", tracks: 8, clash: true, secondName: "Set (2)"}]);
        const dialog = made.dialog;
        const rows = rowsOf(dialog);
        const clash = findChild(rows[1], "playlistImportClash");
        verify(clash.visible);
        const addMissing = findChild(rows[1], "playlistImportAddMissing");
        const second = findChild(rows[1], "playlistImportSecondOne");
        verify(addMissing.visible && !addMissing.checked && !second.checked, "no answer given for them");
        compare(second.text, "Make a second one: Set (2)");
        tryCompare(dialog, "asking", 1);
        verify(findChild(dialog, "playlistImportWaits").visible);
        const importButton = findChild(dialog.footer, "playlistImportWithPlaylists");
        compare(importButton.enabled, false);
        shoot(dialog, "clash-asking");
        mouseClick(second);
        compare(made.model.calls[made.model.calls.length - 1], ["setAnswer", 1, 2]);
        tryCompare(dialog, "asking", 0);
        compare(findChild(dialog, "playlistImportWaits").visible, false);
        verify(importButton.enabled);
        mouseClick(addMissing);
        compare(made.model.get(1).answer, 1);
        verify(importButton.enabled);
        // Unticked, the clash is not asked about.
        made.model.setAnswer(1, 0);
        tryCompare(dialog, "asking", 1);
        mouseClick(findChild(rows[1], "playlistImportTick"));
        tryCompare(dialog, "asking", 0);
        compare(clash.visible, false);
        verify(importButton.enabled, "the one ticked playlist is ready");
    }

    // A folder of that name on the stick: only a second playlist.
    function test_aFolderOffersOnlyASecondOne() {
        const made = makeDialog([{name: "Crates", wantedName: "Crates", tracks: 3, clash: true, clashIsFolder: true,
                                  secondName: "Crates (2)"}]);
        const row = rowsOf(made.dialog)[0];
        compare(findChild(row, "playlistImportAddMissing").visible, false);
        verify(findChild(row, "playlistImportSecondOne").visible);
        verify(findChild(row, "playlistImportClashText").text.indexOf("folder called \"Crates\"") >= 0);
    }

    // The stick has that name stored more than one way (#512): which one
    // is meant is not known, so only a second playlist, and the row says
    // why and what to do.
    function test_aNameStoredTwoWaysOffersOnlyASecondOne() {
        const made = makeDialog([{name: "Caf\u00e9", wantedName: "Caf\u00e9", tracks: 3, clash: true,
                                  clashSpelledTwoWays: true, secondName: "Caf\u00e9 (2)"}]);
        const row = rowsOf(made.dialog)[0];
        compare(findChild(row, "playlistImportAddMissing").visible, false);
        verify(findChild(row, "playlistImportSecondOne").visible);
        const text = findChild(row, "playlistImportClashText").text;
        verify(text.indexOf("more than one way") >= 0 && text.indexOf("Browse") >= 0, text);
    }

    // The tracks outside the folder: unticked, in MB, at least 1 MB.
    function test_outsideTracksAreChosenInMegabytes() {
        const made = makeDialog([{name: "Warm up", wantedName: "Warm up", tracks: 24, outside: 12}],
                                {outsideCount: 12, outsideBytes: 380 * 1024 * 1024 - 5});
        const box = findChild(made.dialog, "playlistImportOutside");
        verify(box.visible);
        compare(box.checked, false);
        compare(box.text, "Also copy the 12 tracks of these playlists that are outside the folder (380 MB)");
        shoot(made.dialog, "outside-tracks");
        mouseClick(box);
        compare(made.model.calls[made.model.calls.length - 1], ["setOutsideTicked", true]);
        verify(box.checked);
        made.model.outsideCount = 1;
        made.model.outsideBytes = 2000;
        compare(box.text, "Also copy the 1 track of these playlists that is outside the folder (1 MB)");
    }

    // What of a playlist is left out, a file that could not be read (by
    // its file's name), one with nothing to import (not ticked, not
    // counted as one to import) and one the stick has whole: on a line
    // under its name.
    function test_notesSayWhatIsLeftOut() {
        const made = makeDialog([
            {name: "Warm up", wantedName: "Warm up", tracks: 20, notFound: 2, problems: 1},
            {name: "Gone", wantedName: "Gone", tracks: 0, notFound: 5, ticked: false, tickable: false},
            {name: "", wantedName: "", file: "/home/dj/Crate/Broken.pls", tracks: 0, ticked: false, tickable: false,
             refusal: "This file has no [playlist] section, so it is not a playlist. Pick another file."},
            {name: "Have", wantedName: "Have", tracks: 6, clash: true, alreadyOnStick: true, secondName: "Have (2)",
             ticked: false, tickable: false}]);
        const dialog = made.dialog;
        tryCompare(dialog, "tickable", 1);
        compare(dialog.headline, "The folder holds 4 playlists, 1 of them can be imported. Import it as well?");
        verify(dialog.detailText.indexOf("It becomes a playlist on the stick") === 0, dialog.detailText);
        const rows = rowsOf(dialog);
        compare(findChild(rows[0], "playlistImportRowNote").text,
                "2 tracks not found, 1 entry that is not one file on this computer: left out.");
        compare(findChild(rows[1], "playlistImportTick").enabled, false);
        compare(findChild(rows[1], "playlistImportTick").checked, false);
        verify(findChild(rows[1], "playlistImportRowNote").text.indexOf("nothing to import") >= 0);
        compare(findChild(rows[2], "playlistImportTick").text, "Broken.pls: can't be read");
        compare(findChild(rows[2], "playlistImportTick").enabled, false);
        verify(findChild(rows[2], "playlistImportRowNote").text.indexOf("no [playlist] section") >= 0);
        verify(findChild(rows[3], "playlistImportRowNote").text.indexOf("on the stick already") >= 0);
        compare(findChild(rows[3], "playlistImportClash").visible, false, "nothing to ask about one it has whole");
        tryCompare(dialog, "asking", 0);
        shoot(dialog, "left-out-entries");
    }

    // None of them can be imported: said, and nothing to press but
    // Tracks Only and Cancel.
    function test_noneCanBeImported() {
        const made = makeDialog([{name: "Gone", wantedName: "Gone", tracks: 0, notFound: 3, ticked: false,
                                  tickable: false}]);
        tryCompare(made.dialog, "tickable", 0);
        compare(made.dialog.headline, "The folder holds a playlist, but it cannot be imported.");
        // Nothing becomes a playlist: no word that one does.
        compare(made.dialog.detailText, "");
        compare(findChild(made.dialog.footer, "playlistImportWithPlaylists").enabled, false);
        shoot(made.dialog, "none-can-be-imported");
    }

    // A file found by its folders' names, not where the playlist says:
    // marked, and named on request.
    function test_aGuessedFileIsMarked() {
        const made = makeDialog([{name: "Warm up", wantedName: "Warm up", tracks: 3, guessed: 2,
                                  guessedFiles: "/home/dj/Crate/a.mp3\n/home/dj/Crate/b.mp3"}]);
        const row = rowsOf(made.dialog)[0];
        const note = findChild(row, "playlistImportGuessed");
        verify(note.visible);
        compare(note.text, "2 tracks were found in another place than the playlist says.");
        const files = findChild(row, "playlistImportGuessedFiles");
        compare(files.visible, false);
        mouseClick(findChild(row, "playlistImportGuessedToggle"));
        tryCompare(files, "visible", true);
        compare(files.text, "/home/dj/Crate/a.mp3\n/home/dj/Crate/b.mp3");
        shoot(made.dialog, "guessed");
    }

    // A clash with nothing to add asks nothing; everything unticked
    // leaves nothing to import with playlists.
    function test_nothingToAddAsksNothingAndNoneTickedHoldsTheButton() {
        const made = makeDialog([{name: "Set", wantedName: "Set", tracks: 2, clash: true, secondName: "Set (2)",
                                  nothingToAdd: true},
                                 {name: "Peak", wantedName: "Peak", tracks: 4}]);
        const dialog = made.dialog;
        tryCompare(dialog, "asking", 0);
        compare(findChild(dialog, "playlistImportWaits").visible, false);
        const button = findChild(dialog.footer, "playlistImportWithPlaylists");
        verify(button.enabled);
        const rows = rowsOf(dialog);
        mouseClick(findChild(rows[0], "playlistImportTick"));
        mouseClick(findChild(rows[1], "playlistImportTick"));
        tryCompare(dialog, "ticked", 0);
        compare(button.enabled, false);
    }

    // The buttons: each closes the dialog and says which it was.
    function test_theButtonsSayWhichOne() {
        const made = makeDialog([{name: "Warm up", wantedName: "Warm up", tracks: 2}]);
        let withPlaylists = 0;
        let tracksOnly = 0;
        let rejected = 0;
        made.dialog.importWithPlaylists.connect(() => ++withPlaylists);
        made.dialog.tracksOnly.connect(() => ++tracksOnly);
        made.dialog.rejected.connect(() => ++rejected);
        mouseClick(findChild(made.dialog.footer, "playlistImportTracksOnly"));
        compare(tracksOnly, 1);
        tryCompare(made.dialog, "visible", false);
        made.dialog.open();
        tryCompare(made.dialog, "opened", true);
        // Import with Playlists leaves the closing to the page: refused,
        // the answers stay.
        mouseClick(findChild(made.dialog.footer, "playlistImportWithPlaylists"));
        compare(withPlaylists, 1);
        wait(50);
        verify(made.dialog.visible);
        made.dialog.close();
        tryCompare(made.dialog, "visible", false);
        made.dialog.open();
        tryCompare(made.dialog, "opened", true);
        mouseClick(findChild(made.dialog.footer, "playlistImportCancel"));
        compare(rejected, 1);
        compare(withPlaylists + tracksOnly, 2);
    }

    // No UI text with a dash for a pause.
    function test_noDashesOnScreen() {
        const made = makeDialog([{name: "Set", wantedName: "Set", tracks: 8, clash: true, secondName: "Set (2)",
                                  notFound: 1}], {outsideCount: 2, outsideBytes: 5e6});
        const texts = [made.dialog.title, made.dialog.headline, made.dialog.detailText];
        const walk = item => {
            if (item.text !== undefined && typeof item.text === "string" && item.visible) {
                texts.push(item.text);
            }
            for (let i = 0; i < item.children.length; ++i) {
                walk(item.children[i]);
            }
        };
        walk(made.dialog.contentItem);
        walk(made.dialog.footer);
        for (const text of texts) {
            verify(text.indexOf("\u2014") < 0 && text.indexOf("--") < 0, text);
        }
    }
}
