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
        ? "Seabass could not read where this MP3 starts, so it cannot put a cue at the same place in every library. "
          + "Export the track again from rekordbox, then scan the stick."
        : root.elsewhereText

    // ---- Which track --------------------------------------------------

    function showTrack() {
        root.note = "";
        const p = root.player;
        if (root.active && root.cuePads && p && p.hasTrack === true) {
            root.cuePads.showTrack(p.currentFormat || "", p.currentLibraryPath || "", p.currentSourceId || "",
                                   p.currentFilePath || "", p.title || "");
        }
    }
    onActiveChanged: {
        if (root.active) {
            root.showTrack();
            return;
        }
        root.note = "";
        padMenu.close();
        if (root.cuePads) {
            root.cuePads.clearMessage();
        }
    }
    onCuePadsChanged: root.showTrack()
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
        const pad = {state: "free", name: "", color: (held && held.defaultColor) || "#ffcc00", positionMs: -1,
                     known: false, canEdit: false, unsaved: !!held && held.unsaved === true,
                     change: (held && held.change) || "", libraries: [], refusal: "",
                     leftAlone: (held && held.leftAlone) || "", inPlayer: cue !== undefined};
        if (held && held.state !== "unknown") {
            pad.known = true;
            pad.state = held.state;
            pad.name = held.name || "";
            pad.color = held.color || pad.color;
            pad.positionMs = held.positionMs;
            pad.canEdit = held.canEdit === true;
            pad.libraries = held.libraries || [];
            pad.refusal = held.refusal || "";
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
            pad.color = cue.color || pad.color;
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
        return lines.concat(root.holdsCue(pad) ? pad.libraries : [], [pad.refusal, pad.leftAlone])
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
    function press(number, place) {
        const pad = root.shownPads[number - 1];
        root.note = "";
        if (root.cuePads) {
            root.cuePads.clearMessage();
        }
        if (!root.ready) {
            root.note = "The track is still loading. Press again in a moment.";
            return;
        }
        if (place.track !== root.player.trackSerial) {
            return;   // another track since the pad went down
        }
        if (root.holdsCue(pad) || pad.state === "unknown") {
            if (root.jump(number, pad) || root.holdsCue(pad)) {
                return;
            }
        }
        if (!root.cuePads) {
            root.note = root.elsewhereText;
        } else if (root.standingText.length > 0) {
            return;   // the status line says why already
        } else if (place.moving) {
            root.note = "The waveform is still moving. Press again when it has stopped.";
        } else {
            root.cuePads.setAt(number, place.ms);
        }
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

    HotCueShortcuts {
        playbackController: root.player
        active: root.active && !padMenu.visible
            && !(root.Window.activeFocusItem && root.Window.activeFocusItem.hasOwnProperty("cursorPosition"))
        repeats: false
        press: (number) => root.press(number, root.placeNow())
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
        columns: root.width - snapButton.implicitWidth - 8 * Theme.tightSpacing >= 8 * Theme.scaled(64) ? 8 : 4
        columnSpacing: Theme.tightSpacing
        rowSpacing: Theme.tightSpacing

        Repeater {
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
                hasMenu: !!root.cuePads && padButton.unsaved
                onPressBegan: padButton.place = root.placeNow()
                onCanceled: padButton.place = null
                onActivated: {
                    const place = padButton.place || root.placeNow();
                    padButton.place = null;
                    root.press(padButton.number, place);
                }
                onMenuRequested: {
                    if (padButton.hasMenu) {
                        padMenu.number = padButton.number;
                        padMenu.popup(padButton, 0, padButton.height);
                    }
                }
            }
        }
    }

    Menu {
        id: padMenu
        objectName: "cuePadMenu"
        property int number: 0
        // Not on a release: the one that ends a long press comes after it opened.
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        // No opening animation, as Browse's menus (Fluent's clips it).
        enter: Transition {}
        MenuItem {
            objectName: "cuePadTakeBack"
            text: "Take Back"
            onTriggered: {
                root.note = "";
                root.cuePads.takeBack(padMenu.number);
            }
        }
    }
}
