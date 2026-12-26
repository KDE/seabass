// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick

// The whole window, as a part of a popup that is open in it (#498): what the
// page puts here, its Save button, lies above the popup and beside it, and is
// clicked and has its keys although the popup is modal. It takes nothing
// itself.
Item {
    id: root
    // The Popup.
    required property var popup
    readonly property Item window: root.parent ? root.parent.parent : null
    parent: root.popup && root.popup.contentItem ? root.popup.contentItem.parent : null
    z: 10
    x: root.parent ? -root.parent.x : 0
    y: root.parent ? -root.parent.y : 0
    width: root.window ? root.window.width : 0
    height: root.window ? root.window.height : 0
}
