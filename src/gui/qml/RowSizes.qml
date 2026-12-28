// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

pragma Singleton

import QtQuick

// The track rows' zoom stops, in one place for Browse (ScanPage.qml) and
// the pop-up playlists (PlaylistPopupWindow.qml): Compact, Small, Normal,
// Large, Extra large.
QtObject {
    readonly property var names: [qsTr("Compact"), qsTr("Small"), qsTr("Normal"), qsTr("Large"), qsTr("Extra large")]
    // Row heights are plain numbers (Normal's 56 always was).
    readonly property var heights: [28, 40, 56, 80, 112]
    // Normal's cover is the icon size it always had. They grow with the
    // system's font and the rows do not, so each is held inside its row.
    readonly property var coverSizes: [Theme.scaled(20), Theme.scaled(32), Theme.iconSizeNormal, Theme.scaled(64), Theme.scaled(96)]
        .map((size, stop) => Math.min(size, heights[stop] - 4))

    // How far a row's layout reaches over the row's top, and as far over its
    // bottom: 0 while its content fits. A layout is never lower than its
    // highest cell; filling a lower row it would begin at the row's top, and
    // every cell in it would sit below the row's middle.
    function overhang(contentHeight, rowHeight) {
        return Math.max(0, Math.ceil((contentHeight - rowHeight) / 2));
    }

    // The wheel's notches, for the slider and the list: what a wheel event
    // adds up to, in whole notches (120 units). `handler.remainder` keeps
    // the part of a notch; it is forgotten when the wheel rests (idle timer)
    // or turns the other way. Momentum after a touchpad lifts is not the
    // user turning anything: 0.
    function wheelNotches(handler, idle, event) {
        const dy = event.angleDelta.y;
        if (event.phase === Qt.ScrollMomentum || dy === 0) {
            return 0;
        }
        if (handler.remainder !== 0 && (handler.remainder > 0) !== (dy > 0)) {
            handler.remainder = 0;
        }
        handler.remainder += dy;
        idle.restart();
        const notches = Math.trunc(handler.remainder / 120);
        handler.remainder -= notches * 120;
        return notches;
    }
}
