// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// The hot cue pads under the zoomed waveform (#102): Q, then pads 1 to 8.
//
// A free pad pressed gets a cue at the time under the popup's line, as it was
// when the pad went down; a taken one jumps to its cue and is never
// overwritten. The keys 1 to 8 do what a click does. With Q on the cue goes to
// the nearest beat of the grid drawn, which `snapMs` says beforehand.
//
// The rest is in a pad's panel (its menu button, right click, long press, Menu
// key): name and colour, Move Here, Clear, Set in Every Library, Take Back. A
// click on a pad's name edits it in place. Ctrl+1 to 8 moves a cue as Move
// Here does, and Delete clears the pad last used, which has a ring.
//
// `cuePads` (CuePadController) holds the pads and the edits not saved. Without
// one, on every page but Browse Library, the pads show the player's cues and
// only jump.
RowLayout {
    id: root
    objectName: "cuePadBar"

    // The PlaybackController.
    required property var player
    property var cuePads: null
    // AppSettingsController, which keeps Q. Without it Q is this bar's own.
    property var settings: null
    // The popup is open.
    property bool active: true
    // The time under the line, on the player's timeline.
    property real lineMs: 0
    // The track is loaded and no other side of it is on its way in.
    property bool ready: true
    // The waveform was thrown by hand and the player goes where it stops.
    property bool seeksSoon: false
    // Why no cue is set in what the popup shows, empty where one can be.
    property string viewOnlyText: ""

    readonly property string elsewhereText: "Open this track in Browse Library to set hot cues."
    readonly property string loadingText: "The track is still loading. Press again in a moment."
    readonly property string noGridText: "This track has no beat grid, so there is nothing to snap to. Cues go exactly "
        + "under the line."

    // ---- The status line, drawn by the popup -------------------------

    // What this bar has to say of the last press.
    property string note: ""
    readonly property string standingText: root.cuePads
        ? (root.viewOnlyText.length > 0 ? root.viewOnlyText : root.cuePads.statusText || "") : ""
    readonly property string leftAloneText: root.shownPads.map((pad) => pad.leftAlone).filter((text) => text.length > 0)
        .join(" ")
    readonly property string unsavedText: root.cuePads ? root.cuePads.unsavedText || "" : ""
    readonly property string statusText: root.note.length > 0 ? root.note
        : root.cuePads && (root.cuePads.message || "").length > 0 ? root.cuePads.message
        : root.standingText.length > 0 ? root.standingText
        : root.leftAloneText.length > 0 ? root.leftAloneText : root.unsavedText
    // Only the count of edits, which is no problem.
    readonly property bool statusIsCalm: root.statusText === root.unsavedText
    // About the longest the line usually has to say: its room is kept, so
    // that the waveform stays where it is when there is something to say.
    readonly property string roomFor: root.cuePads
        ? "Seabass could not read where this MP3 starts, so it does not know the exact place for a cue. "
          + "The file may be damaged. Replace it with a good copy, then play another track and this one again."
        : root.elsewhereText

    // ---- Which track --------------------------------------------------

    property string fileShown: ""
    function showTrack() {
        const p = root.player;
        const file = root.active && p && p.hasTrack === true ? p.currentFilePath || "" : "";
        if (file !== root.fileShown) {
            // A menu, a name being typed and the ring were another track's.
            root.fileShown = file;
            root.note = "";
            root.currentPad = root.focusedPad();
            if (root.active && ((padPanel.visible && padPanel.nameChanged) || (nameEdit.visible && nameField.changed))) {
                root.note = "Another track is loaded now, so the name was not kept.";
            }
            padPanel.leave();
            nameField.text = nameField.before;
            nameEdit.close();
        }
        if (root.active && root.cuePads && p && p.hasTrack === true) {
            root.cuePads.showTrack(p.currentFormat || "", p.currentLibraryPath || "", p.currentSourceId || "",
                                   p.currentFilePath || "", p.title || "");
        }
    }
    onActiveChanged: {
        root.showTrack();
        if (!root.active && root.cuePads) {
            root.cuePads.clearMessage();
        }
    }
    onCuePadsChanged: {
        root.note = "";
        root.showTrack();
    }
    onViewOnlyTextChanged: root.note = ""
    Component.onCompleted: root.showTrack()
    Connections {
        target: root.active ? root.player : null
        ignoreUnknownSignals: true
        function onTrackChanged() { root.showTrack(); }
    }

    // ---- What the pads show -------------------------------------------

    readonly property var shownPads: {
        const p = root.player;
        const cues = {};
        for (const cue of (p && p.cues) || []) {
            // The first of a pad is the one the player jumps to.
            if (cue.kind === "hot" && cues[cue.hotCueNumber] === undefined) {
                cues[cue.hotCueNumber] = cue;
            }
        }
        const held = (root.cuePads && root.cuePads.pads) || [];
        const state = root.cuePads ? root.cuePads.state : "none";
        const out = [];
        for (let number = 1; number <= 8; ++number) {
            out.push(root.shownPad(held[number - 1], cues[number], state));
        }
        return out;
    }
    function shownPad(held, cue, state) {
        // The colour of the cue's flag in the waveform: `color` as Theme has it.
        const pad = {state: "free", name: "", color: Theme.cueColor(null), positionMs: -1,
                     chosenColor: "", known: false, isNew: !!held && held.isNew === true, canEdit: false, differs: false, unsaved: !!held && held.unsaved === true,
                     change: (held && held.change) || "", libraries: [], refusal: "",
                     pair: false, pairText: "", canSplit: false, loopTo: 0, noFreeText: "",
                     moveLoopRefusal: "", keepHotRefusal: "", keepLoopRefusal: "",
                     leftAlone: (held && held.leftAlone) || "", inPlayer: cue !== undefined,
                     // The pads are of cues; Engine keeps loops beside them.
                     loopBeside: !!held && held.state !== "loop" && !!cue && cue.isLoop === true};
        if (held && held.state !== "unknown") {
            pad.known = true;
            pad.state = held.state;
            pad.name = held.name || "";
            pad.color = Theme.cueColor(held);
            pad.positionMs = held.positionMs;
            pad.canEdit = held.canEdit === true;
            pad.differs = held.differs === true;
            pad.chosenColor = held.ownColor === true ? "" : held.color || "";
            pad.libraries = held.libraries || [];
            pad.refusal = held.refusal || "";
            pad.pair = held.pair === true;
            pad.pairText = held.pairText || "";
            pad.canSplit = held.canSplit === true;
            pad.loopTo = held.loopTo || 0;
            pad.noFreeText = held.noFreeText || "";
            pad.moveLoopRefusal = held.moveLoopRefusal || "";
            pad.keepHotRefusal = held.keepHotRefusal || "";
            pad.keepLoopRefusal = held.keepLoopRefusal || "";
            return pad;
        }
        // The stick is not read: the player's cue is shown while it is read,
        // or where it never is. A pad that could not be read is not free, and
        // the player may still have its cue of before.
        if (state === "failed" || (state === "reading" && !cue)) {
            pad.state = "unknown";
        } else if (cue) {
            pad.state = cue.isLoop === true ? "loop" : "taken";
            pad.name = cue.comment || "";
            pad.color = Theme.cueColor(cue);
            pad.positionMs = cue.positionMs;
        }
        return pad;
    }
    function holdsCue(pad) {
        return pad.state === "taken" || pad.state === "elsewhere" || pad.state === "loop";
    }
    // Pads that only jump are not dimmed for it where they have a cue; those
    // the stick will not let change are.
    function isDimmed(pad) {
        if (pad.state === "unknown") {
            return true;
        }
        if (!root.cuePads) {
            return !root.holdsCue(pad);
        }
        return root.standingText.length > 0 || (!pad.canEdit && pad.state !== "loop");
    }
    function toolTipOf(number, pad) {
        const lines = ["Hot cue " + number + (pad.name.length > 0 ? ": " + pad.name : "")];
        if (pad.unsaved) {
            lines.push("Not saved yet: " + pad.change);
        } else if (pad.state === "free" && pad.canEdit && root.viewOnlyText.length === 0) {
            lines[0] = "Set hot cue " + number + " under the line";
        }
        return lines.concat(root.holdsCue(pad) ? pad.libraries : [],
                            [pad.loopBeside && pad.known ? "Engine has a loop on this pad as well. It stays." : "",
                             pad.refusal, pad.leftAlone])
            .filter((line) => line.length > 0).join("\n");
    }

    // ---- Q --------------------------------------------------------------

    property bool localSnap: true
    readonly property bool snaps: root.settings ? root.settings.snapCuesToBeat !== false : root.localSnap
    readonly property bool hasGrid: !!root.player && root.player.hasDrawnBeats === true
    readonly property string gridText: "the beats of "
        + (root.player && root.player.currentFormat === "engine" ? "Engine"
           : FormatLabels.label((root.player && root.player.currentFormat) || "")) + "'s grid"
    // The beat a cue would go to, or -1: before the first beat, after the last
    // and without a grid the place stays as it is.
    function beatAt(ms) {
        if (!root.snaps || !root.hasGrid || typeof root.player.nearestBeat !== "function") {
            return -1;
        }
        const beat = root.player.nearestBeat(ms);
        return beat === undefined || beat === null ? -1 : beat;
    }
    // Shown on the waveform while a cue can be set there.
    readonly property real snapMs: root.active && root.ready && root.cuePads && root.cuePads.canEdit === true
        && root.viewOnlyText.length === 0 ? root.beatAt(root.lineMs) : -1
    function toggleSnap() {
        root.note = "";
        if (!root.hasGrid) {
            root.note = root.noGridText;
        } else if (root.settings) {
            root.settings.snapCuesToBeat = !root.snaps;
        } else {
            root.localSnap = !root.localSnap;
        }
    }

    // ---- A press ----------------------------------------------------------

    // Where a pad pressed now puts its cue.
    function placeNow() {
        const beat = root.beatAt(root.lineMs);
        return {ms: beat >= 0 ? beat : root.lineMs, track: root.player.trackSerial, moving: root.seeksSoon};
    }
    // Whether a pad can be used, the place being of the track still loaded.
    function begin(number, place) {
        root.note = "";
        if (root.cuePads) {
            root.cuePads.clearMessage();
        }
        if (!root.ready) {
            root.note = root.loadingText;
            return false;
        }
        if (place.track !== root.player.trackSerial) {
            return false;   // another track since the pad went down
        }
        root.use(number);
        return true;
    }
    // Whether a cue can be edited now; the status line says why not.
    function editable(moving) {
        if (!root.cuePads) {
            root.note = root.elsewhereText;
        } else if (moving && root.standingText.length === 0) {
            root.note = "The waveform is still moving. Press again when it has stopped.";
        }
        return !!root.cuePads && root.standingText.length === 0 && !moving;
    }
    function press(number, place) {
        if (!root.begin(number, place)) {
            return;
        }
        const pad = root.shownPads[number - 1];
        if (root.holdsCue(pad) || pad.state === "unknown") {
            if (root.jump(number, pad) || root.holdsCue(pad)) {
                return;
            }
        }
        if (root.editable(place.moving)) {
            root.cuePads.setAt(number, place.ms);
        }
    }
    function move(number, place) {
        if (root.begin(number, place) && root.editable(place.moving)) {
            root.cuePads.moveTo(number, place.ms);
        }
    }
    function clear(number) {
        if (root.begin(number, root.placeNow()) && root.editable(false)) {
            root.cuePads.clear(number);
        }
    }
    // A pad with a hot cue and a loop (#516): "move", "hot" or "loop".
    function split(number, how) {
        if (root.begin(number, root.placeNow()) && root.editable(false)) {
            if (how === "move") {
                root.cuePads.moveLoop(number);
            } else if (how === "hot") {
                root.cuePads.keepHotCue(number);
            } else {
                root.cuePads.keepLoop(number);
            }
        }
    }

    // The pad last used, 0 for none yet: the one with the ring.
    property int currentPad: 0
    function use(number) {
        root.currentPad = number;
        const focused = root.focusedPad();
        if (focused > 0 && focused !== number) {
            // The keyboard goes along.
            padRepeater.itemAt(number - 1).forceActiveFocus(Qt.TabFocusReason);
        }
    }
    function focusedPad() {
        for (let i = 0; i < padRepeater.count; ++i) {
            const item = padRepeater.itemAt(i);
            if (item && item.activeFocus) {
                return i + 1;
            }
        }
        return 0;
    }

    function jump(number, pad) {
        const p = root.player;
        if (pad.inPlayer || !pad.known || pad.positionMs < 0) {
            return p.jumpToHotCue(number);
        }
        // Only another library has it. Cues are held on rekordbox's timeline
        // and the player is on Engine's, whichever library plays.
        const moved = p.cuesOnGridTimeline("engine", p.currentFilePath || "", [{positionMs: pad.positionMs}]);
        p.seek(Math.round(moved[0].positionMs));
        return true;
    }

    readonly property bool keysActive: root.active && !nameEdit.visible && !padPanel.visible
        && !(root.Window.activeFocusItem && root.Window.activeFocusItem.hasOwnProperty("cursorPosition"))
    HotCueShortcuts {
        playbackController: root.player
        active: root.keysActive
        repeats: false
        press: (number) => root.press(number, root.placeNow())
    }
    HotCueShortcuts {
        playbackController: root.player
        active: root.keysActive
        repeats: false
        modifier: "Ctrl+"
        press: (number) => root.move(number, root.placeNow())
    }
    Shortcut {
        // A Mac's Delete key is Backspace.
        sequences: ["Delete", "Backspace"]
        autoRepeat: false
        enabled: root.keysActive && root.currentPad > 0
        onActivated: root.clear(root.currentPad)
    }
    Shortcut {
        sequences: ["Menu", "Shift+F10"]
        autoRepeat: false
        enabled: root.keysActive && root.currentPad > 0
        onActivated: root.openMenu(root.currentPad, root.placeNow())
    }

    spacing: Theme.tightSpacing

    AbstractButton {
        id: snapButton
        objectName: "cueSnapButton"
        Layout.alignment: Qt.AlignTop
        implicitWidth: Theme.iconSizeNormal
        implicitHeight: Theme.iconSizeNormal
        hoverEnabled: true
        focusPolicy: Qt.TabFocus
        text: "Q"
        readonly property bool on: root.snaps && root.hasGrid
        readonly property string toolTipText: !root.hasGrid ? root.noGridText
            : root.snaps ? "Snaps to " + root.gridText
            : "Cues go exactly under the line. Click to snap to " + root.gridText
        Accessible.role: Accessible.CheckBox
        Accessible.name: "Snap to the beat"
        Accessible.checkable: true
        Accessible.checked: snapButton.on
        Accessible.description: snapButton.toolTipText
        onClicked: root.toggleSnap()
        Keys.onReturnPressed: root.toggleSnap()
        Keys.onEnterPressed: root.toggleSnap()
        contentItem: Label {
            textFormat: Text.PlainText
            text: snapButton.text
            font.bold: true
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            color: snapButton.on ? Theme.accentInk : Theme.text
            opacity: root.hasGrid ? 1 : 0.45
        }
        background: Rectangle {
            objectName: "cueSnapGround"
            radius: Theme.scaled(4)
            opacity: root.hasGrid ? 1 : 0.45
            color: snapButton.on ? Theme.accent : snapButton.hovered ? Theme.rowHover : "transparent"
            border.width: Math.max(1, Theme.snap(snapButton.visualFocus ? 2 : 1))
            border.color: snapButton.visualFocus ? Theme.text : snapButton.on ? Theme.accent : Theme.border
        }
        HoverHandler { id: snapHover }
        ToolTip.visible: snapHover.hovered
        ToolTip.delay: 600
        ToolTip.text: snapButton.toolTipText
    }

    GridLayout {
        id: padGrid
        objectName: "cuePadGrid"
        Layout.fillWidth: true
        // One row, or two of four where the pads would be too narrow for a
        // name.
        columns: root.width - snapButton.implicitWidth - 8 * Theme.tightSpacing >= 8 * Theme.scaled(72) ? 8 : 4
        columnSpacing: Theme.tightSpacing
        rowSpacing: Theme.tightSpacing

        Repeater {
            id: padRepeater
            model: 8
            delegate: CuePad {
                id: padButton
                required property int index
                readonly property var pad: root.shownPads[padButton.index]
                // Where it was pressed, until it is let go.
                property var place: null
                objectName: "cuePad" + padButton.number
                Layout.fillWidth: true
                Layout.preferredWidth: Theme.scaled(64)
                Layout.minimumWidth: 0
                number: padButton.index + 1
                padState: padButton.pad.state
                name: padButton.pad.name
                cueColor: padButton.pad.color
                unsaved: padButton.pad.unsaved
                dimmed: root.isDimmed(padButton.pad)
                placeText: padButton.pad.positionMs >= 0 ? Theme.trackTime(padButton.pad.positionMs) : ""
                toolTipText: root.toolTipOf(padButton.number, padButton.pad)
                hasMenu: root.hasMenu(padButton.pad)
                nameEditable: !!root.cuePads && root.holdsCue(padButton.pad) && padButton.pad.canEdit
                    && root.refusalOf(padButton.pad).length === 0
                ringed: root.currentPad === padButton.number
                onActiveFocusChanged: {
                    if (padButton.activeFocus) {
                        root.currentPad = padButton.number;
                    }
                }
                onPressBegan: padButton.place = root.placeNow()
                onCanceled: padButton.place = null
                onActivated: {
                    const place = padButton.place || root.placeNow();
                    padButton.place = null;
                    root.press(padButton.number, place);
                }
                onMenuRequested: {
                    const place = padButton.place || root.placeNow();
                    padButton.place = null;
                    root.openMenu(padButton.number, place);
                }
                onNameEditRequested: root.editName(padButton.number)
            }
        }
    }

    // ---- The panel ----------------------------------------------------------

    // A free pad has nothing to change.
    function hasMenu(pad) {
        return !!root.cuePads && (pad.unsaved || root.holdsCue(pad));
    }
    // `place`: where Move Here goes, as it was at the press.
    function openMenu(number, place) {
        const pad = root.shownPads[number - 1];
        root.note = !root.cuePads && root.holdsCue(pad) ? root.elsewhereText : "";
        if (!root.hasMenu(pad)) {
            return;
        }
        root.cuePads.clearMessage();
        root.use(number);
        padPanel.number = number;
        padPanel.place = place;
        padPanel.openOver(padRepeater.itemAt(number - 1));
    }
    // "1:02.500", as the lines of the libraries.
    function exactTime(ms) {
        const whole = Math.max(0, Math.round(ms));
        return Theme.trackTime(whole) + "." + String(whole % 1000).padStart(3, "0");
    }
    // Move Here with the place as the libraries will have it. None while the
    // waveform still moves, nor for an MP3 whose start is not known.
    function moveText(place) {
        const at = place && !place.moving && root.player && typeof root.player.cuePositionAt === "function"
            ? root.player.cuePositionAt(place.ms) : undefined;
        return at === undefined || at === null ? "Move Here" : "Move Here (" + root.exactTime(at) + ")";
    }

    // Why the cue of a pad cannot be changed now.
    function refusalOf(pad) {
        return !root.ready ? root.loadingText : root.standingText.length > 0 ? root.standingText : pad.refusal;
    }

    CuePadPanel {
        id: padPanel
        // Where Move Here goes, as it was when the panel was asked for.
        property var place: null
        cuePads: root.cuePads
        pad: padPanel.number > 0 ? root.shownPads[padPanel.number - 1] : null
        holds: !!padPanel.pad && root.holdsCue(padPanel.pad)
        refusal: padPanel.holds ? root.refusalOf(padPanel.pad) : ""
        moveText: root.moveText(padPanel.place)
        onMoveAsked: root.move(padPanel.number, padPanel.place)
        onClearAsked: root.clear(padPanel.number)
        onSplitAsked: (how) => root.split(padPanel.number, how)
        onEverywhereAsked: {
            if (root.begin(padPanel.number, root.placeNow()) && root.editable(false)) {
                root.cuePads.setInEveryLibrary(padPanel.number);
            }
        }
        onNameLost: {
            if (root.note.length === 0 && (root.cuePads.message || "").length === 0) {
                root.note = "The name was not kept. " + padPanel.refusal;
            }
        }
        onTakeBackAsked: {
            root.note = "";
            root.cuePads.takeBack(padPanel.number);
        }
    }

    // ---- The name, on the pad itself -----------------------------------------

    function editName(number) {
        const item = padRepeater.itemAt(number - 1);
        if (!root.begin(number, root.placeNow()) || !root.editable(false)) {
            return;
        }
        nameEdit.number = number;
        nameEdit.parent = item.nameItem;
        nameField.begin(root.shownPads[number - 1].name);
        nameEdit.open();
    }
    Popup {
        id: nameEdit
        objectName: "cuePadNameEdit"
        property int number: 0
        // Where the page's Save button is while this is open.
        readonly property Item savePlace: SavePlace { popup: nameEdit }
        function keepName() {
            if (!nameField.changed) {
                return true;
            }
            // Refused, the status line says why.
            const kept = root.cuePads.rename(nameEdit.number, nameField.name);
            if (kept) {
                nameField.before = nameField.name;
            }
            return kept;
        }
        // Over the name, with room to type also where the pad has little.
        x: -nameField.leftPadding
        y: parent ? (parent.height - height) / 2 : 0
        width: Math.max(Theme.scaled(140), parent ? parent.width + 2 * nameField.leftPadding : 0)
        padding: 0
        topPadding: 0
        bottomPadding: 0
        leftPadding: 0
        rightPadding: 0
        margins: Theme.tightSpacing
        background: null
        enter: Transition {}
        exit: Transition {}
        // A click elsewhere keeps the name and does nothing else.
        modal: true
        dim: false
        focus: true
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        onOpened: nameField.forceActiveFocus()
        onAboutToShow: OpenWaveform.editor = nameEdit
        onAboutToHide: {
            OpenWaveform.leave(nameEdit);
            nameEdit.keepName();
        }
        Component.onDestruction: OpenWaveform.leave(nameEdit)
        contentItem: CuePadNameField {
            id: nameField
            objectName: "cuePadNameEditField"
            Accessible.name: "Name of hot cue " + nameEdit.number
            onKeepAsked: {
                if (nameEdit.keepName()) {
                    nameEdit.close();
                }
            }
            onGivenUp: nameEdit.close()
            popupItem: nameEdit.contentItem ? nameEdit.contentItem.parent : null
            onMovedOn: nameEdit.keepName()
        }
    }
}
