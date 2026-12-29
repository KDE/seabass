// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// The shared frame every Seabass dialog wears, in the shape KDE's
// KMessageBox settled on: a severity badge on the left, the question in
// the title bar, the consequence first and the reassurance under it, and
// the buttons on the right named by their verb.
//
// This carries chrome only. It has no buttons of its own and no idea what
// the dialog is for -- MessageDialog sits on top of it for the ordinary
// cases, and the purpose-built dialogs (StickRemoved, LockedLibrary,
// UnsavedChanges...) derive from it directly and keep their own logic and
// their own footer.
//
//   SeabassDialog {
//       severity: SeabassDialog.Warning
//       title: "USB stick removed"
//       headline: "WHALESHARK has been removed while editing."
//       detailText: "Either discard changes or plug the stick back in."
//       footer: DialogButtonBox { ... }
//   }
//
// Anything declared as a child is placed under the message, indented to
// the text column so it lines up rather than sitting under the badge.
Dialog {
    id: root

    enum Severity {
        Info,
        Warning,
        Error,
        Question,
        // "It worked" is a result too, and the one case where a dialog is
        // worth putting in someone's way only to reassure them: a repair
        // that ran while the stick vanished and came back needs an
        // unambiguous ending.
        Success
    }

    property int severity: SeabassDialog.Info
    // The consequence, in one sentence. The title bar carries the question.
    property string headline: ""
    // The qualifier under it, quieter. Optional.
    property string detailText: ""
    // A progress dialog has no severity to report; everything else does.
    property bool showBadge: true
    // Only ever offered on a question -- never on a destructive action and
    // never on an error, where "do not tell me again" is not a safe answer.
    property bool dontAskVisible: false
    property alias dontAskChecked: dontAskBox.checked

    // Re-based dialogs keep whatever names their tests already look for.
    property string messageObjectName: "messageLabel"
    property string detailObjectName: "messageDetailLabel"

    default property alias extraContent: extraColumn.data

    readonly property color severityColor: {
        switch (root.severity) {
        case SeabassDialog.Warning: return Theme.warnIcon;
        case SeabassDialog.Error: return Theme.danger;
        case SeabassDialog.Question: return Theme.accent;
        case SeabassDialog.Success: return Theme.good;
        default: return Theme.info;
        }
    }
    readonly property string severityGlyph: {
        switch (root.severity) {
        case SeabassDialog.Warning: return "!";
        case SeabassDialog.Error: return "✕";
        case SeabassDialog.Question: return "?";
        case SeabassDialog.Success: return "\u2713";
        default: return "i";
        }
    }

    modal: true
    // 520, or wider when the footer's buttons need more: a row longer than
    // the box stuck out past its right border ("Discard import" behind
    // "Analyse again" and "Import possible duplicates too"). Never wider
    // than the window.
    width: {
        const wanted = Math.max(520, root.footer ? root.footer.implicitWidth : 0);
        return root.parent && root.parent.width > 0 ? Math.min(wanted, root.parent.width) : wanted;
    }
    // All four sides follow `padding`: FluentWinUI3, the Windows style,
    // sets a Dialog's top and bottom padding itself (12 and 23), and a
    // side a style sets is not reached by `padding` (#230). Bound to it
    // rather than set, so a dialog that sets only `padding` (the zoomed
    // waveform's tight one) still gets it on every side.
    padding: Theme.cardPadding
    topPadding: root.padding
    bottomPadding: root.padding
    leftPadding: root.padding
    rightPadding: root.padding

    // --- Where it sits ---
    //
    // On the window, whatever item declares it: a Popup is placed in its
    // parent's coordinates, and the parent is the window's overlay, so a
    // dialog declared in a page part low on the page is centred on the
    // window all the same. It opens centred and stays centred as the
    // window or the dialog changes size, until the person drags it by an
    // empty part (the title, the padding); from there it stays where it
    // was put, inside the window, until it closes. The next open is
    // centred again.
    parent: Overlay.overlay
    // A style that centres its dialogs by anchoring them (the desktop
    // style does) would keep the dialog from moving: x and y place it.
    anchors.centerIn: undefined
    property bool movedByHand: false
    property real movedX: 0
    property real movedY: 0
    // Inside the room, and inside the style's margins, which the popup
    // keeps to on its own as well, while it fits. Larger than the room,
    // it can be moved as far as shows either edge.
    function placeWithin(value, size, room) {
        const margin = Math.max(0, root.margins);
        const least = Math.min(margin, room - size - margin);
        const most = Math.max(margin, room - size - margin);
        return Math.max(least, Math.min(value, most));
    }
    x: {
        const room = root.parent ? root.parent.width : 0;
        return Theme.snap(root.movedByHand ? root.placeWithin(root.movedX, root.width, room)
                                           : (room - root.width) / 2);
    }
    y: {
        const room = root.parent ? root.parent.height : 0;
        return Theme.snap(root.movedByHand ? root.placeWithin(root.movedY, root.height, room)
                                           : (room - root.height) / 2);
    }
    function moveTo(newX, newY) {
        const roomWidth = root.parent ? root.parent.width : 0;
        const roomHeight = root.parent ? root.parent.height : 0;
        root.movedX = root.placeWithin(newX, root.width, roomWidth);
        root.movedY = root.placeWithin(newY, root.height, roomHeight);
        root.movedByHand = true;
    }
    onAboutToShow: {
        root.focusSettled = false;
        root.forgetLastFocus();
        root.movedByHand = false;
        root.resetFooterDefault();
        root.keyboardItem = null;
        root.heldText = null;
        scroller.contentY = 0;
    }

    // --- One palette for the whole dialog ---
    //
    // The message, the badge and the content are drawn in Theme colours,
    // so the frame, the title and the button row are too. Left to the
    // style, they followed the system colour scheme instead: on a light
    // scheme the frame came out white under Kelp's light grey text, and
    // the headline was all but invisible; under Material rendered
    // offscreen the body had no background at all, so the message sat on
    // top of whatever the dialog covered. Only the buttons stay the
    // style's, like every other button in the app.
    //
    // FluentWinUI3, the Windows style, insets a Dialog's background by -32
    // on every side to leave room for its own shadow. With this frame in
    // its place that made the frame 64 px wider and taller than the
    // dialog, reaching past where it is placed and kept on screen (#210).
    // All four sides, since a style may set each one.
    leftInset: 0
    topInset: 0
    rightInset: 0
    bottomInset: 0
    background: Rectangle {
        color: Theme.surface
        border.color: Theme.border
        border.width: 1
        radius: Theme.scaled(6)

        // The handle the dialog is moved by. Under everything else in the
        // dialog: an item that takes a press (a button, a field, a list,
        // selectable text) takes it before this sees it, so only the empty
        // parts drag. A MouseArea rather than a DragHandler for that
        // reason: a handler is offered a press an item above it took, and
        // could take the drag over from it. The distance is the pointer's
        // in the window, which the dialog moving under it does not change.
        MouseArea {
            id: moveArea
            objectName: "seabassDialogMoveArea"
            anchors.fill: parent
            preventStealing: true
            property point pressedAt: Qt.point(0, 0)
            property point startedAt: Qt.point(0, 0)
            property bool moving: false
            onPressed: (mouse) => {
                moveArea.pressedAt = moveArea.mapToItem(null, mouse.x, mouse.y);
                moveArea.startedAt = Qt.point(root.x, root.y);
                moveArea.moving = false;
            }
            onPositionChanged: (mouse) => {
                const at = moveArea.mapToItem(null, mouse.x, mouse.y);
                const dx = at.x - moveArea.pressedAt.x;
                const dy = at.y - moveArea.pressedAt.y;
                if (!moveArea.moving
                        && Math.abs(dx) < Qt.styleHints.startDragDistance
                        && Math.abs(dy) < Qt.styleHints.startDragDistance) {
                    return;
                }
                moveArea.moving = true;
                root.moveTo(moveArea.startedAt.x + dx, moveArea.startedAt.y + dy);
            }
        }
    }
    // A name in the title can be long: two lines, also for one without a
    // space in it. What is cut after those, hovering it gives back.
    header: Label {
        id: titleLabel
        objectName: "dialogTitle"
        textFormat: Text.PlainText
        text: root.title
        visible: text.length > 0
        color: Theme.text
        font.pointSize: Theme.fontMedium
        wrapMode: Text.Wrap
        maximumLineCount: 2
        elide: Text.ElideRight
        leftPadding: Theme.cardPadding
        rightPadding: Theme.cardPadding
        topPadding: Theme.cardPadding

        HoverHandler { id: titleHover }
        // Not while the dialog is dragged by it.
        ToolTip.visible: titleHover.hovered && titleLabel.truncated && !moveArea.pressed
        ToolTip.delay: 400
        ToolTip.text: root.title
    }

    // Every Seabass dialog puts its buttons on the right, inset from the
    // edge. Enforced here rather than left to each footer, so a derived
    // dialog that supplies its own DialogButtonBox cannot quietly get it
    // wrong -- and several did: the buttons sat flush against the
    // dialog's right border with the frame drawn right up against them.
    //
    // The padding is applied alongside the alignment because they are
    // the same decision. Aligning right without insetting just moves the
    // problem to the other edge.
    function alignFooter() {
        if (!root.footer) {
            return;
        }
        if (root.footer.alignment !== undefined) {
            root.footer.alignment = Qt.AlignRight | Qt.AlignVCenter;
        }
        // The frame above is the dialog's one background; a style that
        // paints the button row as a band of its own would split it.
        // Hidden rather than replaced: assigning null (or another item)
        // orphans the style's background, whose own bindings to its parent
        // then throw on every layout pass (Fusion does exactly that).
        if (root.footer.background) {
            root.footer.background.visible = false;
        }
        if (root.footer.rightPadding !== undefined) {
            // The same right margin as the text above them.
            root.footer.rightPadding = root.rightPadding;
            root.footer.bottomPadding = Theme.scaled(16);
            // A little above them too, so the buttons read as separate
            // from the message rather than as the end of it.
            root.footer.topPadding = Theme.scaled(8);
        }
    }
    onFooterChanged: { root.alignFooter(); root.wireFooterKeys(); }
    Component.onCompleted: { root.alignFooter(); root.wireFooterKeys(); }

    // --- Keyboard: every dialog answers the same way ---
    //
    // Return presses the selected button, Left/Right move the selection,
    // Escape cancels (closePolicy, which for a Dialog is reject() -- the
    // same thing the Cancel button does, so a dialog dismissed either way
    // is indistinguishable to whatever is waiting on the answer).
    //
    // Selection IS keyboard focus, and the highlight follows it. If the
    // arrows moved focus without moving the highlight, the dialog would
    // be showing one answer while Return performed another.
    //
    // The keys are taken on the footer's BUTTONS, wired here once for
    // every dialog, never on the dialog itself: a dialog with a text
    // field in it (TypedConfirmDialog asks you to type a word) must let
    // Left/Right move the cursor, and a key the field takes never reaches
    // a button. On the buttons, not on the footer either: under every
    // style but Basic the DialogButtonBox's own list view takes the
    // arrows before the box sees them. Wired from here rather than
    // declared on each button, because each button declaring four
    // handlers is how several footers came to declare none (Browse's
    // playlist dialogs, the software-running and eject-held questions)
    // and their arrows went nowhere. A footer declaring them as well
    // would move the selection twice per press, so none does.
    property Item wiredFooter: null
    property var wiredButtons: []
    function wireFooterKeys() {
        const box = root.footer;
        if (!box || box.contentChildren === undefined) {
            return;
        }
        if (box !== root.wiredFooter) {
            root.wiredFooter = box;
            root.wiredButtons = [];
            root.hiddenButtonSpot = null;
            box.contentChildrenChanged.connect(root.wireFooterKeys);
            // Before the first frame of every opening.
            box.visibleChanged.connect(root.placeFooterButtons);
        }
        for (let i = 0; i < box.contentChildren.length; ++i) {
            const button = box.contentChildren[i];
            if (!button || button.Keys === undefined || root.wiredButtons.indexOf(button) >= 0) {
                continue;
            }
            root.wiredButtons.push(button);
            // Later, not in the middle of the box showing or hiding all of
            // its buttons.
            button.visibleChanged.connect(() => Qt.callLater(root.placeFooterButtons));
            // A footer declaring its default (`highlighted: true`) has it
            // remembered, and every button keeps to the remembered one
            // (markFooterDefault).
            if (button.highlighted === true && root.footerDefaultButton === null) {
                root.markFooterDefault(button);
            }
            button.highlightedChanged.connect(() => root.keepFooterDefault(button));
            root.keepFooterDefault(button);
            button.Keys.leftPressed.connect((event) => { root.moveFooterSelection(-1); event.accepted = true; });
            button.Keys.rightPressed.connect((event) => { root.moveFooterSelection(1); event.accepted = true; });
            button.Keys.returnPressed.connect((event) => { root.activateFooterSelection(); event.accepted = true; });
            button.Keys.enterPressed.connect((event) => { root.activateFooterSelection(); event.accepted = true; });
        }
    }

    // --- A hidden button leaves no gap ---
    //
    // The box counts every button it holds, shown or not, for its width,
    // and its list view keeps a hidden one's place and the spacing beside
    // it. So a hidden button is taken out of the box, and put back in its
    // declared place once it is shown. Meanwhile it is still a child of
    // the box, in a spot of its own: a focus scope, so that its `focus`
    // is not the dialog's, and visible, so that the button's own `visible`
    // can still be read.
    property Item hiddenButtonSpot: null
    property Component hiddenButtonSpotComponent: Component {
        FocusScope { opacity: 0 }
    }
    function footerIndexOf(button) {
        for (let i = 0; i < root.footer.count; ++i) {
            if (root.footer.itemAt(i) === button) {
                return i;
            }
        }
        return -1;
    }
    function placeFooterButtons() {
        const box = root.footer;
        // Not visible itself, it says nothing about its buttons: they all
        // read as hidden.
        if (!box || box !== root.wiredFooter || !box.visible) {
            return;
        }
        const focused = root.wiredButtons.find(button => button.visible && button.activeFocus);
        const gone = root.wiredButtons.find(button => !button.visible && button === root.keyboardItem);
        let changed = false;
        for (const button of root.wiredButtons) {
            const at = root.footerIndexOf(button);
            if (button.visible || at < 0) {
                continue;
            }
            if (!root.hiddenButtonSpot) {
                root.hiddenButtonSpot = root.hiddenButtonSpotComponent.createObject(box);
            }
            // takeItem leaves the button without a parent for a moment, even
            // one that has a new parent by then. Breeze's button background
            // asks its parent for the spacing, for buttons in a group, and
            // fails without one. A footer's are in none, so the answer is
            // settled here.
            if (button.background && button.background.zeroOrLessSpacing !== undefined) {
                button.background.zeroOrLessSpacing = false;
            }
            box.takeItem(at);
            button.parent = root.hiddenButtonSpot;
            changed = true;
        }
        // Back in the declared order; the box then sorts by role, as it did
        // at first, and keeps this order within a role.
        const shown = root.wiredButtons.filter(button => button.visible);
        if (shown.some(button => root.footerIndexOf(button) < 0)) {
            changed = true;
            shown.forEach((button, place) => {
                const at = root.footerIndexOf(button);
                if (at < 0) {
                    box.insertItem(place, button);
                    root.keepFooterDefault(button);
                } else if (at !== place) {
                    box.moveItem(at, place);
                }
            });
        }
        if (!changed) {
            return;
        }
        root.followFooterFocus(focused ?? root.footerDefaultButton);
        // That can pass the focus of a button hidden just now to the default
        // for a moment. It is not to stay there (onActiveFocusItemChanged).
        if (gone) {
            root.keyboardItem = gone;
        }
        if (focused) {
            // The box takes the focus from the button when it lays itself
            // out again (Qt 6.11): do that now, and give it back.
            box.ensurePolished();
            if (!focused.activeFocus) {
                root.focusFooterButton(focused);
            }
        }
    }

    function footerButtons() {
        const box = root.footer;
        if (!box || box.contentChildren === undefined) {
            return [];
        }
        const out = [];
        for (let i = 0; i < box.contentChildren.length; ++i) {
            const b = box.contentChildren[i];
            if (b && b.visible && b.enabled !== false) {
                out.push(b);
            }
        }
        return out;
    }

    // The button the keys act on: the one with the focus, or, while the
    // focus is elsewhere in the dialog (selected text), the default. -1
    // when neither is among the enabled, visible buttons.
    function footerSelectionIndex(list) {
        for (let i = 0; i < list.length; ++i) {
            if (list[i].activeFocus) {
                return i;
            }
        }
        return list.indexOf(root.footerDefaultButton);
    }

    // The footer's default: `target` highlighted, every other button not,
    // a disabled one included (Create Playlist marks OK before a name is
    // typed). Remembered, and put back whenever a button's highlight
    // changes behind it: since Qt 6.11 DialogButtonBox re-highlights its
    // buttons on every polish (a button joining, the alignment set, the
    // box shown) from a defaultButton of its own, so a highlight assigned
    // without that was wiped at the next layout. Its defaultButton is not
    // used instead: the box also hands that button the focus on every
    // polish, out of a text field the dialog asks to be typed in.
    // Assigned, not bound: a binding on `highlighted` is discarded too.
    property Item footerDefaultButton: null
    // The default the dialog gave itself, declared or marked by its own
    // code, as against one the arrows or the focus moved to. Every
    // opening starts from it again (resetFooterDefault).
    property Item footerOwnDefault: null
    function markFooterDefault(target, movedByTheUser) {
        if (movedByTheUser !== true) {
            root.footerOwnDefault = target;
        }
        root.footerDefaultButton = target;
        const box = root.footer;
        const buttons = box && box.contentChildren !== undefined ? box.contentChildren : [];
        for (let i = 0; i < buttons.length; ++i) {
            root.keepFooterDefault(buttons[i]);
        }
        root.keepFooterDefault(target);
    }
    function keepFooterDefault(button) {
        if (!button || button.highlighted === undefined || root.footerDefaultButton === null) {
            return;
        }
        const wanted = button === root.footerDefaultButton;
        if (button.highlighted !== wanted) {
            button.highlighted = wanted;
        }
    }

    // Before an opening: the default is the dialog's own again, not the
    // button the arrows were left on the last time. With no default of
    // its own no button is highlighted, and focusDefaultFooterButton()
    // takes the last one.
    function resetFooterDefault() {
        if (root.footerDefaultButton === root.footerOwnDefault) {
            return;
        }
        if (root.footerOwnDefault !== null) {
            root.markFooterDefault(root.footerOwnDefault);
            return;
        }
        root.footerDefaultButton = null;
        const box = root.footer;
        const buttons = box && box.contentChildren !== undefined ? box.contentChildren : [];
        for (let i = 0; i < buttons.length; ++i) {
            if (buttons[i] && buttons[i].highlighted === true) {
                buttons[i].highlighted = false;
            }
        }
    }

    function selectFooterButton(target) {
        root.markFooterDefault(target, true);
        root.focusFooterButton(target);
    }

    // Gives a footer button the focus, with the box's view following it
    // first (followFooterFocus).
    function focusFooterButton(target) {
        if (!target) {
            return;
        }
        root.followFooterFocus(target);
        target.forceActiveFocus();
    }

    // Moves the current item of the box's ListView (every style lays the
    // footer out in one) to `button`. The view is a focus scope that
    // hands the focus to its current item whenever it lays the box out
    // again; under the macOS button order that item was Cancel, so the
    // default lost the focus right after it had it and Return pressed
    // Cancel. Run for every way a button gets the focus (the keys, a
    // click, Tab) so a later layout (a button shown, disabled or given
    // another role) cannot move it. Nothing happens for an item that is
    // not one of the buttons.
    function followFooterFocus(button) {
        const box = root.footer;
        const view = box ? box.contentItem : null;
        const model = box ? box.contentModel : null;
        if (!button || !view || typeof view.currentIndex !== "number" || !model || typeof model.count !== "number") {
            return;
        }
        // Buttons just taken out or moved would reach the view at its next
        // frame only, and move its current item then, the focus with it
        // (Qt 6.8).
        if (typeof view.forceLayout === "function") {
            view.forceLayout();
        }
        for (let i = 0; i < model.count; ++i) {
            if (model.get(i) === button) {
                if (view.currentIndex !== i) {
                    view.currentIndex = i;
                }
                return;
            }
        }
    }

    function moveFooterSelection(delta) {
        const list = root.footerButtons();
        if (list.length < 2) {
            return;
        }
        const index = Math.max(0, root.footerSelectionIndex(list));
        root.selectFooterButton(list[(index + delta + list.length) % list.length]);
    }

    // Presses the focused button, or else the default if it can be
    // pressed. Never another button in its place: with the default
    // disabled (a form that cannot start yet) Return presses nothing.
    function activateFooterSelection() {
        const list = root.footerButtons();
        const index = root.footerSelectionIndex(list);
        if (index >= 0) {
            list[index].clicked();
        }
    }

    // Whatever the dialog marked as its default, so Return does the
    // expected thing the instant it opens without anyone having to click
    // into the dialog first.
    //
    // It runs once the entrance has finished. Someone quick has clicked
    // into a field, or is selecting text, by then: the focus stays there,
    // or the letters they type next go to the button (#237).
    property bool focusSettled: true
    function focusDefaultFooterButton() {
        const picked = !root.focusSettled && root.bodyFocusPicked();
        root.focusSettled = true;
        const list = root.footerButtons();
        for (let i = 0; i < list.length; ++i) {
            if (list[i].highlighted) {
                if (!picked) {
                    root.focusFooterButton(list[i]);
                }
                return;
            }
        }
        // Nothing marked as default: take the LAST button rather than the
        // first. Every footer here declares the affirmative action first
        // and the way out last, so the last one is the safe answer, and a
        // dialog that failed to mark a default must not hand Return to
        // the destructive button by accident.
        if (list.length > 0) {
            // A dialog that marked a default of its own keeps it, even
            // while that button cannot be pressed (acceptEnabled: false
            // at opening): no other button is made the default in its
            // place, so once it can be pressed it is the default again
            // and Return takes it. The focus is left alone as well: with
            // the default unable to be pressed, Return must press
            // nothing, not the fallback.
            if (root.footerOwnDefault !== null && list.indexOf(root.footerOwnDefault) < 0) {
                return;
            }
            if (picked) {
                root.markFooterDefault(list[list.length - 1], true);
                return;
            }
            root.selectFooterButton(list[list.length - 1]);
        }
    }
    // A popup opened again hands the focus back to what had it last. Not
    // here, all the way up, as a field can sit in a focus scope of its own
    // (a SpinBox): what has the focus during the entrance was put there
    // since.
    property Item lastFocusItem: null
    // The outermost of them: the item itself can be gone by then (a row
    // of a list filled anew), and the list around it still has its focus.
    property Item lastFocusTop: null
    function forgetLastFocus() {
        const popupItem = root.contentItem.parent;
        if (root.holdsInDialog(root.lastFocusItem)) {
            for (let at = root.lastFocusItem; at && at !== popupItem; at = at.parent) {
                at.focus = false;
            }
        }
        if (root.lastFocusTop) {
            root.lastFocusTop.focus = false;
        }
        root.lastFocusItem = null;
        root.lastFocusTop = null;
    }
    // Whether the person has put the focus in the body since the dialog
    // began to open. Text that was only clicked does not count.
    function bodyFocusPicked() {
        const item = contentRow.Window.activeFocusItem;
        if (!item || !root.holdsInDialog(item)
                || (root.isReadOnlyText(item) && !item.held && item.selectedText.length === 0)) {
            return false;
        }
        for (let at = item; at; at = at.parent) {
            if (at === contentRow) {
                return true;
            }
        }
        return false;
    }
    // A derived dialog that declares an onOpened (or an onAboutToShow) of
    // its own runs it as well as this one: a handler in the deriving file
    // does not replace the one here (tst_DialogPlacement checks both).
    onOpened: Qt.callLater(root.focusDefaultFooterButton)
    // The window's message card holds its time while a dialog is up
    // (ToastHost, #546).
    onVisibleChanged: root.visible ? WindowToast.modalOpened(root) : WindowToast.modalClosed(root)
    Component.onDestruction: WindowToast.modalClosed(root)

    // As tall as the body, up to what the window has room for; the rest
    // scrolls. Bound here for every dialog: the desktop style gives a
    // dialog a content item of its own and keeps the content height from
    // when the dialog was made, so a text set later ran over the buttons.
    contentHeight: root.bodyRoom > 0 ? Math.min(contentRow.implicitHeight, root.bodyRoom) : contentRow.implicitHeight

    // How tall the body can be in this window before it scrolls, and how
    // much of that the message above the dialog's own content takes: for
    // a list that is to have what is left.
    readonly property real bodyRoom: {
        const margin = Math.max(root.margins, Theme.tightSpacing);
        const around = root.topPadding + root.bottomPadding + 2 * root.spacing
            + (root.header ? root.header.implicitHeight : 0) + (root.footer ? root.footer.implicitHeight : 0);
        return Math.floor((root.parent ? root.parent.height : 0) - 2 * margin - around);
    }
    readonly property real extraContentTop: extraColumn.y

    // The keyboard on a control under the fold brings it into view. Not
    // for a click: the control would move away under the pointer.
    function scrollToItem(item) {
        if (!item || !scroller.interactive || item.focusReason === undefined
                || item.focusReason === Qt.MouseFocusReason) {
            return;
        }
        for (let up = item; up !== contentRow; up = up.parent) {
            if (!up) {
                return;
            }
        }
        const top = item.mapToItem(contentRow, 0, 0).y;
        const least = top + item.height - scroller.height;
        scroller.contentY = Math.min(top, Math.max(least, scroller.contentY));
    }

    // --- Keyboard while text in the dialog has the focus ---
    //
    // Selectable text takes the focus when it is pressed. The dialog keeps
    // the last item inside it that had the focus and is not read-only text
    // (a button, a field, a check box, a list): keyboardItem. A press and
    // release on text that leaves nothing selected gives the focus back to
    // it, or, with none still shown and enabled, to the footer's default,
    // so a click on the text above a field (Type X to confirm) leaves the
    // typing where it was. A release that leaves text selected keeps the
    // focus on the text, so Ctrl+C copies it; a later plain click that
    // clears the selection hands the focus back as above.
    //
    // Both are read from the window's focus item, not from the texts
    // themselves: whatever text a dialog shows, declared with it or made
    // while it is open (a list's rows, a part that appears), is seen the
    // moment it takes the focus, with nothing to connect per text.
    //
    // A key the focused text leaves unaccepted comes up to the content
    // below. There Return and Enter press the footer's default if it can
    // be pressed, and nothing otherwise; Left and Right move the footer's
    // selection, as they do on the buttons. Keys with Ctrl, Alt or Meta,
    // and Shift with the arrows, are left alone. Nothing typed is passed
    // on: a click on the field types into it again. Keys a field leaves
    // unaccepted (Return, Left at its start) are not taken here: the
    // field is not read-only.
    property Item keyboardItem: null
    property Item heldText: null
    function isReadOnlyText(item) {
        return item !== null && item !== undefined && item.readOnly === true;
    }
    // Whether `item` is the footer or a part of it that is not inside
    // one of its content children (its buttons).
    function isFooterFrame(item) {
        const box = root.footer;
        if (!box || box.contentChildren === undefined) {
            return false;
        }
        let inFooter = false;
        for (let at = item; at && !inFooter; at = at.parent) {
            inFooter = at === box;
        }
        if (!inFooter) {
            return false;
        }
        for (let i = 0; i < box.contentChildren.length; ++i) {
            for (let at = item; at && at !== box; at = at.parent) {
                if (at === box.contentChildren[i]) {
                    return false;
                }
            }
        }
        return true;
    }
    // Whether the focus is in this dialog and on nothing the person put it
    // on: on the dialog itself, around its buttons, or left on one that is
    // hidden or disabled by now. Not while another dialog on top of this
    // one has it.
    function focusIsIdle() {
        const item = contentRow.Window.activeFocusItem;
        if (!item) {
            return false;
        }
        return item === root.contentItem.parent || root.isFooterFrame(item)
            || (root.holdsInDialog(item) && (!item.visible || !item.enabled));
    }
    function holdsInDialog(item) {
        for (let at = item; at; at = at.parent) {
            if (at === contentRow || (root.footer !== null && at === root.footer)) {
                return true;
            }
        }
        return false;
    }
    Connections {
        target: contentRow.Window
        function onActiveFocusItemChanged() {
            const item = contentRow.Window.activeFocusItem;
            if (!item || !root.holdsInDialog(item)) {
                return;
            }
            root.lastFocusItem = item;
            root.followFooterFocus(item);
            const popupItem = root.contentItem.parent;
            for (let at = item; at && at !== popupItem; at = at.parent) {
                if (at.focus) {
                    root.lastFocusTop = at;
                }
            }
            if (!root.isReadOnlyText(item)) {
                // In the footer only a button is remembered: when a
                // focused button is disabled or hidden the focus falls
                // to a part of the box around the buttons, which no key
                // acts on. The focus is left there until a click on
                // text hands it on (settleTextFocus): taking it away at
                // once would put Return on the default the moment a
                // button the user was on went away under them.
                // Not when the button is still there to be pressed: then
                // the box only laid itself out again, which it also does
                // once a hidden button is taken out of it, and the button
                // gets the focus back.
                if (!root.isFooterFrame(item)) {
                    root.keyboardItem = item;
                } else if (root.footerButtons().indexOf(root.keyboardItem) >= 0) {
                    Qt.callLater(root.giveFocusBack);
                }
                Qt.callLater(root.scrollToItem, item);
            } else if (item.held !== undefined) {
                root.heldText = item;
            }
        }
    }
    Connections {
        target: root.heldText
        function onHeldChanged() {
            const text = root.heldText;
            if (text && !text.held) {
                root.settleTextFocus(text);
            }
        }
    }
    function giveFocusBack() {
        if (root.isFooterFrame(contentRow.Window.activeFocusItem)
                && root.footerButtons().indexOf(root.keyboardItem) >= 0) {
            root.focusFooterButton(root.keyboardItem);
        }
    }
    function settleTextFocus(text) {
        if (!text.activeFocus || text.selectedText.length > 0) {
            return;
        }
        const item = root.keyboardItem;
        if (item && item.visible && item.enabled !== false && root.holdsInDialog(item)) {
            // As by the mouse: the click must not scroll the body.
            item.forceActiveFocus(Qt.MouseFocusReason);
            return;
        }
        // The item that had the keyboard cannot take it (a footer
        // button or a control in the body, disabled or hidden): the
        // default takes it if it can be pressed. No other button is made the default in its place, so with the
        // default disabled the text keeps the focus and Return presses
        // nothing.
        const fallback = root.footerDefaultButton;
        if (fallback && root.footerButtons().indexOf(fallback) >= 0) {
            fallback.forceActiveFocus(Qt.MouseFocusReason);
        }
    }
    function handleTextKey(event) {
        if (!root.isReadOnlyText(contentRow.Window.activeFocusItem)
                || (event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier))) {
            return;
        }
        switch (event.key) {
        case Qt.Key_Return:
        case Qt.Key_Enter:
            root.activateFooterSelection();
            event.accepted = true;
            return;
        case Qt.Key_Left:
        case Qt.Key_Right:
            if (event.modifiers & Qt.ShiftModifier) {
                return;
            }
            root.moveFooterSelection(event.key === Qt.Key_Left ? -1 : 1);
            event.accepted = true;
            return;
        }
    }

    Flickable {
        id: scroller
        objectName: "seabassDialogScroller"
        // The scroll bar sits in the dialog's padding, so the body is as
        // wide with it as without.
        readonly property real gutter: Math.min(root.rightPadding, 12)
        anchors.fill: parent
        anchors.rightMargin: -scroller.gutter
        contentWidth: width
        contentHeight: contentRow.implicitHeight
        // Off while everything fits, so a press on an empty part still
        // reaches the area the dialog is moved by.
        interactive: contentHeight > height + 1
        clip: interactive
        boundsBehavior: Flickable.StopAtBounds
        ScrollBar.vertical: BigScrollBar {}

        RowLayout {
            id: contentRow
            objectName: "seabassDialogContent"
            width: scroller.width - scroller.gutter
            spacing: 14
            Keys.onPressed: (event) => root.handleTextKey(event)

            Rectangle {
                objectName: "severityBadge"
                visible: root.showBadge
                Layout.alignment: Qt.AlignTop
                Layout.preferredWidth: Theme.iconSizeSmall
                Layout.preferredHeight: Theme.iconSizeSmall
                radius: width / 2
                color: Qt.rgba(root.severityColor.r, root.severityColor.g, root.severityColor.b, 0.14)
                border.width: 1
                border.color: Qt.rgba(root.severityColor.r, root.severityColor.g, root.severityColor.b, 0.45)

                Label {
                    textFormat: Text.PlainText
                    anchors.centerIn: parent
                    text: root.severityGlyph
                    color: root.severityColor
                    font.bold: true
                    font.pointSize: Theme.fontMedium
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 8

                // Selectable, both: a message is often the string someone
                // needs to quote back, and Label cannot be selected.
                SelectableText {
                    objectName: root.messageObjectName
                    Layout.fillWidth: true
                    visible: root.headline.length > 0
                    text: root.headline
                    color: Theme.text
                    wrapMode: TextEdit.WordWrap
                }

                SelectableText {
                    objectName: root.detailObjectName
                    visible: root.detailText.length > 0
                    text: root.detailText
                    color: Theme.textMuted
                    font.pointSize: Theme.fontSmall
                }

                ColumnLayout {
                    id: extraColumn
                    Layout.fillWidth: true
                    spacing: 8
                }

                SeabassCheckBox {
                    id: dontAskBox
                    objectName: "dontAskCheckBox"
                    visible: root.dontAskVisible
                    text: "Do not ask again"
                    font.pointSize: Theme.fontSmall
                }
            }
        }
    }
}
