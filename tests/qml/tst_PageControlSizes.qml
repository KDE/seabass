// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

import "PageSpecs.js" as PageSpecs

// #381: a control was twice found 0 px wide on a real page while its
// tests passed, because the tests gave it a width the page never gave
// it: the library switcher in four page headers (a T.ComboBox with no
// implicitWidth) and the Export page's BusyOverlay (no anchors.fill).
//
// So this file loads every real page at the app's normal window size
// (Main.qml's 1100x720) and walks the whole item tree: every control
// that is actually shown (buttons, combo boxes, switchers, progress
// bars, and the page's overlays with their cards) must be wider and
// taller than 0 and inside the window. Overlays are forced on first
// (busy/active), because an unanchored overlay is 0x0 exactly while it
// is the thing on screen.
//
// What is checked: every visible Qt Quick Controls control that paints
// something (a contentItem or a background), which is what a layout
// sizes from an implicit size, plus the overlays by type name. Plain
// container Items are not checked: a 0-sized spacer row with nothing in
// it harms nothing, and the control inside it is what this walk flags. A
// bare Control with neither contentItem nor background (TabListView's
// keyboard focus doorway) paints nothing and is not checked either.
TestCase {
    id: testCase
    name: "PageControlSizes"
    width: 1100
    height: 720
    visible: true
    when: windowShown

    // The real controllers, as in tst_PagesCompile: the pages are built
    // with the same objects the application builds.
    MediaController { id: realMedia }
    PlaybackController { id: realPlayback }
    AppSettingsController { id: realAppSettings }
    ScanController { id: realScan }
    BackupAdvisorController { id: realAdvisor }
    FormatUsbController { id: realFormatUsb }
    RestoreStickBackupController { id: realRestore }
    CloneStickController { id: realClone }
    StickBackupController { id: realStickBackup }
    RecordingsController { id: realRecordings }
    KeepRecordingController { id: realKeepRecording }

    function controllers() {
        return {
            media: realMedia, playback: realPlayback, appSettings: realAppSettings, scan: realScan,
            advisor: realAdvisor, formatUsb: realFormatUsb, restore: realRestore, clone: realClone,
            stickBackup: realStickBackup, recordings: realRecordings, keepRecording: realKeepRecording,
        };
    }

    function typeName(item) {
        // QML-defined types stringify as "Name_QMLTYPE_42(0x...)": the
        // suffix is stripped so the type can be matched by name.
        return String(item).replace(/\(.*$/, "").replace(/_QMLTYPE_\d+$/, "");
    }

    // A control that shows something: it carries contentItem, and either
    // a contentItem or a background that paints. A bare Control used as a
    // keyboard focus doorway (TabListView's) has neither, paints nothing,
    // and is legitimately 0x0: there is no "0 px wide on screen" for it.
    function isShownControl(item) {
        return item.contentItem !== undefined
            && (item.contentItem !== null || item.background !== null);
    }

    function isOverlayType(item) {
        return /Overlay$/.test(typeName(item));
    }

    function makePage(spec) {
        const component = Qt.createComponent(PageSpecs.qmlDir() + (spec.dir || "") + spec.name + ".qml");
        compare(component.status, Component.Ready, spec.name + ": " + component.errorString());
        const page = createTemporaryObject(component, testCase, spec.props);
        verify(page !== null, spec.name + " did not instantiate");
        // The normal window size, not the 880x660 the compile test uses:
        // a control can be fine at one width and squeezed out at another.
        page.width = testCase.width;
        page.height = testCase.height;
        waitForRendering(page);
        return page;
    }

    // The categories of Preferences sit in AppSettingsPage's scroll view.
    function scrollsInTheApp(spec) {
        return spec.dir === "preferences/";
    }

    // Every effectively visible control and overlay under page, with
    // its size and its rectangle in window coordinates. Visibility is
    // inherited down the walk (an item inside a hidden item is not
    // shown), and opacity 0 counts as not shown. The inside-the-window
    // half does not apply below a clipped container: a page's scrollable
    // content is sized to be scrolled, so a control there can legitimately
    // sit below the window's edge, out of view but not off the layout. The
    // same goes for a page that is itself such content (`scrolls`): how
    // tall it gets depends on the font.
    function collectProblems(page, label, scrolls) {
        const problems = [];
        const bottom = scrolls ? Infinity : testCase.height + 0.5;
        function walk(item, effVisible, inClip, path) {
            const vis = effVisible && item.visible && item.opacity > 0;
            const name = path + "/" + (item.objectName ? item.objectName : typeName(item));
            if (vis && (isShownControl(item) || isOverlayType(item))) {
                if (!(item.width > 0) || !(item.height > 0)) {
                    problems.push(label + ": " + name + " is " + item.width + "x" + item.height + " px");
                } else if (!inClip) {
                    const p = item.mapToItem(testCase, 0, 0);
                    if (p.x < -0.5 || p.y < -0.5
                            || p.x + item.width > testCase.width + 0.5
                            || p.y + item.height > bottom) {
                        problems.push(label + ": " + name + " spans "
                                      + Math.round(p.x) + "," + Math.round(p.y) + " to "
                                      + Math.round(p.x + item.width) + "," + Math.round(p.y + item.height)
                                      + ", outside the " + testCase.width + "x" + testCase.height + " window");
                    }
                }
            }
            const clipped = inClip || item.clip === true;
            const kids = item.children || [];
            for (let i = 0; i < kids.length; ++i) {
                walk(kids[i], vis, clipped, name);
            }
        }
        walk(page, true, false, page.objectName ? page.objectName : typeName(page));
        return problems;
    }

    function findOverlays(page) {
        const overlays = [];
        function walk(item) {
            if (isOverlayType(item)) {
                overlays.push(item);
            }
            const kids = item.children || [];
            for (let i = 0; i < kids.length; ++i) {
                walk(kids[i]);
            }
        }
        walk(page);
        return overlays;
    }

    function test_everyVisibleControlHasASize_data() {
        return PageSpecs.allPageSpecs(controllers()).map(function(spec) {
            return {tag: spec.name, spec: spec};
        });
    }

    function test_everyVisibleControlHasASize(row) {
        const page = makePage(row.spec);
        const problems = collectProblems(page, row.spec.name, scrollsInTheApp(row.spec));
        compare(problems.length, 0, problems.join("\n"));
    }

    function test_everyOverlayCoversItsPage_data() {
        return PageSpecs.allPageSpecs(controllers()).map(function(spec) {
            return {tag: spec.name, spec: spec};
        });
    }

    function test_everyOverlayCoversItsPage(row) {
        const page = makePage(row.spec);
        const overlays = findOverlays(page);
        const saved = [];
        for (const o of overlays) {
            if ("busy" in o) {
                saved.push([o, "busy", o.busy]);
                o.busy = true;
            } else if ("active" in o) {
                saved.push([o, "active", o.active]);
                o.active = true;
            }
        }
        if (overlays.length > 0) {
            waitForRendering(page);
        }
        const problems = collectProblems(page, row.spec.name + " with overlays on", scrollsInTheApp(row.spec));
        for (const s of saved) {
            s[0][s[1]] = s[2];
        }
        compare(problems.length, 0, problems.join("\n"));
    }
}
