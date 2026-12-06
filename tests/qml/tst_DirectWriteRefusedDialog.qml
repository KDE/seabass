// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The dialog a refused direct write is shown in (Main.qml's
// DirectWriteRefusedDialog), driven by the registry's own
// directWriteRefused signal: each kind of refusal gets its own title and
// words. A browsed backup is read-only, with "Nothing was changed."
// under the reason; a library another Seabass task of this window is
// writing to is busy, and the reason already says nothing was written,
// so no second "nothing" line is shown under it.
TestCase {
    id: testCase
    name: "DirectWriteRefusedDialog"
    width: 900
    height: 700
    visible: true
    when: windowShown

    Component {
        id: dialogComponent
        DirectWriteRefusedDialog {}
    }

    function findByObjectName(item, name) {
        if (!item) return null;
        if (item.objectName === name) return item;
        const kids = [];
        if (item.contentItem) kids.push(item.contentItem);
        if (item.footer) kids.push(item.footer);
        const children = item.children ? item.children : [];
        for (let i = 0; i < children.length; ++i) kids.push(children[i]);
        for (let j = 0; j < kids.length; ++j) {
            const found = findByObjectName(kids[j], name);
            if (found) return found;
        }
        return null;
    }

    // A library another task of this window is writing to: "busy", not
    // "read-only", and no "nothing" repeated under a reason that already
    // says nothing was written.
    function test_heldRefusalHasItsOwnTitleAndNoRepeatedDetail() {
        const dialog = createTemporaryObject(dialogComponent, testCase);
        const reason = "Another Seabass task is writing to T right now. Nothing was written.";
        EditSessionRegistry.directWriteRefused("lib-held", reason, "held");
        tryCompare(dialog, "opened", true);
        compare(dialog.title, "This stick is busy");
        compare(dialog.headline, reason);
        compare(dialog.detailText, "");
        const message = findByObjectName(dialog, "messageLabel");
        verify(message !== null);
        compare(message.visible, true);
        compare(message.text, reason);
        const detail = findByObjectName(dialog, "messageDetailLabel");
        verify(detail !== null);
        compare(detail.visible, false);
        dialog.close();
        tryCompare(dialog, "opened", false);
    }

    // A stick backup being browsed: read-only, with the reassurance line
    // under the reason, as before.
    function test_readOnlyRefusalKeepsReadOnlyTitleAndDetail() {
        const dialog = createTemporaryObject(dialogComponent, testCase);
        const reason = "\"T\" is a stick backup being browsed, not a stick. It cannot be written to.";
        EditSessionRegistry.directWriteRefused("lib-ro", reason, "readOnly");
        tryCompare(dialog, "opened", true);
        compare(dialog.title, "This library is read-only");
        compare(dialog.headline, reason);
        compare(dialog.detailText, "Nothing was changed.");
        const detail = findByObjectName(dialog, "messageDetailLabel");
        verify(detail !== null);
        compare(detail.visible, true);
        compare(detail.text, "Nothing was changed.");
        dialog.close();
        tryCompare(dialog, "opened", false);
    }
}
