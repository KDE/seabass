// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import SeabassGui

Page {
    id: root
    required property var appSettingsController
    // Null in the tests that do not care about it: every use below is
    // guarded, so the page renders without one.
    property var updateChecker: null

    readonly property var allCategories: [displayCategory, cuesAndGridsCategory, analysisCategory, systemCategory]
    readonly property var categories: root.allCategories.filter(category => category.offered)
    // The one last shown while the app runs, or the first when that one is
    // not offered any more (Analysis, with experimental features off).
    readonly property var currentCategory: root.categories.find(category => category.key === PreferencesCategories.last)
        || root.categories[0]
    onCurrentCategoryChanged: {
        settingsScroll.cancelFlick();
        settingsScroll.contentY = 0;
    }
    // Too narrow for the list beside the settings: it goes on top.
    readonly property real besideList: categoryList.implicitWidth + Theme.scaled(24)
    readonly property bool compact: root.width < 2 * Theme.pageMargin + root.besideList + Theme.scaled(400)

    // What the ten taps on the version line did. The checkbox it talks
    // about has just appeared in System.
    SeabassDialog {
        id: testingRevealedDialog
        objectName: "testingRevealedDialog"
        severity: SeabassDialog.Info
        title: "Alpha and beta versions"
        headline: "Seabass will now also tell you about alpha and beta versions."
        detailText: "A checkbox in the Updates section lets you turn that off again."
        standardButtons: Dialog.Ok
    }

    signal anonymizeLibraryRequested()

    // Escape goes back, as the breadcrumb does. Every setting here takes
    // effect the moment it is changed, so Escape -- "back out of this" --
    // first asks whether to keep what was changed on this visit or put it
    // back the way it was when the page opened (Sebastian, 2026-09-28).
    // The breadcrumb's Back keeps them, as it always did. It is about all
    // of Preferences, whichever category is in view.
    property var openedWith: ({})

    function settingSources(categories) {
        const sources = [];
        for (const category of categories || root.allCategories) {
            sources.push({prefix: "app:", object: root.appSettingsController, keys: category.settings});
            if (root.updateChecker !== null) {
                sources.push({prefix: "update:", object: root.updateChecker, keys: category.updateSettings});
            }
        }
        return sources;
    }
    function rememberSettings() {
        const remembered = {};
        for (const source of settingSources()) {
            for (const key of source.keys) {
                if (source.object[key] !== undefined) {
                    remembered[source.prefix + key] = source.object[key];
                }
            }
        }
        root.openedWith = remembered;
    }
    // What differs from when the page opened, as {object, key, was}: in
    // these categories, or in all of them.
    function changedSettings(categories) {
        const changed = [];
        for (const source of settingSources(categories)) {
            for (const key of source.keys) {
                const id = source.prefix + key;
                if (id in root.openedWith && source.object[key] !== root.openedWith[id]) {
                    changed.push({object: source.object, key: key, was: root.openedWith[id]});
                }
            }
        }
        return changed;
    }
    function runPendingLeave() {
        const leave = root.pendingLeave || (() => root.StackView.view.pop());
        root.pendingLeave = null;
        leave();
    }
    function resetSettings() {
        for (const setting of changedSettings()) {
            setting.object[setting.key] = setting.was;
        }
    }
    // What happens once the changed-settings question is answered: a pop
    // for Escape and the breadcrumb, a move to another page for the
    // header's buttons.
    property var pendingLeave: null
    function leaveOnEscape() {
        root.leaveTo(() => root.StackView.view.pop());
    }
    function leaveTo(leave) {
        // A number still being typed is a change too.
        categoryList.takeTypedNumber();
        const count = changedSettings().length;
        if (count === 0) {
            leave();
            return;
        }
        root.pendingLeave = leave;
        changedOnLeaveDialog.message = count === 1
            ? "You changed a setting on this page. Keep it, or put it back the way it was?"
            : "You changed " + count + " settings on this page. Keep them, or put them back the way they were?";
        changedOnLeaveDialog.open();
    }

    Component.onCompleted: root.rememberSettings()

    Shortcut {
        sequences: [StandardKey.Cancel]
        enabled: root.StackView.status === StackView.Active && !changedOnLeaveDialog.visible
        onActivated: root.leaveOnEscape()
    }

    UnsavedChangesDialog {
        id: changedOnLeaveDialog
        objectName: "changedOnLeaveDialog"
        title: "Changed settings"
        saveText: "Keep Changes"
        discardText: "Reset Settings"
        onSaveRequested: root.runPendingLeave()
        onDiscardRequested: {
            root.resetSettings();
            root.runPendingLeave();
        }
    }

    // The window's header row (AppHeaderOverlay) shows over this page's
    // header: it names this place and sets how much of the header's
    // right to keep clear.
    readonly property string appHeaderPlace: "preferences"
    property real appHeaderReserve: 0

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
        // Explicit opaque background. KDE's platform theme integration
        // resolves ToolBar to its own "org.kde.breeze" style regardless of
        // this app's Material palette (see main.cpp's exportMaterialPalette()
        // comment for the fuller story of why that isn't forced away
        // globally), and Breeze's own ToolBar background can render
        // translucent/blurred, letting whatever window is behind Seabass
        // show through the header. A plain opaque Rectangle sidesteps
        // whichever style actually resolves, same fix class as
        // StickListPage.qml's Frame-vs-Rectangle precedent.
        background: Rectangle { color: Theme.surface }

        RowLayout {
            anchors.fill: parent
            anchors.margins: Theme.pageMargin
            BackBreadcrumb {
                title: "Preferences"
                onHomeRequested: root.StackView.view.pop(null)
            }
            Item { Layout.fillWidth: true }
            // Room for the window's header row (AppHeaderOverlay), which
            // lies over this header and sets this width itself.
            Item {
                objectName: "appHeaderSpace"
                Layout.preferredWidth: root.appHeaderReserve
                Layout.minimumWidth: root.appHeaderReserve
            }
        }
    }

    PreferencesCategoryList {
        id: categoryList
        x: Theme.pageMargin
        y: Theme.pageMargin
        width: root.compact ? parent.width - 2 * Theme.pageMargin : implicitWidth
        compact: root.compact
        categories: root.categories
        current: root.currentCategory
        isChanged: category => root.changedSettings([category]).length > 0
        onPicked: category => PreferencesCategories.last = category.key
    }

    // Only the settings scroll; the categories stay put. The scroll view
    // runs to the window's right edge, so its bar is there too.
    PageScrollView {
        id: settingsScroll
        objectName: "settingsScroll"
        anchors.fill: parent
        anchors.margins: Theme.pageMargin
        anchors.leftMargin: Theme.pageMargin + (root.compact ? 0 : root.besideList)
        anchors.topMargin: Theme.pageMargin + (root.compact ? categoryList.height + Theme.sectionSpacing : 0)

        // A setting is a Subtitle with its controls indented under it, not a
        // two-column grid: some have more than one control, and a grid has
        // to line all of them up.
        ColumnLayout {
            objectName: "settingsColumn"
            // Capped, or a wide window makes lines too long to read. It
            // stays beside the list it belongs to rather than in the middle.
            // Bound to the width, or no label here elides or wraps.
            readonly property int maxWidth: 640
            width: Math.min(parent.width, maxWidth)

            // All of them made, one shown: a switch loses nothing.
            PreferencesDisplay {
                id: displayCategory
                visible: root.currentCategory === displayCategory
                appSettingsController: root.appSettingsController
            }
            PreferencesCuesAndGrids {
                id: cuesAndGridsCategory
                visible: root.currentCategory === cuesAndGridsCategory
                appSettingsController: root.appSettingsController
            }
            PreferencesAnalysis {
                id: analysisCategory
                visible: root.currentCategory === analysisCategory
                appSettingsController: root.appSettingsController
            }
            PreferencesSystem {
                id: systemCategory
                visible: root.currentCategory === systemCategory
                appSettingsController: root.appSettingsController
                updateChecker: root.updateChecker
                onAnonymizeLibraryRequested: root.anonymizeLibraryRequested()
                onTestingRevealed: testingRevealedDialog.open()
            }
        }
    }
}
