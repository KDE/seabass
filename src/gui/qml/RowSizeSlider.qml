// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// The track rows' size: "Zoom:" and a slider, Compact to Extra large. The
// wheel over it moves it one stop a notch (a touchpad adds up to a notch),
// and takes the event, so nothing behind it scrolls. It only reports the
// stop wanted; the host sets the setting (and keeps its list in place).
RowLayout {
    id: root
    // The stop shown, and the last one there is.
    property int stop: 2
    property int lastStop: 3
    signal stopWanted(int stop)
    // The word goes, and then the slider gives way, where there is no room.
    property bool labelShown: true
    readonly property real fullWidth: zoomLabel.implicitWidth + root.spacing + slider.implicitWidth
    // Without the word, the slider at its shortest.
    readonly property real leastWidth: slider.Layout.minimumWidth
    spacing: Theme.tightSpacing

    Label {
        textFormat: Text.PlainText
        id: zoomLabel
        objectName: "rowZoomLabel"
        visible: root.labelShown
        text: qsTr("Zoom:")
        color: Theme.textMuted
        Layout.alignment: Qt.AlignVCenter
    }
    Slider {
        id: slider
        objectName: "rowSizeSlider"
        Layout.alignment: Qt.AlignVCenter
        from: 0
        to: root.lastStop
        stepSize: 1
        snapMode: Slider.SnapAlways
        implicitWidth: Theme.scaled(120)
        Layout.fillWidth: true
        Layout.minimumWidth: Theme.scaled(60)
        Layout.maximumWidth: implicitWidth
        value: root.stop
        focusPolicy: Qt.TabFocus
        Accessible.name: qsTr("Track row size: %1").arg(RowSizes.names[root.stop])
        ToolTip.visible: hovered || pressed
        ToolTip.text: qsTr("Track row size: %1").arg(RowSizes.names[root.stop])
        onMoved: root.stopWanted(Math.round(value))
        // Accepted whole: a wheel over the slider never reaches the page
        // or the list, momentum included (it does nothing).
        WheelHandler {
            id: sliderWheel
            objectName: "sliderWheel"
            acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
            property real remainder: 0
            onWheel: event => {
                const notches = RowSizes.wheelNotches(sliderWheel, sliderWheelIdle, event);
                if (notches !== 0) {
                    root.stopWanted(root.stop + notches);
                }
                event.accepted = true;
            }
        }
        Timer {
            id: sliderWheelIdle
            interval: 400
            onTriggered: sliderWheel.remainder = 0
        }
    }
}
