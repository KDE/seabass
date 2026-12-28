// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// The one way changes reach the stick: a floating Save button in the
// bottom-right corner of an edit page, prominent on purpose (user
// decision) and disabled until there is something to save. The badge
// shows how many changes are staged; the tooltip lists them.
Item {
    id: root
    required property var session
    // A count with its noun in English, singular or plural.
    function plural(n, one, many) {
        return n === 1 ? "1 " + one : n + " " + many;
    }
    property string label: "Save"
    // Where this button's save actually lands. Every edit page writes to
    // the stick and takes the default; Metadata Backup writes to this
    // computer and never touches a stick, and its tooltip was the one
    // string on the page still saying otherwise.
    property string destinationPhrase: "written to the stick"
    // The page shows this save's progress itself, so it runs in the
    // background (LibraryEditSession::saveInBackground) with no modal
    // dialog over the page. See EditSessionHost.savesInBackground.
    property bool savesInBackground: false
    // The name its background save goes by on the bar ("sync"): set on the
    // session at the press, and taken by that save alone (#371).
    property string backgroundTag: ""
    // The page asks before its Save writes (EditSessionHost.saveConfirmText:
    // a save that removes something for good). A click, or Ctrl+S, then
    // says saveAsked() and writes nothing; the page calls saveNow() once
    // the question is answered.
    property bool asksFirst: false
    signal saveAsked()
    function save() {
        // Text typed and not yet staged goes in with this save (#538).
        // Refused, nothing is saved: the text is still in its field, and
        // the person is told why.
        if (!OpenEdits.commitAll()) {
            saveRefusedDialog.open();
            return;
        }
        if (root.asksFirst) {
            root.saveAsked();
            return;
        }
        root.saveNow();
    }
    MessageDialog {
        id: saveRefusedDialog
        objectName: "saveRefusedDialog"
        severity: SeabassDialog.Warning
        title: "Text not kept"
        headline: OpenEdits.saveRefusal
        showReject: false
        acceptText: "OK"
    }
    function saveNow() {
        // Free Up Space beside another page's changes: this page's part
        // alone is saved, named with the save itself (#471).
        if (root.savesInBackground) {
            root.session.backgroundTag = root.backgroundTag;
            root.session.saveInBackground(root.part);
        } else {
            root.session.save(root.part);
        }
    }

    // Why there is nothing to save yet, on a page that asks questions
    // first: "1 question left". The button then shows, not as one that
    // saves, and a click says blockedClicked() for the page to show what
    // it waits for. A page with no button at all looks unfinished.
    property string blockedText: ""
    // What the tooltip says over a blocked button.
    property string blockedToolTip: "Show what is still to answer"
    readonly property bool blocked: root.blockedText.length > 0 && root.pendingCount === 0
        && !(root.hasSession && root.session.state === "writing")
    signal blockedClicked()

    readonly property bool hasSession: root.session !== null && root.session !== undefined
    // The page whose part of the staged changes this button saves (#471):
    // EditSessionHost.feature.
    property string part: ""
    readonly property bool countsPart: root.hasSession && root.part.length > 0
        && typeof root.session.pendingCountOf === "function"
    readonly property int pendingCount: !root.hasSession ? 0
        : root.countsPart ? (root.session.pendingCount, root.session.pendingCountOf(root.part)) : root.session.pendingCount
    // What this Save saves: the page's part alone (#471).
    readonly property var pendingDescriptions: !root.hasSession ? []
        : root.countsPart && typeof root.session.pendingDescriptionsOf === "function"
          ? (root.session.pendingDescriptions, root.session.pendingDescriptionsOf(root.part))
          : root.session.pendingDescriptions
    // Three lines, each trimmed. Eight full descriptions was a wall
    // of text hanging off a button, and a cleanup description is a
    // long sentence naming a track, a filename and a cue count, so
    // eight of them covered a good part of the window and told you
    // less than the count already did. The tooltip's job is "what am
    // I about to save"; the page itself lists the detail.
    readonly property string toolTipText: {
        if (root.locked) return root.lockedText;
        if (root.blocked) return root.blockedToolTip;
        if (!root.hasSession) return "";
        if (root.pendingCount === 0) return "No unsaved changes";
        const shown = 3;
        const lines = root.pendingDescriptions.slice(0, shown).map(line =>
            "- " + (line.length > 64 ? line.substring(0, 63) + "\u2026" : line));
        if (root.pendingCount > shown) {
            lines.push("- and " + (root.pendingCount - shown) + " more");
        }
        return root.label + ": " + root.plural(root.pendingCount, "change", "changes") + " " + root.destinationPhrase + "\n"
             + lines.join("\n");
    }
    // Not now: the page is working out anew what is staged, and a save
    // would write what was staged before.
    property bool held: false
    // Why no save may run while a backup or a restore has the stick
    // (EditSessionHost.saveLockedText), and what the button says then.
    // Locked, it shows a padlock and the short line, the reason on hover;
    // a click and Ctrl+S save nothing and queue nothing.
    property string lockedText: ""
    property string lockedLabel: ""
    readonly property bool locked: root.lockedText.length > 0 && root.pendingCount > 0
        && !(root.hasSession && root.session.state === "writing")
    readonly property bool canSave: !root.held && !root.locked && root.hasSession && (root.session.dirty === true || OpenEdits.edited) && root.session.state !== "writing"

    implicitWidth: button.implicitWidth
    implicitHeight: button.implicitHeight
    // Only when there is something to save. It used to sit there
    // permanently on any page with an edit session, which made a
    // floating button that does nothing the most prominent thing on a
    // page the user was only reading. Stays up while a save is running,
    // because that is when its progress matters most.
    visible: root.blocked || (root.hasSession && (root.pendingCount > 0 || OpenEdits.edited || root.session.state === "writing"))
    // The window's card keeps clear of it while it is up (#546).
    Component.onCompleted: ProgressAreas.addSaveButton(root)
    Component.onDestruction: ProgressAreas.removeSaveButton(root)

    // Ctrl+S (Cmd+S on the Mac) saves whenever the button would: a DJ who
    // has just staged an edit should not have to reach for the mouse
    // (Sebastian 2026-10-17). Only while the button is up and enabled, so
    // the key does nothing on a page with nothing staged or mid-write.
    Shortcut {
        objectName: "saveShortcut"
        sequences: [StandardKey.Save]
        enabled: root.visible && root.canSave
        context: Qt.WindowShortcut
        onActivated: root.save()
    }

    Button {
        id: button
        objectName: "saveButton"
        anchors.fill: parent
        // Locked stays enabled, so the reason shows on hover.
        enabled: root.canSave || root.blocked || root.locked
        Accessible.name: root.blocked ? root.label + ", " + root.blockedText
            : root.locked ? root.label + ", " + root.lockedLabel : root.label
        Accessible.description: root.locked ? root.lockedText : ""
        hoverEnabled: true
        leftPadding: 28
        rightPadding: 28
        topPadding: 14
        bottomPadding: 14
        onClicked: {
            if (root.locked) {
                return;
            }
            if (root.blocked) {
                root.blockedClicked();
            } else {
                root.save();
            }
        }

        background: Rectangle {
            radius: height / 2
            color: !root.canSave ? ((root.blocked || root.locked) && button.hovered ? Qt.lighter(Theme.surface, 1.3) : Theme.surface)
                : button.down ? Qt.darker(Theme.accent, 1.25)
                : button.hovered ? Qt.lighter(Theme.accent, 1.1)
                : Theme.accent
            border.color: root.canSave ? Qt.darker(Theme.accent, 1.3) : Theme.border
            border.width: 1
        }
        contentItem: RowLayout {
            spacing: 10
            SeabassIcon {
                objectName: "saveLockedIcon"
                visible: root.locked
                iconName: "object-locked"
                size: Theme.iconSizeSmall
                color: Theme.warnText
                Layout.alignment: Qt.AlignVCenter
            }
            Label {
                textFormat: Text.PlainText
                objectName: "saveButtonLabel"
                text: root.label
                font.family: Theme.titleFamily
                font.weight: Font.Bold
                font.pointSize: Theme.fontLarge
                color: root.canSave ? "#ffffff" : Theme.textMuted
            }
            Label {
                textFormat: Text.PlainText
                objectName: "saveLockedLabel"
                visible: root.locked
                text: root.lockedLabel
                font.pointSize: Theme.fontNormal
                color: Theme.warnText
            }
            Label {
                textFormat: Text.PlainText
                objectName: "saveBlockedLabel"
                visible: root.blocked
                text: root.blockedText
                font.pointSize: Theme.fontNormal
                color: Theme.warnText
            }
            Rectangle {
                objectName: "pendingBadge"
                visible: root.pendingCount > 0
                radius: height / 2
                color: button.enabled ? "#ffffff" : Theme.border
                implicitWidth: Math.max(badgeText.implicitWidth + 12, implicitHeight)
                implicitHeight: badgeText.implicitHeight + 6
                Label {
                    textFormat: Text.PlainText
                    id: badgeText
                    anchors.centerIn: parent
                    text: root.pendingCount
                    font.bold: true
                    font.pointSize: Theme.fontSmall
                    color: button.enabled ? Theme.accent : Theme.textMuted
                }
            }
        }

        ToolTip.visible: hovered
        ToolTip.delay: 400
        ToolTip.text: root.toolTipText
    }
}
