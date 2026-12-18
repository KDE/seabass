// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

pragma Singleton

import QtQuick

// How much room the player bar takes at the bottom of the window, so every
// page can leave that much empty space under its last item. A Save button
// was once seen sitting under the bar and could not be reached; with this
// space below the content, the end of any page scrolls clear of the bar.
//
// One source for every page: Main.qml binds `height` to the bar's height
// while it is shown, and to 0 while no track is loaded. PageScrollView and
// TabListView use it as their bottomMargin; pages with their own Flickable
// or ListView add it to theirs. Tests set it directly.
QtObject {
    property real height: 0
}
