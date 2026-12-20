// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// #381, second half: a shared control in src/gui/qml/common is created
// here with NO width and NO anchors (only the content its props
// carry) and must still have an implicit size. A control whose implicit
// size is 0 lands at 0 px the moment a page drops it into a layout
// without sizing it (the library switcher in four page headers was
// exactly that), and the page's own test only catches it if the page
// happens to be swept. This file catches it at the control.
//
// The data's kind says which part of its size the component owns when
// it is created bare:
//
//   "both": it sizes itself; implicitWidth and implicitHeight must both
//   be above 0.
//   "width" / "height": it owns one dimension and spans the other from
//   its parent (a bar or banner spans the width and owns its height, a
//   scrollbar spans the height and owns its width); the owned dimension
//   must be above 0.
//   "parent": its contract is to take its size from its parent or from
//   the child it holds (an overlay that fills the page, a delegate a
//   view sizes, a scrim that shades what is under it, an entrance slot
//   around one button, a column that centres itself in its parent).
//   Created bare it has no size to claim, so there is nothing to assert
//   here; its placement is checked where it is used, by
//   tst_PageControlSizes, which forces every page's overlays on and
//   requires them to cover the page.
//
// Not listed at all: the non-visual objects (ThemePalette, Heartbeat,
// HotCueShortcuts, PlayPauseShortcut): they have no size to have.
TestCase {
    id: testCase
    name: "CommonControlSizes"
    width: 800
    height: 600
    visible: true
    when: windowShown

    readonly property string commonDir: "qrc:/qt/qml/SeabassGui/src/gui/qml/common/"

    MediaController { id: realMedia }
    PlaybackController { id: realPlayback }
    AppSettingsController { id: realAppSettings }
    BackupAdvisorController { id: realAdvisor }

    Flickable { id: dummyFlickable; width: 200; height: 200; visible: false }

    function test_everySharedControlHasAnImplicitSize_data() {
        return [
            {tag: "ActionCard", kind: "both",
             props: {text: "Open", cardTitle: "Title", cardSubtitle: "Sub", cardIcon: "arrow-down"}},
            {tag: "AppHeaderButtons", kind: "both", props: {current: "home"}},
            {tag: "AppHeaderOverlay", kind: "both", props: {stackView: testCase}},
            {tag: "ArtworkImage", kind: "parent", props: {}},
            {tag: "BackBreadcrumb", kind: "both", props: {title: "Home"}},
            {tag: "BigScrollBar", kind: "width", props: {}},
            {tag: "BusyOverlay", kind: "parent", props: {busy: false}},
            {tag: "Card", kind: "both", props: {}},
            {tag: "CheckmarkCanvas", kind: "parent", props: {}},
            {tag: "ConfirmationToast", kind: "both", props: {text: "Saved"}},
            {tag: "CueCoveragePie", kind: "both", props: {}},
            {tag: "DamagedAudioBadge", kind: "parent", props: {}},
            {tag: "DirectWriteRefusedDialog", kind: "both", props: {headline: "Refused", detailText: "Why"}},
            {tag: "DjSoftwareRunningDialog", kind: "both", props: {guard: ({}), headline: "Running", detailText: "Why"}},
            {tag: "EditSessionHost", kind: "parent", props: {libraryId: ""}},
            {tag: "EjectHeldDialog", kind: "both", props: {mediaController: realMedia, headline: "Held", detailText: "Why"}},
            {tag: "EmptyState", kind: "height", props: {text: "Nothing here", detail: "Why"}},
            {tag: "EntranceSlot", kind: "parent", props: {}},
            {tag: "ExperimentalBadge", kind: "both", props: {}},
            {tag: "FadeStackView", kind: "parent", props: {}},
            {tag: "FixedDriveCheck", kind: "both", props: {driveName: "Drive"}},
            {tag: "GoldenColumn", kind: "parent", props: {}},
            {tag: "HealthCheckCard", kind: "height", props: {title: "Check", summary: "Summary"}},
            {tag: "HealthCheckPage", kind: "both", props: {stickLabel: "TESTSTICK", rekordboxPath: "/nonexistent/TESTSTICK/PIONEER", enginePath: "/nonexistent/TESTSTICK/Engine Library"}},
            {tag: "HeartIcon", kind: "both", props: {}},
            {tag: "HomeIcon", kind: "both", props: {}},
            {tag: "HomeRail", kind: "both", props: {sticks: []}},
            {tag: "IconLabel", kind: "both",
             props: {text: "Label", iconName: "arrow-down"}},
            {tag: "IconToolButton", kind: "both",
             props: {iconName: "arrow-down", text: "Home"}},
            {tag: "InfoButton", kind: "both", props: {explanationTitle: "Title", explanationText: "Text"}},
            {tag: "ListenCloseGuard", kind: "both", props: {headline: "Leaving", detailText: "Why"}},
            {tag: "LockedLibraryDialog", kind: "both", props: {headline: "Locked", detailText: "Why"}},
            {tag: "MessageDialog", kind: "both", props: {headline: "Head", detailText: "Detail"}},
            {tag: "MessagePopup", kind: "both", props: {headline: "Head", detailText: "Detail"}},
            {tag: "MetadataListToolbar", kind: "both", props: {summary: "3 tracks"}},
            {tag: "MetadataTrackDelegate", kind: "parent", props: {index: 0}},
            {tag: "OperationSummaryDialog", kind: "both", props: {headline: "Done", detailText: "Detail"}},
            {tag: "PageScrollView", kind: "parent", props: {}},
            {tag: "PageSection", kind: "both", props: {title: "Section"}},
            {tag: "PageTitle", kind: "both", props: {text: "Title"}},
            {tag: "PanelPopup", kind: "both", props: {}},
            {tag: "PassiveProgress", kind: "parent", props: {running: true, summary: "Scanning", total: 10, done: 3}},
            {tag: "PlayableCover", kind: "parent", props: {}},
            {tag: "ProgressReport", kind: "both", props: {unitsTotal: 10, unitsDone: 3, unitName: "tracks"}},
            {tag: "ProgressTrack", kind: "height", props: {}},
            {tag: "QueueCloseGuard", kind: "both", props: {headline: "Busy", detailText: "Why"}},
            {tag: "ReplaceUnreadableDialog", kind: "both", props: {headline: "Unreadable", detailText: "Why"}},
            {tag: "RowHoverShade", kind: "parent", props: {}},
            {tag: "SaveOverlayButton", kind: "both", props: {session: null}},
            {tag: "ScrollCollapse", kind: "parent", props: {flickable: dummyFlickable}},
            {tag: "SeabassBusyIndicator", kind: "both", props: {}},
            {tag: "SeabassCheckBox", kind: "both", props: {text: "Check"}},
            {tag: "SeabassDialog", kind: "both", props: {headline: "Head", detailText: "Detail"}},
            {tag: "SeabassIcon", kind: "both",
             props: {iconName: "arrow-down"}},
            {tag: "SelectableLine", kind: "both", props: {text: "Line"}},
            {tag: "SelectableText", kind: "both", props: {text: "Some text"}},
            {tag: "SortableTableHeader", kind: "both", props: {label: "Name", sortKey: "name"}},
            {tag: "SpaceReclaimBar", kind: "height", props: {totalBytes: 1000, freeBytes: 400, reclaimableBytes: 200}},
            {tag: "StatValue", kind: "both", props: {text: "1,234"}},
            {tag: "StatusBadge", kind: "both", props: {label: "OK", badgeColor: "green"}},
            {tag: "StickGoneDialog", kind: "both", props: {headline: "Gone", detailText: "Why"}},
            {tag: "StickHeaderRow", kind: "height", props: {row: {label: "TESTSTICK", mountPoint: "/nonexistent/TESTSTICK", devicePath: "", isSdCard: false, isFolder: false, mounted: true, readOnly: false, hasRekordbox: true, hasEngine: false, hasOneLibrary: false, rekordboxPath: "/nonexistent/TESTSTICK/PIONEER", enginePath: "", totalBytes: 1000, freeBytes: 400, capacityBytes: 1000, safeToUnplug: true, slowWrite: false, syncNeeded: false, engineUpdate: ""}, mediaController: realMedia, playbackController: realPlayback}},
            {tag: "StickRemovedDialog", kind: "both", props: {headline: "Removed", detailText: "Why"}},
            {tag: "StickToolCards", kind: "height", props: {row: ({}), group: "tools", mediaController: realMedia, appSettingsController: realAppSettings, backupAdvisor: realAdvisor}},
            {tag: "Subtitle", kind: "both", props: {text: "Subtitle"}},
            {tag: "TableHeaderLabel", kind: "both", props: {label: "Name"}},
            {tag: "TabListView", kind: "parent", props: {}},
            {tag: "TransferOverlay", kind: "parent", props: {active: false, title: "Working"}},
            {tag: "TransferProgressFrame", kind: "parent", props: {}},
            {tag: "TransferResultFrame", kind: "parent", props: {}},
            {tag: "TypedConfirmDialog", kind: "both", props: {headline: "Confirm", detailText: "Detail"}},
            {tag: "UnreferencedFilesNotice", kind: "both", props: {info: {filesFound: 3, bytesHuman: "1 MB", catalogsConsulted: ["rekordbox"], unreadable: 0}}},
            {tag: "UnsavedChangesDialog", kind: "both", props: {headline: "Unsaved", detailText: "Why"}},
            {tag: "WarningBanner", kind: "height", props: {text: "Warning"}},
            {tag: "WatermarkLayer", kind: "parent", props: {}},
            {tag: "WatermarkRing", kind: "parent", props: {playbackController: realPlayback}},
            {tag: "WriteProgressDialog", kind: "both", props: {session: ({}), headline: "Writing", detailText: "Detail"}},
        ];
    }

    function test_everySharedControlHasAnImplicitSize(row) {
        const component = Qt.createComponent(commonDir + row.tag + ".qml");
        compare(component.status, Component.Ready, row.tag + ": " + component.errorString());
        const control = createTemporaryObject(component, testCase, row.props);
        verify(control !== null, row.tag + " did not instantiate");
        // Popups (the dialogs) are not Items: they have width but no
        // children of their own. Their implicit size is computed without
        // a frame, so there is nothing to wait for.
        if ("children" in control && !("contentChildren" in control)) {
            waitForRendering(control);
        }
        if (row.kind === "both" || row.kind === "width") {
            verify(control.implicitWidth > 0,
                   row.tag + " created with no width or anchors has implicitWidth " + control.implicitWidth);
        }
        if (row.kind === "both" || row.kind === "height") {
            verify(control.implicitHeight > 0,
                   row.tag + " created with no width or anchors has implicitHeight " + control.implicitHeight);
        }
    }
}
