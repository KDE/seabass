// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The Damaged badge on a waveform whose analysis file is broken (#366):
// it shows for "damaged" and "unreadable" only, its tooltip says the file
// is damaged and that a click repairs it, and a click offers Analyse again,
// which asks the repairer (a TrackImportController in the app) for the
// track's file. Then, against a real stick copy with one analysis file
// damaged, the badge comes through DamagedAnalysisMarks once its check off
// the GUI thread has landed.
TestCase {
    id: testCase
    name: "DamagedWaveformBadge"
    width: 800
    height: 600
    visible: true
    when: windowShown

    readonly property string tooltip: "The waveform file of this track is damaged. Click to repair it."

    function fixture(name) {
        const url = Qt.resolvedUrl("../fixtures/" + name).toString();
        return decodeURIComponent(url.replace(/^file:\/\//, "").replace(/^\/([A-Za-z]:)/, "$1"));
    }

    Component {
        id: fakeRepairerComponent
        QtObject {
            property var asked: []
            property bool busy: false
            property string errorMessage: ""
            function analyseTrackAgain(rekordboxPath, enginePath, filePath) {
                asked = asked.concat([[rekordboxPath, enginePath, filePath]]);
                return true;
            }
        }
    }

    Component {
        id: badgeComponent
        Item {
            width: 200
            height: 120
            DamagedWaveformBadge {
                objectName: "badgeUnderTest"
                x: 40
                y: 40
            }
        }
    }

    function makeBadge(props) {
        const host = createTemporaryObject(badgeComponent, testCase);
        verify(host !== null);
        const badge = findChild(host, "badgeUnderTest");
        verify(badge !== null);
        for (const key of Object.keys(props || {})) {
            badge[key] = props[key];
        }
        return badge;
    }

    // A host that asks DamagedAnalysisMarks the way the pages do: the
    // revision read, then the state of the track shown.
    Component {
        id: hostComponent
        Item {
            id: host
            property string format: ""
            property string libraryPath: ""
            property string enginePath: ""
            property string filePath: ""
            property var repairer: null
            property bool experimental: true
            width: 400
            height: 120
            DamagedWaveformBadge {
                objectName: "hostBadge"
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                damageState: {
                    DamagedAnalysisMarks.revision;
                    return host.filePath.length > 0
                        ? DamagedAnalysisMarks.stateFor(host.format, host.libraryPath, host.filePath) : "";
                }
                filePath: host.filePath
                rekordboxPath: host.libraryPath
                enginePath: host.enginePath
                repairer: host.repairer
                experimental: host.experimental
            }
        }
    }

    // A host with a focusable control before the badge, to come into the
    // badge's Tab stop with a real Tab key.
    Component {
        id: keyHostComponent
        Item {
            id: keyHost
            property var repairer: null
            width: 320
            height: 120
            Button {
                objectName: "beforeButton"
                text: "Before"
                x: 8
                y: 40
            }
            DamagedWaveformBadge {
                objectName: "keyBadge"
                x: 240
                y: 40
                damageState: "damaged"
                filePath: "/stick/Contents/a.mp3"
                rekordboxPath: "/stick/PIONEER"
                enginePath: "/stick/Engine Library"
                repairer: keyHost.repairer
                experimental: true
            }
        }
    }

    Component {
        id: scanComponent
        ScanController {}
    }

    function cleanup() {
        mouseMove(testCase, testCase.width - 1, testCase.height - 1);
    }

    // It shows for a broken file only, and its tooltip and its screen-reader
    // name are the sentence.
    function test_itShowsForABrokenFileOnly() {
        const badge = makeBadge({damageState: ""});
        compare(badge.visible, false, "nothing checked yet: no badge");
        badge.damageState = "missing";
        compare(badge.visible, false, "the file missing is not damaged: no badge");
        badge.damageState = "damaged";
        compare(badge.visible, true, "damaged: the badge");
        compare(badge.ToolTip.text, testCase.tooltip, "the tooltip says the file is damaged and a click repairs it");
        compare(badge.Accessible.name, testCase.tooltip, "and so does its name");
        badge.damageState = "unreadable";
        compare(badge.visible, true, "unreadable: the badge too");
        badge.damageState = "";
        compare(badge.visible, false, "sound again: gone");
    }

    // A click offers Analyse again; the confirm asks the repairer for the
    // track's file with both library paths, the cancel asks nothing.
    function test_aClickOffersTheRepair() {
        const repairer = createTemporaryObject(fakeRepairerComponent, testCase);
        const badge = makeBadge({
            damageState: "damaged",
            filePath: "/stick/Contents/a.mp3",
            rekordboxPath: "/stick/PIONEER",
            enginePath: "/stick/Engine Library",
            repairer: repairer,
            experimental: true,
        });
        const offer = findChild(badge, "damagedWaveformRepairOffer");
        verify(offer !== null, "the badge has its offer");
        compare(offer.opened, false);
        mouseClick(badge, badge.width / 2, badge.height / 2);
        // tryVerify, not verify: under a style whose dialogs animate, `opened`
        // is true only once the transition has run (org.kde.desktop, Breeze).
        tryVerify(() => offer.opened, 2000, "a click opens the offer");
        const confirm = findChild(offer, "damagedWaveformRepairConfirmButton");
        const cancel = findChild(offer, "damagedWaveformRepairCancelButton");
        verify(confirm !== null && cancel !== null);
        verify(confirm.enabled, "experimental on, a repairer there: the confirm is enabled");
        cancel.clicked();
        compare(repairer.asked.length, 0, "cancel asks nothing");
        tryVerify(() => !offer.visible && !offer.opened, 2000, "cancel closes it");
        mouseClick(badge, badge.width / 2, badge.height / 2);
        tryVerify(() => offer.opened, 2000);
        confirm.clicked();
        compare(repairer.asked, [["/stick/PIONEER", "/stick/Engine Library", "/stick/Contents/a.mp3"]],
                "the confirm asks Analyse again for the track's file");
        tryVerify(() => !offer.opened, 2000, "and closes");
    }

    // The badge is on the Tab order while it shows (not when it does not),
    // a real Tab lands on it with the focus ring showing, and Enter, Return
    // and Space each open the offer.
    function test_keyboardReachesItAndEnterOpensTheOffer() {
        const repairer = createTemporaryObject(fakeRepairerComponent, testCase);
        const host = createTemporaryObject(keyHostComponent, testCase, {repairer: repairer});
        const before = findChild(host, "beforeButton");
        const badge = findChild(host, "keyBadge");
        verify(before !== null && badge !== null);
        compare(badge.activeFocusOnTab, true, "damaged: on the Tab order");
        badge.damageState = "";
        compare(badge.activeFocusOnTab, false, "sound: off it");
        badge.damageState = "damaged";
        before.forceActiveFocus();
        keyClick(Qt.Key_Tab);
        verify(badge.activeFocus, "a real Tab lands on the badge");
        const ring = findChild(badge, "focusRing");
        verify(ring !== null, "the badge has its focus ring");
        compare(ring.visible, true, "and it shows while the badge has focus");
        const offer = findChild(badge, "damagedWaveformRepairOffer");
        verify(offer !== null);
        keyClick(Qt.Key_Return);
        tryVerify(() => offer.opened, 2000, "Return opens the offer");
        findChild(offer, "damagedWaveformRepairCancelButton").clicked();
        tryVerify(() => !offer.opened, 2000, "cancel closes it");
        badge.forceActiveFocus();
        keyClick(Qt.Key_Enter);
        tryVerify(() => offer.opened, 2000, "Enter opens it");
        findChild(offer, "damagedWaveformRepairCancelButton").clicked();
        tryVerify(() => !offer.opened, 2000);
        badge.forceActiveFocus();
        keyClick(Qt.Key_Space);
        tryVerify(() => offer.opened, 2000, "Space opens it");
        findChild(offer, "damagedWaveformRepairConfirmButton").clicked();
        compare(repairer.asked, [["/stick/PIONEER", "/stick/Engine Library", "/stick/Contents/a.mp3"]],
                "the confirm from the keyboard asks Analyse again for the track's file");
        tryVerify(() => !offer.opened, 2000, "and closes");
    }

    // Experimental off: the offer says so and its confirm is disabled, so a
    // click on it asks nothing.
    function test_experimentalOffDisablesTheConfirm() {
        const repairer = createTemporaryObject(fakeRepairerComponent, testCase);
        const badge = makeBadge({
            damageState: "damaged",
            filePath: "/stick/Contents/a.mp3",
            rekordboxPath: "/stick/PIONEER",
            enginePath: "/stick/Engine Library",
            repairer: repairer,
            experimental: false,
        });
        mouseClick(badge, badge.width / 2, badge.height / 2);
        const offer = findChild(badge, "damagedWaveformRepairOffer");
        tryVerify(() => offer.opened, 2000);
        waitForRendering(badge);
        const confirm = findChild(offer, "damagedWaveformRepairConfirmButton");
        compare(confirm.enabled, false, "the confirm is disabled");
        verify(offer.detailText.indexOf("experimental") >= 0, "and the offer says why");
        mouseClick(confirm, confirm.width / 2, confirm.height / 2);
        compare(repairer.asked.length, 0, "a click on the disabled confirm asks nothing");
    }

    // Against a real stick with one analysis file damaged: the badge comes
    // once the check off the GUI thread lands, and a click on it asks the
    // repairer for that track. A sound track's host keeps no badge.
    function test_againstARealStickWithADamagedFile() {
        const stick = stickFixture.t73StickCopy(fixture("testshark_t73"), "m-after-R1b.db");
        verify(stick.length > 0, "the fixture must assemble");
        const pioneer = stick + "/PIONEER";
        const ids = stickFixture.rekordboxTrackIds(pioneer, 2);
        verify(ids.length === 2, "two track ids");
        verify(stickFixture.damageAnalysisFile(pioneer, ids[0]), "the first track's analysis file is damaged");

        const scan = createTemporaryObject(scanComponent, testCase);
        scan.scan("rekordbox", pioneer);
        tryVerify(() => !scan.busy && !scan.cuesPending && scan.tracks.trackCount() > 0, 120000, "scanned");
        let damagedRow = null;
        let soundRow = null;
        for (let i = 0; i < scan.tracks.trackCount(); ++i) {
            const row = scan.tracks.trackAt(i);
            if (row.sourceId === ids[0] && damagedRow === null) {
                damagedRow = row;
            } else if (row.sourceId === ids[1] && soundRow === null) {
                soundRow = row;
            }
        }
        verify(damagedRow !== null && damagedRow.filePath.length > 0, "the damaged track's row has its file");
        verify(soundRow !== null && soundRow.filePath.length > 0, "the sound track's row has its file");

        const repairer = createTemporaryObject(fakeRepairerComponent, testCase);
        // The sound track first: its check lands (the revision moves even for
        // an answer of nothing said) and its badge stays hidden.
        const sound = createTemporaryObject(hostComponent, testCase, {
            format: "rekordbox", libraryPath: pioneer, enginePath: stick + "/Engine Library",
            filePath: soundRow.filePath, repairer: repairer, experimental: true,
        });
        const soundBadge = findChild(sound, "hostBadge");
        verify(soundBadge !== null);
        const revisionBefore = DamagedAnalysisMarks.revision;
        tryVerify(() => DamagedAnalysisMarks.revision > revisionBefore, 60000, "the sound track's check lands");
        compare(soundBadge.visible, false, "a sound analysis file: no badge");
        compare(DamagedAnalysisMarks.stateFor("rekordbox", pioneer, soundRow.filePath), "", "nothing said of it");

        const damaged = createTemporaryObject(hostComponent, testCase, {
            format: "rekordbox", libraryPath: pioneer, enginePath: stick + "/Engine Library",
            filePath: damagedRow.filePath, repairer: repairer, experimental: true,
        });
        const badge = findChild(damaged, "hostBadge");
        verify(badge !== null);
        compare(badge.visible, false, "before the check lands: no badge yet");
        tryVerify(() => badge.visible, 60000, "the damaged file's check lands and the badge shows");
        compare(badge.damageState, "damaged");

        // A click on the badge offers the repair for that track.
        mouseClick(badge, badge.width / 2, badge.height / 2);
        const offer = findChild(badge, "damagedWaveformRepairOffer");
        tryVerify(() => offer.opened, 2000, "a click opens the offer");
        findChild(offer, "damagedWaveformRepairConfirmButton").clicked();
        compare(repairer.asked, [[pioneer, stick + "/Engine Library", damagedRow.filePath]],
                "Analyse again is asked for the damaged track's file");
    }
}
