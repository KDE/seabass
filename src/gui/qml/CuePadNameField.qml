// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import SeabassGui

// A hot cue's name being typed (#102, #498), in the pad's panel and on the
// pad itself. Return says keepAsked(), Escape puts the name back as it was and
// says givenUp(); whoever holds the field keeps a changed name when it goes.
TextField {
    id: root

    // As it was when typing began, or as last kept.
    property string before: ""
    readonly property int nameLimit: 60
    readonly property bool changed: root.name !== root.before
    // Half of a character cut in two at the limit is left out.
    readonly property string name: root.text.replace(/[\uD800-\uDBFF](?![\uDC00-\uDFFF])/g, "")

    signal keepAsked()
    signal givenUp()

    function begin(name) {
        root.before = name;
        // Room first: a longer name on the stick would be cut.
        root.maximumLength = Math.max(root.nameLimit, name.length);
        root.text = name;
        root.selectAll();
    }

    placeholderText: "Name"
    // A longer name can be made shorter, not longer.
    onTextEdited: root.maximumLength = Math.max(root.nameLimit, root.text.length)
    onAccepted: root.keepAsked()
    // Taken before the popup's own Escape, which would close it with the name
    // kept.
    Keys.onShortcutOverride: (event) => { event.accepted = event.key === Qt.Key_Escape; }
    Keys.onEscapePressed: {
        root.text = root.before;
        root.givenUp();
    }
}
