// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui
import "SaveSummary.js" as SaveSummary

// "27 cues removed", or "5 of 31 tracks synchronised" when some of it
// did not happen: what the user asked for and how much of it took
// effect, shown after it finished, was cancelled, or failed. OK is the
// only way out; the page decides what happens after (stay, or go back
// to where the user came from).
//
// summary: {written, total, unit, cancelled, error, rolledBack} plus an optional
// verb ("written" by default; "deleted" for a prune), an optional
// detail line that replaces the default cancel explanation, and an
// optional skipped count (part of total, not of written) with the part
// of it left alone (leftAlone) and the part not written for a damaged
// Engine row (damagedRow). leftAloneNoted is the part of leftAlone whose
// change said why in a note of the save (a playlist order Save could not
// put in, #384): those point at the notes, the rest of leftAlone is said
// as cue points that could not be written safely. An optional headline and guidance lead
// the dialog when the page has something to say about what the user can
// do now; the count then follows as detail.
SeabassDialog {
    id: dialog
    property var summary: ({})

    readonly property int written: dialog.summary.written !== undefined ? dialog.summary.written : 0
    readonly property int total: dialog.summary.total !== undefined ? dialog.summary.total : 0
    readonly property string unit: dialog.summary.unit !== undefined ? dialog.summary.unit : "items"
    readonly property string verb: dialog.summary.verb !== undefined ? dialog.summary.verb : "written"
    readonly property bool cancelled: dialog.summary.cancelled === true
    readonly property string error: dialog.summary.error !== undefined ? dialog.summary.error : ""
    // The save failed and went back whole: nothing on the stick changed,
    // and every change is still staged. Said as that, not as "0 of 283
    // cues removed. Then: ...", which reads as a count of what landed.
    readonly property bool rolledBack: dialog.summary.rolledBack === true
    // Everything was written, but something after it was not finished --
    // a write-ahead log that would not fold. Never "Done" in silence:
    // before this existed the same state was reported as an error, and a
    // warning nobody renders is worse than the error it replaced.
    readonly property string warning: dialog.summary.warning !== undefined ? dialog.summary.warning : ""
    readonly property string detail: dialog.summary.detail !== undefined ? dialog.summary.detail : ""
    // What a part of the save did that the count cannot say (the beat
    // grids and waveforms a sync copied along with its tracks): said after
    // everything else, never instead of it.
    readonly property string notes: dialog.summary.notes !== undefined ? dialog.summary.notes : ""
    // Informational sentences (what a Cover Art repair also tidied away):
    // said when the dialog opens for another reason.
    readonly property string info: dialog.summary.info !== undefined ? dialog.summary.info : ""
    // The stick's log, offered as a link when what is said points at it.
    readonly property string logUrl: dialog.summary.logUrl !== undefined ? dialog.summary.logUrl : ""
    readonly property bool pointsAtLog: dialog.logUrl.length > 0 && /\b(the|stick's) log\b/.test(detailLabel.text)
    // It could not be opened (no program for it, the stick is gone): its
    // place is said instead.
    property bool logNotOpened: false
    property var openUrl: url => Qt.openUrlExternally(url)
    function openLog() {
        dialog.logNotOpened = !dialog.openUrl(dialog.logUrl);
    }
    readonly property string headline: dialog.summary.headline !== undefined ? dialog.summary.headline : ""
    readonly property string guidance: dialog.summary.guidance !== undefined ? dialog.summary.guidance : ""
    // Reached by the save and gone by then: a track deleted, or an image
    // that stopped reading, since the page scanned. Counted in total and
    // not in written, so the count sentence already shows a shortfall;
    // this says where it went, which the count alone cannot.
    readonly property int skipped: dialog.summary.skipped !== undefined ? dialog.summary.skipped : 0
    // The part of skipped Sync left alone because it could not tell which
    // OneLibrary row a track's cue points belong to (#155). Nothing changed
    // on the stick for those, so the changed-after-the-scan reason is said
    // only of the rest, and these get a reason of their own.
    readonly property int leftAlone: dialog.summary.leftAlone !== undefined ? dialog.summary.leftAlone : 0
    // The part of leftAlone whose change said why in a note of the save
    // (a playlist order Save could not put in, #384): the reason is the
    // note's, not the cue points one.
    readonly property int leftAloneNoted: dialog.summary.leftAloneNoted !== undefined ? dialog.summary.leftAloneNoted : 0
    // The part of skipped not written because an Engine row it met, or a
    // change of the same unit met, is damaged (the save's note names the
    // row). Neither changed on the stick after the scan nor left alone by
    // Sync, so it gets a reason of its own too.
    readonly property int damagedRow: dialog.summary.damagedRow !== undefined ? dialog.summary.damagedRow : 0
    readonly property int changedOnStick: dialog.skipped - dialog.leftAlone - dialog.damagedRow
    readonly property string skippedSentence: {
        const parts = [];
        if (dialog.changedOnStick > 0) {
            const one = dialog.changedOnStick === 1;
            parts.push(dialog.changedOnStick + " " + (one ? dialog.singularUnit : dialog.unit) + " skipped, because "
                + (one ? "it" : "they")
                + " changed on the stick after the scan. The stick's log names "
                + (one ? "it." : "each one."));
        }
        const cuesLeftAlone = dialog.leftAlone - dialog.leftAloneNoted;
        if (cuesLeftAlone > 0) {
            const one = cuesLeftAlone === 1;
            parts.push(cuesLeftAlone + " " + (one ? dialog.singularUnit : dialog.unit)
                + " left alone, because " + (one ? "its" : "their")
                + " cue points could not be written safely.");
        }
        if (dialog.leftAloneNoted > 0) {
            const one = dialog.leftAloneNoted === 1;
            parts.push(dialog.leftAloneNoted + " " + (one ? dialog.singularUnit : dialog.unit)
                + " left alone; the " + (one ? "note below says" : "notes below say")
                + " why.");
        }
        if (dialog.damagedRow > 0) {
            const one = dialog.damagedRow === 1;
            parts.push(dialog.damagedRow + " " + (one ? dialog.singularUnit : dialog.unit)
                + " not written, because of a damaged Engine row. The stick's log names "
                + (one ? "it." : "each one."));
        }
        return parts.join(" ");
    }

    // "27 cues removed." when everything staged went through, and
    // "5 of 31 cues removed." only when it did not.
    //
    // "27 of 27" is a report of a loop rather than an answer: the reader
    // has to compare the two numbers to learn that nothing was left, and
    // the interesting case -- some of it did not happen -- is the one
    // that looks identical at a glance. Naming the shortfall only when
    // there is one makes the two outcomes different shapes.
    readonly property string countSentence: {
        if (dialog.rolledBack) {
            return SaveSummary.isUndo(dialog.summary) ? "Nothing was undone. The stick is as it was before."
                : "Nothing was saved. The stick is as it was before.";
        }
        // Undo Last Save that landed whole says what every page says
        // after one, with no count (SaveSummary.js); one that did not
        // keeps the count below.
        if (SaveSummary.isUndo(dialog.summary) && dialog.written === dialog.total && dialog.error.length === 0
            && dialog.warning.length === 0 && !dialog.cancelled && dialog.skipped === 0) {
            return SaveSummary.undoneText();
        }
        // The noun agrees with the number it follows, which is the
        // total in both shapes: "1 cue added", but "1 of 9 groups
        // cleaned up" -- there are nine groups, one of which was done.
        // Singularising on the count instead gives "1 of 9 group", which
        // a test caught.
        const noun = dialog.total === 1 ? dialog.singularUnit : dialog.unit;
        const count = dialog.written === dialog.total
            ? String(dialog.written)
            : dialog.written + " of " + dialog.total;
        // What was there already (#410) is no part of the count: said after it.
        const already = SaveSummary.alreadyDoneSentence(dialog.summary);
        return count + " " + noun + " " + dialog.verb + "." + (already.length > 0 ? " " + already : "");
    }

    // "1 cues added" is the same kind of wrongness one word smaller.
    // Enough English for the nouns this app actually counts -- cues,
    // tracks, entries, groups, settings, files -- rather than a general
    // pluraliser it has no use for.
    readonly property string singularUnit: {
        if (dialog.unit.endsWith("ies")) {
            return dialog.unit.substring(0, dialog.unit.length - 3) + "y";
        }
        if (dialog.unit.endsWith("s")) {
            return dialog.unit.substring(0, dialog.unit.length - 1);
        }
        return dialog.unit;
    }

    function show(newSummary) {
        dialog.summary = newSummary;
        dialog.logNotOpened = false;
        // A result with nothing to read -- no error, no warning, no
        // cancel, no rollback, nothing skipped or failed, no note or detail, and
        // everything staged written -- is said as a toast over the
        // window and the dialog stays shut (#316). The toast goes to the
        // window's sayDone (Main.qml's toastHost, #546), or to `toastSink`
        // when a host or test sets one.
        if (dialog.cleanResult) {
            const sink = dialog.toastSink !== null ? dialog.toastSink : (dialog.parent ? dialog.parent.Window.window : null);
            if (sink !== null && typeof sink.sayDone === "function") {
                sink.sayDone(dialog.toastText);
                // As if OK had been clicked: a page leaving after its
                // save still leaves.
                dialog.accepted();
                return;
            }
        }
        dialog.open();
    }

    // Where a clean result is said as a toast: the window's toast, or an
    // explicit sink a host or test sets.
    property var toastSink: null
    // Nothing conflicts, was skipped or failed, and no note needs action:
    // the only thing left to say is that it worked. A detail line is
    // something to read (what a backup did not keep, what a created
    // library left out), so it keeps the dialog.
    readonly property bool cleanResult: dialog.isClean(dialog.summary)
    // The same for any summary, this dialog's or not: whether it has
    // something to read (Save on quit shows each one that has).
    function isClean(s) {
        const text = key => (s[key] ?? "").length === 0;
        return text("error") && text("warning") && s.cancelled !== true && s.rolledBack !== true
            && (s.skipped ?? 0) === 0 && text("notes") && text("guidance") && text("detail")
            && (s.written ?? 0) === (s.total ?? 0);
    }
    // What the toast says: the headline when there is one, else what every
    // page's toast says for a whole save (SaveSummary.wholeSaveText), with
    // the informational sentences after it. The two are two sentences, so
    // they are separated with ". " ("5 tracks stored. 2 cues in the first
    // second left out..."), not run together.
    readonly property string toastText: {
        const head = dialog.headline.length > 0 ? dialog.headline : SaveSummary.wholeSaveText(dialog.summary);
        if (dialog.info.length === 0) {
            return head;
        }
        return head + (head.endsWith(".") ? " " : ". ") + dialog.info;
    }

    severity: dialog.error.length > 0 ? SeabassDialog.Error
        : ((dialog.warning.length > 0 || dialog.skipped > 0) && !dialog.cancelled) ? SeabassDialog.Warning
        : dialog.cancelled ? SeabassDialog.Warning
        : SeabassDialog.Info
    closePolicy: Popup.NoAutoClose
    title: dialog.rolledBack ? "Nothing was changed"
        : dialog.error.length > 0 ? "Stopped with an error"
        : (dialog.warning.length > 0 && !dialog.cancelled) ? "Done, with something left over"
        : dialog.cancelled ? "Cancelled"
        : dialog.skipped > 0 ? "Done, with some skipped"
        : "Done"

    footer: DialogButtonBox {
        Button {
            objectName: "okButton"
            text: "OK"
            highlighted: true
            DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
        }
    }

    ColumnLayout {
        Layout.fillWidth: true
        spacing: 8
        SelectableText {
            objectName: "headlineLabel"
            visible: text.length > 0
            color: Theme.text
            Layout.fillWidth: true
            wrapMode: TextEdit.WordWrap
            font.family: Theme.titleFamily
            font.weight: Theme.cardTitleWeight
            font.pointSize: Theme.fontMedium
            text: dialog.headline
        }
        SelectableText {
            id: guidanceLabel
            objectName: "guidanceLabel"
            visible: text.length > 0
            color: Theme.text
            Layout.fillWidth: true
            wrapMode: TextEdit.WordWrap
            text: dialog.guidance
        }
        // The headline when there is none of its own; under one, the
        // count is detail and set as body text.
        SelectableText {
            objectName: "countLabel"
            color: dialog.headline.length > 0 ? Theme.textMuted : Theme.text
            Layout.fillWidth: true
            wrapMode: TextEdit.WordWrap
            font: dialog.headline.length > 0 ? guidanceLabel.font
                : Qt.font({family: Theme.titleFamily, weight: Theme.cardTitleWeight, pointSize: Theme.fontMedium})
            text: dialog.countSentence
        }
        // Selectable, because when this carries an error it is the text
        // someone will be asked to paste into a bug report.
        SelectableText {
            id: detailLabel
            objectName: "detailLabel"
            visible: text.length > 0
            color: dialog.error.length > 0 ? Theme.danger : Theme.textMuted
            // The notes under what is said of the whole save, one to a line.
            text: [[dialog.skippedSentence,
                   // Its own words say what stopped an undo, and what to do;
                   // nothing is staged after one.
                   dialog.rolledBack && SaveSummary.isUndo(dialog.summary) ? dialog.error
                   : dialog.rolledBack ? "The save stopped because: " + dialog.error
                       + (/[.!?]$/.test(dialog.error) ? "" : ".")
                       + " Your changes are still staged, so you can save again once that is fixed."
                   : dialog.error.length > 0 ? "Then: " + dialog.error
                   : (dialog.warning.length > 0 && dialog.cancelled)
                       ? "Stopped at your request. " + dialog.warning
                   : dialog.warning.length > 0 ? dialog.warning
                   : dialog.detail.length > 0 ? dialog.detail
                   : dialog.cancelled ? "Stopped at your request. Everything up to here is complete; the rest was not touched."
                   : ""].filter(part => part.length > 0).join(" "),
                   dialog.notes, dialog.info].filter(part => part.length > 0).join("\n")
        }
        Label {
            textFormat: Text.PlainText
            id: logLink
            objectName: "openLogLink"
            visible: dialog.pointsAtLog
            text: qsTr("Open the stick's log")
            color: Theme.accent
            font.underline: logHover.hovered || logLink.activeFocus
            activeFocusOnTab: true
            Accessible.role: Accessible.Link
            Accessible.focusable: true
            Accessible.name: text
            Accessible.onPressAction: dialog.openLog()
            Keys.onReturnPressed: event => { dialog.openLog(); event.accepted = true; }
            Keys.onEnterPressed: event => { dialog.openLog(); event.accepted = true; }
            Keys.onSpacePressed: event => { dialog.openLog(); event.accepted = true; }
            HoverHandler { id: logHover; cursorShape: Qt.PointingHandCursor }
            TapHandler { onTapped: dialog.openLog() }
        }
        SelectableText {
            objectName: "logPlaceLabel"
            visible: dialog.pointsAtLog && dialog.logNotOpened
            color: Theme.textMuted
            Layout.fillWidth: true
            wrapMode: TextEdit.WordWrap
            text: qsTr("The log could not be opened. It is the file seabass.log in the folder Seabass on the stick; "
                       + "any text editor shows it.")
        }
    }
}
