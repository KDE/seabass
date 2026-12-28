// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtCore
import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui
import SeabassStyle as AppStyle

// A name that comes from a file or a library is shown as it is written
// (#533): a title with markup keeps its brackets and is not drawn bold,
// and a picture tag in it loads nothing. On the track list, the now
// playing bar and a button.
TestCase {
    id: testCase
    name: "MarkupNames"
    width: 1000
    height: 700
    visible: true
    when: windowShown

    readonly property string markupTitle: "Song <b>Mix</b>"
    readonly property string markupArtist: "<img src=\"http://example.invalid/x.png\">"

    PlaybackController { id: realPlayback }
    AppSettingsController { id: realAppSettings }

    Component {
        id: pageComponent
        ScanPage {}
    }
    Component {
        id: barComponent
        PlayerBar { width: 800 }
    }
    Component {
        id: buttonComponent
        AppStyle.Button { text: "Song <b>Mix</b>" }
    }

    function cleanup() {
        browseFixture.releaseCues();
        browseFixture.restore();
    }

    function shownLiterally(label, expected) {
        verify(label !== null);
        compare(label.text, expected);
        compare(label.textFormat, Text.PlainText);
        compare(label.contentWidth > 0, true);
    }

    function test_theTrackListShowsATitleWithMarkupAsWritten() {
        realAppSettings.experimentalFeaturesEnabled = false;
        const root = stickFixture.scratchDirectory();
        verify(root.length > 0);
        browseFixture.holdFirstNamed(markupTitle, markupArtist);
        browseFixture.holdCues(3, false, true);
        browseFixture.releaseCues();
        const page = createTemporaryObject(pageComponent, testCase, {
            width: 1100, height: 660, stickLabel: "TESTSTICK",
            rekordboxPath: root + "/PIONEER", enginePath: root + "/Engine Library",
            playbackController: realPlayback, appSettingsController: realAppSettings,
            keepController: null});
        verify(page !== null);
        const scan = findChild(page, "scanController");
        tryVerify(() => scan.playlistNames.length > 0 && !scan.busy && !scan.cuesPending, 10000);
        const list = findChild(page, "trackListView");
        tryVerify(() => list.count > 0, 10000);
        let found = null;
        for (let i = 0; i < list.count && found === null; ++i) {
            list.positionViewAtIndex(i, ListView.Contain);
            const item = list.itemAtIndex(i);
            const cell = item ? findChild(item, "rowTitle") : null;
            if (cell && cell.text === markupTitle) {
                found = cell;
            }
        }
        shownLiterally(found, markupTitle);
    }

    function test_theNowPlayingBarShowsATitleWithMarkupAsWritten() {
        const controller = {title: markupTitle, artist: markupArtist, artworkPath: "", position: 0, duration: 372000,
                playing: false, errorMessage: "", waveform: [], cues: [], calls: [], trackSerial: 1,
                beatTicksAt: function(durationMs, widthPx) { return []; },
                togglePlay: function() {}, seek: function(ms) {}, stop: function() {}};
        const bar = createTemporaryObject(barComponent, testCase, {controller: controller});
        verify(bar !== null);
        waitForRendering(bar);
        shownLiterally(findChild(bar, "playerTitle"), markupTitle + "  - " + markupArtist);
    }

    function test_aButtonShowsItsTextAsWritten() {
        const button = createTemporaryObject(buttonComponent, testCase);
        verify(button !== null);
        waitForRendering(button);
        function textItems(item, found) {
            for (const child of item.children) {
                if (child.hasOwnProperty("textFormat") && child.text === markupTitle) {
                    found.push(child);
                }
                textItems(child, found);
            }
            return found;
        }
        const drawn = textItems(button, []);
        compare(drawn.length > 0, true);
        for (const item of drawn) {
            compare(item.textFormat, Text.PlainText);
        }
    }
}
