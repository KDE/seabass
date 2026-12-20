// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import SeabassGui

// A row of covers: the one in the middle flat and full size, its
// neighbours smaller, turned away and dimmer on both sides. `position` is
// the place in the middle, a fraction while the row slides from one cover
// to the next.
//
// The hover card of a playlist or folder moves `position` itself (one
// cover on each side, round and round); the summary page lets the user
// move it (`interactive`: a drag, the wheel, a click on a cover at the
// side) and the row then rests on a whole cover.
//
// Only the covers that can be seen have an item: 2 * sideCount + 2 of
// them, each showing the place nearest to `position` that is its own
// modulo their number, so a list of a thousand tracks costs no more than
// one of twenty.
Item {
    id: row

    // One entry per place: the covers its mosaic draws, [{source,
    // fallbackSource}] (one for a track, up to four for a playlist).
    property var covers: []
    property real position: 0
    // How many covers stand on each side of the middle one.
    property int sideCount: 1
    // The middle cover's size; a cover at the side is `sideScale` of it.
    property real coverSize: Theme.scaled(72)
    property real sideScale: 0.76
    // How far a cover at the side is turned away, in degrees.
    property real sideAngle: 55
    // From the middle cover's centre to its neighbour's, and from one
    // cover at the side to the next.
    property real firstStep: coverSize
    property real nextStep: 0.4 * coverSize
    // How much dimmer each cover is than the one before it.
    property real sideDim: 0.4
    // Round and round (the hover card), or from the first to the last.
    property bool wrap: true
    property bool interactive: false
    // The covers are named `slotName` + their slot's number.
    property string slotName: "coverRowSlot"

    // A cover was clicked (an interactive row): the place it stands for,
    // whether it slid to the middle or was there already.
    signal coverTapped(int place)

    readonly property int count: row.covers ? row.covers.length : 0
    readonly property int slots: row.count <= 1 ? row.count : 2 * row.sideCount + 2
    // The place in the middle, or the nearest to it while the row slides.
    readonly property int currentIndex: row.count === 0 ? -1 : row.placeOf(Math.round(row.position))
    // Where the row comes to rest once it has stopped sliding.
    property int goal: 0
    readonly property bool moving: rowDrag.active || settle.running

    function mod(a, n) {
        return ((a % n) + n) % n;
    }
    // The place number `i` stands for: itself, or wrapped into the list.
    function placeOf(i) {
        if (row.count === 0) {
            return -1;
        }
        return row.wrap ? row.mod(i, row.count) : Math.max(0, Math.min(row.count - 1, i));
    }
    function bounded(value) {
        return row.wrap ? value : Math.max(0, Math.min(row.count - 1, value));
    }
    // Slides to place `index` (the user's doing: a wheel notch, a click).
    function slideTo(index) {
        if (row.count === 0) {
            return;
        }
        row.goal = row.bounded(index);
        settle.to = row.goal;
        settle.restart();
    }
    // Puts place `index` in the middle with no slide.
    function jumpTo(index) {
        settle.stop();
        row.goal = row.count === 0 ? 0 : row.bounded(index);
        row.position = row.goal;
    }

    NumberAnimation {
        id: settle
        target: row
        property: "position"
        duration: 260
        easing.type: Easing.OutCubic
    }

    DragHandler {
        id: rowDrag
        objectName: "coverRowDrag"
        enabled: row.interactive && row.count > 1
        target: null
        yAxis.enabled: false
        property real startPosition: 0
        onActiveChanged: {
            if (active) {
                settle.stop();
                startPosition = row.position;
            } else {
                // Let go: the row carries on a little the way it was
                // thrown, and rests on a whole cover.
                const thrown = -centroid.velocity.x * 0.2 / row.nextStep;
                row.slideTo(Math.round(row.position + thrown));
            }
        }
        onTranslationChanged: {
            if (active) {
                row.position = row.bounded(startPosition - translation.x / row.nextStep);
            }
        }
    }

    // One notch, one cover: down or to the right is the next one. The
    // part of a notch is kept until the wheel rests or turns round, as
    // the zoom slider keeps it (RowSizes.wheelNotches).
    WheelHandler {
        id: rowWheel
        objectName: "coverRowWheel"
        enabled: row.interactive && row.count > 1
        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
        // Both axes: a tilting wheel or a touchpad swipes sideways only.
        // With the default vertical orientation Qt drops a sideways event
        // whenever the handler is not active, which it is only for
        // activeTimeout (100 ms) after the last event of a plain wheel.
        orientation: Qt.Horizontal | Qt.Vertical
        property real remainder: 0
        onWheel: event => {
            const dx = event.angleDelta.x;
            const dy = event.angleDelta.y;
            const delta = Math.abs(dx) > Math.abs(dy) ? dx : dy;
            // At either end of a row that does not wrap, the wheel goes on
            // to the page behind it, so the page scrolls on.
            const atEnd = !row.wrap && ((delta > 0 && row.goal <= 0) || (delta < 0 && row.goal >= row.count - 1));
            event.accepted = !atEnd;
            rowWheel.blocking = !atEnd;
            if (event.phase === Qt.ScrollMomentum || delta === 0) {
                return;
            }
            if (remainder !== 0 && (remainder > 0) !== (delta > 0)) {
                remainder = 0;
            }
            remainder += delta;
            wheelIdle.restart();
            const notches = Math.trunc(remainder / 120);
            remainder -= notches * 120;
            if (notches !== 0) {
                row.slideTo(row.goal - notches);
            }
        }
    }
    Timer {
        id: wheelIdle
        interval: 400
        onTriggered: rowWheel.remainder = 0
    }

    Repeater {
        model: row.slots
        PlaylistCoverMosaic {
            id: slot
            required property int index
            objectName: row.slotName + index
            // The place this slot shows: the one nearest to the middle
            // among those that are this slot's, so a cover changes only
            // where it is out of sight.
            readonly property int shown: index + row.slots * Math.round((row.position - index) / row.slots)
            readonly property bool inList: row.wrap || (shown >= 0 && shown < row.count)
            // The place it shows, in the list (the test's and the tap's).
            readonly property int place: inList ? row.placeOf(shown) : -1
            // Where it stands: 0 in the middle, -1 and 1 at its sides.
            readonly property real at: shown - row.position
            readonly property real away: Math.abs(at)
            readonly property real near: Math.min(1, away)
            width: row.coverSize
            height: row.coverSize
            x: (row.width - width) / 2
                + (at < 0 ? -1 : 1) * (near * row.firstStep + Math.max(0, away - 1) * row.nextStep)
            y: (row.height - height) / 2
            z: 100 - Math.round(away * 10)
            scale: 1 - (1 - row.sideScale) * near
            opacity: away <= row.sideCount
                ? 1 - row.sideDim * away
                : Math.max(0, (1 - row.sideDim * row.sideCount) * (row.sideCount + 1 - away))
            visible: inList && opacity > 0
            transform: Rotation {
                origin.x: slot.width / 2
                origin.y: slot.height / 2
                axis { x: 0; y: 1; z: 0 }
                angle: -row.sideAngle * Math.max(-1, Math.min(1, slot.at))
            }
            covers: slot.place >= 0 ? row.covers[slot.place] : []
            TapHandler {
                enabled: row.interactive && slot.place >= 0
                onTapped: {
                    row.slideTo(slot.shown);
                    row.coverTapped(slot.place);
                }
            }
        }
    }
}
