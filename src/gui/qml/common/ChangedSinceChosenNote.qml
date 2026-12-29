// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// The line under a row that a save left alone, or that Sync after Rekordbox
// Export read again (#651), because the stick had changed since the row was
// chosen (#425): why it is back in the list and
// not ticked. One wording for every page. The page sets `visible` from the
// row's changedSinceChosen, and gives it its width.
Label {
    textFormat: Text.PlainText
    id: note
    objectName: "changedSinceChosenNote"

    text: "Changed on the stick since you chose it"
    color: Theme.textMuted
    font.pointSize: Theme.fontSmall
    wrapMode: Text.WordWrap

    HoverHandler { id: noteHover }
    ToolTip.visible: noteHover.hovered
    ToolTip.delay: 400
    ToolTip.text: "Seabass left it alone. This is what the stick holds now, so look at it once more before you choose it."
}
