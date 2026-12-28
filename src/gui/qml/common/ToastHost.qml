// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// The window's one message card (#546, design A): what a page did, or did
// not do, said in the lower right corner of the window for a moment. Every
// page says it here (WindowToast.say, Main.qml's sayDone), so a message
// for a page that was just left still shows, and two pages never draw two.
//
// It fills the window's content item and takes nothing itself: only the
// card takes the pointer. Dialogs are in the window's overlay, above it.
// While a popup that has the page's Save button in it is open (the zoomed
// waveform, a hot cue's name, #498), the card is there too, so a save made
// from it is seen.
//
// say(text, options), options all optional:
//   kind: "done" (as drawn: green, thumbs-up), "warning" (what did not
//         happen or needs a hand: amber, the warning sign) or "info" (a
//         notice that is neither); only the circle, its icon and the time
//         line change with it.
//   title, line: the card's two lines. Without a title, `text` is the
//         title alone; with one, `text` is the second line unless `line`
//         is given.
//   tag: a name to take it off the card again with forget(tag), up or
//         waiting (a notice that a later event makes untrue).
//   savedTo: the catalog path a whole save went to. Where stickNameFor()
//         names the stick for certain, the title says "Saved to <stick>"
//         and `text` goes under it; a folder or a computer library is no
//         stick and keeps `text` as the title.
//
// Nothing pushes away what is up: a new message waits in one queue,
// warnings first, then in the order said. A text said again goes to the
// end of that order, also when it is up, so the last word is the last said. A done or an info gives way after 3 s when another
// waits; a warning keeps its own time. A warning stays 10 s, the others
// 6 s, and a long text longer (60 ms a character, up to 20 s). The pointer
// resting on the card, the keyboard on its close button or a modal dialog
// over the window holds it; a click on it, or its close button, sends it
// away.
Item {
    id: host

    // Where the card stands on: the top of whatever is at the foot of the
    // window (the background save bar, the player bar), in this item's
    // coordinates. The card moves with it.
    property real bottomEdge: host.height
    // The gap to the window's right edge and to bottomEdge.
    property real margin: Theme.scaled(20)
    // The stick a catalog path is on, named for certain, or "" (Main.qml).
    property var stickNameFor: null

    property int doneDuration: 6000
    property int warningDuration: 10000
    property int perCharacter: 60
    property int longestDuration: 20000
    // How long a done or an info stays up when another message waits.
    property int giveWayAfter: 3000

    // What is up, or was up last.
    readonly property bool showing: internal.shown
    readonly property string kind: internal.current.kind
    readonly property string title: internal.current.title
    readonly property string line: internal.current.line
    // The text it was said with, as given.
    property string text: ""
    readonly property int duration: internal.current.duration
    // What waits, in the order it comes up, and the first of it or null.
    readonly property var queue: internal.queue
    readonly property var waiting: internal.queue.length > 0 ? internal.queue[0] : null
    // The pointer on the card, the keyboard on its close button, or a
    // modal dialog over the window (WindowToast.modals) that is not the
    // popup the card is in.
    readonly property bool held: hover.hovered || closeButton.activeFocus || internal.underModal
    // The card, wherever it is (it moves into a raised popup, see place).
    readonly property Item cardItem: card
    signal dismissed()

    function durationFor(kind, text) {
        return Math.min(host.longestDuration,
                        Math.max(kind === "warning" ? host.warningDuration : host.doneDuration,
                                 host.perCharacter * text.length));
    }

    function messageFor(text, options) {
        const o = options || {};
        const kind = o.kind === "warning" || o.kind === "info" ? o.kind : "done";
        const said = String(text || "");
        let title = typeof o.title === "string" && o.title.length > 0 ? o.title : "";
        let line = typeof o.line === "string" ? o.line : "";
        if (title.length === 0 && kind === "done" && typeof o.savedTo === "string" && o.savedTo.length > 0
                && typeof host.stickNameFor === "function") {
            const stick = host.stickNameFor(o.savedTo);
            if (typeof stick === "string" && stick.length > 0) {
                title = "Saved to " + stick;
            }
        }
        if (title.length === 0) {
            title = said;
        } else if (line.length === 0 && title !== said) {
            line = said;
        }
        const whole = line.length > 0 ? title + "\n" + line : title;
        return {kind: kind, title: title, line: line, text: said, whole: whole,
                tag: typeof o.tag === "string" ? o.tag : "", duration: host.durationFor(kind, whole)};
    }

    function say(text, options) {
        const message = host.messageFor(text, options);
        if (!internal.shown) {
            internal.show(message);
            return;
        }
        // Said again: to the end, not dropped (and not twice in line).
        const queue = internal.queue.filter((m) => m.whole !== message.whole);
        if (message.kind === "warning") {
            const firstOther = queue.findIndex((m) => m.kind !== "warning");
            queue.splice(firstOther < 0 ? queue.length : firstOther, 0, message);
        } else {
            queue.push(message);
        }
        internal.queue = queue;
        internal.giveWayIfDue();
    }

    function dismiss() {
        if (!internal.shown) {
            return;
        }
        countdown.stop();
        host.dismissed();
        if (internal.queue.length > 0) {
            // The next one takes over the card that is up, in place.
            const queue = internal.queue.slice();
            const next = queue.shift();
            internal.queue = queue;
            internal.show(next);
        } else {
            internal.shown = false;
            // Space on the X keeps its focus while disabled; the next
            // message would give it the active focus back and be held.
            closeButton.focus = false;
        }
    }

    // Takes what was said with this tag off the card: waiting, or up (the
    // next one then takes over, as when it is dismissed).
    function forget(tag) {
        if (typeof tag !== "string" || tag.length === 0) {
            return;
        }
        if (internal.queue.some((m) => m.tag === tag)) {
            internal.queue = internal.queue.filter((m) => m.tag !== tag);
        }
        if (internal.shown && internal.current.tag === tag) {
            host.dismiss();
        }
    }

    // Nothing up and nothing waiting, at once and without a word: for a
    // test that starts over with the same window.
    function clear() {
        countdown.stop();
        internal.queue = [];
        internal.shown = false;
        internal.current = {kind: "done", title: "", line: "", text: "", whole: "", duration: 0};
        host.text = "";
    }

    QtObject {
        id: internal
        property bool shown: false
        property var current: ({kind: "done", title: "", line: "", text: "", whole: "", duration: 0})
        property var queue: []
        // A modal dialog over the window, other than the popup the card is
        // in (it is seen there).
        readonly property bool underModal: {
            const inside = host.place !== host ? host.place.popup : null;
            return WindowToast.modals.some((p) => p !== inside && p.visible);
        }
        // A done or an info that has been up its giveWayAfter, counted
        // while not held, goes for what waits; never while held (the
        // text would change under the pointer, and a click close it unread).
        function giveWayIfDue() {
            if (internal.shown && !host.held && internal.queue.length > 0 && internal.current.kind !== "warning"
                    && (1 - internal.remaining) * internal.current.duration >= host.giveWayAfter) {
                host.dismiss();
            }
        }
        function show(message) {
            internal.current = message;
            host.text = message.text;
            if (!internal.shown) {
                // Rises into place from a little below, each time it comes.
                card.rise = Theme.scaled(16);
            }
            internal.shown = true;
            card.Accessible.announce(message.whole);
            countdown.restart();
            if (host.held) {
                countdown.pause();
            }
        }
        // The circle's colour and icon, and the time line's colour.
        readonly property color mark: internal.current.kind === "warning" ? Theme.warnIcon
            : internal.current.kind === "info" ? Theme.accent : Theme.good
        readonly property string icon: internal.current.kind === "warning" ? "dialog-warning"
            : internal.current.kind === "info" ? "dialog-information" : "thumbs-up"
        // 1 at show(), 0 when the card goes: the time line, and the card's
        // clock.
        property real remaining: 1
        onRemainingChanged: {
            // Not the animation's finished(): a restart stops it first.
            if (internal.remaining <= 0 && internal.shown) {
                host.dismiss();
            } else {
                internal.giveWayIfDue();
            }
        }
    }

    NumberAnimation {
        id: countdown
        target: internal
        property: "remaining"
        from: 1
        to: 0
        duration: internal.current.duration
    }

    onHeldChanged: {
        if (!countdown.running) {
            return;
        }
        if (host.held) {
            countdown.pause();
        } else {
            countdown.resume();
            internal.giveWayIfDue();
        }
    }

    // A popup with the page's Save in it (OpenWaveform.savePlace, #498),
    // open in this window: the card goes into it, above the popup.
    readonly property Item place: {
        const raised = OpenWaveform.savePlace;
        return raised && raised.window && raised.window === host.Overlay.overlay ? raised : host;
    }

    // Where the card is in this item, before stepping clear of progress.
    readonly property real cardX: host.width - host.margin - card.width
    readonly property real cardY: host.bottomEdge - host.margin - card.height

    // Never over an operation's progress (#122): a save's message comes up
    // as the page reads the stick again. Where its place covers a progress
    // area (ProgressAreas), it steps to the nearest place above or below
    // that covers none, above first, and never below bottomEdge. A page's
    // floating Save button that is up counts as such a place too.
    readonly property real clearance: {
        const areas = ProgressAreas.items.concat(ProgressAreas.saveButtons);
        if (areas.length === 0) {
            return 0;
        }
        const top = host.cardY;
        const left = host.cardX;
        const right = left + card.width;
        const h = card.height;
        const room = host.bottomEdge;
        const gap = Theme.sectionSpacing;
        const ownWindow = host.Window.window;
        const blocks = [];
        for (const area of areas) {
            // x and y read here so the binding follows the area as it moves.
            if (!area.visible || area.width <= 0 || area.height <= 0 || !isFinite(area.x + area.y)
                    || area.Window.window !== ownWindow) {
                continue;
            }
            const r = area.mapToItem(host, 0, 0, area.width, area.height);
            if (r.x < right && left < r.x + r.width) {
                blocks.push({top: r.y, bottom: r.y + r.height});
            }
        }
        const free = (y) => blocks.every((b) => y + h <= b.top || y >= b.bottom);
        if (free(top)) {
            return 0;
        }
        let best = null;
        for (const b of blocks) {
            for (const y of [b.top - gap - h, b.bottom + gap]) {
                if (y < 0 || y + h > room || !free(y)) {
                    continue;
                }
                if (best === null || Math.abs(y - top) < Math.abs(best - top)
                        || (Math.abs(y - top) === Math.abs(best - top) && y < best)) {
                    best = y;
                }
            }
        }
        return best === null ? 0 : best - top;
    }

    Item {
        id: card
        objectName: "toastCard"
        parent: host.place
        // In the place's own coordinates; the raised place lies over the
        // whole window, as this item does.
        readonly property point at: {
            const p = host.place;
            const y = host.cardY + host.clearance;
            return p === host ? Qt.point(host.cardX, y) : host.mapToItem(p, host.cardX, y);
        }
        x: Theme.snap(card.at.x)
        // Placed by its bottom edge: a taller message grows the card
        // upwards at once, its bottom staying on its line, and only the
        // line itself glides.
        property real bottomLine: card.at.y + card.height
        y: Theme.snap(card.bottomLine - card.height)
        z: 1100
        width: Math.max(0, Math.min(Theme.scaled(380), host.width - 2 * host.margin))
        height: Math.max(Theme.scaled(42), content.implicitHeight) + 2 * Theme.cardPadding
        visible: opacity > 0
        // A glide, not a jump, when a bar comes or goes under a card that
        // is up; none while it is hidden.
        Behavior on bottomLine {
            enabled: card.visible && internal.shown
            NumberAnimation { duration: 2 * Theme.shortTransitionDuration; easing.type: Easing.OutCubic }
        }

        Accessible.role: Accessible.AlertMessage
        Accessible.name: internal.current.whole
        Accessible.ignored: !internal.shown

        // How far below its place it still is: a short rise as it comes.
        property real rise: 0
        opacity: 0
        transform: Translate { y: card.rise }
        states: State {
            name: "shown"
            when: internal.shown
            PropertyChanges { card.opacity: 1; card.rise: 0 }
        }
        transitions: [
            Transition {
                to: "shown"
                NumberAnimation {
                    properties: "opacity,rise"
                    duration: 2 * Theme.shortTransitionDuration
                    easing.type: Easing.OutCubic
                }
            },
            Transition {
                from: "shown"
                // It fades where it is, and is put back below only then.
                SequentialAnimation {
                    NumberAnimation {
                        property: "opacity"
                        duration: Theme.departureTransitionDuration
                        easing.type: Easing.InCubic
                    }
                    PropertyAction { target: card; property: "rise" }
                }
            }
        ]

        HoverHandler {
            id: hover
        }

        // A soft shadow under it, as stacked rounded rectangles: a wide one
        // well below, a tight one just under (MultiEffect draws nothing in
        // software rendering).
        Repeater {
            model: 8
            Rectangle {
                required property int index
                readonly property real grow: Theme.scaled(2 * (index + 1))
                x: -grow
                y: Theme.scaled(12) - grow
                width: card.width + 2 * grow
                height: card.height + 2 * grow
                radius: Theme.popupRadius + grow
                color: Theme.toastShadow
                opacity: 0.6 / 8
            }
        }
        Repeater {
            model: 3
            Rectangle {
                required property int index
                readonly property real grow: Theme.scaled(index + 1)
                x: -grow
                y: Theme.scaled(2) - grow
                width: card.width + 2 * grow
                height: card.height + 2 * grow
                radius: Theme.popupRadius + grow
                color: Theme.toastShadow
                opacity: 0.5 / 3
            }
        }

        Rectangle {
            objectName: "toastGround"
            anchors.fill: parent
            color: Theme.toastGround
            border.width: 1
            border.color: Theme.toastBorder
            radius: Theme.popupRadius
        }

        // A click on the card is the card's: a MouseArea takes the press,
        // so nothing under it hears it (a TapHandler only shares it, and a
        // tap handler under the card, a list's empty part, took it too).
        MouseArea {
            objectName: "toastClickArea"
            anchors.fill: parent
            // While it fades too: a double click's second click is the
            // card's, not the row's under it.
            enabled: card.visible
            acceptedButtons: Qt.LeftButton | Qt.RightButton | Qt.MiddleButton
            onClicked: host.dismiss()
        }

        RowLayout {
            id: content
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            anchors.leftMargin: Theme.cardPadding
            anchors.rightMargin: Theme.cardPadding
            spacing: Theme.sectionSpacing

            Rectangle {
                objectName: "toastMark"
                Layout.alignment: Qt.AlignVCenter
                implicitWidth: Theme.scaled(42)
                implicitHeight: Theme.scaled(42)
                radius: width / 2
                color: internal.mark
                SeabassIcon {
                    objectName: "toastIcon"
                    anchors.centerIn: parent
                    iconName: internal.icon
                    size: Theme.scaled(26)
                    color: Theme.accentInk
                }
                // SeabassIcon paints the whole icon one colour, the glyph
                // inside it too: drawn again on top in the mark's colour,
                // so a warning still reads "!" and a notice "i".
                Label {
                    objectName: "toastGlyph"
                    anchors.centerIn: parent
                    anchors.verticalCenterOffset: internal.current.kind === "warning" ? Theme.scaled(3) : 0
                    visible: internal.current.kind !== "done"
                    text: internal.current.kind === "warning" ? "!" : "i"
                    color: internal.mark
                    font.pixelSize: Theme.scaled(16)
                    font.weight: Font.Bold
                    textFormat: Text.PlainText
                    Accessible.ignored: true
                }
            }
            ColumnLayout {
                Layout.fillWidth: true
                Layout.alignment: Qt.AlignVCenter
                spacing: 0
                Label {
                    objectName: "toastTitle"
                    Layout.fillWidth: true
                    text: internal.current.title
                    // It may hold a comment or a name read from the stick.
                    textFormat: Text.PlainText
                    wrapMode: Text.Wrap
                    color: Theme.toastTitle
                    font.pointSize: Theme.fontMedium
                    font.weight: Font.DemiBold
                }
                Label {
                    objectName: "toastLine"
                    Layout.fillWidth: true
                    visible: text.length > 0
                    text: internal.current.line
                    textFormat: Text.PlainText
                    wrapMode: Text.Wrap
                    color: Theme.toastLine
                    font.pointSize: Theme.fontNormal
                }
            }
            IconToolButton {
                id: closeButton
                objectName: "toastCloseButton"
                // A click on it leaves the focus where it is (a text field).
                focusPolicy: Qt.TabFocus
                Layout.alignment: Qt.AlignVCenter
                iconName: "window-close"
                iconSize: Theme.scaled(16)
                iconColor: Theme.toastLine
                enabled: internal.shown
                Accessible.name: "Close"
                onClicked: host.dismiss()
            }
        }

        // The time left, along the bottom edge, running down. Inset from the
        // corners so it stays inside the rounding.
        Rectangle {
            objectName: "toastTimeLine"
            readonly property real inset: Theme.scaled(3)
            x: inset
            y: card.height - 1 - height
            height: Theme.scaled(3)
            width: Math.max(0, (card.width - 2 * inset) * internal.remaining)
            color: internal.mark
        }
    }
}
