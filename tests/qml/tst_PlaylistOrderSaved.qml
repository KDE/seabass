// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// A playlist edited at random with the real controllers (#564): tracks taken
// out, added, dragged within it and taken back, in any order. After every
// drag the list shows the rows where they were dropped, and after Save every
// library has the order the list showed, less the tracks taken out. The seed
// is in the case's name, the steps in what a failure says.
TestCase {
    id: testCase
    name: "PlaylistOrderSaved"
    width: 100
    height: 100

    readonly property string list: "probe50"

    Component {
        id: scanControllerComponent
        ScanController {}
    }
    Component {
        id: playlistEditComponent
        PlaylistEditController {}
    }

    function cleanup() {
        EditSessionRegistry.discardAll();
    }

    // The playlist as `format` has it.
    function scanned(stick, format) {
        const scan = createTemporaryObject(scanControllerComponent, testCase);
        scan.scan(format, stick + (format === "engine" ? "/Engine Library" : "/PIONEER"));
        tryVerify(() => !scan.busy && scan.playlistNames.length > 0, 120000, format + " is read");
        scan.filterByPlaylist(testCase.list);
        return scan;
    }
    function rowsOf(scan) {
        const rows = [];
        for (let i = 0; i < scan.tracks.trackCount(); ++i) {
            rows.push(scan.tracks.trackAt(i).filePath);
        }
        return rows;
    }
    function names(files) {
        return files.map(file => file.split(/[\/\\]/).pop()).join(" ");
    }

    function test_theOrderSavedIsTheOrderShown_data() {
        return [{tag: "seed 1, rekordbox shown", seed: 1, shown: "rekordbox"},
                {tag: "seed 2, Engine shown", seed: 2, shown: "engine"},
                {tag: "seed 3, OneLibrary shown", seed: 3, shown: "onelibrary"},
                {tag: "seed 4, each library by itself", seed: 4, shown: ""},
                {tag: "seed 5, each library by itself", seed: 5, shown: ""}];
    }
    function test_theOrderSavedIsTheOrderShown(data) {
        const url = Qt.resolvedUrl("../fixtures/cue-offsets/stick").toString();
        const stick = stickFixture.wholeStickCopy(
            decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1")));
        verify(stick.length > 0, "the fixture must copy");
        const pioneer = stick + "/PIONEER";
        const engine = stick + "/Engine Library";
        const list = testCase.list;
        const format = data.shown.length > 0 ? data.shown : "rekordbox";
        const edits = createTemporaryObject(playlistEditComponent, testCase, {libraryShown: format});
        const session = EditSessionRegistry.sessionFor(EditSessionRegistry.libraryIdForPath(pioneer));
        let scan = scanned(stick, format);
        const pool = rowsOf(scan);
        verify(pool.length > 5, "tracks: " + pool.length);

        let number = data.seed;
        const below = count => {
            number = number * 48271 % 2147483647;
            return number % count;
        };
        const steps = [];
        const said = () => data.tag + ": " + steps.join("; ");
        const staged = (accepted) => {
            verify(accepted, edits.errorMessage + ", " + said());
            tryCompare(edits, "busy", false, 60000);
            compare(edits.errorMessage, "", said());
            scan.setPendingEdits(edits.pendingAdditions, edits.pendingMoves, edits.pendingAddedAgain);
        };
        const takeOut = file => {
            steps.push("out " + names([file]));
            staged(edits.removeFromPlaylist(pioneer, engine, list, file, "Out", [list]));
        };
        const saveAndCompare = () => {
            const wanted = names(rowsOf(scan).filter(file => !edits.leavesPlaylist(list, file)));
            if (session.pendingCount > 0) {
                let summary = null;
                const done = (result) => { summary = result; };
                session.saveFinished.connect(done);
                session.save();
                tryVerify(() => summary !== null, 120000, "the save finishes");
                session.saveFinished.disconnect(done);
                compare(summary.error, "", said());
            }
            steps.push("saved");
            for (const library of ["rekordbox", "onelibrary", "engine"]) {
                compare(names(rowsOf(scanned(stick, library))), wanted, library + ", " + said());
            }
            scan = scanned(stick, format);
        };

        // Two on the stick that the playlist does not have, to be added. The
        // same order in every library from then on; with none shown, a save
        // puts none in the order of another.
        takeOut(pool[1]);
        takeOut(pool[4]);
        saveAndCompare();
        edits.libraryShown = data.shown;

        for (let round = 0; round < 3; ++round) {
            for (let step = 0; step < 8; ++step) {
                const rows = rowsOf(scan);
                const stay = rows.filter(file => !edits.leavesPlaylist(list, file));
                const out = pool.filter(file => stay.indexOf(file) < 0);
                const waiting = pool.filter(file => edits.isRemovalStaged(list, file) || edits.isAdditionStaged(list, file)
                                                    || edits.isMoveStaged(list, file));
                const what = below(6);
                if (what === 0 && stay.length > 2) {
                    takeOut(stay[below(stay.length)]);
                } else if (what === 1 && out.length > 0) {
                    const file = out[below(out.length)];
                    const place = below(2) === 0 ? -1 : below(rows.length + 1);
                    steps.push("add " + names([file]) + " at " + place);
                    staged(edits.addToPlaylist(pioneer, engine, list, file, "In", place, "", [list]));
                } else if (what === 2 && waiting.length > 0) {
                    const file = waiting[below(waiting.length)];
                    steps.push("take back " + names([file]));
                    if (edits.isMoveStaged(list, file)) {
                        edits.keepPositionInPlaylist(list, file);
                    } else if (edits.isAdditionStaged(list, file)) {
                        edits.keepOutOfPlaylist(list, file);
                    } else {
                        edits.keepInPlaylist(list, file);
                    }
                    staged(true);
                } else {
                    let run = rows.filter(() => below(3) === 0);
                    if (run.length === 0) {
                        run = [rows[below(rows.length)]];
                    }
                    const gap = below(rows.length + 1);
                    const rest = rows.filter(file => run.indexOf(file) < 0);
                    const above = rows.slice(0, gap).filter(file => run.indexOf(file) < 0).length;
                    const wanted = rest.slice(0, above).concat(run, rest.slice(above));
                    steps.push("drag " + names(run) + " to " + gap);
                    const moves = scan.movesToGap(run.map(file => scan.tracks.trackAt(rows.indexOf(file)).sourceId), gap);
                    verify(moves.length >= run.length, said());
                    staged(edits.moveTracksInPlaylist(pioneer, engine, list, moves, [list]));
                    compare(names(rowsOf(scan)), names(wanted), said());
                }
            }
            saveAndCompare();
        }
    }
}
