// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// Just a music player: Seabass starts in the folder that was open last, once,
// when that is there right away, and else on the start page (#553).
TestCase {
    id: testCase
    name: "StartWithMusic"
    when: windowShown

    Component { id: spyComponent; SignalSpy {} }
    Component { id: mediaComponent; QtObject { property string startMusicFolder: "" } }
    Component {
        id: startComponent
        StartWithMusic {
            property var opened: []
            atHome: true
            sticksKnown: true
            stickComesFirst: false
            onOpenRequested: (folderPath) => opened = opened.concat([folderPath])
        }
    }

    function make(overrides, folder) {
        const media = createTemporaryObject(mediaComponent, testCase, {startMusicFolder: folder ?? ""});
        const start = createTemporaryObject(startComponent, testCase,
            Object.assign({appSettingsController: {justPlayer: true}, mediaController: media, patience: 300}, overrides));
        return {media: media, start: start};
    }

    function test_opensOnce() {
        const known = make({}, "/home/dj/Music");
        tryCompare(known.start, "waits", false, 200);
        compare(known.start.opened.join(), "/home/dj/Music");
        const m = make({});
        compare(m.start.opened.length, 0);
        m.media.startMusicFolder = "/home/dj/Music";
        tryCompare(m.start, "waits", false, 200);
        compare(m.start.opened.join(), "/home/dj/Music");
        m.media.startMusicFolder = "/home/dj/Other";
        wait(50);
        compare(m.start.opened.length, 1);
        // Back on the start page, it stays there.
        m.start.atHome = false;
        m.start.atHome = true;
        m.media.startMusicFolder = "";
        m.media.startMusicFolder = "/home/dj/Sets";
        wait(50);
        compare(m.start.opened.length, 1);
    }

    function test_onlyAJustAPlayer() {
        const m = make({appSettingsController: {justPlayer: false}}, "/home/dj/Music");
        m.media.startMusicFolder = "/home/dj/Sets";
        wait(50);
        compare(m.start.opened.length, 0);
    }

    function test_aLateAnswerOpensNothing() {
        const m = make({});
        tryCompare(m.start, "waits", false, 5000);
        m.media.startMusicFolder = "/home/dj/Music";
        wait(50);
        compare(m.start.opened.length, 0);
    }

    function test_notOverWhatWasOpenedMeanwhile() {
        const m = make({});
        m.start.atHome = false;
        m.media.startMusicFolder = "/home/dj/Music";
        m.start.atHome = true;
        wait(50);
        compare(m.start.opened.length, 0);
    }

    // The folder answers first; what the sticks say decides.
    function test_theSticksAreAskedFirst() {
        const free = make({sticksKnown: false, patience: 5000}, "/home/dj/Music");
        wait(50);
        compare(free.start.opened.length, 0);
        free.start.sticksKnown = true;
        tryVerify(() => free.start.opened.length === 1, 1000);

        // Known a moment before what follows from it.
        const told = make({sticksKnown: false, patience: 5000}, "/home/dj/Music");
        told.start.sticksKnown = true;
        told.start.stickComesFirst = true;
        wait(50);
        compare(told.start.opened.length, 0);
        told.start.stickComesFirst = false;
        wait(50);
        compare(told.start.opened.length, 0, "settled later: the start page stays");

        const silent = make({sticksKnown: false}, "/home/dj/Music");
        tryCompare(silent.start, "waits", false, 5000);
        silent.start.sticksKnown = true;
        wait(50);
        compare(silent.start.opened.length, 0);
    }
}
