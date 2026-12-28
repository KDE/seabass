// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// The loaded track's time, "1:01 / 4:00", or the time left, "-2:59 /
// 4:00": a click, or Return or Enter with the focus on it, switches.
// Space stays the app's play key (PlayPauseShortcut, which takes it
// before any focused control). The
// player bar and the zoomed waveform popup show one each, and both follow
// the one setting (AppSettingsController.showRemainingTime) so they always
// agree; without a settings controller (a test, a preview) it switches
// on its own.
AbstractButton {
    id: root

    property real positionMs: 0
    property real durationMs: 0
    property var settings: null
    property bool localRemaining: false
    readonly property bool remaining: root.settings ? root.settings.showRemainingTime === true : root.localRemaining

    // Whole seconds, as shown: the time left is the length shown less the
    // time played shown, so the two always add up. Without a length there
    // is no time left to show, only the time played.
    readonly property int shownLength: Math.floor(Math.max(0, root.durationMs) / 1000)
    readonly property int shownPlayed: Math.min(root.shownLength > 0 ? root.shownLength : Infinity,
                                                Math.floor(Math.max(0, root.positionMs) / 1000))
    readonly property bool showsLeft: root.remaining && root.durationMs > 0
    readonly property string shownText: (root.showsLeft
        ? "-" + Theme.trackTime((root.shownLength - root.shownPlayed) * 1000)
        : Theme.trackTime(root.shownPlayed * 1000)) + " / " + Theme.trackTime(root.durationMs)

    // The time left should only fall while the track plays. When it keeps
    // going up between ticks (jumps back by more than a second, but not
    // so far that it is a seek), the label says so, `confusedJumps` times
    // within `confusedWindowMs`: the owner makes a small joke of it.
    property bool playing: false
    property int confusedJumps: 3
    property int confusedWindowMs: 30000
    signal timingsConfused()
    // The player (anything with a seeked() signal): a seek it makes is the
    // user's doing, and the position that follows is not counted.
    property var seekSource: null
    Connections {
        target: root.seekSource
        ignoreUnknownSignals: true
        function onSeeked() {
            root.lastPositionMs = -1;
            root.jumpTimes = [];
        }
    }
    // The time played and the time left start the count again.
    onShowsLeftChanged: root.jumpTimes = []
    property real lastPositionMs: -1
    property var jumpTimes: []
    onPositionMsChanged: {
        const before = root.lastPositionMs;
        root.lastPositionMs = root.positionMs;
        const back = before - root.positionMs;
        if (before < 0 || !root.showsLeft || !root.playing || back <= 1000 || back > 8000) {
            return;
        }
        const now = Date.now();
        const recent = root.jumpTimes.filter(when => now - when <= root.confusedWindowMs);
        recent.push(now);
        if (recent.length >= root.confusedJumps) {
            root.jumpTimes = [];
            root.timingsConfused();
        } else {
            root.jumpTimes = recent;
        }
    }
    // Another track: its ticks are not this one's.
    onDurationMsChanged: {
        root.jumpTimes = [];
        root.lastPositionMs = -1;
    }

    focusPolicy: Qt.TabFocus
    hoverEnabled: true
    padding: 0
    text: root.shownText
    Accessible.name: root.showsLeft ? "Time left, " + root.shownText : "Time played, " + root.shownText
    Accessible.description: root.remaining ? "Press Return to show the time played"
                                           : "Press Return to show the time left"
    ToolTip.visible: root.hovered
    ToolTip.text: root.remaining ? "Show the time played" : "Show the time left"

    contentItem: Label {
        textFormat: Text.PlainText
        objectName: "trackTimeText"
        text: root.shownText
        color: root.hovered || root.visualFocus ? Theme.text : Theme.textMuted
        horizontalAlignment: Text.AlignRight
    }
    background: Rectangle {
        color: "transparent"
        border.width: root.visualFocus ? 1 : 0
        border.color: Theme.accent
        radius: Theme.scaled(3)
    }

    Keys.onReturnPressed: root.clicked()
    Keys.onEnterPressed: root.clicked()

    onClicked: {
        if (root.settings) {
            root.settings.showRemainingTime = !root.remaining;
        } else {
            root.localRemaining = !root.localRemaining;
        }
    }
}
