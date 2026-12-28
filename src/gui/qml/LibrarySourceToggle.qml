// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Templates as T
import SeabassGui

// Browse Library's own three-way catalog switch -- Engine OS, Rekordbox's
// classic per-USB Device Library, and Rekordbox 7's newer OneLibrary
// (Device Library Plus). Deliberately separate from FormatToggle.qml
// (used everywhere else): that's a persisted, binary Rekordbox/Engine
// setting shared by Clean Up, Sync, and Local Cue Backup, none of which
// have an "onelibrary" write path -- this is browse-only, scoped to this
// one page, and not persisted. See AboutPage.qml for the fuller
// explanation of what distinguishes all three.
//
// A combo box rather than the three side-by-side buttons this used to be.
// Three buttons cost the header three labels' worth of width permanently,
// on a row that also carries the breadcrumb -- and the breadcrumb was what
// gave way, eliding the stick's name to pay for two catalogs the reader
// isn't currently looking at. The picker now states the one that is and
// costs one label.
// T.ComboBox, not ComboBox: every part is supplied below, so the style's own
// parts would only be built and thrown away -- and Breeze's, anchored to
// parent.top, log a TypeError when that discarded copy is collected.
T.ComboBox {
    id: root
    objectName: "librarySourceToggle"
    // The template has no width of its own: without this the control is 0
    // wide wherever nobody else gives it one, as in a page header.
    implicitWidth: Math.max(implicitBackgroundWidth + leftInset + rightInset,
                            implicitContentWidth + leftPadding + rightPadding)
    // Not the style's height: see Theme.compactControlHeight.
    implicitHeight: Theme.compactControlHeight
    property string current: "rekordbox"
    property bool hasRekordbox: true
    property bool hasEngine: true
    property bool hasOneLibrary: true
    // Distinct from hasOneLibrary: a page can have a real OneLibrary
    // export present (hasOneLibrary true) but still not support it for
    // the specific operation this toggle drives -- e.g. CleanupPage's
    // destructive removal, which needs OneLibraryCueWriter to reassign a
    // removed track's playlist membership to the survivor and doesn't
    // yet (see cleanup_controller.cpp's own comment). Defaults to
    // mirroring hasOneLibrary, so a page that never sets this keeps the
    // exact same enabled/disabled behavior as before this existed.
    property bool oneLibrarySupported: hasOneLibrary
    // Overrides the disabled tooltip specifically for the "present but
    // not supported here" case above -- the default tooltip below
    // ("Not present on this export") would be actively wrong there.
    property string oneLibraryUnsupportedReason: ""
    // Not named currentChanged -- `property string current` already
    // auto-generates that signal (with no arguments) for its own change
    // notification; declaring another signal with the same name here
    // would collide with it.
    signal sourceRequested(string value)

    // Glyphs are original/generic, not reproductions of either company's
    // real logo -- same principle FormatToggle.qml's own comment states.
    // The tooltips name the vendor and, for the two Rekordbox catalogs,
    // which of them is the newer: a reader picking between DeviceLibrary
    // and OneLibrary needs to tell them apart, and the on-disk file names
    // they used to quote answered a question nobody browsing a library is
    // asking. AboutPage.qml still carries the full story, file names and
    // all, for anyone who wants it.
    readonly property var entries: [
        {
            value: "engine",
            label: FormatLabels.label("engine"),
            selectable: root.hasEngine,
            tooltip: "Denon's own library, read directly by Engine DJ hardware "
                + "(SC5000, Prime series, ...)."
        },
        {
            value: "rekordbox",
            label: FormatLabels.label("rekordbox"),
            selectable: root.hasRekordbox,
            tooltip: qsTr("Pioneer's classic per-stick export, read directly by CDJs "
                + "and XDJs. The older of the two %1 catalogs, and every "
                + "%1 export has it.").arg(FormatLabels.rekordbox)
        },
        {
            value: "onelibrary",
            label: "OneLibrary",
            selectable: root.hasOneLibrary && root.oneLibrarySupported,
            // A plain call, not an inline block: an object literal's value
            // is an expression, and the three-branch version this used to
            // be only parsed because it sat directly in a QML binding.
            // The binding still re-evaluates when any property the
            // function touches changes -- dependency capture follows the
            // call.
            tooltip: root.oneLibraryTooltip()
        }
    ]

    function oneLibraryTooltip() {
        if (!root.hasOneLibrary) {
            return qsTr("Not present on this export: OneLibrary only exists on "
                + "newer %1 exports.").arg(FormatLabels.rekordbox);
        }
        if (!root.oneLibrarySupported && root.oneLibraryUnsupportedReason.length > 0) {
            return root.oneLibraryUnsupportedReason;
        }
        return qsTr("Pioneer's newer catalog, written by %1 7. Mirrors "
            + "DeviceLibrary's tracks in a richer schema, and you can add "
            + "cues to it directly.").arg(FormatLabels.rekordbox);
    }

    model: entries
    textRole: "label"
    valueRole: "value"

    // One-way: the page owns `current` and hands it back changed (or not)
    // after its own checks, so the selection can never run ahead of the
    // catalog actually being shown. indexOfValue needs the model, hence
    // the guard for the moment before it exists.
    currentIndex: count > 0 ? indexOfValue(root.current) : -1

    // Every route to a selection ends here, because the page -- not this
    // control -- owns which catalog is shown. A disabled entry stays
    // clickable precisely so its tooltip can say why it is unavailable
    // (see the delegate), which is why the check lives here rather than
    // in `enabled`.
    function selectEntry(index) {
        const entry = root.entries[index];
        // Closed even when the answer is no. The entry is deliberately
        // still live, so without this a click on an unavailable catalog
        // did nothing whatsoever -- list still open, nothing moved --
        // which reads as a hung control rather than as a refusal.
        root.popup.close();
        if (!entry || !entry.selectable) {
            return;
        }
        if (entry.value !== root.current) {
            root.sourceRequested(entry.value);
        }
    }

    // Arrow keys on a closed ComboBox are handled in C++
    // (incrementCurrentIndex/decrementCurrentIndex): they write
    // currentIndex directly, never reaching selectEntry(). Left alone,
    // Down on a picker showing DeviceLibrary relabelled the header
    // "OneLibrary" -- emitting no sourceRequested, so the page went on
    // showing DeviceLibrary -- and did it even where OneLibrary is not on
    // the stick at all. So the keys are taken over here and routed the
    // same way a click is, skipping catalogs this export does not have.
    Keys.onPressed: (event) => {
        if (root.popup.visible) {
            return;
        }
        if (event.key === Qt.Key_Down) {
            root.stepTo(1);
            event.accepted = true;
        } else if (event.key === Qt.Key_Up) {
            root.stepTo(-1);
            event.accepted = true;
        }
    }

    // A click on an entry ends in the delegate's onClicked, with the
    // delegate's own index. The ComboBox's activated comes with it for
    // that click (under org.kde.desktop and Qt 6.8.3 both; in 6.8.3 with
    // the index of the CURRENT entry, not the one clicked, so a click
    // asked for nothing when only activated was listened to), and alone
    // for Return/Enter in the open popup. So activated waits one turn of
    // the event loop and asks only if no click just did: one request per
    // click on every style and Qt version.
    property double lastClickMs: 0
    onActivated: (index) => Qt.callLater(() => {
        if (Date.now() - root.lastClickMs > 250) {
            root.selectEntry(index);
        }
    })

    function stepTo(delta) {
        for (var n = 1; n <= root.entries.length; ++n) {
            const next = root.currentIndex + delta * n;
            if (next < 0 || next >= root.entries.length) {
                return;
            }
            if (root.entries[next].selectable) {
                root.selectEntry(next);
                return;
            }
        }
    }

    // The backstop for anything else that writes currentIndex from C++.
    // What is displayed mirrors `current` or the control is lying about
    // which catalog the page is showing.
    onCurrentIndexChanged: {
        if (root.count === 0) {
            return;
        }
        const want = root.indexOfValue(root.current);
        if (want >= 0 && root.currentIndex !== want) {
            root.currentIndex = want;
        }
    }

    ToolTip.visible: hovered && !popup.visible && ToolTip.text.length > 0
    ToolTip.text: {
        const entry = root.entries[root.currentIndex];
        return entry ? entry.tooltip : "";
    }

    contentItem: RowLayout {
        spacing: 4

        Label {
            textFormat: Text.PlainText
            id: currentName
            objectName: "catalogName"
            leftPadding: 8
            text: {
                const entry = root.entries[root.currentIndex];
                return entry ? entry.label : "";
            }
            color: Theme.text
            elide: Text.ElideRight
            Layout.fillWidth: true
        }
    }

    // The style's own indicator does not survive the background override
    // below (and on this KDE system it draws nothing legible against the
    // app's palette anyway), so the control drew as a bordered box with a
    // word in it -- a text field, as far as a reader is concerned, with
    // nothing saying the other two catalogs are behind it. Breeze's
    // arrow, the same one the expandable rows use.
    // The arrow and its 8 px either side: its size follows the icon scale, which is larger on a Mac than the
    // fixed 24 px this was, and the name ran 5 px under the arrow there.
    rightPadding: indicator.width + 16
    indicator: SeabassIcon {
        x: root.width - width - 8
        y: Theme.snap(root.topPadding + (root.availableHeight - height) / 2)
        iconName: "arrow-down"
        size: Theme.iconSizeSmall * 0.5
        color: Theme.textMuted
    }

    // Explicit background rather than the active style's default -- on
    // this KDE system that resolves to org.kde.breeze regardless of the
    // app's own Material palette (same issue already worked around for
    // ToolBar elsewhere) and draws square corners, unlike every other
    // radius: 4 element this app draws itself.
    //
    // Opaque, not transparent. Transparent meant the catalog's name was
    // drawn on whatever happened to be behind the control, and Theme's
    // ink is near-white unless the user has asked for the system
    // palette: on macOS in light appearance that is #e8ecef on white,
    // and the closed control reads as an empty box until it is clicked.
    // The list below had the same fault and this is the same fix, so
    // both halves of the control stand on a ground Theme chose.
    background: Rectangle {
        implicitWidth: Theme.compactComboWidth
        radius: Theme.cornerRadius
        color: root.hovered ? Theme.rowHover : Theme.surface
        border.color: Theme.border
        border.width: 1
    }

    // The template has no popup of its own. Every padding side is named:
    // FluentWinUI3 gives a Popup 16 on each side itself (#230).
    popup: Popup {
        y: root.height
        width: root.width
        implicitHeight: Math.min(contentItem.implicitHeight + 2, 320)
        padding: 1
        topPadding: 1
        bottomPadding: 1
        leftPadding: 1
        rightPadding: 1
        background: Rectangle {
            radius: Theme.cornerRadius
            color: Theme.surface
            border.color: Theme.border
            border.width: 1
        }
        contentItem: ListView {
            clip: true
            implicitHeight: contentHeight
            model: root.popup.visible ? root.delegateModel : null
            currentIndex: root.highlightedIndex
        }
    }

    delegate: ItemDelegate {
        id: entryDelegate
        required property int index
        required property var modelData
        // The same fallback the playlist picker's rows needed: under
        // org.kde.desktop the ListView.view attachment comes back null
        // for rows built through a DelegateModel, and a row that falls
        // back to implicitWidth is narrow or empty rather than the width
        // of the list. Windows reports the same shape under FluentWinUI3
        // -- one row painting nothing at all, another's name band 5 px
        // tall beside a 20 px glyph -- which is what a delegate sized by
        // its own content instead of its list looks like.
        width: ListView.view ? ListView.view.width
                             : (parent ? parent.width : implicitWidth)
        highlighted: root.currentIndex === index
        hoverEnabled: true

        // Deliberately NOT `enabled: modelData.selectable`. A disabled
        // item takes no input at all in Qt Quick, tooltip included, and
        // the one thing a reader wants from an unavailable catalog is the
        // sentence saying why it is unavailable. So it stays live, looks
        // spent, and declines the click in selectEntry().
        opacity: modelData.selectable ? 1.0 : 0.5

        ToolTip.visible: hovered && ToolTip.text.length > 0
        ToolTip.text: modelData.tooltip
        ToolTip.delay: 400

        // The row paints its own ground, for the same reason the field
        // below carries an explicit background: what the style draws
        // there comes from the PLATFORM's palette, while every colour in
        // this app comes from Theme, which is an always-dark palette
        // unless the user asks for the system one. Where the two
        // disagree the text is drawn on a surface Theme never chose.
        //
        // macOS is where that showed: Theme's #e8ecef text on the
        // style's white popup, fourteen levels of contrast on the tinted
        // row and twenty on the plain ones. Not a pixel-threshold
        // argument -- a white list with three ghost-grey labels on it,
        // unreadable, which anybody running Seabass on a Mac in light
        // appearance would see. The test that found it was measuring
        // where the glyph sat, and could not see the ink at all.
        background: Rectangle {
            color: entryDelegate.highlighted
                   ? Theme.rowPressed
                   : (entryDelegate.hovered ? Theme.rowHover : Theme.surface)
        }

        contentItem: RowLayout {
            spacing: 4
            Label {
                textFormat: Text.PlainText
                id: entryName
                objectName: "entryName"
                text: entryDelegate.modelData.label
                color: Theme.text
                elide: Text.ElideRight
                Layout.fillWidth: true
            }
        }

        onClicked: {
            root.lastClickMs = Date.now();
            root.selectEntry(index);
        }
    }
}
