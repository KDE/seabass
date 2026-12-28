// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Creates empty libraries on a stick that has none (#367), so that Seabass
// and a player can use a stick rekordbox never exported to.
Page {
    id: root
    required property string stickLabel
    required property string mountPoint
    // Only used to re-detect once the libraries exist; see onWriteFinished.
    required property var mediaController

    LibrariesCreatorController {
        id: controller
    }
    // The stick the page shows is the one create() may write (#383).
    Component.onCompleted: controller.readStick(root.mountPoint)
    // Exposed for tests, as EngineLibraryCreatorPage's.
    readonly property alias controller: controller

    property bool deviceLibrary: true
    // Kept while DeviceLibrary is off, so ticking that again brings it back.
    property bool oneLibraryWanted: true
    readonly property bool oneLibrary: root.deviceLibrary && root.oneLibraryWanted
    property bool engine: true
    // 3.x, as Create Engine Library.
    property int schemaGeneration: 2

    // What takes the libraries away again; PIONEER/USBANLZ comes with the
    // first import. Not all of PIONEER: a player's settings are in it.
    readonly property string foldersToDelete: {
        const folders = root.deviceLibrary ? ["PIONEER/rekordbox"] : [];
        if (root.deviceLibrary) {
            folders.push("PIONEER/USBANLZ (once there is one)");
        }
        if (root.engine) {
            folders.push("Engine Library");
        }
        return folders.length > 1 ? folders.slice(0, -1).join(", ") + " and " + folders[folders.length - 1] : folders.join("");
    }
    readonly property string chosenNames: {
        const names = [];
        if (root.deviceLibrary) {
            names.push("DeviceLibrary");
        }
        if (root.oneLibrary) {
            names.push("OneLibrary");
        }
        if (root.engine) {
            names.push(FormatLabels.engineDjLibrary);
        }
        return names.length < 2 ? names.join("")
            : names.slice(0, -1).join(", ") + " and " + names[names.length - 1];
    }

    function create() {
        controller.create(root.mountPoint, root.deviceLibrary, root.oneLibrary, root.engine, root.schemaGeneration,
                          root.stickLabel);
    }

    header: ToolBar {
        // Every side zeroed: see EngineLibraryCreatorPage.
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
                stack: root.StackView.view
                middleLabel: root.stickLabel
                title: "Create Libraries"
                backEnabled: !controller.busy
                backDisabledTooltip: "Wait for creation to finish before leaving this page"
                onHomeRequested: root.StackView.view.pop(null)
                onBackRequested: root.StackView.view.pop()
            }
            // The card that opens this page is behind the setting.
            ExperimentalBadge {
                Layout.alignment: Qt.AlignVCenter
            }
            Item { Layout.fillWidth: true }
            SeabassBusyIndicator { running: controller.busy; visible: controller.busy; implicitWidth: 20; implicitHeight: 20 }
        }
    }

    MessageDialog {
        id: confirmDialog
        objectName: "confirmDialog"
        severity: SeabassDialog.Warning
        title: "Create Libraries?"
        headline: "This creates on this stick, empty: " + root.chosenNames + "."
        detailText: "Nothing that is on the stick now is changed or removed. This is new: no player has been tried with "
            + "such a stick yet. There is no Undo: to go back, delete " + root.foldersToDelete + "."
        acceptText: "Create"
        onAccepted: root.create()
    }
    LockedLibraryDialog {
        id: lockedDialog
        objectName: "lockedDialog"
        onRemoveLockRequested: {
            EditSessionRegistry.removeLock(controller.libraryId);
            root.create();
        }
    }
    // OK goes back unless something went wrong: with its libraries made,
    // the stick has nothing more to do here.
    OperationSummaryDialog {
        id: summaryDialog
        objectName: "summaryDialog"
        onAccepted: {
            if (controller.errorMessage.length === 0 && root.StackView.view) {
                root.StackView.view.pop();
            }
        }
    }
    Connections {
        target: controller
        function onLockRefused(holder) { lockedDialog.openFor(controller.libraryId, holder); }
        function onWriteFinished(summary) {
            // What the stick has is a snapshot nothing else takes again
            // (see EngineLibraryCreatorPage). A failure may have written.
            if (!summary.cancelled) {
                root.mediaController.detect();
            }
            summaryDialog.show(summary);
        }
    }

    PageScrollView {
        anchors.fill: parent
        anchors.margins: 16

        ColumnLayout {
            width: parent.width
            spacing: Theme.sectionSpacing

            PageSection {
                title: "Libraries to create"
                Layout.fillWidth: true
                ColumnLayout {
                    anchors.fill: parent
                    spacing: 4
                    SeabassCheckBox {
                        objectName: "deviceLibraryBox"
                        text: "DeviceLibrary, for Pioneer DJ and AlphaTheta players"
                        checked: root.deviceLibrary
                        onToggled: root.deviceLibrary = checked
                    }
                    SeabassCheckBox {
                        objectName: "oneLibraryBox"
                        text: "OneLibrary, for their newest players; it always comes together with DeviceLibrary"
                        enabled: root.deviceLibrary
                        checked: root.oneLibrary
                        onToggled: {
                            root.oneLibraryWanted = checked;
                            // Without the tick while DeviceLibrary is off.
                            checked = Qt.binding(() => root.oneLibrary);
                        }
                    }
                    SeabassCheckBox {
                        objectName: "engineBox"
                        text: qsTr("%1, for Denon DJ players").arg(FormatLabels.engineDjLibrary)
                        checked: root.engine
                        onToggled: root.engine = checked
                    }
                    Label {
                        textFormat: Text.PlainText
                        objectName: "musicNote"
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        text: "The libraries are empty. Music that is already on this stick is not in them yet. To "
                            + "add it, drag it from the stick onto All tracks in Browse Library. It stays where it is."
                    }
                }
            }

            EngineSchemaChoice {
                objectName: "schemaChoice"
                Layout.fillWidth: true
                visible: root.engine
                schemaGeneration: root.schemaGeneration
                onChosen: generation => root.schemaGeneration = generation
            }

            Button {
                objectName: "createButton"
                text: "Create Libraries"
                enabled: !controller.busy && root.chosenNames.length > 0
                onClicked: confirmDialog.open()
            }

            Label {
                textFormat: Text.PlainText
                objectName: "errorLabel"
                visible: controller.errorMessage.length > 0
                text: controller.errorMessage
                color: Theme.danger
                wrapMode: Text.WordWrap
                Layout.fillWidth: true
            }
        }
    }

    BusyOverlay {
        anchors.fill: parent
        busy: controller.busy
        current: controller.current
        total: controller.total
        label: "Creating the libraries... Do not remove your USB stick."
        cancellable: controller.cancellable
        onCancelRequested: controller.cancelWrite()
    }
}
