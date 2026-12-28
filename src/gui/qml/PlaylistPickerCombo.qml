// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// A playlist-picker dropdown: name (elided) + right-aligned track count per
// row, same alternating-shading/hover/press/current-border idiom the rest
// of this app's row delegates use. Model is a plain array of {name, count}
// objects (index 0 is conventionally "All tracks", same as every other
// playlist picker here -- see e.g. ScanController's own playlistNames), the
// component doesn't care what index 0 means, that's a caller decision.
//
// Self-contained (its row delegate is inlined, not a separate shared
// PlaylistRowDelegate.qml) -- there isn't one in this branch to share yet.
// If a shared row delegate exists by the time this merges with other
// in-flight playlist-picker UI work, folding this one into it is a
// reasonable follow-up cleanup, not a redesign.
ComboBox {
    id: root
    // No local `model` property here -- ComboBox already declares one
    // (FINAL in Qt 6, so redeclaring it is a hard QML error, not just
    // shadowing); callers set the inherited one directly, same as they
    // would on a plain ComboBox.
    signal playlistPicked(int index, var modelData)

    // A tick box on every row (Beat Grids & Waveforms), as PlaylistListView
    // has them: checkStateOf(name) gives a row's state ("" for the row at
    // index 0, "All tracks"), read again when checkRevision moves; a click
    // on a box asks with playlistCheckToggled and leaves the popup open, so
    // several playlists can be ticked in one go; Space does the same for
    // the current row. A click on the name still picks the row, and one on
    // a box that is off does nothing.
    property bool checkable: false
    property var checkStateOf: name => Qt.Unchecked
    property var checkEnabledFor: name => true
    // Every box at once: off while what is ticked cannot change.
    property bool checksEnabled: true
    property int checkRevision: 0
    // Why a row's box is off, shown on it in place of its state: "" for
    // the box's own words.
    property var checkOffReason: name => ""
    signal playlistCheckToggled(string name, bool checked)
    // The name a row's box stands for: "" for "All tracks".
    function checkNameAt(index) {
        return index === 0 ? "" : root.textAt(index);
    }
    // Whether the box of the row at model index `index` can be ticked now.
    function checkEnabledAt(index) {
        return root.checkable && root.checksEnabled && root.checkRevision >= 0
            && root.checkEnabledFor(root.checkNameAt(index));
    }
    // A click on (or Space for) the box of a row in the popup, by its
    // place in shownRows: asks for all of its tracks ticked, or none when
    // all are. Nothing where the box is off.
    function toggleShown(place) {
        if (place < 0 || place >= root.shownRows.length) {
            return;
        }
        const index = root.shownRows[place];
        if (!root.checkEnabledAt(index)) {
            return;
        }
        const name = root.checkNameAt(index);
        root.playlistCheckToggled(name, root.checkStateOf(name) !== Qt.Checked);
    }

    textRole: "name"
    // A model whose entries carry a `thumbnail` (a playlist's small cover,
    // as ScanController.playlistThumbnails gives it) shows it on every
    // row, left of the name; one without shows none.
    readonly property bool showsThumbnails: {
        const entries = root.model;
        if (!entries || entries.length === undefined) {
            return false;
        }
        for (let i = 0; i < entries.length; ++i) {
            if (entries[i] && entries[i].thumbnail !== undefined) {
                return true;
            }
        }
        return false;
    }

    // Typing while the popup is open (Sebastian's long lists): keys that
    // follow each other within typeAheadInterval build a filter, the list
    // narrowed to the names holding the typed text (case folded) with the
    // first of them current; Backspace takes a letter off, Escape clears
    // the filter (a second Escape closes), Enter picks the current row.
    // After a pause the typing starts over, and a letter typed alone
    // jumps to the next name starting with it, as type-ahead does,
    // without narrowing anything. The filter goes when the popup closes.
    property int typeAheadInterval: 600
    // What has been typed, while it filters the list; "" when it does not.
    readonly property string typedFilter: typeAhead.filtering ? typeAhead.typed : ""
    // The rows the popup lists, as indices into the model, in its order.
    readonly property var shownRows: {
        const rows = [];
        const wanted = root.typedFilter.toLocaleLowerCase();
        for (let i = 0; i < root.count; ++i) {
            if (wanted.length === 0 || root.textAt(i).toLocaleLowerCase().includes(wanted)) {
                rows.push(i);
            }
        }
        return rows;
    }

    QtObject {
        id: typeAhead
        property string typed: ""
        // The typed text narrows the list: from its second letter on, and
        // still after Backspace takes it back to one.
        property bool filtering: false
        // The row current in the popup, as a place in shownRows.
        property int current: -1
        // A key moved the current row since the popup opened: it is shaded.
        property bool keyed: false

        function reset() {
            keyed = false;
            typed = "";
            filtering = false;
            pause.stop();
        }
        function key(text) {
            keyed = true;
            const fresh = !pause.running;
            pause.restart();
            if (fresh) {
                typed = text;
                filtering = false;
                jumpToInitial(text);
            } else {
                typed += text;
                filtering = true;
                current = root.shownRows.length > 0 ? 0 : -1;
            }
        }
        // The next name after the current row starting with `letter`,
        // round the list.
        function jumpToInitial(letter) {
            const wanted = letter.toLocaleLowerCase();
            const n = root.shownRows.length;
            for (let step = 1; step <= n; ++step) {
                const at = (current + step + n) % n;
                if (root.textAt(root.shownRows[at]).toLocaleLowerCase().startsWith(wanted)) {
                    current = at;
                    return;
                }
            }
        }
        function backspace() {
            if (typed.length === 0) {
                return;
            }
            pause.restart();
            typed = typed.slice(0, -1);
            if (typed.length === 0) {
                filtering = false;
            }
            current = root.shownRows.length > 0 ? 0 : -1;
        }
    }
    Timer {
        id: pause
        interval: root.typeAheadInterval
    }

    // The combo's field says what is typed while it filters the list,
    // above the popup, where the name picked shows otherwise.
    // The style cuts that name at its end: the whole of it on hover.
    TextMetrics {
        id: fieldName
        font: root.font
        text: root.currentText
    }
    // A HoverHandler, as the rows have: the ComboBox's own hovered follows the platform's "use hover effects"
    // hint, which is off under the offscreen platform on a Mac (and for a touch screen), and the name then
    // never showed whole.
    HoverHandler { id: fieldHover }
    ToolTip.visible: fieldHover.hovered && !root.popup.visible && fieldName.advanceWidth > root.contentItem.width
    ToolTip.delay: 400
    ToolTip.text: root.currentText
    displayText: root.typedFilter.length > 0 ? qsTr("Filter: %1").arg(root.typedFilter) : root.currentText

    function pickShown(place) {
        if (place < 0 || place >= root.shownRows.length) {
            return;
        }
        const index = root.shownRows[place];
        root.playlistPicked(index, root.model[index]);
        root.popup.close();
    }

    // Before the ComboBox's own handling, which would search by initial
    // and move its current index under the popup.
    Keys.priority: Keys.BeforeItem
    Keys.onPressed: event => {
        if (!root.popup.visible) {
            return;
        }
        if (event.key === Qt.Key_Escape) {
            if (typeAhead.typed.length > 0) {
                typeAhead.reset();
                typeAhead.current = Math.max(0, root.shownRows.indexOf(root.currentIndex));
                event.accepted = true;
            }
            return;  // a second Escape closes, as before
        }
        if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
            root.pickShown(typeAhead.current);
            event.accepted = true;
        } else if (event.key === Qt.Key_Space && root.checkable && !(pause.running && typeAhead.filtering)) {
            // With boxes on the rows, Space ticks the current row's box,
            // as it would a focused box; the letters still type ahead. A
            // Space in the middle of a name ("deep house") is typed: once
            // two letters filter the list and while the typing goes on.
            // After one letter it ticks the row that letter jumped to.
            root.toggleShown(typeAhead.current);
            typeAhead.keyed = true;
            event.accepted = true;
        } else if (event.key === Qt.Key_Backspace) {
            typeAhead.backspace();
            event.accepted = true;
        } else if (event.key === Qt.Key_Down || event.key === Qt.Key_Up) {
            typeAhead.keyed = true;
            const step = event.key === Qt.Key_Down ? 1 : -1;
            typeAhead.current = Math.max(0, Math.min(root.shownRows.length - 1, typeAhead.current + step));
            event.accepted = true;
        } else if (event.text.length > 0 && event.text.charCodeAt(0) >= 32
                   && !(event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier))) {
            typeAhead.key(event.text);
            event.accepted = true;
        }
    }

    // The popup's rows, its own: they list shownRows, indices into the
    // model, so the ComboBox's delegateModel (one row per model entry) is
    // not what they come from.
    Component {
        id: rowComponent
    Rectangle {
        id: rowRoot
        // The row's place in the popup's list, and the model entry it
        // shows (shownRows[place]).
        required property int index
        required property var modelData
        readonly property int sourceIndex: rowRoot.modelData
        readonly property var entry: root.model[rowRoot.sourceIndex]
        // Where the keys have put the current row since the popup opened.
        readonly property bool keyCurrent: typeAhead.keyed && rowRoot.index === typeAhead.current
        // The row's name, and its box (checkable only).
        readonly property string name: root.textAt(rowRoot.sourceIndex)
        readonly property int checkState: root.checkable && root.checkRevision >= 0
            ? root.checkStateOf(root.checkNameAt(rowRoot.sourceIndex)) : Qt.Unchecked
        readonly property bool checkEnabled: root.checkEnabledAt(rowRoot.sourceIndex)
        // The pointer is on the box. Read from the row: a box that is off
        // hears no hover of its own.
        readonly property bool overCheck: rowCheck.visible && rowHover.hovered
            && rowCheck.contains(rowCheck.mapFromItem(rowRoot, rowHover.point.position.x, rowHover.point.position.y))
        // A press on a box that is off: the row neither picks nor shades.
        property bool pressOnCheck: false
        // What the box shows, in words, and what a click does next, as
        // PlaylistListView's rows say it.
        readonly property string checkTooltip: {
            const why = rowRoot.checkEnabled ? "" : root.checkOffReason(root.checkNameAt(rowRoot.sourceIndex));
            if (why.length > 0) {
                return why;
            }
            const what = rowRoot.sourceIndex === 0 ? "tracks" : "tracks of this playlist";
            if (rowRoot.checkState === Qt.Checked) {
                return "All " + what + " are ticked. Click to untick them all.";
            }
            if (rowRoot.checkState === Qt.PartiallyChecked) {
                return "Some " + what + " are ticked. Click to tick them all.";
            }
            return "No " + what + " are ticked. Click to tick them all.";
        }

        // ListView.view first, then the item it was parented into, then
        // its own implicit width. The attached property is not always
        // there: these rows are built through a DelegateModel and handed
        // to a ListView this file owns, and under org.kde.desktop the
        // attachment came back null, which left every row 0 wide. A row
        // with no width still paints -- it has height and a background --
        // and simply cannot be clicked, which is how it was mistaken for
        // a popup in a window of its own (seabass#18).
        width: ListView.view ? ListView.view.width
                             : (parent ? parent.width : implicitWidth)
        height: 32

        color: rowMouseArea.pressed && !rowRoot.pressOnCheck ? Theme.rowPressed
            : rowHover.hovered || rowRoot.keyCurrent ? Theme.rowHover
            : (rowRoot.index % 2 === 0 ? Theme.rowEven : Theme.rowOdd)
        border.color: rowRoot.sourceIndex === root.currentIndex ? Theme.accent : "transparent"
        border.width: rowRoot.sourceIndex === root.currentIndex ? 2 : 0
        radius: rowRoot.sourceIndex === root.currentIndex ? 4 : 0

        // Not rowMouseArea's own hover: under org.kde.desktop a Label
        // carries a HoverHandler of its own, and the MouseArea under the
        // row's name never hears the pointer arrive.
        HoverHandler { id: rowHover }

        MouseArea {
            id: rowMouseArea
            anchors.fill: parent
            hoverEnabled: true
            // A click on a box that is off (a batch staged) is the box's,
            // not the row's: it neither picks, nor closes, nor shades.
            onPressed: mouse => {
                rowRoot.pressOnCheck = rowCheck.visible
                    && rowCheck.contains(rowCheck.mapFromItem(rowMouseArea, mouse.x, mouse.y));
            }
            onClicked: mouse => {
                if (!rowRoot.pressOnCheck) {
                    root.pickShown(rowRoot.index);
                }
            }
        }

        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: 8
            anchors.rightMargin: 8
            spacing: 6
            SeabassCheckBox {
                id: rowCheck
                objectName: "playlistRowCheck"
                visible: root.checkable
                Layout.alignment: Qt.AlignVCenter
                // Every side, not `padding`: a style that sets a side itself
                // (FluentWinUI3 does) wins over it.
                leftPadding: 0
                rightPadding: 0
                topPadding: 0
                bottomPadding: 0
                enabled: rowRoot.checkEnabled
                // The keys stay the combo's: a box clicked must not take
                // the focus from its type-ahead, Space and Enter.
                focusPolicy: Qt.NoFocus
                checkState: rowRoot.checkState
                ToolTip.visible: rowCheck.enabled ? rowCheck.hovered : rowRoot.overCheck
                ToolTip.delay: 400
                ToolTip.text: rowRoot.checkTooltip
                // The playlist it ticks, and how much of it is ticked.
                Accessible.name: rowRoot.name + ": " + (rowRoot.checkState === Qt.Checked ? "all tracks ticked"
                    : rowRoot.checkState === Qt.PartiallyChecked ? "some tracks ticked" : "no tracks ticked")
                onClicked: {
                    // The host's state decides; the click only asks.
                    rowCheck.checkState = Qt.binding(() => rowRoot.checkState);
                    root.toggleShown(rowRoot.index);
                }
            }
            PlaylistThumbnail {
                visible: root.showsThumbnails
                Layout.preferredWidth: implicitWidth
                Layout.preferredHeight: implicitHeight
                Layout.alignment: Qt.AlignVCenter
                source: rowRoot.entry && rowRoot.entry.thumbnail ? rowRoot.entry.thumbnail : ""
            }
            Label {
                textFormat: Text.PlainText
                id: rowName
                objectName: "pickerRowName"
                text: root.textAt(rowRoot.sourceIndex)
                // Theme's, like the count beside it: the style's palette
                // text is a light theme's on a Mac, dark on this popup.
                color: Theme.text
                Layout.fillWidth: true
                // Of two that read the same, the end says which is which
                // ("Techno/Peak Time (top level)", #324).
                elide: Text.ElideMiddle
                ToolTip.visible: rowName.truncated && rowHover.hovered && !rowRoot.overCheck
                ToolTip.delay: 400
                ToolTip.text: rowName.text
            }
            Label {
                textFormat: Text.PlainText
                text: rowRoot.entry && rowRoot.entry.count !== undefined ? rowRoot.entry.count : ""
                color: Qt.darker(Theme.textMuted, 1.3)
                font.pointSize: Theme.fontSmall
                horizontalAlignment: Text.AlignRight
            }
        }
    }
    }

    // The default popup doesn't size itself correctly against a custom
    // item delegate (a plain Rectangle, not an ItemDelegate the style
    // already knows how to measure) -- came out oversized with rows barely
    // visible inside it. Sizing it explicitly, the documented way to
    // customize a ComboBox popup: width matches the combo, height matches
    // the real row count up to a cap, with its own scrollbar past that.
    popup: Popup {
        id: popupRoot
        y: root.height
        width: root.width
        // + topPadding/bottomPadding: without them the popup's own
        // bounding box comes out `padding`-times-2 short of what the
        // ListView actually needs, so the last row's real geometry
        // (inside a ListView positioned at the padding-inset content
        // area) ends up partly below the popup's OWN outer bounds --
        // and a click there reads as "outside the popup" (closing it)
        // rather than reaching the row's MouseArea. Confirmed directly:
        // clicking the last row of a 3-row list closed the popup
        // instead of picking it, every time, before this.
        implicitHeight: Math.min(contentItem.implicitHeight, 320) + topPadding + bottomPadding
        // Every side named: FluentWinUI3, the Windows style, gives a Popup
        // 16 on each side itself, which `padding` alone does not reach (#230).
        padding: 1
        topPadding: 1
        bottomPadding: 1
        leftPadding: 1
        rightPadding: 1
        // Each opening starts on the playlist picked, unfiltered: the
        // filter went when the popup last closed.
        onAboutToShow: typeAhead.current = root.shownRows.indexOf(root.currentIndex)
        onClosed: typeAhead.reset()

        contentItem: ListView {
            clip: true
            implicitHeight: contentHeight
            // Width named rather than inherited. A Popup's contentItem is
            // given its width by the style, and the style Linux actually
            // ships does not give it one: under org.kde.desktop this
            // ListView came out 0 wide, so every row delegate bound to
            // ListView.view.width was 0 wide too. The rows were visible --
            // they have height and they paint -- and clicking one did
            // nothing at all, because there was nothing under the pointer
            // to click. That is the whole of what seabass#18 recorded as
            // "the popup must be a separate window": it is not, the rows
            // simply had no width.
            width: popupRoot.availableWidth
            // The rows shown (every one, or the typed filter's), built
            // from rowComponent; nothing while the popup is shut.
            model: root.popup.visible ? root.shownRows : null
            delegate: rowComponent
            currentIndex: typeAhead.current
            onCurrentIndexChanged: {
                if (currentIndex >= 0) {
                    positionViewAtIndex(currentIndex, ListView.Contain);
                }
            }
            ScrollBar.vertical: BigScrollBar {}
        }
        background: Rectangle {
            color: Theme.surface
            border.color: Theme.border
            radius: Theme.cornerRadius
        }
    }
}
