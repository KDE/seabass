// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Progress of work that goes on beside what the person is doing: one
// line and a thin bar at the edge of a pane, never in the way. A click
// opens it into a panel with room to read: the steps of the work with
// their counts, what is in hand right now by name, what was done last,
// and Cancel. Its button top right makes it the strip again, so it may
// take the room. With opensOnStart every run starts as the panel, the
// keyboard on it, and the strip is what it is minimised to (#207); a
// minimise is not remembered for the next run.
//
// By keyboard it is one stop in the Tab order while it shows: Return,
// Enter or Space open and close it, Escape minimises it, and once open
// Tab goes on to its buttons. When the panel is minimised, or the work
// ends, with the keyboard on it, the keyboard goes back to where it was
// before (or to focusFallback when that is gone or hidden), not with the
// strip out of sight.
Rectangle {
    id: root

    // Shown while this is true.
    property bool running: false
    // One line for the closed strip, e.g. "Reading 12 of 40 files".
    property string summary: ""
    // Of the step in hand; total 0 for one that cannot count ahead.
    property real done: 0
    property real total: 0
    // A line under what is in hand, e.g. the file done last; "" for none.
    property string detail: ""
    // Off for work that never has one: the open panel then keeps no room
    // for it.
    property bool hasDetail: true
    // The summary on as many lines as it takes rather than cut off with
    // "...": for a line that says how a job ended, and what next (#371).
    property bool wrapsSummary: false
    // What is in hand right now, a line each: "Analysing a.mp3".
    property var activity: []
    // A line of small print at the foot of the open panel; "" for none.
    property string note: ""
    // The steps of the work, in order: [{label, state, count}], state
    // one of "done", "now", "later"; count ("3 of 20") may be missing.
    property var steps: []
    // The steps beside each other, for a panel that is wide and low.
    property bool stepsInARow: false
    readonly property int stepNow: root.steps.findIndex(step => step.state === "now")
    onStepNowChanged: Qt.callLater(activityView.followStep)
    onExpandedChanged: Qt.callLater(activityView.followStep)
    property bool expanded: false
    // How high the open panel is, whatever it says: the steps and the lines
    // of what is in hand scroll in the room the rest leaves them. A page
    // sets it by the room it has, never by what is in the panel.
    property real openHeight: Theme.scaled(280)
    // Neither steps nor anything in hand by name: work that has only its
    // line and its bar, as the copy of a save. compactHeight is how high
    // the open panel has to be then, with what waits its turn.
    readonly property bool compact: root.steps.length === 0 && root.activity.length === 0
    readonly property real compactHeight: {
        const gap = Theme.tightSpacing;
        return 2 * gap + titleRow.implicitHeight + gap + bar.implicitHeight
            + (root.waiting.length > 0 ? gap + activityLines.implicitHeight : 0)
            + (detailLine.visible ? gap + detailLine.implicitHeight : 0)
            + 2 * gap + Math.max(footRow.implicitHeight, cancelButton.visible ? cancelButton.implicitHeight : 0);
    }
    // How high it has to be for that many lines, steps and what is in hand
    // together, to show without scrolling. For a page that knows how many
    // there can be at most: of the fonts only, so it is the same for the
    // whole run.
    function heightForLines(lines) {
        const line = Math.ceil(activityMetrics.height);
        const gap = Theme.tightSpacing;
        // The rule between the steps and the lines: a gap, itself, a gap.
        const shown = lines * (line + gap) + gap + 1;
        // Two lines of small print at the foot.
        const foot = gap + Math.max(cancelButton.implicitHeight, 2 * line);
        return 2 * gap + titleRow.implicitHeight + gap + bar.implicitHeight + gap + shown
            + (root.hasDetail ? gap + line : 0) + gap + foot;
    }
    // Every run starts as the open panel, with the keyboard on it.
    property bool opensOnStart: false
    property bool cancellable: true
    // Buttons on the strip's own line, open or closed: [{key, text}], e.g.
    // "Show in Folder" once the work is done, with `enabled: false` for one
    // that shows but cannot be pressed now. actionTriggered(key) says which
    // was pressed. A button stays the same while the list keeps its length,
    // so the keyboard stays on it when its text changes.
    property var actions: []
    // The closed strip says "More": off for a line that is all there is
    // to say, as the result of work that has ended.
    property bool offersMore: true
    // The summary is a link (titleClicked), e.g. to the page of the work.
    property bool titleOpens: false
    signal titleClicked()
    // What waits its turn after the work in hand, a row each in the open
    // panel with a button that takes it out: [{key, text}].
    // waitingDropped(key) says which.
    property var waiting: []

    // Where the keyboard goes when the work ends with it here and the
    // item it came from is gone or hidden: the page, say.
    property Item focusFallback: null

    signal cancelRequested()
    signal actionTriggered(string key)
    signal waitingDropped(string key)

    // The panel, with the keyboard on it (so Escape minimises it).
    function open() {
        root.expanded = true;
        root.takeKeyboard();
    }
    function takeKeyboard() {
        if (root.running && root.expanded && root.visible && !root.activeFocus) {
            root.forceActiveFocus();
            root.tookKeyboard = true;
        }
    }
    // The panel took the keyboard itself (it started, or a click opened
    // it): minimised, it gives it back. Brought here by Tab, it stays.
    property bool tookKeyboard: false
    // The strip, and the keyboard back where it was if the panel took it.
    function minimise() {
        // The keyboard first: the button it may be on hides with the panel.
        if (root.tookKeyboard) {
            root.tookKeyboard = false;
            root.handFocusBack();
        }
        root.expanded = false;
    }
    function handFocusBack() {
        if (!root.keyboardHere) {
            return;
        }
        root.keyboardHere = false;
        // Chosen first: letting go below moves the keyboard to a scope
        // around the strip, which would count as where it was before.
        const back = root.focusBefore !== null && root.focusBefore.visible ? root.focusBefore : root.focusFallback;
        // Let go of it first: the scopes the strip is in would give it
        // back to the strip otherwise.
        const inHand = root.Window.activeFocusItem;
        if (inHand !== null && root.holds(inHand)) {
            inHand.focus = false;
        }
        root.focus = false;
        if (back !== null) {
            back.forceActiveFocus();
        }
    }
    function holds(item) {
        for (let at = item; at !== null; at = at.parent) {
            if (at === root) {
                return true;
            }
        }
        return false;
    }
    // The item the keyboard was on before it came here, and whether it is
    // here: kept while the work runs, so that once it ends (and the strip
    // hides, which takes the keyboard from it) it can be handed back.
    property Item focusBefore: null
    property bool keyboardHere: false
    Connections {
        target: root.Window.window
        function onActiveFocusItemChanged() {
            // root is null while the page is torn down.
            if (!root || !root.running) {
                return;
            }
            const item = root.Window.activeFocusItem;
            root.keyboardHere = item !== null && root.holds(item);
            if (item !== null && !root.keyboardHere) {
                root.focusBefore = item;
            }
        }
    }

    activeFocusOnTab: root.running
    // To a screen reader: a button named by what runs, which opens and
    // closes the steps.
    Accessible.role: Accessible.Button
    Accessible.name: root.summary
    Accessible.description: root.expanded ? qsTr("Showing the steps of the work. Press to close.")
                                          : qsTr("Press to show the steps of the work.")
    Accessible.onPressAction: root.expanded ? root.minimise() : root.open()
    Keys.onPressed: (event) => {
        if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter || event.key === Qt.Key_Space) {
            root.expanded = !root.expanded;
            event.accepted = true;
        } else if (event.key === Qt.Key_Escape && root.expanded) {
            root.minimise();
            event.accepted = true;
        } else if (root.expanded && activityView.interactive) {
            const line = activityMetrics.height + Theme.tightSpacing;
            const by = {[Qt.Key_Up]: -line, [Qt.Key_Down]: line,
                        [Qt.Key_PageUp]: -activityView.height, [Qt.Key_PageDown]: activityView.height,
                        [Qt.Key_Home]: -activityView.contentHeight, [Qt.Key_End]: activityView.contentHeight}[event.key];
            if (by !== undefined) {
                activityView.scrolledByHand = true;
                activityView.scrollTo(activityView.contentY + by);
                event.accepted = true;
            }
        }
    }

    visible: root.running
    implicitHeight: !root.running ? 0 : root.expanded ? root.openHeight : column.implicitHeight + 2 * Theme.tightSpacing
    color: Theme.surface
    // Open, it may reach over what is beside it: an edge of its own.
    border.color: Theme.borderSubtle
    border.width: root.expanded ? 1 : 0
    onRunningChanged: {
        if (root.running) {
            root.focusBefore = root.Window.activeFocusItem;
            root.keyboardHere = false;
            root.tookKeyboard = false;
            if (root.opensOnStart) {
                root.expanded = true;
                // Once the strip shows (visible follows running).
                Qt.callLater(root.takeKeyboard);
            }
            return;
        }
        root.expanded = false;
        root.handFocusBack();
    }

    Rectangle {
        anchors.top: parent.top
        width: parent.width
        height: 1
        color: Theme.borderSubtle
    }
    // Where the keyboard is.
    Rectangle {
        objectName: "passiveProgressFocusRing"
        anchors.fill: parent
        visible: root.activeFocus
        color: "transparent"
        border.color: Theme.accent
        border.width: 1
    }

    // Under the strip's buttons, over the rest: a click anywhere else
    // opens and closes the strip.
    MouseArea {
        objectName: "passiveProgressArea"
        anchors.fill: parent
        cursorShape: Qt.PointingHandCursor
        onClicked: root.expanded ? root.minimise() : root.open()
    }

    // Open, the lines of what is in hand take the room the others leave.
    ColumnLayout {
        id: column
        anchors.fill: parent
        anchors.leftMargin: Theme.rowSpacing
        anchors.rightMargin: Theme.rowSpacing
        anchors.topMargin: Theme.tightSpacing
        anchors.bottomMargin: Theme.tightSpacing
        spacing: Theme.tightSpacing

        RowLayout {
            id: titleRow
            Layout.fillWidth: true
            spacing: Theme.tightSpacing
            Label {
                textFormat: Text.PlainText
                id: summaryLabel
                objectName: "passiveProgressSummary"
                Layout.fillWidth: true
                text: root.summary
                wrapMode: root.wrapsSummary ? Text.WordWrap : Text.NoWrap
                elide: root.wrapsSummary ? Text.ElideNone : Text.ElideRight
                font.pointSize: root.expanded ? Theme.fontNormal : Theme.fontSmall
                font.bold: root.expanded
                font.underline: root.titleOpens && (titleArea.containsMouse || titleLink.activeFocus)
                color: Theme.text
                // The link, by mouse and by keyboard: a Tab stop of its own
                // after the strip, Return, Enter or Space follow it.
                Item {
                    id: titleLink
                    objectName: "passiveProgressTitleLink"
                    // Over the text only: beside it a click opens and closes.
                    width: Math.min(parent.width, summaryLabel.contentWidth)
                    height: parent.height
                    activeFocusOnTab: root.titleOpens && root.running
                    Accessible.role: Accessible.Link
                    Accessible.name: root.summary
                    Accessible.onPressAction: root.titleClicked()
                    Keys.onPressed: event => {
                        if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter || event.key === Qt.Key_Space) {
                            root.titleClicked();
                            event.accepted = true;
                        }
                    }
                    Rectangle {
                        objectName: "passiveProgressTitleFocusRing"
                        anchors.fill: parent
                        anchors.margins: -2
                        visible: titleLink.activeFocus
                        color: "transparent"
                        border.color: Theme.accent
                        border.width: 1
                        radius: 2
                    }
                    MouseArea {
                        id: titleArea
                        objectName: "passiveProgressTitleArea"
                        anchors.fill: parent
                        enabled: root.titleOpens
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: root.titleClicked()
                    }
                }
            }
            Label {
                textFormat: Text.PlainText
                objectName: "passiveProgressToggle"
                visible: !root.expanded && root.offersMore
                text: qsTr("More")
                font.pointSize: Theme.fontSmall
                color: Theme.accent
            }
            Repeater {
                model: root.actions.length
                delegate: Button {
                    id: actionButton
                    required property int index
                    readonly property var entry: root.actions[actionButton.index] ?? ({key: "", text: ""})
                    objectName: "passiveProgressAction_" + actionButton.entry.key
                    text: actionButton.entry.text
                    enabled: actionButton.entry.enabled !== false
                    font.pointSize: Theme.fontSmall
                    onClicked: root.actionTriggered(actionButton.entry.key)
                    Keys.onReturnPressed: event => { root.actionTriggered(actionButton.entry.key); event.accepted = true; }
                    Keys.onEnterPressed: event => { root.actionTriggered(actionButton.entry.key); event.accepted = true; }
                }
            }
            IconToolButton {
                objectName: "passiveProgressMinimise"
                visible: root.expanded
                iconName: "go-down"
                iconSize: Theme.scaled(16)
                text: qsTr("Minimise")
                ToolTip.visible: hovered
                ToolTip.text: text
                onClicked: root.minimise()
                Keys.onReturnPressed: event => { root.minimise(); event.accepted = true; }
                Keys.onEnterPressed: event => { root.minimise(); event.accepted = true; }
            }
        }
        ProgressTrack {
            id: bar
            objectName: "passiveProgressBar"
            Layout.fillWidth: true
            barHeight: root.expanded ? 8 : 6
            // As a share: a ProgressBar clamps its value to the range it
            // has at that moment, and done and total do not arrive at once.
            from: 0
            to: 1
            value: root.total > 0 ? Math.min(1, root.done / root.total) : 0
            indeterminate: root.total <= 0
        }
        // The steps, and what is in hand by name: as many lines as there
        // are, in the room there is. More than fit scroll.
        Flickable {
            id: activityView
            objectName: "passiveProgressActivity"
            function scrollTo(y) {
                contentY = Math.max(0, Math.min(y, contentHeight - height));
            }
            // The step in hand is kept in view until the person scrolls.
            property bool scrolledByHand: false
            onMovementStarted: scrolledByHand = true
            function followStep() {
                // activityView is null while the page is torn down.
                if (!activityView) {
                    return;
                }
                if (!root.expanded) {
                    scrolledByHand = false;
                    contentY = 0;
                    return;
                }
                const row = root.stepNow >= 0 ? stepRows.itemAt(root.stepNow) : null;
                if (row !== null && height > 0 && !scrolledByHand) {
                    // As little as shows it.
                    scrollTo(row.mapToItem(activityLines, 0, row.height).y - height);
                }
            }
            visible: root.expanded && (!root.compact || root.waiting.length > 0)
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            contentWidth: width
            contentHeight: activityLines.implicitHeight
            boundsBehavior: Flickable.StopAtBounds
            interactive: contentHeight > height
            function keepInRange() {
                scrollTo(contentY);
                Qt.callLater(activityView.followStep);
            }
            onContentHeightChanged: keepInRange()
            onHeightChanged: keepInRange()
            ScrollBar.vertical: ScrollBar {
                id: activityBar
                policy: activityView.interactive ? ScrollBar.AlwaysOn : ScrollBar.AlwaysOff
                onPressedChanged: activityView.scrolledByHand = true
            }
            ColumnLayout {
                id: activityLines
                width: activityView.width - (activityView.interactive ? activityBar.width + Theme.tightSpacing : 0)
                spacing: Theme.tightSpacing
                // A click on the lines closes the panel, as anywhere else on
                // it; where they all fit it reaches the area underneath.
                TapHandler {
                    enabled: activityView.interactive
                    onTapped: root.minimise()
                }
                GridLayout {
                    Layout.fillWidth: true
                    visible: root.steps.length > 0
                    columns: root.stepsInARow ? Math.max(1, root.steps.length) : 1
                    columnSpacing: Theme.rowSpacing
                    rowSpacing: Theme.tightSpacing
                    Repeater {
                        id: stepRows
                        model: root.expanded ? root.steps : []
                        delegate: RowLayout {
                            id: stepRow
                            required property var modelData
                            Layout.fillWidth: true
                            spacing: Theme.tightSpacing
                            Label {
                                textFormat: Text.PlainText
                                text: stepRow.modelData.state === "done" ? "✓" : stepRow.modelData.state === "now" ? "▸" : "·"
                                font.pointSize: Theme.fontSmall
                                color: stepRow.modelData.state === "later" ? Theme.textMuted : Theme.accent
                                Layout.preferredWidth: Theme.scaled(14)
                                // The marks come from different fonts, of different
                                // heights: one height for the row all the same.
                                Layout.preferredHeight: activityMetrics.height
                                verticalAlignment: Text.AlignVCenter
                                horizontalAlignment: Text.AlignHCenter
                            }
                            Label {
                                textFormat: Text.PlainText
                                objectName: "passiveProgressStep"
                                Layout.fillWidth: true
                                text: stepRow.modelData.label
                                elide: Text.ElideRight
                                font.pointSize: Theme.fontSmall
                                color: stepRow.modelData.state === "later" ? Theme.textMuted : Theme.text
                            }
                            Label {
                                textFormat: Text.PlainText
                                objectName: "passiveProgressStepCount"
                                visible: text.length > 0
                                text: stepRow.modelData.count ?? ""
                                font.pointSize: Theme.fontSmall
                                color: Theme.textMuted
                            }
                        }
                    }
                }
                Rectangle {
                    visible: root.expanded && !root.compact
                    Layout.fillWidth: true
                    Layout.topMargin: Theme.tightSpacing
                    implicitHeight: 1
                    color: Theme.borderSubtle
                }
                Repeater {
                    model: root.expanded ? root.activity : []
                    delegate: Label {
                        textFormat: Text.PlainText
                        required property string modelData
                        objectName: "passiveProgressActivityLine"
                        Layout.fillWidth: true
                        text: modelData
                        elide: Text.ElideMiddle
                        font.pointSize: Theme.fontSmall
                        color: Theme.text
                    }
                }
                Label {
                    textFormat: Text.PlainText
                    objectName: "passiveProgressWaitingHeading"
                    visible: root.expanded && root.waiting.length > 0
                    Layout.fillWidth: true
                    Layout.topMargin: Theme.tightSpacing
                    text: qsTr("Waiting their turn")
                    font.pointSize: Theme.fontSmall
                    color: Theme.textMuted
                }
                Repeater {
                    model: root.expanded ? root.waiting : []
                    delegate: RowLayout {
                        id: waitingRow
                        required property var modelData
                        Layout.fillWidth: true
                        spacing: Theme.tightSpacing
                        Label {
                            textFormat: Text.PlainText
                            objectName: "passiveProgressWaitingLine"
                            Layout.fillWidth: true
                            text: waitingRow.modelData.text
                            elide: Text.ElideMiddle
                            font.pointSize: Theme.fontSmall
                            color: Theme.text
                        }
                        Button {
                            objectName: "passiveProgressWaitingDrop_" + waitingRow.modelData.key
                            text: qsTr("Don't import")
                            font.pointSize: Theme.fontSmall
                            Accessible.name: qsTr("Don't import %1").arg(waitingRow.modelData.text)
                            onClicked: root.waitingDropped(waitingRow.modelData.key)
                            Keys.onReturnPressed: event => { root.waitingDropped(waitingRow.modelData.key); event.accepted = true; }
                            Keys.onEnterPressed: event => { root.waitingDropped(waitingRow.modelData.key); event.accepted = true; }
                        }
                    }
                }
            }
        }
        // Its line is kept while there is nothing to say, so nothing moves
        // when there is.
        Item {
            id: detailLine
            visible: root.expanded && root.hasDetail && (!root.compact || root.detail.length > 0)
            Layout.fillWidth: true
            implicitHeight: activityMetrics.height
            Label {
                textFormat: Text.PlainText
                objectName: "passiveProgressDetail"
                anchors.fill: parent
                visible: root.expanded && root.detail.length > 0
                text: root.detail
                elide: Text.ElideMiddle
                font.pointSize: Theme.fontSmall
                color: Theme.textMuted
            }
        }
        // The foot: the note, beside the room the Cancel button takes.
        RowLayout {
            id: footRow
            visible: root.expanded
            Layout.fillWidth: true
            Layout.topMargin: Theme.tightSpacing
            Layout.alignment: Qt.AlignBottom
            spacing: Theme.rowSpacing
            Label {
                textFormat: Text.PlainText
                objectName: "passiveProgressNote"
                Layout.fillWidth: true
                text: root.note
                wrapMode: Text.WordWrap
                font.pointSize: Theme.fontSmall
                color: Theme.textMuted
            }
            Item {
                implicitWidth: root.cancellable ? cancelButton.width : 0
                implicitHeight: root.cancellable ? cancelButton.height : 0
            }
        }
    }
    FontMetrics {
        id: activityMetrics
        font.pointSize: Theme.fontSmall
    }

    Button {
        id: cancelButton
        objectName: "passiveProgressCancel"
        visible: root.expanded && root.cancellable
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.rightMargin: Theme.rowSpacing
        anchors.bottomMargin: Theme.tightSpacing
        text: qsTr("Cancel")
        font.pointSize: Theme.fontSmall
        onClicked: root.cancelRequested()
        Keys.onReturnPressed: event => { root.cancelRequested(); event.accepted = true; }
        Keys.onEnterPressed: event => { root.cancelRequested(); event.accepted = true; }
    }
}
