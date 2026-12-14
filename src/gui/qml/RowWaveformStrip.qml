// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import SeabassGui
import "common/RowWaveformUrl.js" as RowWaveformUrl

// A track row's overview waveform at the largest zoom stop: an image drawn
// in C++ on a pool thread and kept on the computer (RowWaveformImageProvider),
// in a lane whose size does not depend on it. Nothing shows until it is
// there, then it fades in over the player's blend time; one that is there
// when the row is made (the image cache has it) shows at once. A strip
// being made again (a save, other cues) leaves the one shown in place until
// the new one is ready.
Item {
    id: root

    property bool wanted: false
    property string format: ""
    property string libraryPath: ""
    property string sourceId: ""
    property real durationMs: 0
    property int revision: 0
    property var cues: []

    // 0 to 1: how much of the strip shows, for what is drawn under it.
    readonly property real shown: strip.opacity
    readonly property bool ready: strip.status === Image.Ready && root.shownSource.length > 0
    // The pixels asked for, device pixels, in steps and once the lane has
    // kept its size for a moment: the row grows and shrinks as the zoom
    // slides, and a window is resized, without a strip drawn for each step.
    readonly property real pixelRatio: Screen.devicePixelRatio
    property size pixelSize: Qt.size(0, 0)
    function settle() {
        if (root.width <= 0 || root.height <= 0) {
            return;
        }
        const first = root.pixelSize.width === 0;
        root.pixelSize = Qt.size(Math.max(32, Math.ceil(root.width * root.pixelRatio / 32) * 32),
                                 Math.max(16, Math.ceil(root.height * root.pixelRatio / 16) * 16));
        if (first) {
            // A strip the image cache has is there at once, with no fade;
            // only one that arrives later fades in.
            if (probe.status === Image.Ready) {
                root.shownSource = probe.source;
            }
            root.animate = true;
        }
    }
    // The first size is taken at once.
    function resized() {
        if (root.pixelSize.width === 0) {
            root.settle();
        } else {
            settleTimer.restart();
        }
    }
    onWidthChanged: root.resized()
    onHeightChanged: root.resized()
    Timer {
        id: settleTimer
        interval: 150
        onTriggered: root.settle()
    }
    readonly property string wantedSource: root.wanted && root.sourceId.length > 0 && root.pixelSize.width > 0
        ? RowWaveformUrl.url(root.format, root.libraryPath, root.sourceId, root.durationMs, root.revision, root.cues) : ""
    property string shownSource: ""
    property bool animate: false

    onWantedSourceChanged: {
        if (root.wantedSource.length === 0) {
            root.shownSource = "";
        }
    }
    // Loads what is wanted; the Image that shows it takes it over once it is
    // ready (from the cache the probe fills, so with no gap).
    Image {
        id: probe
        visible: false
        width: 1
        height: 1
        asynchronous: true
        cache: true
        source: root.wantedSource
        sourceSize: root.pixelSize
        onStatusChanged: {
            if (probe.status === Image.Ready) {
                root.shownSource = probe.source;
            }
        }
    }
    Image {
        id: strip
        objectName: "rowWaveformStrip"
        anchors.fill: parent
        asynchronous: true
        cache: true
        fillMode: Image.Stretch
        source: root.shownSource
        sourceSize: root.pixelSize
        opacity: strip.status === Image.Ready && root.shownSource.length > 0 ? 1 : 0
        Behavior on opacity {
            enabled: root.animate
            NumberAnimation { duration: Theme.playerBlendDuration }
        }
    }
}
