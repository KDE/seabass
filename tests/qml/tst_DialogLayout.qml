// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// Every dialog on SeabassDialog is tall enough for what it says, in the
// style the suite runs with: the last line ends above the buttons, and the
// buttons inside the frame. On Plasma "Discard changes" and "Nothing was
// changed" were not in 1.0, because their text came after the dialog was made.
TestCase {
    id: testCase
    name: "DialogLayout"
    width: 900
    height: 700
    visible: true
    when: windowShown

    readonly property string longText: "One sentence that is long enough to need a second line in a dialog of this "
        + "width, whatever the font, and then some more of it for a third.\n- one\n- two\n- and 22 more"

    QtObject {
        id: fakeSession
        property string libraryId: "EB9F-F032"
        property string stickLabel: "A3"
        property bool writing: true
        property string writeLabel: "Writing cues for Track 7"
        property int writeCurrent: 5
        property int writeTotal: 31
        property bool cancelRequested: false
        property bool stickPresent: false
        property string stickIdentityStrength: ""
        function cancelWrite() {}
    }
    QtObject {
        id: fakeMedia
        property string ejectHeldBy: "another program with a fairly long name"
        property string ejectHeldLabel: "A3"
        signal ejectHeldChanged()
        function dismissHeldEject() {}
        function ejectAnyway() {}
    }
    QtObject {
        id: fakeGuard
        property string conflictingSoftware: "rekordbox"
        property bool blocking: true
        property bool dialogOpen: false
    }

    Component {
        id: longButtons
        SeabassDialog {
            title: "Long buttons"
            footer: DialogButtonBox {
                Button { text: "Analyse again"; DialogButtonBox.buttonRole: DialogButtonBox.ActionRole }
                Button { text: "Import possible duplicates too"; DialogButtonBox.buttonRole: DialogButtonBox.ActionRole }
                Button { text: "Discard import"; DialogButtonBox.buttonRole: DialogButtonBox.DestructiveRole }
                Button { text: "OK"; DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole }
            }
            Label { text: "A few buttons whose labels add up to more than the dialog is wide."; width: 300; wrapMode: Text.WordWrap }
        }
    }

    Component {
        id: plain
        SeabassDialog {
            title: "Plain"
            footer: DialogButtonBox { Button { text: "OK" } }
            Label { text: testCase.longText; width: 300; wrapMode: Text.WordWrap }
        }
    }
    Component { id: message; MessageDialog { title: "Discard changes" } }
    Component { id: popup; MessagePopup {} }
    Component { id: summary; OperationSummaryDialog {} }
    Component { id: typed; TypedConfirmDialog { title: "Erase"; confirmTarget: "A3" } }
    Component { id: unsaved; UnsavedChangesDialog {} }
    Component { id: locked; LockedLibraryDialog {} }
    Component { id: writing; WriteProgressDialog { session: fakeSession } }
    Component { id: removed; StickRemovedDialog { session: fakeSession } }
    Component { id: held; EjectHeldDialog { mediaController: fakeMedia } }
    Component { id: running; DjSoftwareRunningDialog { guard: fakeGuard } }

    // The lowest point, in the window, of anything drawn under `item`.
    function bottomOf(item) {
        let bottom = 0;
        for (const child of item.children) {
            if (child.visible && child.width > 0 && child.height > 0) {
                bottom = Math.max(bottom, child.mapToItem(null, 0, child.height).y, bottomOf(child));
            }
        }
        return bottom;
    }

    function checkFits(dialog, when) {
        const frame = dialog.background;
        // What is right once the layouts have settled; a dialog that never
        // gets there fails with the numbers.
        tryVerify(() => bottomOf(dialog.contentItem) > 0
                  && bottomOf(dialog.contentItem) <= dialog.footer.mapToItem(null, 0, 0).y + 0.5
                  && dialog.footer.mapToItem(null, 0, dialog.footer.height).y
                     <= frame.mapToItem(null, 0, frame.height).y + 0.5, 2000,
                  when + ": text down to " + bottomOf(dialog.contentItem)
                  + ", buttons from " + dialog.footer.mapToItem(null, 0, 0).y
                  + ", frame to " + frame.mapToItem(null, 0, frame.height).y);
    }

    // However long the labels, no button reaches past the padding on the right.
    function test_buttonsStayInsideThePadding() {
        const dialog = createTemporaryObject(longButtons, testCase);
        dialog.parent = Overlay.overlay;
        dialog.open();
        tryCompare(dialog, "opened", true);
        tryVerify(() => dialog.opacity === 1 && dialog.scale === 1);
        const buttons = dialog.footer.contentChildren;
        verify(buttons.length === 4);
        for (let i = 0; i < buttons.length; ++i) {
            const button = buttons[i];
            const right = () => button.mapToItem(null, button.width, 0).x;
            const limit = () => dialog.background.mapToItem(null, dialog.background.width, 0).x - dialog.rightPadding;
            tryVerify(() => right() <= limit() + 0.5 && button.mapToItem(null, 0, 0).x >= dialog.background.mapToItem(null, 0, 0).x,
                      2000, button.text + ": right edge " + right() + ", limit " + limit());
        }
    }

    function test_theTextFits_data() {
        return [
            {tag: "SeabassDialog", component: plain},
            {tag: "MessageDialog", component: message},
            {tag: "MessagePopup", component: popup},
            {tag: "OperationSummaryDialog", component: summary,
             say: d => d.show({written: 0, total: 9, rolledBack: true, cancelled: false, error: testCase.longText})},
            {tag: "TypedConfirmDialog", component: typed,
             say: d => { d.warningTitle = "This erases the stick"; d.warningText = testCase.longText; }},
            {tag: "UnsavedChangesDialog", component: unsaved, say: d => { d.pendingCount = 25; }},
            {tag: "LockedLibraryDialog", component: locked,
             say: d => d.openFor("EB9F-F032", {hostname: "studio", pid: 4242, startedAtUtc: "2026-09-06T10:00:00Z"})},
            {tag: "WriteProgressDialog", component: writing, say: d => {}},
            {tag: "StickRemovedDialog", component: removed, say: d => {}},
            {tag: "EjectHeldDialog", component: held, say: d => {}},
            {tag: "DjSoftwareRunningDialog", component: running, say: d => {}},
        ];
    }

    function test_theTextFits(data) {
        const dialog = createTemporaryObject(data.component, testCase);
        verify(dialog !== null);
        // Said after it was made, as the pages do.
        if (data.say) {
            data.say(dialog);
        } else {
            dialog.headline = "Discard 25 staged changes?";
            dialog.detailText = testCase.longText;
        }
        dialog.open();
        tryCompare(dialog, "opened", true);
        checkFits(dialog, "opened");
        // And again while it is open.
        if (!data.say) {
            dialog.detailText = testCase.longText + "\n" + testCase.longText;
            checkFits(dialog, "longer text");
            dialog.detailText = "";
            checkFits(dialog, "no detail");
        }
    }
}
