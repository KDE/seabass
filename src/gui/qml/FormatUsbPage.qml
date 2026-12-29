// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Prepares a USB drive for real DJ hardware -- FAT32 or exFAT, always
// MBR, picked in plain language with a size-based recommendation. Pushed
// as a top-level page (not per-stick, unlike most of this app's other
// actions) because it must offer blank/unrecognized drives too, which the
// per-stick ActionCard grid on StickListPage.qml structurally can't show
// (that grid only ever renders for a drive StickListPage already
// recognizes as a DJ stick). See the approved plan for the filesystem
// research and hardware-compatibility list this page's copy is based on.
Page {
    id: root

    // Untyped and required, not self-instantiated -- a plain JS object can
    // stand in for the whole controller in tests/qml/tst_FormatUsbPage.qml
    // (same technique tst_TrackDetailPage.qml already uses for its own
    // controllers), so this page never needs a real disk, real udisks2/
    // PowerShell call, or real RemovableMediaLocator result to be tested.
    // The real instance is supplied where this page is pushed (Main.qml).
    required property var controller

    readonly property var disks: controller.disks
    // Tracked by the selected disk's own wholeDiskPath, not a plain
    // index -- selectedIndex/selectedDisk below are derived by searching
    // the *current* disks list for it on every read, so a background
    // refresh (a hotplug event while this page is already open) can
    // never leave a stale index silently pointing at a different
    // physical disk than the one actually chosen. Empty ("") means
    // nothing is selected, and this deliberately starts and stays that
    // way until the person clicks a drive themselves: formatting is
    // destructive enough that this page never guesses on anyone's
    // behalf, not even when opened from a specific stick's own "Format
    // USB Stick" action card -- picking the drive here is always a
    // separate, conscious step.
    property string selectedWholeDiskPath: ""
    readonly property int selectedIndex: {
        for (var i = 0; i < root.disks.length; ++i) {
            if (root.disks[i].wholeDiskPath === root.selectedWholeDiskPath) {
                return i;
            }
        }
        return -1;
    }
    readonly property var selectedDisk: root.selectedIndex >= 0 ? root.disks[root.selectedIndex] : null
    property string selectedFilesystem: "fat32"
    property bool fat32Available: root.selectedDisk === null
        || controller.fat32MaxBytes < 0
        || root.selectedDisk.capacityBytes <= controller.fat32MaxBytes
    // The recommendation always tracks the selected drive's size, whether
    // or not the person has manually picked the other option -- so
    // deviating from it stays visible rather than the tag just following
    // whatever's currently checked.
    readonly property string recommendedFilesystem: root.selectedDisk
        ? controller.recommendedFilesystem(root.selectedDisk.capacityBytes) : ""

    // Whether formatting this drive would actually destroy anything.
    // Two ways to be empty: no filesystem at all (blank/unpartitioned),
    // or mounted, listed, and nothing in its root.
    //
    // The `mounted` check on the second is load-bearing, not defensive.
    // rootEntries is only ever populated for a mounted drive (see
    // DetectedStick::rootEntries), so an unmounted one always has an
    // empty list -- meaning "contents unknown", not "empty". Keying off
    // the list alone would disarm the warning on exactly the drives
    // Seabass knows least about. The Contains row below draws the same
    // distinction and says "(not mounted, contents unknown)".
    readonly property bool nothingToLose: root.selectedDisk && root.selectedDisk.silent !== true
        ? (root.selectedDisk.hasNoFilesystem
           || (root.selectedDisk.mounted && !root.selectedDisk.rootUnlisted
               && root.selectedDisk.rootEntries.length === 0))
        : false

    // Unmounted, erased and mounted again, with a new number: the page under
    // this one may name the drive, and nobody has pulled it (Main.qml).
    readonly property bool stickAwayExpected: controller.busy === true

    function applySelection(index) {
        if (index < 0 || index >= root.disks.length) {
            root.selectedWholeDiskPath = "";
            // Clicking the selected drive again unselects it (see the
            // delegate below), and the controller has to hear that too:
            // otherwise it keeps a chosen drive nothing on screen shows
            // as chosen, and announces its disappearance later.
            controller.chooseDrive("");
            return;
        }
        const disk = root.disks[index];
        if (disk.silent === true) {
            return;  // nothing says what is on it
        }
        root.selectedWholeDiskPath = disk.wholeDiskPath;
        // Tells the controller WHICH drive this is, not just where it
        // sits: the format checks that the same drive is still in that
        // port, and a replug puts a different one there under the same
        // path (see FormatUsbController::chooseDrive).
        controller.chooseDrive(disk.wholeDiskPath);
        root.selectedFilesystem = controller.recommendedFilesystem(disk.capacityBytes);
        volumeLabelField.text = disk.hasNoFilesystem ? "" : disk.volumeLabel;
        if (disk.hasDjLibrary) {
            djLibraryWarningDialog.open();
        }
    }

    header: ToolBar {
        // Every side zeroed so the header's inset is Theme.pageMargin
        // and nothing else. `padding` alone does not do it: styles set
        // horizontalPadding or leftPadding of their own on top of it,
        // 4px under Breeze and 6 under the default style, and that is
        // exactly how far right of the body the breadcrumb used to sit.
        leftPadding: 0
        rightPadding: 0
        topPadding: 0
        bottomPadding: Theme.headerBottomPadding
        background: Rectangle { color: Theme.surface }
        RowLayout {
            anchors.fill: parent
            anchors.margins: Theme.pageMargin
            spacing: 12
            BackBreadcrumb {
                title: "Format USB Stick"
                backEnabled: !controller.busy
                backDisabledTooltip: "Wait for formatting to finish before leaving this page"
                onHomeRequested: root.StackView.view.pop(null)
                onBackRequested: root.StackView.view.pop(null)
            }
            Item { Layout.fillWidth: true }
            SeabassBusyIndicator { running: controller.busy; visible: controller.busy; implicitWidth: 20; implicitHeight: 20 }
        }
    }

    MessagePopup { id: messagePopup }
    // Another instance is editing one of the libraries this operation
    // would write; "Remove Lock" re-runs the refused action.
    LockedLibraryDialog {
        id: lockedDialog
        objectName: "lockedDialog"
        onRemoveLockRequested: {
            EditSessionRegistry.removeLock(lockedDialog.libraryId);
            root.controller.retryLockedAction();
        }
    }
    Connections {
        // A plain JS stand-in (tests) has no signals and is not a QObject.
        target: ("objectName" in root.controller) ? root.controller : null
        ignoreUnknownSignals: true
        function onLockRefused(holder, libraryId) {
            lockedDialog.openFor(libraryId, holder);
        }
        function onActionFeedback(message, isError) {
            messagePopup.show(message, isError);
        }
        function onChosenDriveWentAway() {
            // The drive that was picked is not in that port any more (or
            // has just been formatted and is a different drive now).
            // Dropping the selection is the point: leaving it would point
            // the next Format at whatever took its place.
            root.selectedWholeDiskPath = "";
            confirmDialog.close();
        }
    }

    // Shown every time selection lands on a drive with a recognized DJ
    // library (see applySelection() above) -- separate from confirmDialog
    // below, which gates the actual write. This one's job is just making
    // sure a real, existing library was actually noticed before the
    // person goes any further, not confirming the write itself.
    MessageDialog {
        id: djLibraryWarningDialog
        objectName: "djLibraryWarningDialog"
        severity: SeabassDialog.Warning
        title: "This Drive Has a DJ Library"
        headline: "\"" + (root.selectedDisk ? root.selectedDisk.label : "") + "\" has an existing DJ "
            + "library on it: tracks, playlists, cues, all of it. Formatting will erase it permanently."
        // Acknowledgement, not a decision -- and not dismissable by Escape
        // either, so it cannot be skipped past accidentally.
        showReject: false
        acceptText: "I Understand"
        acceptObjectName: "djLibraryWarningAcknowledgeButton"
        closePolicy: Popup.NoAutoClose
    }

    SeabassDialog {
        id: confirmDialog
        objectName: "confirmDialog"
        // The warning panel below carries its own icon and the strongest
        // colours in the app; a badge beside it would say it twice.
        showBadge: false
        severity: root.nothingToLose ? SeabassDialog.Warning : SeabassDialog.Error
        title: "Format " + (root.selectedDisk ? root.selectedDisk.label : "") + "?"

        // The confirmation text a person must type back exactly -- the
        // new volume label about to be written, not necessarily the
        // drive's current one (a blank drive has no current label at
        // all). Matching against what the label field will actually
        // write is the one thing true for both a blank drive and one
        // being reused.
        readonly property string confirmTarget: volumeLabelField.text.length > 0
            ? volumeLabelField.text : "(untitled)"
        // Not reported as removable media: see FixedDriveCheck.
        readonly property bool needsDriveCheck: root.selectedDisk !== null && root.selectedDisk.reportedFixed === true

        footer: DialogButtonBox {
            Button {
                objectName: "formatAcceptButton"
                text: "Format Drive"
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
                enabled: confirmField.text === confirmDialog.confirmTarget
                    && (!confirmDialog.needsDriveCheck || fixedDriveCheck.checked)
            }
            Button { text: "Cancel"; DialogButtonBox.buttonRole: DialogButtonBox.RejectRole }
        }
        // Before it shows, not once its entrance has finished: the box
        // must never be seen, or pressed, still ticked from the last time,
        // and letters typed during the entrance stay.
        // The drive is looked at again, too: "This drive is empty" is said
        // of what is on it now, not when it was plugged in (#631).
        onAboutToShow: {
            if (root.controller.refresh) {
                root.controller.refresh();
            }
            fixedDriveCheck.checked = false;
            confirmField.text = "";
        }
        onAccepted: controller.format(root.selectedDisk.wholeDiskPath, root.selectedFilesystem, volumeLabelField.text)

        ColumnLayout {
            Layout.fillWidth: true
            spacing: 14

            // The strongest warning in this app -- every other destructive
            // action here backs its data up first; formatting has no such
            // safety net, so this is the first genuinely irreversible
            // action in Seabass. Deliberately heavier than this app's
            // usual Dialog body text.
            Rectangle {
                Layout.fillWidth: true
                implicitHeight: warnColumn.implicitHeight + 24
                radius: Theme.cornerRadius
                color: root.nothingToLose ? Theme.warnBg : Theme.dangerBg
                border.color: root.nothingToLose ? Theme.warnBorder : Theme.dangerBorder
                border.width: 1

                RowLayout {
                    id: warnRow
                    anchors.fill: parent
                    anchors.margins: 12
                    spacing: 10

                    SeabassIcon {
                        iconName: "dialog-warning"
                        size: Theme.iconSizeSmall
                        color: root.nothingToLose ? Theme.warnIcon : Theme.dangerText
                        Layout.alignment: Qt.AlignTop
                    }
                    ColumnLayout {
                        id: warnColumn
                        Layout.fillWidth: true
                        spacing: 4
                        SelectableText {
                            objectName: "confirmDialogHeadlineLabel"
                            Layout.fillWidth: true
                            wrapMode: TextEdit.WordWrap
                            color: root.nothingToLose ? Theme.warnText : Theme.dangerText
                            font.family: Theme.titleFamily
                            font.weight: Font.Bold
                            font.pointSize: Theme.fontMedium
                            text: root.nothingToLose
                                ? "This drive is empty. Formatting will set it up fresh."
                                : "This permanently erases everything on this drive."
                        }
                        SelectableText {
                            objectName: "confirmDialogDataLossLabel"
                            // Nothing on the drive, nothing to claim. The
                            // Contains row below already says so, and this
                            // line contradicting it is what made the whole
                            // warning easy to click past.
                            visible: !root.nothingToLose
                            Layout.fillWidth: true
                            wrapMode: TextEdit.WordWrap
                            color: Theme.dangerText
                            text: "All data on \"" + (root.selectedDisk ? root.selectedDisk.label : "") + "\" ("
                                + (root.selectedDisk ? root.selectedDisk.wholeDiskPath : "") + ") will be lost "
                                + "permanently, including any existing DJ library. This cannot be undone."
                        }
                        // Never softened away, even on an empty drive.
                        // The residual risk there is not that this drive
                        // holds data, it is that this is not the drive
                        // the user thinks it is after a replug -- the
                        // near-miss rootEntries exists for.
                        SelectableText {
                            objectName: "confirmDialogDoubleCheckLabel"
                            Layout.fillWidth: true
                            wrapMode: TextEdit.WordWrap
                            color: root.nothingToLose ? Theme.warnText : Theme.dangerText
                            font.weight: Font.Bold
                            text: "Double-check that you've selected the correct storage device before "
                                + "continuing."
                        }
                    }
                }
            }

            GridLayout {
                Layout.fillWidth: true
                columns: 2
                columnSpacing: 12
                rowSpacing: 4
                Label { textFormat: Text.PlainText; text: "Drive"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
                SelectableText {
                    Layout.fillWidth: true
                    wrapMode: TextEdit.WordWrap
                    font.family: Theme.dataFamily
                    text: root.selectedDisk ? (root.selectedDisk.wholeDiskPath + "  ·  "
                        + Math.round(root.selectedDisk.capacityBytes / (1000*1000*1000)) + " GB") : ""
                }
                Label { textFormat: Text.PlainText; text: "Contains"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
                SelectableText {
                    Layout.fillWidth: true
                    wrapMode: TextEdit.WordWrap
                    font.family: Theme.dataFamily
                    text: {
                        if (!root.selectedDisk) return "";
                        if (root.selectedDisk.silent === true) return "(doesn't answer, contents unknown)";
                        if (root.selectedDisk.hasNoFilesystem) return "Empty, no files";
                        if (!root.selectedDisk.mounted) return "(not mounted, contents unknown)";
                        var entries = root.selectedDisk.rootEntries;
                        if (root.selectedDisk.rootUnlisted)
                            return entries && entries.length > 0 ? entries.join(", ") + ", and more that could not be listed"
                                                                 : "(could not be listed, contents unknown)";
                        return entries && entries.length > 0 ? entries.join(", ") : "empty";
                    }
                }
                Label { textFormat: Text.PlainText; text: "Format"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
                Label {
                    textFormat: Text.PlainText
                    font.family: Theme.dataFamily
                    text: (root.selectedFilesystem === "fat32" ? "FAT32" : "exFAT") + " (MBR)"
                }
                Label { textFormat: Text.PlainText; text: "New label"; color: Theme.textMuted; font.pointSize: Theme.fontSmall }
                Label { textFormat: Text.PlainText; font.family: Theme.dataFamily; text: confirmDialog.confirmTarget }
            }

            FixedDriveCheck {
                id: fixedDriveCheck
                objectName: "driveCheck"
                visible: confirmDialog.needsDriveCheck
                Layout.fillWidth: true
                driveName: root.selectedDisk ? root.selectedDisk.label : ""
            }

            SelectableText {
                Layout.fillWidth: true
                wrapMode: TextEdit.WordWrap
                color: Theme.textMuted
                text: "Type " + confirmDialog.confirmTarget + " to confirm"
            }
            TextField {
                id: confirmField
                objectName: "confirmField"
                Layout.fillWidth: true
            }
        }
    }

    PageScrollView {
        anchors.fill: parent
        anchors.margins: 16

        ColumnLayout {
            width: parent.width
            spacing: Theme.sectionSpacing

            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                color: Theme.textMuted
                text: "Prepares a drive so it's readable on CDJs, XDJs, and Denon Engine players. Pick a "
                    + "drive below; Seabass already knows which format fits it."
            }

            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                color: Theme.danger
                visible: controller.errorMessage.length > 0
                text: controller.errorMessage
            }
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                color: Theme.good
                visible: controller.statusMessage.length > 0
                text: controller.statusMessage
            }

            PageSection {
                title: "1. Choose a drive"
                Layout.fillWidth: true
                ColumnLayout {
                    anchors.fill: parent
                    spacing: 4

                    Label {
                        textFormat: Text.PlainText
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        text: root.disks.length > 0
                            ? "Every removable drive Seabass can see, formatted or not."
                            : root.controller.listing === true ? "Looking for drives..."
                            : "No removable drives found. Plug one in and it will appear here."
                    }

                    ButtonGroup { id: driveGroup }

                    Repeater {
                        model: root.disks
                        delegate: RadioButton {
                            // A screen reader ticks it as a click does (see SeabassCheckBox).
                            Accessible.onToggleAction: click()
                            Accessible.onPressAction: click()
                            id: driveRadio
                            objectName: "driveRadio"
                            required property var modelData
                            required property int index
                            Layout.fillWidth: true
                            ButtonGroup.group: driveGroup
                            enabled: modelData.silent !== true
                            checked: root.selectedIndex === index
                            // FluentWinUI3's RadioButton indicator is only
                            // pinned to the left when `text` is non-empty --
                            // left blank (as it was, since the visible
                            // label lives in contentItem below), the style
                            // centers the indicator in the middle of the
                            // row instead. Doubles as the accessible name,
                            // which a custom contentItem doesn't provide on
                            // its own.
                            text: modelData.label
                            // onClicked, not onToggled: clicking the
                            // already-selected drive again is meant to
                            // unselect it, but re-clicking an already-
                            // checked exclusive RadioButton never actually
                            // changes `checked` (nothing to toggle), so
                            // onToggled would never fire for that case.
                            // onClicked fires on every press+release
                            // inside the button regardless of whether
                            // checked changed, so it can tell the two
                            // cases apart itself.
                            onClicked: root.applySelection(root.selectedIndex === index ? -1 : index)

                            // Control.leftPadding (tried first) turned out
                            // not to reliably shift a RowLayout-based
                            // contentItem clear of the indicator -- unlike
                            // Label.leftPadding (used below for the format
                            // RadioButtons), which Text's own internal
                            // layout genuinely respects regardless of
                            // whatever x/width Control's resizeContent()
                            // externally imposes, RowLayout has no
                            // comparable internal padding concept of its
                            // own. Confirmed via an actual offscreen
                            // screenshot (Xvfb + xdotool + xwd, cropped
                            // and zoomed 4x) that leftPadding alone still
                            // left the checked indicator drawn directly
                            // over "WHALESHARK2"'s first two letters.
                            // Layout.leftMargin on the RowLayout's own
                            // first child is a real Qt Quick Layouts
                            // property RowLayout consumes internally when
                            // positioning its children -- immune to the
                            // same external-stomping problem since
                            // nothing outside the RowLayout ever touches
                            // it.
                            contentItem: RowLayout {
                                spacing: 10
                                opacity: driveRadio.enabled ? 1.0 : 0.5

                                ColumnLayout {
                                    Layout.fillWidth: true
                                    Layout.leftMargin: driveRadio.indicator.width + driveRadio.spacing
                                    spacing: 2
                                    Label {
                                        textFormat: Text.PlainText
                                        text: driveRadio.modelData.label
                                        font.pointSize: Theme.fontNormal
                                    }
                                    Label {
                                        textFormat: Text.PlainText
                                        objectName: "driveSubtitleLabel"
                                        Layout.fillWidth: true
                                        elide: Text.ElideRight
                                        color: Theme.textMuted
                                        font.family: Theme.dataFamily
                                        font.pointSize: Theme.fontTiny
                                        // "empty" only when the drive was actually
                                        // looked at: an unmounted one is just unknown.
                                        text: driveRadio.modelData.silent === true
                                            ? (driveRadio.modelData.wholeDiskPath + " · doesn't answer")
                                            : driveRadio.modelData.hasNoFilesystem
                                            ? (driveRadio.modelData.wholeDiskPath + " · no filesystem")
                                            : (driveRadio.modelData.wholeDiskPath + " · "
                                                + (!driveRadio.modelData.mounted ? "not mounted"
                                                    : (driveRadio.modelData.rootEntries.length > 0
                                                        ? driveRadio.modelData.rootEntries.join(", ")
                                                        : (driveRadio.modelData.rootUnlisted ? "contents unknown" : "empty"))))
                                    }
                                }
                                StatusBadge {
                                    objectName: "driveStatusBadge"
                                    // "In use" used to render exactly like
                                    // "Blank" (both Theme.good) -- correct
                                    // for a genuinely empty drive, but
                                    // misleading for one that already has
                                    // real (non-DJ-library) files on it:
                                    // formatting loses those too.
                                    label: driveRadio.modelData.silent === true ? "Doesn't answer"
                                        : driveRadio.modelData.hasDjLibrary ? "Has a DJ library"
                                        : (driveRadio.modelData.hasNoFilesystem ? "Blank" : "Data will be lost")
                                    badgeColor: driveRadio.modelData.silent === true ? Theme.textMuted
                                        : driveRadio.modelData.hasDjLibrary ? Theme.danger
                                        : (driveRadio.modelData.hasNoFilesystem ? Theme.good : Theme.danger)
                                }
                                Label {
                                    textFormat: Text.PlainText
                                    font.family: Theme.dataFamily
                                    color: Theme.textMuted
                                    text: Math.round(driveRadio.modelData.capacityBytes / (1000*1000*1000)) + " GB"
                                }
                            }
                        }
                    }
                }
            }

            PageSection {
                objectName: "formatGroupBox"
                title: "2. Choose a format"
                Layout.fillWidth: true
                // Greyed out (not hidden) until a drive is picked -- shows
                // what's coming next rather than making the page jump
                // around every time the drive selection changes.
                enabled: root.selectedDisk !== null
                ColumnLayout {
                    anchors.fill: parent
                    spacing: 4

                    Label {
                        textFormat: Text.PlainText
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        text: root.selectedDisk
                            ? ("Recommended for this " + Math.round(root.selectedDisk.capacityBytes / (1000*1000*1000))
                                + " GB drive, based on the widest player compatibility.")
                            : ""
                    }

                    ButtonGroup { id: fsGroup }

                    RadioButton {
                        // A screen reader ticks it as a click does (see SeabassCheckBox).
                        Accessible.onToggleAction: click()
                        Accessible.onPressAction: click()
                        id: fat32Radio
                        objectName: "fat32Radio"
                        Layout.fillWidth: true
                        Layout.maximumWidth: 560
                        // Without this, Layout.fillWidth can't actually
                        // shrink the control below its own implicitWidth,
                        // and a wrapping Label's implicitWidth is still
                        // its full *unwrapped* single-line width (wrapMode
                        // only affects rendering once a width is already
                        // imposed, not the implicit-size calculation) --
                        // so the button (and the whole page) was forced at
                        // least as wide as this row's longest unwrapped
                        // string, overflowing a narrower window instead of
                        // the text ever actually wrapping.
                        Layout.minimumWidth: 0
                        ButtonGroup.group: fsGroup
                        checked: root.selectedFilesystem === "fat32"
                        enabled: root.fat32Available
                        // See driveRadio's comment above: non-empty text
                        // is what keeps FluentWinUI3's indicator pinned
                        // left instead of centered.
                        text: "FAT32 · Works on every player"
                        onToggled: if (checked) root.selectedFilesystem = "fat32"

                        // A custom contentItem, so this can wrap -- the
                        // default RadioButton contentItem doesn't. Uses
                        // Label's own `leftPadding` (a real Text/Label
                        // property that Text's internal layout genuinely
                        // respects, both for where it paints and for how
                        // much width is left to wrap/elide within), NOT a
                        // manual `x`/`width` binding: Control's own
                        // resizeContent() imperatively calls
                        // contentItem->setPosition()/setSize() on every
                        // relayout, silently overwriting a plain `x:`/
                        // `width:` QML binding out from under it. That's
                        // what caused the checked-state overlap bug this
                        // page shipped with twice already -- confirmed
                        // via an actual offscreen screenshot
                        // (DISPLAY=:99 xdotool + xwd, not just a
                        // synthetic test) that the checked radio's own
                        // indicator visibly overlapped "FAT32"'s first
                        // couple of characters. leftPadding is left
                        // completely alone by resizeContent(), so it
                        // can't be clobbered the same way.
                        contentItem: Label {
                            textFormat: Text.PlainText
                            objectName: "fat32Label"
                            leftPadding: fat32Radio.indicator.width + fat32Radio.spacing
                            wrapMode: Text.WordWrap
                            verticalAlignment: Text.AlignVCenter
                            text: "FAT32 · Works on every player"
                                + (root.recommendedFilesystem === "fat32" ? "  (Recommended)" : "")
                        }
                    }
                    Label {
                        textFormat: Text.PlainText
                        Layout.fillWidth: true
                        Layout.maximumWidth: 560
                        Layout.leftMargin: 28
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        font.pointSize: Theme.fontSmall
                        text: root.fat32Available
                            ? "Very long recordings or lossless masters over 4 GB won't fit. Everything else "
                                + "is unaffected."
                            : "Not available for this drive: Windows can't create a FAT32 filesystem this large."
                    }

                    RadioButton {
                        // A screen reader ticks it as a click does (see SeabassCheckBox).
                        Accessible.onToggleAction: click()
                        Accessible.onPressAction: click()
                        id: exfatRadio
                        objectName: "exfatRadio"
                        Layout.fillWidth: true
                        Layout.maximumWidth: 560
                        // See fat32Radio's own comment above.
                        Layout.minimumWidth: 0
                        ButtonGroup.group: fsGroup
                        checked: root.selectedFilesystem === "exfat"
                        // See driveRadio's comment above: non-empty text
                        // is what keeps FluentWinUI3's indicator pinned
                        // left instead of centered.
                        text: "exFAT · Modern players, no file-size limit"
                        onToggled: if (checked) root.selectedFilesystem = "exfat"

                        // See fat32Radio's own comment: leftPadding, not
                        // a manual x/width binding.
                        contentItem: Label {
                            textFormat: Text.PlainText
                            objectName: "exfatLabel"
                            leftPadding: exfatRadio.indicator.width + exfatRadio.spacing
                            wrapMode: Text.WordWrap
                            verticalAlignment: Text.AlignVCenter
                            text: "exFAT · Modern players, no file-size limit"
                                + (root.recommendedFilesystem === "exfat" ? "  (Recommended)" : "")
                        }
                    }
                    Label {
                        textFormat: Text.PlainText
                        Layout.fillWidth: true
                        Layout.maximumWidth: 560
                        Layout.leftMargin: 28
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        font.pointSize: Theme.fontSmall
                        text: qsTr("CDJ-3000(X), OPUS-QUAD, XDJ-XZ/RX3/AZ/AN, OMNIS-DUO, Denon Prime & "
                            + "%1 (2022 or newer). Older players won't read it at all.").arg(FormatLabels.engineDjOs)
                    }

                    Label {
                        textFormat: Text.PlainText
                        Layout.fillWidth: true
                        Layout.maximumWidth: 560
                        Layout.topMargin: 6
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        font.pointSize: Theme.fontSmall
                        text: "Drives over 32 GB always use exFAT: Windows itself can't create a FAT32 "
                            + "filesystem larger than that, so bigger sticks aren't limited by the old 32 GB "
                            + "ceiling, they just skip FAT32 automatically."
                    }
                }
            }

            PageSection {
                objectName: "nameGroupBox"
                title: "3. Name it"
                Layout.fillWidth: true
                // See "2. Choose a format" above: greyed out, not hidden.
                enabled: root.selectedDisk !== null
                ColumnLayout {
                    anchors.fill: parent
                    spacing: 4
                    TextField {
                        id: volumeLabelField
                        objectName: "volumeLabelField"
                        Layout.fillWidth: true
                        Layout.maximumWidth: 320
                        placeholderText: "Name this drive..."
                        // FAT32/exFAT volume labels are limited by the
                        // filesystem spec itself (not a Seabass choice):
                        // 11 characters for FAT32, 15 for exFAT.
                        maximumLength: root.selectedFilesystem === "fat32" ? 11 : 15
                    }
                    Label {
                        textFormat: Text.PlainText
                        Layout.fillWidth: true
                        Layout.maximumWidth: 320
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        font.pointSize: Theme.fontSmall
                        text: root.selectedFilesystem === "fat32"
                            ? "Up to 11 characters for FAT32."
                            : "Up to 15 characters for exFAT."
                    }
                }
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: 4
                Item { Layout.fillWidth: true }
                Button {
                    objectName: "openConfirmButton"
                    text: "Format Drive…"
                    enabled: root.selectedDisk !== null && root.selectedDisk.silent !== true && !controller.busy
                    onClicked: confirmDialog.open()
                }
            }
        }
    }
}
