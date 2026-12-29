// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import SeabassGui

// A row of controls that goes onto more lines where it does not fit (#616).
// In a layout: Layout.preferredWidth: oneLineWidth, and Layout.fillWidth where
// it may wrap.
Flow {
    id: root

    // What the row takes on one line. Its implicitWidth is that of the lines
    // it has now. A control that wants more than its implicitWidth says so in
    // a wantedWidth.
    readonly property real oneLineWidth: {
        let sum = 0;
        let shown = 0;
        for (const item of root.children) {
            if (item.visible) {
                sum += item.wantedWidth ?? item.implicitWidth;
                ++shown;
            }
        }
        return Math.ceil(sum + root.spacing * Math.max(0, shown - 1));
    }
    // The tallest control's: a Flow lines its items up at the top, so each
    // takes this height.
    readonly property real lineHeight: {
        let tallest = 0;
        for (const item of root.children) {
            if (item.visible) {
                tallest = Math.max(tallest, item.implicitHeight);
            }
        }
        return tallest;
    }

    spacing: Theme.rowSpacing
}
