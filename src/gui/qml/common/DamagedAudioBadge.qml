// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// The patch on a track whose audio Seabass found damaged when it analysed
// it (DamagedAudioMarks): a red waveform in a white badge with a dark
// ring, snapped through the middle (qml/icons/damaged_audio.svg). Damaged
// audio as a broken wave, and not a cross; white and the dark ring read
// on a light cover and a dark one, in either theme. Shown only with
// something said; its tooltip, and its name for a screen reader, are the
// sentence the track's details say.
//
// Drawn as an Image, not a SeabassIcon: it has three colours, and
// ColorImage would paint them all one. Rasterised at the size drawn
// (sourceSize, which Qt scales by the screen's pixel ratio), so it is
// crisp at every scale.
//
// It takes no press: a press on it goes to whatever is under it (a
// cover's play key, Browse's drag area), as anywhere else on the cover.
Item {
    id: badge

    // The sentence, or empty for no patch.
    property string remark: ""
    // The height of the badge's body (the drawing's 21-unit rectangle);
    // it is half as wide again. The item is the drawing's whole box
    // (41 x 29 units), with room for the turned halves' corners; drawn*
    // are where the halves really reach, in the item, for placing it.
    property real side: Theme.scaled(16)
    readonly property bool hovered: hover.hovered
    readonly property real unit: badge.side / 21
    readonly property real drawnLeft: (-1.6 + 2.5) * badge.unit
    readonly property real drawnTop: (-0.45 + 2.5) * badge.unit
    readonly property real drawnRight: (37.6 + 2.5) * badge.unit
    readonly property real drawnBottom: (25.3 + 2.5) * badge.unit
    readonly property real drawnWidth: badge.drawnRight - badge.drawnLeft
    readonly property real drawnHeight: badge.drawnBottom - badge.drawnTop

    visible: badge.remark.length > 0
    width: 41 * badge.unit
    height: 29 * badge.unit

    Accessible.role: Accessible.StaticText
    Accessible.name: badge.remark

    Image {
        anchors.fill: parent
        source: "qrc:/qt/qml/SeabassGui/qml/icons/damaged_audio.svg"
        // The height alone: the width follows the drawing's own aspect, so
        // the rendered image is not stretched a fraction to fit.
        sourceSize.height: Math.ceil(badge.height)
        fillMode: Image.PreserveAspectFit
        smooth: true
    }

    HoverHandler { id: hover }
    ToolTip.visible: hover.hovered
    ToolTip.delay: 400
    ToolTip.text: badge.remark
}
