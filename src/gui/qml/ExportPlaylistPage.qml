// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Export Playlist to Another Stick (#347), from Browse's playlist menu:
// one playlist of the stick in hand (A) onto another stick (B), in A's
// order, into every library B has.
//
// The page first says what the export comes to: the tracks to copy, their
// size against B's free space, the tracks B has already, and what it
// cannot be sure of. Then it asks, as Sync Cue Points does, the choices
// side by side and nothing written until each is answered: a playlist of
// that name on B, a track on both sticks with other cues or another
// tempo, a track that cannot be matched with certainty. With every
// question answered the export is staged into B's edit session. One that
// makes a new playlist on B saves by itself then, in the background
// (LibraryEditSession::saveInBackground), its progress on this page; one
// that adds to a playlist B has waits for Save. Either way backup first,
// with Undo after. Nothing is written to A.
//
// Nothing saves by itself once the person turned away from it: on the way
// off the page, under a question about leaving, discarding or closing
// (heldBack), and after a discard, a save of their own or a pulled stick
// (waitsForSave).
Page {
    id: root
    objectName: "exportPlaylistPage"

    // A: the stick the playlist is on.
    required property string sourceLabel
    required property string sourceRekordboxPath
    required property string sourceEnginePath
    // The playlist, by its full path on A.
    required property string playlist
    // B: the stick it goes to.
    required property string targetLabel
    // What B is called on screen: its label, and where it is mounted when
    // another stick has the same one (ScanPage.exportSticks).
    property string targetName: root.targetLabel
    // B itself, known again if another stick takes its place.
    property string targetLibraryId: ""
    required property string targetRekordboxPath
    required property string targetEnginePath

    // A test hands in a stand-in; the page makes its own otherwise.
    property var controller: null
    readonly property var exporter: root.controller !== null ? root.controller : ownController

    readonly property var overview: root.exporter?.overview ?? ({})
    readonly property bool ready: root.overview.ready === true
    readonly property var rows: root.overview.rows ?? []
    readonly property bool idle: !(root.exporter?.busy ?? false) && !(editHost.session?.writing ?? false)

    // The export adds to a playlist B has, rather than making a new one.
    readonly property bool addsToExisting: root.overview.playlistExists === true
        && root.overview.existingChoice === "add"
    // A new playlist saves by itself as soon as the exporter says it may
    // (readyToSaveItself has the whole rule of what is staged) and nobody
    // is turning away from it (heldBack). Off, every export waits for Save.
    property bool savesNewPlaylists: true
    // Not now: the page is leaving or covered, or a question is open whose
    // answer may be no. Asked again once it is over.
    readonly property bool heldBack: root.StackView.status !== StackView.Active || editHost.askingAboutChanges
        || root.Window.window?.askingToClose === true
    // Not any more, for as long as the page is open: it saved once, or
    // tried to; someone pressed Save; what was staged was discarded; the
    // stick was pulled.
    property bool waitsForSave: false
    property bool ownSave: false
    // That save wrote the whole export; and Undo took it back.
    property bool saved: false
    property bool undone: false
    // What was staged was discarded, and nothing is prepared since.
    property bool discarded: false
    // Not readonly: tests put a session of their own here.
    property var writeSession: editHost.session
    readonly property bool savingItself: root.ownSave && !root.saved && root.writeSession?.writing === true
        && root.writeSession.writingPassively === true
    function saveNewPlaylist() {
        if (!root.savesNewPlaylists || root.waitsForSave || root.heldBack
            || root.exporter.readyToSaveItself !== true) {
            return;
        }
        root.waitsForSave = true;
        root.ownSave = root.exporter.saveStaged();
    }
    // Later, not here: a dialog is closed before its answer is acted on.
    onHeldBackChanged: {
        if (!root.heldBack) {
            Qt.callLater(root.saveNewPlaylist);
        }
    }
    // The save running or last run began while a changed answer was still
    // worked out (Save in the question about leaving): it wrote the one
    // before it, and the page is not done.
    property bool savedWhileReading: false
    readonly property bool targetWriting: root.writeSession?.writing === true
    onTargetWritingChanged: {
        if (root.targetWriting) {
            root.waitsForSave = true;
            root.savedWhileReading = root.exporter?.busy ?? false;
        }
    }
    // The window says so when the stick this page is for is gone.
    function stickWentAway() {
        root.waitsForSave = true;
    }
    // Left with the sticks still being read: the run would stage into the
    // other stick's session, with no page to save or discard it.
    StackView.onDeactivating: root.exporter.cancel()

    function plural(n, one, many) {
        return n === 1 ? "1 " + one : n + " " + many;
    }
    function sizeText(bytes) {
        if (bytes < 1000 * 1000) {
            return Math.max(0, Math.round(bytes / 1000)) + " KB";
        }
        if (bytes < 1000 * 1000 * 1000) {
            return (bytes / (1000 * 1000)).toFixed(1) + " MB";
        }
        return (bytes / (1000 * 1000 * 1000)).toFixed(2) + " GB";
    }
    function fileName(path) {
        const at = path.lastIndexOf("/"); // path-ok: file path
        return at < 0 ? path : path.substring(at + 1);
    }
    function trackText(row) {
        const title = row.title.length > 0 ? row.title : root.fileName(row.sourceFile);
        return row.artist.length > 0 ? row.artist + ": " + title : title;
    }
    function rowsOf(status) {
        return root.rows.filter((row) => row.status === status);
    }
    function bpmText(bpm) {
        return bpm > 0 ? bpm.toFixed(2) + " BPM" : "no tempo";
    }
    // The first question without an answer, scrolled to, with the keyboard
    // on its first button.
    function showNextQuestion() {
        const asked = [];
        if (existingSection.visible && !existingSection.answered) {
            asked.push(existingSection);
        }
        for (const repeater of [differsRepeater, unsureRepeater]) {
            for (let i = 0; i < repeater.count; ++i) {
                const item = repeater.itemAt(i);
                if (item !== null && item.modelData.answered !== true) {
                    asked.push(item);
                }
            }
        }
        if (asked.length === 0) {
            return;
        }
        const top = asked[0].mapToItem(scroll.contentItem, 0, 0).y - Theme.rowSpacing;
        scroll.contentY = Math.max(0, Math.min(top, scroll.contentHeight - scroll.height));
        asked[0].firstAnswer.forceActiveFocus(Qt.TabFocusReason);
    }
    function startExport() {
        root.exporter.prepare(root.sourceRekordboxPath, root.sourceEnginePath,
                              root.targetRekordboxPath, root.targetEnginePath, root.playlist, root.targetLibraryId);
    }

    PlaylistExportController {
        id: ownController
    }

    EditSessionHost {
        id: editHost
        objectName: "exportEditHost"
        anchors.fill: parent
        // The import's changes: the same editor as Browse's import.
        feature: "addcue"
        libraryId: typeof EditSessionRegistry !== "undefined"
            ? EditSessionRegistry.libraryIdForPath(root.targetRekordboxPath.length > 0
                ? root.targetRekordboxPath : root.targetEnginePath) : ""
        stickLabel: root.targetLabel
        rekordboxPath: root.targetRekordboxPath
        enginePath: root.targetEnginePath
        saveLabel: "Export Playlist"
        // The button is there from the start, so it is clear that one
        // comes, and what it waits for.
        saveBlockedText: {
            const open = root.overview.openQuestions ?? 0;
            return root.ready && !root.saved && open > 0 && (root.overview.refusal ?? "").length === 0
                && root.overview.fits !== false ? root.plural(open, "question left", "questions left") : "";
        }
        onSaveBlockedClicked: root.showNextQuestion()
        // An answer just changed: what is staged still has the old one.
        saveHeld: root.exporter?.busy ?? false
        // The page says itself that its own save landed.
        quietCleanSaves: root.ownSave
        onBackupLocationAccepted: root.exporter.localBackupAccepted = true
        onBackupLocationDeclined: editHost.requestLeave(() => root.StackView.view.pop())
    }

    Connections {
        target: root.exporter
        function onBusyChanged() {
            if (root.exporter.busy) {
                root.discarded = false;
            }
        }
        function onReadyToSaveItselfChanged() {
            root.saveNewPlaylist();
        }
        // All of it written, by the page's own save or the person's: done,
        // and said so. Read again, B would have the playlist now, and the
        // page would ask what to do about it. After any other save both
        // sticks are read again, so the page says what B has now.
        function onExported(whole) {
            if (whole && !root.savedWhileReading) {
                root.saved = true;
                return;
            }
            root.ownSave = false;
            root.exporter.refresh();
        }
    }

    Connections {
        target: root.writeSession
        // Discarded, also while a newer answer is prepared: that one is
        // not staged in its place.
        function onChangesDiscarded() {
            root.waitsForSave = true;
            root.discarded = true;
            root.exporter.cancel();
        }
        function onSaveFinished(summary) {
            // Refused before it wrote anything is an answer too.
            root.waitsForSave = true;
            if (root.saved && summary.undo === true && summary.cancelled !== true
                && (summary.error ?? "").length === 0) {
                root.undone = true;
            }
        }
    }

    Component.onCompleted: root.startExport()

    header: ToolBar {
        leftPadding: 0
        rightPadding: 0
        topPadding: 0
        bottomPadding: Theme.headerBottomPadding
        background: Rectangle { color: Theme.surface }

        RowLayout {
            anchors.fill: parent
            anchors.margins: Theme.pageMargin
            spacing: Theme.rowSpacing

            BackBreadcrumb {
                stack: root.StackView.view
                stickLabel: root.sourceLabel
                middleLabel: "Browse"
                title: "Export to " + root.targetName
                backEnabled: !(editHost.session?.writing ?? false)
                onHomeRequested: editHost.requestLeave(() => root.StackView.view.pop(null))
                onBackRequested: editHost.requestLeave(() => root.StackView.view.pop())
            }
            Item { Layout.fillWidth: true }
        }
    }

    component Figure: RowLayout {
        id: figure
        property string value: ""
        property string label: ""
        property color valueColor: Theme.text
        spacing: Theme.tightSpacing
        StatValue {
            Layout.alignment: Qt.AlignBaseline
            text: figure.value
            color: figure.valueColor
        }
        TableHeaderLabel {
            Layout.alignment: Qt.AlignBaseline
            label: figure.label
        }
    }

    // Beside a question's buttons: the answer it has, in words, as the
    // highlight of a button is not seen in every style; or that it has none.
    component AnswerMark: Label {
        property string answer: ""
        Layout.fillWidth: true
        text: answer.length > 0 ? "Chosen: " + answer : "Not answered yet"
        textFormat: Text.PlainText
        elide: Text.ElideRight
        color: answer.length > 0 ? Theme.good : Theme.warnText
        font.pointSize: Theme.fontSmall
    }

    // A track of the playlist, as a line: its name, and under it why.
    component TrackLine: ColumnLayout {
        id: line
        required property var row
        Layout.fillWidth: true
        spacing: 0
        Label {
            Layout.fillWidth: true
            text: root.trackText(line.row)
            textFormat: Text.PlainText
            elide: Text.ElideRight
        }
        Label {
            Layout.fillWidth: true
            visible: text.length > 0
            text: line.row.reason
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            font.pointSize: Theme.fontSmall
        }
    }

    PageScrollView {
        id: scroll
        objectName: "exportScroll"
        anchors.fill: parent
        anchors.margins: Theme.pageMargin

        ColumnLayout {
            width: parent.width
            spacing: Theme.sectionSpacing

            Label {
                objectName: "exportHeadline"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                font.family: Theme.titleFamily
                font.pointSize: Theme.subtitleSize
                text: (root.exporter?.busy ?? false) && !root.ready
                    ? "Reading both sticks..."
                    : "“" + root.playlist + "” from " + root.sourceLabel + " to " + root.targetName
            }

            Label {
                objectName: "exportError"
                Layout.fillWidth: true
                visible: text.length > 0
                text: root.exporter?.errorMessage ?? ""
                textFormat: Text.PlainText
                color: Theme.danger
                wrapMode: Text.WordWrap
            }

            // The sticks could not be read for the answer given last: what
            // is shown and staged is still from the ones before it.
            Label {
                objectName: "exportKeptAnswers"
                Layout.fillWidth: true
                visible: !root.saved && root.exporter?.busy !== true && root.overview.staged === true
                    && (root.exporter?.errorMessage ?? "").length > 0
                text: "Your last answer is not in the export yet. The answers below are the ones it has. "
                    + "Give the last one again, or export with these."
                textFormat: Text.PlainText
                color: Theme.warnText
                wrapMode: Text.WordWrap
            }

            WarningBanner {
                objectName: "exportRefusal"
                Layout.fillWidth: true
                visible: root.ready && (root.overview.refusal ?? "").length > 0
                text: root.overview.refusal ?? ""
            }

            // What the export goes ahead in spite of.
            Repeater {
                model: root.ready && (root.overview.refusal ?? "").length === 0 ? (root.overview.warnings ?? []) : []
                delegate: WarningBanner {
                    required property string modelData
                    objectName: "exportWarning"
                    Layout.fillWidth: true
                    text: modelData
                }
            }

            // What the export comes to.
            Flow {
                objectName: "exportFigures"
                Layout.fillWidth: true
                // Saved, they would say what was still to do.
                visible: !root.saved && root.ready && (root.overview.refusal ?? "").length === 0
                spacing: Theme.sectionSpacing
                Figure {
                    objectName: "toCopyFigure"
                    value: root.overview.toCopy ?? 0
                    label: "to copy (" + root.sizeText(root.overview.bytesToCopy ?? 0) + ")"
                }
                Figure {
                    objectName: "freeFigure"
                    value: root.sizeText(root.overview.freeBytes ?? 0)
                    label: "free on " + root.targetName
                    valueColor: root.overview.fits === false ? Theme.danger : Theme.text
                }
                Figure {
                    objectName: "onTargetFigure"
                    value: root.overview.onTarget ?? 0
                    label: "on " + root.targetName + " already"
                }
                Figure {
                    objectName: "unsureFigure"
                    value: root.overview.unsure ?? 0
                    label: "not certain"
                }
                Figure {
                    objectName: "differingFigure"
                    value: root.overview.differing ?? 0
                    label: "other cues or tempo"
                }
                Figure {
                    objectName: "leftOutFigure"
                    value: root.overview.leftOut ?? 0
                    label: "left out"
                }
            }

            Label {
                objectName: "exportState"
                Layout.fillWidth: true
                // An error above says why nothing is staged; "Nothing to
                // export." under it would only contradict it.
                visible: root.ready && (root.overview.refusal ?? "").length === 0 && text.length > 0
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                color: root.overview.staged === true ? Theme.good : Theme.textMuted
                text: {
                    if (root.undone) {
                        return root.addsToExisting
                            ? "Undone: “" + (root.overview.targetPlaylist ?? "") + "” on " + root.targetName + " is as it was."
                            : "Undone: “" + (root.overview.targetPlaylist ?? "") + "” is off " + root.targetName + " again.";
                    }
                    if (root.saved) {
                        return root.addsToExisting
                            ? "Saved: the missing tracks are in “" + (root.overview.targetPlaylist ?? "") + "” on " + root.targetName + "."
                            : "Saved to " + root.targetName + " as “" + (root.overview.targetPlaylist ?? "") + "”.";
                    }
                    if (root.savingItself) {
                        return "Saving to " + root.targetName + " as “" + (root.overview.targetPlaylist ?? "")
                            + "”, with a backup first. Do not remove the stick until it is done.";
                    }
                    if (root.overview.fits === false) {
                        return "The tracks to copy do not fit on " + root.targetName + ".";
                    }
                    if (root.discarded && root.overview.staged !== true) {
                        return "Discarded: nothing waits to be saved to " + root.targetName + ".";
                    }
                    const open = root.overview.openQuestions ?? 0;
                    if (open > 0) {
                        return root.plural(open, "question", "questions") + " below to answer before the export can be saved.";
                    }
                    if (root.overview.staged === true) {
                        // The playlist on B by its whole path, so a folder
                        // it goes into is named too.
                        const target = "“" + (root.overview.targetPlaylist ?? "") + "”";
                        return root.addsToExisting
                            ? "Ready: Export Playlist adds the missing tracks to " + target + " on " + root.targetName
                              + ", with a backup first."
                            : "Ready: Export Playlist saves it to " + root.targetName + " as " + target
                              + ", with a backup first.";
                    }
                    if ((root.overview.note ?? "").length > 0) {
                        return root.overview.note;
                    }
                    return (root.exporter?.errorMessage ?? "").length > 0 ? "" : "Nothing to export.";
                }
            }

            // The way back from a save nobody pressed.
            Button {
                objectName: "undoExportButton"
                visible: root.saved && !root.undone && root.writeSession?.canUndo === true
                enabled: root.writeSession?.writing !== true
                text: "Undo Last Save"
                onClicked: root.writeSession.undoLastSave()
            }

            // The page's own save as it runs, in place of the modal dialog.
            PassiveProgress {
                objectName: "exportSaveProgress"
                Layout.fillWidth: true
                Layout.preferredHeight: implicitHeight
                visible: running
                running: root.savingItself
                done: root.writeSession?.writeCurrent ?? 0
                total: root.writeSession?.writeTotal ?? 0
                summary: root.writeSession?.writeLabel ?? ""
                note: root.writeSession?.writeNotice ?? ""
                hasDetail: false
                // Not while it puts the stick back: that has to finish.
                cancellable: root.writeSession?.waitingToPutBack !== true
                focusFallback: root
                onCancelRequested: root.writeSession.cancelWrite()
            }

            // A playlist of that name on B, or one where a folder of it would go.
            ColumnLayout {
                id: existingSection
                objectName: "existingSection"
                Layout.fillWidth: true
                readonly property bool nameNeeded: root.overview.nameNeeded === true
                readonly property string choice: root.overview.existingChoice ?? "ask"
                readonly property Item firstAnswer: nameNeeded ? newNameField : addMissingButton
                // A new name that is refused is no answer.
                readonly property bool answered: (choice === "add" && !nameNeeded)
                    || (choice === "rename" && (root.overview.newNameRefused ?? "").length === 0)
                visible: !root.saved && root.ready && (root.overview.playlistExists === true || nameNeeded)
                spacing: Theme.tightSpacing
                Subtitle {
                    objectName: "existingTitle"
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    text: existingSection.nameNeeded
                        ? (root.overview.nameNeededWhy ?? "")
                        : root.targetName + " has a playlist “" + (root.overview.targetPlaylist ?? "") + "”"
                }
                RowLayout {
                    Layout.fillWidth: true
                    spacing: Theme.tightSpacing
                    Button {
                        id: addMissingButton
                        objectName: "addMissingButton"
                        visible: !existingSection.nameNeeded
                        text: "Add the Missing Tracks to It"
                        highlighted: root.overview.existingChoice === "add"
                        enabled: root.idle
                        onClicked: root.exporter.setExistingPlaylist("add", "")
                    }
                    Button {
                        objectName: "newNameButton"
                        text: "Make a New Playlist"
                        highlighted: root.overview.existingChoice === "rename"
                        // One title at the top level; a "/" is part of the name.
                        enabled: root.idle && newNameField.text.trim().length > 0
                        onClicked: root.exporter.setExistingPlaylist("rename", newNameField.text.trim())
                    }
                    TextField {
                        id: newNameField
                        objectName: "newNameField"
                        Layout.preferredWidth: 260
                        placeholderText: "New playlist name"
                        text: (root.overview.newName ?? "").length > 0 ? root.overview.newName
                            : existingSection.nameNeeded ? (root.overview.suggestedName ?? "")
                            : (root.overview.playlistName ?? "") + " (" + root.sourceLabel + ")"
                    }
                    ToolButton {
                        objectName: "existingUndoButton"
                        visible: root.overview.existingChoice !== undefined && root.overview.existingChoice !== "ask"
                        text: "Undo choice"
                        font.pointSize: Theme.fontSmall
                        enabled: root.idle
                        onClicked: root.exporter.setExistingPlaylist("ask", "")
                    }
                    Item { Layout.fillWidth: true }
                }
                AnswerMark {
                    objectName: "existingAnswer"
                    // A refusal says why the answer given does not do.
                    visible: (root.overview.refusal ?? "").length === 0
                    answer: !existingSection.answered ? ""
                        : existingSection.choice === "add" ? "add the missing tracks to it"
                        : "a new playlist, “" + (root.overview.newName ?? "") + "”"
                }
                // Why the new name given does not answer it, under the field;
                // gone once the field reads another name.
                Label {
                    objectName: "newNameRefused"
                    Layout.fillWidth: true
                    visible: text.length > 0 && newNameField.text.trim() === (root.overview.newName ?? "")
                    text: root.overview.newNameRefused ?? ""
                    textFormat: Text.PlainText
                    wrapMode: Text.WordWrap
                    color: Theme.danger
                }
            }

            // On both sticks, with other cues or another tempo: each
            // stick's side by side.
            ColumnLayout {
                objectName: "differsSection"
                Layout.fillWidth: true
                visible: !root.saved && differsRepeater.count > 0
                spacing: Theme.tightSpacing
                RowLayout {
                    Layout.fillWidth: true
                    spacing: Theme.rowSpacing
                    Subtitle {
                        Layout.fillWidth: true
                        text: "On both sticks, with other cues or tempo"
                    }
                    Button {
                        objectName: "keepAllButton"
                        text: "Use " + root.targetName + "'s for All"
                        enabled: root.idle
                        onClicked: root.exporter.setAllDiffering("keep")
                    }
                }
                Repeater {
                    id: differsRepeater
                    model: root.rowsOf("differs")
                    delegate: ColumnLayout {
                        id: differs
                        required property var modelData
                        readonly property Item firstAnswer: keepTargetButton
                        objectName: "differsRow"
                        Layout.fillWidth: true
                        spacing: Theme.tightSpacing
                        TrackLine { row: differs.modelData }
                        GridLayout {
                            Layout.fillWidth: true
                            columns: 2
                            uniformCellWidths: true
                            columnSpacing: Theme.rowSpacing
                            rowSpacing: Theme.tightSpacing
                            Label {
                                objectName: "differsSourceSide"
                                Layout.fillWidth: true
                                font.family: Theme.dataFamily
                                font.pointSize: Theme.fontSmall
                                text: root.sourceLabel + ": " + root.plural(differs.modelData.sourceCueCount, "cue", "cues")
                                    + ", " + root.bpmText(differs.modelData.sourceBpm)
                            }
                            Label {
                                objectName: "differsTargetSide"
                                Layout.fillWidth: true
                                font.family: Theme.dataFamily
                                font.pointSize: Theme.fontSmall
                                text: root.targetName + ": " + root.plural(differs.modelData.targetCueCount, "cue", "cues")
                                    + ", " + root.bpmText(differs.modelData.targetBpm)
                            }
                        }
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: Theme.tightSpacing
                            Button {
                                id: keepTargetButton
                                objectName: "keepTargetButton"
                                text: "Use " + root.targetName + "'s Track"
                                highlighted: differs.modelData.answered && differs.modelData.choice === "keep"
                                enabled: root.idle
                                onClicked: root.exporter.setDifferingChoice(differs.modelData.sourceFile, "keep")
                            }
                            Button {
                                objectName: "leaveOutButton"
                                text: "Leave It Out"
                                highlighted: differs.modelData.answered && differs.modelData.choice === "leave"
                                enabled: root.idle
                                onClicked: root.exporter.setDifferingChoice(differs.modelData.sourceFile, "leave")
                            }
                            ToolButton {
                                visible: differs.modelData.answered
                                text: "Undo choice"
                                font.pointSize: Theme.fontSmall
                                enabled: root.idle
                                onClicked: root.exporter.setDifferingChoice(differs.modelData.sourceFile, "ask")
                            }
                            Item { Layout.fillWidth: true }
                        }
                        AnswerMark {
                            objectName: "differsAnswer"
                            answer: !differs.modelData.answered ? ""
                                : differs.modelData.choice === "keep" ? root.targetName + "'s track" : "leave it out"
                        }
                    }
                }
            }

            // Cannot be matched with certainty: B's tracks it could be,
            // each its own button, beside copying it and leaving it out.
            ColumnLayout {
                objectName: "unsureSection"
                Layout.fillWidth: true
                visible: !root.saved && unsureRepeater.count > 0
                spacing: Theme.tightSpacing
                Subtitle {
                    Layout.fillWidth: true
                    text: "Not certain"
                }
                Repeater {
                    id: unsureRepeater
                    model: root.rowsOf("unsure")
                    delegate: ColumnLayout {
                        id: unsure
                        required property var modelData
                        readonly property Item firstAnswer: copyAnywayButton
                        objectName: "unsureRow"
                        Layout.fillWidth: true
                        spacing: Theme.tightSpacing
                        TrackLine { row: unsure.modelData }
                        AnswerMark {
                            objectName: "unsureAnswer"
                            answer: !unsure.modelData.answered ? ""
                                : unsure.modelData.choice === "" ? "leave it out"
                                : unsure.modelData.choice === "copy" ? "copy it"
                                : root.fileName(unsure.modelData.choice)
                        }
                        Flow {
                            Layout.fillWidth: true
                            spacing: Theme.tightSpacing
                            Repeater {
                                model: unsure.modelData.candidates
                                delegate: Button {
                                    required property var modelData
                                    objectName: "candidateButton"
                                    text: "Use " + root.fileName(modelData.file)
                                    highlighted: unsure.modelData.answered && unsure.modelData.choice === modelData.file
                                    enabled: root.idle
                                    ToolTip.visible: hovered
                                    ToolTip.text: modelData.reason
                                    onClicked: root.exporter.setUnsureChoice(unsure.modelData.sourceFile, modelData.file)
                                }
                            }
                            Button {
                                id: copyAnywayButton
                                objectName: "copyAnywayButton"
                                text: "Copy It"
                                highlighted: unsure.modelData.answered && unsure.modelData.choice === "copy"
                                enabled: root.idle
                                onClicked: root.exporter.setUnsureChoice(unsure.modelData.sourceFile, "copy")
                            }
                            Button {
                                objectName: "unsureLeaveOutButton"
                                text: "Leave It Out"
                                highlighted: unsure.modelData.answered && unsure.modelData.choice === ""
                                enabled: root.idle
                                onClicked: root.exporter.setUnsureChoice(unsure.modelData.sourceFile, "")
                            }
                            ToolButton {
                                visible: unsure.modelData.answered
                                text: "Undo choice"
                                font.pointSize: Theme.fontSmall
                                enabled: root.idle
                                onClicked: root.exporter.setUnsureChoice(unsure.modelData.sourceFile, "ask")
                            }
                        }
                    }
                }
            }

            // The rest, as lists: what is copied, what B has, what is left
            // out and why.
            Repeater {
                model: [
                    {status: "copy", title: root.saved ? "Copied" : "To copy"},
                    {status: "onTarget", title: "On " + root.targetName + " already"},
                    {status: "leftOut", title: "Left out"},
                ]
                delegate: ColumnLayout {
                    id: listSection
                    required property var modelData
                    readonly property var listed: root.rowsOf(modelData.status)
                    objectName: "list_" + modelData.status
                    Layout.fillWidth: true
                    visible: !root.undone && listed.length > 0
                    spacing: Theme.tightSpacing
                    Subtitle {
                        Layout.fillWidth: true
                        text: listSection.modelData.title + " (" + listSection.listed.length + ")"
                    }
                    Repeater {
                        model: listSection.listed
                        delegate: TrackLine {
                            required property var modelData
                            row: modelData
                        }
                    }
                }
            }

            Item {
                Layout.preferredHeight: editHost.saveClearance
            }
        }
    }

    BusyOverlay {
        busy: root.exporter?.busy ?? false
        label: "Reading both sticks..."
        cancellable: true
        onCancelRequested: root.exporter.cancel()
    }
}
