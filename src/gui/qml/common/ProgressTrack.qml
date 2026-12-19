// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Templates as T
import QtQuick.Layouts
import SeabassGui

// The progress bar itself, in one place.
//
// This exact delegate was written out three times -- in BusyOverlay, in
// TransferProgressFrame, and inline in StickBackupPage -- with the same
// height, the same radius, the same colours and the same 1100 ms sweep.
// Three copies of a thing nobody would ever remember to change together.
//
// The custom background and contentItem are not decoration. Material's
// own delegates are a fixed 4 px internally and do not scale just
// because the control's height does, so a plain height override leaves
// a thin bar in a tall box. And ProgressBar's indeterminate
// visualPosition is not meaningful to bind to, so the indeterminate
// state animates a fixed-width segment across the track directly.
// T.ProgressBar, not the style's: a styled ProgressBar builds its own
// content item before ours replaces it, and Breeze's has a Repeater
// whose delegates anchor to a parent that is gone by the time the
// replaced item is collected. That is a TypeError at ProgressBar.qml:71,
// which the tests turn into a failure whenever a bar is indeterminate and
// the collector runs inside a test. Both parts are ours, so the style's
// contribution was only ever that discarded item.
T.ProgressBar {
    id: track

    property real barHeight: 16

    Layout.preferredHeight: track.barHeight
    implicitHeight: track.barHeight

    background: Rectangle {
        implicitHeight: track.barHeight
        radius: height / 2
        // A translucent tint of the text colour rather than
        // Theme.surface. Surface is the background tinted three per
        // cent, which is invisible against a BusyOverlay -- that dims
        // the page with the same background colour at 72% opacity, so a
        // part-filled bar read as a short bar floating in space with no
        // track behind it. This reads on a card and on the dim alike.
        color: Qt.rgba(Theme.text.r, Theme.text.g, Theme.text.b, 0.14)
        border.color: Theme.borderSubtle
    }

    contentItem: Item {
        implicitHeight: track.barHeight
        clip: true

        // Clipped, not narrowed. A Rectangle narrower than it is tall has
        // its radius cut down to fit, so a small fill came out as a
        // square-ended sliver inside a round track. The pill stays at least
        // as wide as it is tall and the clip trims it, which keeps the
        // start of the fill the track's own round end at any value.
        Item {
            objectName: "progressFill"
            visible: !track.indeterminate
            height: parent.height
            width: track.visualPosition * parent.width
            clip: true

            Rectangle {
                height: parent.height
                width: Math.max(parent.width, height)
                radius: height / 2
                color: Theme.accent
            }
        }

        Rectangle {
            visible: track.indeterminate
            width: Theme.snap(parent.width * 0.3)
            height: parent.height
            radius: height / 2
            color: Theme.accent
            // Only while actually on screen: an animation left running
            // behind a hidden overlay wakes the render thread forever.
            SequentialAnimation on x {
                running: track.indeterminate && track.visible
                loops: Animation.Infinite
                NumberAnimation {
                    from: -parent.width * 0.3
                    to: parent.width
                    duration: 1100
                    easing.type: Easing.InOutQuad
                }
            }
        }
    }
}
