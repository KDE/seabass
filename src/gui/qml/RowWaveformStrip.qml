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
    // The size asked for, logical pixels, in steps (Qt multiplies a sourceSize
    // by the screen's ratio itself): taken once the lane has kept its size
    // for a moment while a strip is wanted, so the row growing and shrinking
    // as the zoom slides, a window being resized or the columns settling
    // do not draw a strip for each step.
    property size pixelSize: Qt.size(0, 0)
    // Set once the size is taken: nothing is asked for before.
    property bool armed: false
    // False while the row is still growing to its size (the zoom's animation).
    property bool layoutSettled: true
    function settle() {
        if (!root.wanted || root.width <= 0 || root.height <= 0 || !root.layoutSettled) {
            return;
        }
        const first = !root.armed;
        // The size first, then the source that is asked for at it.
        root.pixelSize = Qt.size(Math.max(32, Math.ceil(root.width / 32) * 32),
                                 Math.max(16, Math.ceil(root.height / 16) * 16));
        root.armed = true;
        if (first) {
            // A strip the image cache has is there at once, with no fade;
            // only one that arrives later fades in.
            if (probe.status === Image.Ready) {
                root.show();
            }
            root.animate = true;
        }
    }
    function resized() {
        if (root.wanted) {
            settleTimer.restart();
        }
    }
    function show() {
        // The size and the source change together (the one that did not
        // change does nothing): the shown strip is never asked for again
        // at a size it was not made at.
        root.shownSize = probe.sourceSize;
        root.shownSource = probe.source;
    }
    onWidthChanged: root.resized()
    onHeightChanged: root.resized()
    onLayoutSettledChanged: root.resized()
    onWantedChanged: {
        if (root.wanted) {
            root.resized();
        } else {
            settleTimer.stop();
            root.armed = false;
            root.animate = false;
            root.pixelSize = Qt.size(0, 0);
        }
    }
    Component.onCompleted: root.resized()
    Timer {
        id: settleTimer
        // A row that is new waits a little for its layout; a size that
        // changes again later waits for the changes to stop.
        interval: root.armed ? 150 : 50
        onTriggered: root.settle()
    }
    readonly property string wantedSource: root.wanted && root.armed && root.sourceId.length > 0 && root.pixelSize.width > 0
        ? RowWaveformUrl.url(root.format, root.libraryPath, root.sourceId, root.durationMs, root.revision, root.cues) : ""
    property string shownSource: ""
    property size shownSize: Qt.size(0, 0)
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
                root.show();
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
        sourceSize: root.shownSize
        opacity: strip.status === Image.Ready && root.shownSource.length > 0 ? 1 : 0
        Behavior on opacity {
            enabled: root.animate
            NumberAnimation { duration: Theme.playerBlendDuration }
        }
    }
}
