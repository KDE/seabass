// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui
import "../qml-live/LiveHelpers.js" as Live

// StickHeaderRow.qml with fake controllers: the selected stick's row at
// the top of the home pane. What it says about the stick, mounted or not,
// and what its row and buttons do. The cases are the ones the home
// list's rows had (tst_StickListPage.qml). Also screenshots of the row's
// states when SEABASS_SCREENSHOT_DIR is set.
TestCase {
    id: testCase
    name: "StickHeaderRow"
    width: 1000
    height: 400
    visible: true
    when: windowShown

    property int grounds: 0

    Component {
        id: groundComponent
        Rectangle {
            width: 860
            height: 200
            color: Theme.background
        }
    }
    Component {
        id: rowComponent
        StickHeaderRow {
            x: Theme.pageMargin
            y: Theme.pageMargin
            width: 820
        }
    }
    Component {
        id: spyComponent
        SignalSpy {}
    }

    function makeStick(overrides) {
        const s = {
            label: "MAIN", mountPoint: "/media/MAIN", devicePath: "/dev/sdb1", mounted: true,
            hasRekordbox: true, hasEngine: true, rekordboxPath: "/media/MAIN/PIONEER",
            enginePath: "/media/MAIN/Engine Library", isSdCard: false, isFolder: false,
            isBrowsedBackup: false, libraryId: "lib-main", safeToUnplug: false, hasOneLibrary: false,
            readOnly: false,
        };
        for (const key in overrides) {
            s[key] = overrides[key];
        }
        return s;
    }

    function fakeMediaController(overrides) {
        const m = {busy: false, busyDevicePath: "", calls: [],
                   mountStick: function(d) { this.calls.push("mount:" + d); },
                   unmountStick: function(d) { this.calls.push("unmount:" + d); }};
        for (const key in (overrides || {})) {
            m[key] = overrides[key];
        }
        return m;
    }

    // "Sync Needed": the player will offer to import the rekordbox library
    // over the Engine one. The badge sits with the library badges and is
    // the way to Sync Cue Points, where a save settles it.
    function test_syncNeededBadgeLeadsToSync() {
        const quiet = makeRow(makeStick({syncNeeded: false}));
        verify(!findChild(quiet, "syncNeededBadge").visible, "nothing to settle: no badge");

        const row = makeRow(makeStick({syncNeeded: true}));
        const badge = findChild(row, "syncNeededBadge");
        verify(badge.visible);
        compare(badge.label, "Sync Needed");
        const spy = createTemporaryObject(spyComponent, testCase, {target: row, signalName: "syncRequested"});
        mouseClick(badge);
        tryCompare(spy, "count", 1, 2000);
        compare(spy.signalArguments[0][0], "MAIN");
        compare(spy.signalArguments[0][1], "/media/MAIN/PIONEER");
        compare(spy.signalArguments[0][2], "/media/MAIN/Engine Library");
    }

    // The same badge for Sync after Rekordbox Export (EngineUpdateRole):
    // "library" reads "Engine needs syncing" and leads there; "cues" reads
    // "Sync Needed" and leads to Sync Cue Points; "" leaves it to the old
    // counter test, which still shows the badge on its own.
    function test_engineUpdateBadgeRoutesByWhatMoved() {
        const cases = [
            {engineUpdate: "", syncNeeded: false, visible: false},
            {engineUpdate: "", syncNeeded: true, visible: true, label: "Sync Needed", signalName: "syncRequested"},
            {engineUpdate: "cues", syncNeeded: false, visible: true, label: "Sync Needed", signalName: "syncRequested"},
            {engineUpdate: "library", syncNeeded: false, visible: true, label: "Engine DJ needs syncing",
             signalName: "rekordboxExportSyncRequested"},
            {engineUpdate: "library", syncNeeded: true, visible: true, label: "Engine DJ needs syncing",
             signalName: "rekordboxExportSyncRequested"},
        ];
        for (const c of cases) {
            const name = "engineUpdate \"" + c.engineUpdate + "\", syncNeeded " + c.syncNeeded;
            const row = makeRow(makeStick({engineUpdate: c.engineUpdate, syncNeeded: c.syncNeeded}));
            const badge = findChild(row, "syncNeededBadge");
            compare(badge.visible, c.visible, name);
            if (!c.visible) {
                continue;
            }
            compare(badge.label, c.label, name);
            const other = c.signalName === "syncRequested" ? "rekordboxExportSyncRequested" : "syncRequested";
            const spy = createTemporaryObject(spyComponent, testCase, {target: row, signalName: c.signalName});
            const otherSpy = createTemporaryObject(spyComponent, testCase, {target: row, signalName: other});
            mouseClick(badge);
            tryCompare(spy, "count", 1, 2000, name);
            compare(otherSpy.count, 0, name + ": one way only");
            compare(spy.signalArguments[0][0], "MAIN", name);
            compare(spy.signalArguments[0][1], "/media/MAIN/PIONEER", name);
            compare(spy.signalArguments[0][2], "/media/MAIN/Engine Library", name);
        }
        // Not mounted: nothing to say, whatever the last answer was.
        const unmounted = makeRow(makeStick({engineUpdate: "library", mounted: false}));
        verify(!findChild(unmounted, "syncNeededBadge").visible);
    }

    // A slow stick or port the user can do something about (#351): the same
    // role, with an advice. Each kind says what to do, a click opens USB
    // Stick Performance, and "Writes slowly" (the stick against its own
    // past) takes the place of any of them.
    function test_speedAdviceBadges() {
        const none = makeRow(makeStick({slowWrite: {}}));
        verify(!findChild(none, "speedAdviceBadge").visible, "no advice: no badge");
        verify(!findChild(makeRow(makeStick({})), "speedAdviceBadge").visible, "no answer yet: no badge");

        const kinds = [
            {advice: "slowStick", label: "Slow stick",
             tip: "This stick writes about 10 MB/s, so saves and backups onto it take long. A faster stick helps."},
            {advice: "usbTwoStick", label: "USB 2 stick",
             tip: "This is a USB 2 stick and writes about 10 MB/s, so saves and backups onto it take long. "
                  + "A USB 3 stick can be much faster on this computer."},
            {advice: "slowPort", label: "Slow port",
             tip: "Connected at USB 2 speed. Another port on this computer is faster."}];
        for (const kind of kinds) {
            const row = makeRow(makeStick({slowWrite: {advice: kind.advice, adviceMBps: 10.0}}));
            const badge = findChild(row, "speedAdviceBadge");
            verify(badge.visible, kind.advice);
            compare(badge.label, kind.label);
            compare(badge.tooltipText, kind.tip + "\n\nClick to open USB Stick Performance.");
            verify(!/[\u2013\u2014]|--/.test(badge.tooltipText), "no dashes on screen");
            verify(!findChild(row, "slowWriteBadge").visible, kind.advice + ": not the stick's own past");
            const spy = createTemporaryObject(spyComponent, testCase, {target: row, signalName: "stickPerformanceRequested"});
            mouseClick(badge);
            tryCompare(spy, "count", 1, 2000);
            compare(spy.signalArguments[0][3], "/media/MAIN");
        }
        // An advice this build does not know: no empty badge.
        const unknown = makeRow(makeStick({slowWrite: {advice: "somethingNew", adviceMBps: 3}}));
        verify(!findChild(unknown, "speedAdviceBadge").visible, "an unrecognised advice shows nothing");
        // Slower than it was: that warning, and no advice beside it.
        const both = makeRow(makeStick({slowWrite: {nowMBps: 4.3, wasMBps: 11, untilMonth: "November",
                                                    advice: "slowStick", adviceMBps: 4.3}}));
        verify(findChild(both, "slowWriteBadge").visible);
        verify(!findChild(both, "speedAdviceBadge").visible, "the stick's own past wins");
        // Not mounted: nothing to say about its speed.
        const gone = makeRow(makeStick({mounted: false, slowWrite: {advice: "slowPort", adviceMBps: 0}}));
        verify(!findChild(gone, "speedAdviceBadge").visible, "no badge for an unmounted stick");
    }

    // "Writes slowly" (SlowWriteRole): saves in this port write at half
    // its usual speed or less. The tooltip says how slow, since when, what
    // the other port still does when there is one, and what a stick this
    // slow in every port may mean; a click opens USB Stick Performance.
    function test_slowWriteBadgeLeadsToPerformance() {
        const quiet = makeRow(makeStick({slowWrite: {}}));
        verify(!findChild(quiet, "slowWriteBadge").visible, "no warning: no badge");
        const unknown = makeRow(makeStick({}));
        verify(!findChild(unknown, "slowWriteBadge").visible, "no answer yet: no badge");

        const row = makeRow(makeStick({slowWrite: {nowMBps: 4.3, wasMBps: 11, untilMonth: "November"}}));
        const badge = findChild(row, "slowWriteBadge");
        verify(badge.visible);
        compare(badge.label, "Writes slowly");
        compare(badge.iconName, "dialog-warning");
        compare(String(badge.badgeColor), String(Theme.warnIcon));
        compare(badge.tooltipText,
                "In this port it now writes about 4.3 MB/s; until November it wrote 11.0 MB/s here.\n\n"
                + "Slow in every port? A stick that stays this slow is often wearing out: saves take longer, "
                + "and it may start to lose files. Back it up, and think about moving the library to a new stick."
                + "\n\nClick to open USB Stick Performance.");
        verify(!/[\u2013\u2014]|--/.test(badge.tooltipText), "no dashes on screen");
        const spy = createTemporaryObject(spyComponent, testCase, {target: row, signalName: "stickPerformanceRequested"});
        mouseClick(badge);
        tryCompare(spy, "count", 1, 2000);
        compare(spy.signalArguments[0][0], "MAIN");
        compare(spy.signalArguments[0][1], "/media/MAIN/PIONEER");
        compare(spy.signalArguments[0][2], "/media/MAIN/Engine Library");
        compare(spy.signalArguments[0][3], "/media/MAIN");

        // Another port still writes fast: the port may be the cause.
        const other = makeRow(makeStick({slowWrite: {nowMBps: 2, wasMBps: 9, untilMonth: "December 2025",
                                                     otherMBps: 8.8}}));
        const otherBadge = findChild(other, "slowWriteBadge");
        verify(otherBadge.tooltipText.startsWith(
            "In this port it now writes about 2.0 MB/s; until December 2025 it wrote 9.0 MB/s here.\n\n"
            + "In another port on this computer it still wrote 8.8 MB/s, so the port may be the cause: "
            + "try the stick there first.\n\nSlow in every port?"), otherBadge.tooltipText);

        // No month known: no "until" with nothing after it.
        const undated = makeRow(makeStick({slowWrite: {nowMBps: 3, wasMBps: 10, untilMonth: ""}}));
        const undatedBadge = findChild(undated, "slowWriteBadge");
        verify(undatedBadge.tooltipText.startsWith(
            "In this port it now writes about 3.0 MB/s; it used to write 10.0 MB/s here.\n\nSlow in every port?"),
            undatedBadge.tooltipText);
        verify(!/  /.test(undatedBadge.tooltipText), "no double space");

        // Not mounted: nothing to say.
        const unmounted = makeRow(makeStick({mounted: false, slowWrite: {nowMBps: 2, wasMBps: 9, untilMonth: "May"}}));
        verify(!findChild(unmounted, "slowWriteBadge").visible);
    }

    // A stick that cannot be written to (TroubleRole, #364): what to do
    // first, and the way to Library Health. A worn one is said in red.
    function test_troubleBadgeLeadsToLibraryHealth() {
        verify(!findChild(makeRow(makeStick({})), "troubleBadge").visible, "no answer yet: no badge");
        verify(!findChild(makeRow(makeStick({trouble: ""})), "troubleBadge").visible, "nothing wrong: no badge");
        verify(!findChild(makeRow(makeStick({trouble: "worn", mounted: false})), "troubleBadge").visible);

        const damaged = findChild(makeRow(makeStick({trouble: "filesystem"})), "troubleBadge");
        verify(damaged.visible);
        compare(damaged.label, "Cannot be written to");
        compare(String(damaged.badgeColor), String(Theme.warnIcon));
        verify(damaged.tooltipText.includes("Back it up, then let Library Health check it."), damaged.tooltipText);

        const locked = findChild(makeRow(makeStick({trouble: "switch"})), "troubleBadge");
        compare(locked.label, "Write-protected");
        verify(!locked.clickable, "a switch is nothing Seabass can slide");

        const row = makeRow(makeStick({trouble: "worn"}));
        const worn = findChild(row, "troubleBadge");
        compare(worn.label, "Don't use for gigs");
        compare(String(worn.badgeColor), String(Theme.danger));
        verify(worn.tooltipText.startsWith("This stick is probably worn out. Don't take it to a gig: back it up now"),
               worn.tooltipText);
        for (const badge of [damaged, locked, worn]) {
            verify(!/[\u2013\u2014]|--/.test(badge.tooltipText), "no dashes on screen");
        }
        const spy = createTemporaryObject(spyComponent, testCase, {target: row, signalName: "libraryHealthRequested"});
        mouseClick(worn);
        tryCompare(spy, "count", 1, 2000);
        compare(spy.signalArguments[0][0], "MAIN");
        compare(spy.signalArguments[0][1], "/media/MAIN/PIONEER");
        compare(spy.signalArguments[0][2], "/media/MAIN/Engine Library");
    }

    function makeRow(stick, overrides, groundWidth) {
        // The newest on top: a click must land on the row just made.
        const groundProps = {z: ++testCase.grounds};
        if (groundWidth) {
            groundProps.width = groundWidth;
        }
        const ground = createTemporaryObject(groundComponent, testCase, groundProps);
        verify(ground !== null);
        const props = {
            row: stick,
            mediaController: fakeMediaController(),
            playbackController: {stop: function() {}},
        };
        if (groundWidth) {
            props.width = groundWidth - 2 * Theme.pageMargin;
        }
        for (const key in (overrides || {})) {
            props[key] = overrides[key];
        }
        const row = createTemporaryObject(rowComponent, ground, props);
        verify(row !== null);
        ground.height = row.y + row.implicitHeight + Theme.pageMargin;
        waitForRendering(row);
        return row;
    }

    function named(row, objectName) {
        return Live.findByObjectName(row, objectName);
    }

    function saveScreenshot(row, name) {
        if (!screenshotDir || screenshotDir.length === 0) {
            return;
        }
        const ground = row.parent;
        ground.height = row.y + row.implicitHeight + Theme.pageMargin;
        waitForRendering(ground);
        grabImage(ground).save(screenshotDir + "/" + name + ".png");
    }

    function test_aMountedStickShowsItsNamePathSizeAndCatalogs() {
        const row = makeRow(makeStick({hasOneLibrary: true, capacityBytes: 32 * 1000 * 1000 * 1000}));
        compare(named(row, "stickLabel").text, "MAIN");
        compare(named(row, "stickPathLabel").text, "/media/MAIN");
        const size = named(row, "stickCapacityLabel");
        compare(size.visible, true);
        compare(size.text, Theme.humanBytes(32 * 1000 * 1000 * 1000));
        compare(named(row, "deviceLibraryBadge").visible, true);
        compare(named(row, "oneLibraryBadge").visible, true);
        compare(named(row, "engineBadge").visible, true);
        compare(named(row, "unmountedLabel").visible, false, "a mounted stick shows its catalogs in that row instead");
        compare(named(row, "noKnownLibraryLabel").visible, false);
        compare(named(row, "ejectButton").visible, true);
        compare(named(row, "ejectButton").text, "Eject");
        compare(named(row, "closeFolderButton").visible, false);
        saveScreenshot(row, "stick-header-mounted");
    }

    // Hidden rather than shown as "0 B" when the locator could not read a
    // capacity, and a model row without the role at all is not an error.
    function test_anUnknownSizeIsLeftOut() {
        compare(named(makeRow(makeStick({})), "stickCapacityLabel").visible, false);
        compare(named(makeRow(makeStick({capacityBytes: 0})), "stickCapacityLabel").visible, false);
    }

    // A small grey line beside the size, green for the share that is free.
    function test_aMountedStickShowsHowMuchIsFree() {
        const row = makeRow(makeStick({capacityBytes: 32 * 1000 * 1000 * 1000,
                                       totalBytes: 32 * 1000 * 1000 * 1000,
                                       freeBytes: 8 * 1000 * 1000 * 1000}));
        const line = named(row, "stickFreeLine");
        verify(line !== null, "the row has a free-space line");
        compare(line.visible, true);
        verify(line.width > 0 && line.width <= Theme.scaled(80), "it is small: " + line.width);
        const fill = named(row, "stickFreeFill");
        compare(fill.width, Math.round(line.width / 4), "a quarter is free");
        compare(line.freeText, Theme.humanBytes(8 * 1000 * 1000 * 1000) + " free");
        saveScreenshot(row, "stick-header-free-space");
    }

    function test_theFreeLineIsFullWhenNothingIsUsedAndEmptyWhenFull() {
        const total = 32 * 1000 * 1000 * 1000;
        const empty = makeRow(makeStick({totalBytes: total, freeBytes: total}));
        compare(named(empty, "stickFreeFill").width, named(empty, "stickFreeLine").width);
        const full = makeRow(makeStick({totalBytes: total, freeBytes: 0}));
        compare(named(full, "stickFreeLine").visible, true);
        compare(named(full, "stickFreeFill").width, 0);
        // More free than there is room: the line never runs past its end.
        const odd = makeRow(makeStick({totalBytes: total, freeBytes: 2 * total}));
        compare(named(odd, "stickFreeFill").width, named(odd, "stickFreeLine").width);
    }

    // No line rather than an empty one when the size is not known, and none
    // on a stick that is not mounted: what it said last may be stale.
    function test_theFreeLineIsLeftOutWhenUnknownOrNotMounted() {
        compare(named(makeRow(makeStick({})), "stickFreeLine").visible, false);
        compare(named(makeRow(makeStick({totalBytes: 0, freeBytes: 0})), "stickFreeLine").visible, false);
        const total = 32 * 1000 * 1000 * 1000;
        compare(named(makeRow(makeStick({mounted: false, totalBytes: total, freeBytes: total / 2})),
                      "stickFreeLine").visible, false);
    }

    // What is on the stick is shown as labels, one per catalog, and only
    // for the catalogs that are there.
    function test_theRowLabelsEachCatalogOnTheStick() {
        const row = makeRow(makeStick({hasRekordbox: true, hasEngine: false, hasOneLibrary: true}));
        compare(named(row, "deviceLibraryBadge").label, "DeviceLibrary");
        compare(named(row, "oneLibraryBadge").label, "OneLibrary");
        compare(named(row, "engineBadge").visible, false);
    }

    // A mounted stick with no catalog says so in that row, and under it
    // what can be done with it.
    function test_aStickWithNoLibrarySaysSo() {
        const row = makeRow(makeStick({hasRekordbox: false, hasEngine: false, hasOneLibrary: false}));
        const label = named(row, "noLibraryLabel");
        compare(label.visible, true);
        compare(label.text, "No library");
        const line = named(row, "noKnownLibraryLabel");
        compare(line.visible, true);
        compare(line.text, "No DeviceLibrary or Engine DJ library detected on this stick. "
                           + "Restore a backup onto it, or format it.");
        // Before the next row is built: it would be drawn over this one.
        saveScreenshot(row, "stick-header-no-library");
        compare(named(makeRow(makeStick({})), "noLibraryLabel").visible, false,
                "a stick with a catalog shows its labels instead");
    }

    // One that has not answered since it came: nobody knows of a library, or
    // of none.
    function test_aStickThatDoesNotAnswerSaysSo() {
        const row = makeRow(makeStick({hasRekordbox: false, hasEngine: false, hasOneLibrary: false, unanswered: true}));
        compare(named(row, "noLibraryLabel").text, "Doesn't answer");
        const line = named(row, "noKnownLibraryLabel").text;
        verify(line.startsWith("This stick doesn't answer yet"), line);
        verify(line.indexOf("format") < 0, line);
    }

    // The line under an empty stick carries the advisor's news: a stick
    // to copy from, and the backup that can be restored.
    function test_theNoLibraryLineCarriesTheAdvice() {
        const advice = {state: "restore", detail: "The newest backup can be restored onto this empty stick.",
                        backupLabel: "MAIN"};
        const row = makeRow(makeStick({hasRekordbox: false, hasEngine: false}),
                            {advice: advice, adviceState: "restore",
                             cloneSource: {detail: "Copy MAIN's library onto this stick."}});
        compare(named(row, "noKnownLibraryLabel").text,
                "No DeviceLibrary or Engine DJ library detected on this stick. Copy MAIN's library onto this stick. "
                + "The newest backup can be restored onto this empty stick. (MAIN)");
    }

    // What the row says once a stick is unmounted: whether it may be pulled.
    function test_anUnmountedStickSaysItIsSafeToUnplug() {
        const row = makeRow(makeStick({mounted: false, safeToUnplug: true}));
        // Green, and a badge like the library badges it replaces: it is
        // the answer to "may I pull it out", not a remark in grey.
        const badge = named(row, "okToUnplugBadge");
        compare(badge.visible, true);
        compare(badge.label, "OK to unplug");
        verify(Qt.colorEqual(badge.badgeColor, Theme.good), "in the good colour");
        compare(named(row, "unmountedLabel").visible, false, "one statement, not two");
        compare(named(row, "stickPathLabel").text, "/dev/sdb1", "an unmounted stick is named by its device");
        compare(named(row, "ejectButton").text, "Mount");
        compare(named(row, "deviceLibraryBadge").visible, false);
        compare(named(row, "noKnownLibraryLabel").visible, false, "the library is still known from before");
        saveScreenshot(row, "stick-header-unmounted");
    }

    // The claim is about the device, not this partition: the model works
    // it out across rows, and the row only repeats a proven answer.
    function test_anUnmountedPartitionOfABusyDeviceDoesNotSaySoIsSafe() {
        const row = makeRow(makeStick({mounted: false, safeToUnplug: false}));
        compare(named(row, "unmountedLabel").text, "(not mounted)");
    }

    function test_anUnmountedStickWithNothingKnownSaysClickToMount() {
        const row = makeRow(makeStick({mounted: false, hasRekordbox: false, hasEngine: false, mountPoint: ""}));
        compare(named(row, "noKnownLibraryLabel").text,
                "Click to mount, then Seabass will show what's available here.");
    }

    // A click anywhere on an unmounted stick's row mounts it; once it is
    // mounted the row takes no clicks.
    function test_clickingAnUnmountedRowMountsIt() {
        const row = makeRow(makeStick({mounted: false, safeToUnplug: true, mountPoint: ""}));
        const area = named(row, "mountRowArea");
        compare(area.enabled, true);
        mouseClick(named(row, "stickLabel"));
        compare(JSON.stringify(row.mediaController.calls), JSON.stringify(["mount:/dev/sdb1"]));

        const mounted = makeRow(makeStick({}));
        compare(named(mounted, "mountRowArea").enabled, false);
        mouseClick(named(mounted, "stickLabel"));
        compare(mounted.mediaController.calls.length, 0);
    }

    // Eject stops playback first (the playing track's file is on the
    // stick), then unmounts; on an unmounted stick the button mounts.
    function test_ejectStopsPlaybackThenUnmounts() {
        const row = makeRow(makeStick({}));
        // One log for both controllers, so the order shows.
        row.playbackController = {stop: function() { row.mediaController.calls.push("stop"); }};
        named(row, "ejectButton").clicked();
        compare(JSON.stringify(row.mediaController.calls), JSON.stringify(["stop", "unmount:/dev/sdb1"]));
        const unmounted = makeRow(makeStick({mounted: false, mountPoint: ""}));
        named(unmounted, "ejectButton").clicked();
        compare(JSON.stringify(unmounted.mediaController.calls), JSON.stringify(["mount:/dev/sdb1"]));
    }

    // The app-wide busy flag must not grey this row out when another
    // stick's task is the one running: a click just queues.
    function test_ejectButtonStaysUsableWhileAnotherStickIsBusy() {
        const row = makeRow(makeStick({}), {mediaController: fakeMediaController({busy: true, busyDevicePath: "/dev/sdc1"})});
        compare(row.thisRowBusy, false);
        const eject = named(row, "ejectButton");
        compare(eject.visible, true);
        compare(eject.enabled, true);
        eject.clicked();
        verify(row.mediaController.calls.indexOf("unmount:/dev/sdb1") >= 0);
        compare(named(row, "stickBusyIndicator").visible, false);
    }

    // This row's own task: a spinner in the eject button's place, and
    // the row takes no mount click meanwhile.
    function test_thisRowsOwnTaskShowsTheSpinner() {
        const row = makeRow(makeStick({mounted: false, mountPoint: ""}),
                            {mediaController: fakeMediaController({busy: true, busyDevicePath: "/dev/sdb1"})});
        compare(row.thisRowBusy, true);
        compare(named(row, "stickBusyIndicator").visible, true);
        compare(named(row, "ejectButton").visible, false);
        compare(named(row, "mountRowArea").enabled, false);
        // The page may say so itself, too.
        const told = makeRow(makeStick({}), {thisRowBusy: true});
        compare(named(told, "stickBusyIndicator").visible, true);
    }

    // An eject that runs long says what is going on, next to the spinner;
    // under the delay, after a finish, and for a mount it stays hidden.
    function test_aSlowEjectSaysWhatIsGoingOn() {
        const media = fakeMediaController({busy: true, busyDevicePath: "/dev/sdb1", busyIsUnmount: true});
        const row = makeRow(makeStick({}), {mediaController: media, slowEjectMs: 600000});
        const label = named(row, "slowEjectLabel");
        compare(row.ejecting, true);
        compare(label.visible, false, "under the delay: nothing yet");
        row.slowEjectMs = 10;
        tryCompare(label, "visible", true);
        compare(label.text, "Still writing data to the USB stick\u2026");
        verify(label.x + label.width <= named(row, "stickBusyIndicator").x, "next to the spinner");
        saveScreenshot(row, "stick-header-slow-eject");
        media.busy = false;
        row.mediaController = fakeMediaController();
        tryCompare(label, "visible", false);
    }

    function test_aSlowMountDoesNotSayItIsWriting() {
        const row = makeRow(makeStick({mounted: false, mountPoint: ""}), {slowEjectMs: 10,
            mediaController: fakeMediaController({busy: true, busyDevicePath: "/dev/sdb1", busyIsUnmount: false})});
        compare(row.ejecting, false);
        // Well past the delay: a label that ignored which task is running
        // would be showing by now.
        wait(50);
        compare(named(row, "slowEjectLabel").visible, false);
    }

    // A narrow window: the name and the badges keep their room, and the
    // text shortens into what is left instead of running over them. The
    // row is sized from the label's own implicitWidth, not a fixed width:
    // at a fixed 560 the text just fits with some fonts, so whether it
    // gets cut there depends on the machine's font.
    function test_aSlowEjectInANarrowRowShortensInsteadOfOverlapping() {
        const media = fakeMediaController({busy: true, busyDevicePath: "/dev/sdb1", busyIsUnmount: true});
        const row = makeRow(makeStick({label: "A-LONGER-STICK-NAME"}),
                            {mediaController: media, slowEjectMs: 10});
        const label = named(row, "slowEjectLabel");
        tryCompare(label, "visible", true);
        waitForPolish(row);
        // Narrow the row until only half of the text fits: whatever the
        // font measures, the text must shorten on every machine. The
        // relayout runs on render, not on polish alone.
        row.width -= label.roomLeft - label.implicitWidth / 2;
        row.parent.width = row.width + 2 * Theme.pageMargin;
        waitForRendering(row);
        compare(label.elide, Text.ElideRight);
        // The relayout after the narrowing lands a moment after the render (it came late once in ten
        // runs, "width 194.86 vs implicit 194.86"): waited for, not read at once.
        tryVerify(() => label.width > 0 && label.width < label.implicitWidth, 2000,
                  "the text must shorten (width " + label.width + " vs implicit " + label.implicitWidth + ")");
        const labelLeft = label.mapToItem(row, 0, 0).x;
        const name = named(row, "stickLabel");
        const state = named(row, "stickStateRow");
        verify(name.mapToItem(row, name.implicitWidth, 0).x <= labelLeft,
               "the name ends before the text starts (" + name.mapToItem(row, name.implicitWidth, 0).x
               + " vs " + labelLeft + ")");
        verify(state.mapToItem(row, state.implicitWidth, 0).x <= labelLeft, "the badges end before the text starts");
        const spinner = named(row, "stickBusyIndicator");
        verify(labelLeft + label.width <= spinner.mapToItem(row, 0, 0).x, "the text ends before the spinner");
        verify(spinner.mapToItem(row, spinner.width, 0).x <= row.width, "the spinner stays on the row");
        saveScreenshot(row, "stick-header-slow-eject-narrow");
    }

    // With room, the text is whole.
    function test_aSlowEjectWithRoomIsNotShortened() {
        const row = makeRow(makeStick({}), {slowEjectMs: 10,
            mediaController: fakeMediaController({busy: true, busyDevicePath: "/dev/sdb1", busyIsUnmount: true})});
        const label = named(row, "slowEjectLabel");
        tryCompare(label, "visible", true);
        waitForPolish(row);
        verify(!label.truncated, "width " + label.width + " vs implicit " + label.implicitWidth);
    }

    function test_aSlowEjectOfAnSdCardCallsItACard() {
        const row = makeRow(makeStick({isSdCard: true}), {slowEjectMs: 10,
            mediaController: fakeMediaController({busy: true, busyDevicePath: "/dev/sdb1", busyIsUnmount: true})});
        const label = named(row, "slowEjectLabel");
        tryCompare(label, "visible", true);
        compare(label.text, "Still writing data to the card\u2026");
    }

    // A folder has nothing to eject: its button removes it from the list,
    // which the page does once it has let go of the folder's edit session.
    function test_aFolderRowIsClosedNotEjected() {
        const row = makeRow(makeStick({label: "restored-backup", mountPoint: "/home/dj/restored", devicePath: "",
                                       isFolder: true}));
        compare(named(row, "ejectButton").visible, false);
        const close = named(row, "closeFolderButton");
        compare(close.visible, true);
        compare(named(row, "stickIcon").iconName, "folder");
        const spy = createTemporaryObject(spyComponent, testCase, {target: row, signalName: "closeFolderRequested"});
        close.clicked();
        compare(spy.count, 1);
        compare(spy.signalArguments[0][0], "/home/dj/restored");
        compare(row.mediaController.calls.length, 0, "closing is the page's to do, after its checks");
        saveScreenshot(row, "stick-header-folder");
    }

    function test_anSdCardIsDrawnAsOne() {
        compare(named(makeRow(makeStick({isSdCard: true})), "stickIcon").iconName, "media-flash-sd-mmc");
        compare(named(makeRow(makeStick({})), "stickIcon").iconName, "drive-removable-media-usb-pendrive");
    }

    // Ejecting swaps the labels for "OK to unplug" in the same row, at the
    // same place and height, so the row does not jump under the pointer.
    function test_ejectingDoesNotMoveTheRow() {
        const mounted = makeRow(makeStick({}));
        const unmounted = makeRow(makeStick({mounted: false, safeToUnplug: true}));
        const mountedRow = named(mounted, "stickStateRow");
        const unmountedRow = named(unmounted, "stickStateRow");
        compare(unmountedRow.visible, true, "the row stays when the stick is unmounted");
        compare(unmountedRow.height, mountedRow.height);
        compare(unmountedRow.mapToItem(unmounted, 0, 0).y, mountedRow.mapToItem(mounted, 0, 0).y);
        compare(unmounted.height, mounted.height);
    }

    // The name's left edge is what textInset says, so the pane can line
    // its group heading and cards up with it.
    function test_textInsetIsWhereTheNameIs() {
        const row = makeRow(makeStick({}));
        const name = named(row, "stickLabel");
        // Within a pixel: with a font whose icon size or spacing is
        // fractional the two round apart (78.5 as 78 and 79).
        fuzzyCompare(name.mapToItem(row, 0, 0).x, row.textInset, 1);
    }

    function test_aLongMountPointElidesInsteadOfPushingTheRowWide() {
        // A narrow row, so the label really is out of room on any font.
        const row = makeRow(makeStick({
            label: "LONGONE",
            mountPoint: "/run/media/sebas/a-very-long-mount-point-name-that-will-not-fit-on-one-card-line",
            capacityBytes: 64 * 1000 * 1000 * 1000,
        }), {}, 420);
        const label = named(row, "stickPathLabel");
        compare(label.elide, Text.ElideMiddle);
        verify(label.implicitWidth > 0, "the label must have measured its text");
        verify(label.width < label.implicitWidth,
               "a path too long for the row must be elided down (width " + label.width
               + " vs implicit " + label.implicitWidth + ")");
        const size = named(row, "stickCapacityLabel");
        verify(size.mapToItem(row, size.width, 0).x <= row.width, "the size stays on the row");
    }

    // A path the row has room for is shown whole, including one whose
    // natural width is a fraction of a pixel (the layout hands out whole
    // pixels, and a Text a fraction short of its width elides).
    function test_aMountPointWithRoomIsNotElided_data() {
        return [{tag: "short", mountPoint: "/media/MAIN"}, {tag: "real", mountPoint: "/media/sebas/WHALESHARK2"}];
    }
    function test_aMountPointWithRoomIsNotElided(data) {
        const row = makeRow(makeStick({label: "WHALESHARK2", mountPoint: data.mountPoint}));
        const label = named(row, "stickPathLabel");
        verify(!label.truncated,
               "a path with room to spare must not be abbreviated (width " + label.width
               + " vs implicit " + label.implicitWidth + ")");
    }

    // An unmounted stick's row shades with the pointer over its name: under org.kde.desktop a Label has a
    // HoverHandler of its own, and the MouseArea's hover under it never
    // fired.
    function test_anUnmountedRowShadesUnderItsName() {
        const row = makeRow(makeStick({mounted: false, mountPoint: ""}));
        const shade = named(row, "mountRowShade");
        const label = named(row, "stickLabel");
        verify(!Qt.colorEqual(shade.color, Theme.rowHover));
        mouseMove(label, 4, label.height / 2);
        tryVerify(() => Qt.colorEqual(shade.color, Theme.rowHover), 1000, "shaded under the name: " + shade.color);
        mouseMove(testCase, testCase.width - 2, testCase.height - 2);
        tryVerify(() => !Qt.colorEqual(shade.color, Theme.rowHover), 1000, "not once the pointer has gone");
    }

    // A backup or a restore on this stick (#342), held as the real job
    // holds it: the row says "Backing up" or "Restoring", and Eject waits,
    // saying why on hover; a click ejects nothing. Another stick's row
    // shows no badge and ejects.
    function test_zz_aStickJobIsSaidOnTheRowAndEjectWaits_data() {
        return [
            {tag: "backup", job: "backup", badge: "Backing up",
             reason: "Seabass is backing up JOBSTICK right now. Eject it when the backup is done, or cancel the backup."},
            {tag: "restore", job: "restore", badge: "Restoring",
             reason: "Seabass is restoring a backup to JOBSTICK right now. Eject it when the restore is done."},
            {tag: "restore from it", job: "restore-source", badge: "Restoring from it",
             reason: "Seabass is restoring a backup from JOBSTICK right now. Eject it when the restore is done."},
            // Another stick's backup is written to this one (#371).
            {tag: "backup written here", job: "backup-archive", badge: "Backup going here",
             reason: "Seabass is writing a backup to JOBSTICK right now. Eject it when the backup is done, or cancel the backup."},
        ];
    }
    function test_zz_aStickJobIsSaidOnTheRowAndEjectWaits(data) {
        const root = controllerFixture.jobStick("ROWJOB");
        const row = makeRow(makeStick({label: "ROWJOB", mountPoint: root, libraryId: "lib-rowjob"}),
                            {editRegistry: EditSessionRegistry});
        const other = makeRow(makeStick({label: "ROWFREE", mountPoint: controllerFixture.jobStick("ROWFREE"),
                                         libraryId: "lib-rowfree", devicePath: "/dev/sdc1"}),
                              {editRegistry: EditSessionRegistry});
        const badge = named(row, "stickJobBadge");
        compare(badge.visible, false, "no job, no badge");
        verify(controllerFixture.holdStickJob(root, data.job), "the job holds the stick");
        try {
            tryCompare(badge, "visible", true, 5000);
            compare(badge.label, data.badge);
            compare(named(other, "stickJobBadge").visible, false, "not on another stick's row");
            const eject = named(row, "ejectButton");
            compare(row.ejectToolTip, data.reason, "said on hover");
            compare(row.ejectRefusal, data.reason);
            // The disabled look of a greyed card.
            compare(eject.opacity, 0.4, "Eject reads as off");
            verify(Qt.colorEqual(eject.iconColor, Qt.darker(Theme.textMuted, 1.6)), "its icon darkened: " + eject.iconColor);
            eject.clicked();
            compare(JSON.stringify(row.mediaController.calls), "[]", "nothing is ejected");
            named(other, "ejectButton").clicked();
            compare(JSON.stringify(other.mediaController.calls), JSON.stringify(["unmount:/dev/sdc1"]),
                    "another stick ejects");
        } finally {
            controllerFixture.releaseStickJob(root);
        }
        tryCompare(badge, "visible", false, 5000, "gone with the job");
        compare(row.ejectToolTip, "Eject ROWJOB");
        compare(named(row, "ejectButton").opacity, 1, "Eject on again");
        verify(Qt.colorEqual(named(row, "ejectButton").iconColor, Theme.text), "its normal icon");
    }
    // A copy onto the stick (#623): its badge, and Eject in the words of a copy.
    function test_zy_aCopyOntoTheStickSaysSo() {
        const source = controllerFixture.jobStick("ROWFROM");
        const root = controllerFixture.jobStick("ROWONTO");
        const row = makeRow(makeStick({label: "ROWONTO", mountPoint: root, libraryId: "lib-rowonto"}),
                            {editRegistry: EditSessionRegistry});
        const from = makeRow(makeStick({label: "ROWFROM", mountPoint: source, libraryId: "lib-rowfrom",
                                        devicePath: "/dev/sdc1"}), {editRegistry: EditSessionRegistry});
        verify(controllerFixture.holdCopyOnto(source, root), "the copy's hold is taken");
        try {
            tryCompare(named(row, "stickJobBadge"), "visible", true, 5000);
            compare(named(row, "stickJobBadge").label, "Copying onto it");
            compare(row.ejectToolTip, "Seabass is copying a library onto COPYONTO right now. Eject it when the copy "
                    + "is done, or cancel the copy first.");
            compare(named(from, "stickJobBadge").visible, false, "the stick it reads has no badge");
        } finally {
            controllerFixture.releaseStickJob(root);
        }
        tryCompare(named(row, "stickJobBadge"), "visible", false, 5000, "gone with the copy");
    }
    // Every other hold on the stick (#371), held as its controller holds
    // it: Eject waits with the same greyed look, saying what runs and what
    // to do next, and no badge is shown (the badge is for a backup or a
    // restore). Another stick's row ejects.
    function test_zz_anyHoldMakesEjectWait_data() {
        return [
            {tag: "clone", activity: "clone", shared: false,
             reason: "Seabass is copying a library onto HOLDSTICK right now. Eject it when the copy is done, or cancel the copy first."},
            {tag: "speed test", activity: "speedTest", shared: false,
             reason: "Seabass is measuring the speed of HOLDSTICK right now. Eject it when the measurement is done, or cancel it first."},
            {tag: "keep recording", activity: "keepRecording", shared: true,
             reason: "Seabass is keeping a recording from HOLDSTICK right now. Eject it when that is done, or cancel it first."},
            {tag: "repair", activity: "repair", shared: false,
             reason: "Seabass is checking and repairing HOLDSTICK right now. Eject it when the repair is done."},
        ];
    }
    function test_zz_anyHoldMakesEjectWait(data) {
        const root = controllerFixture.jobStick("ROWHOLD");
        const row = makeRow(makeStick({label: "ROWHOLD", mountPoint: root, libraryId: "lib-rowhold"}),
                            {editRegistry: EditSessionRegistry});
        const other = makeRow(makeStick({label: "ROWOPEN", mountPoint: controllerFixture.jobStick("ROWOPEN"),
                                         libraryId: "lib-rowopen", devicePath: "/dev/sdc1"}),
                              {editRegistry: EditSessionRegistry});
        const eject = named(row, "ejectButton");
        compare(row.ejectRefusal, "", "nothing holds the stick yet");
        verify(controllerFixture.holdStickFor(root, data.activity, data.shared), "the hold is taken");
        try {
            tryCompare(row, "ejectRefusal", data.reason, 5000);
            compare(row.ejectToolTip, data.reason, "said on hover");
            compare(named(row, "stickJobBadge").visible, false, "no backup or restore badge");
            compare(eject.opacity, 0.4, "Eject reads as off");
            verify(Qt.colorEqual(eject.iconColor, Qt.darker(Theme.textMuted, 1.6)), "its icon darkened: " + eject.iconColor);
            eject.clicked();
            compare(JSON.stringify(row.mediaController.calls), "[]", "nothing is ejected");
            compare(other.ejectRefusal, "", "another stick is free");
            named(other, "ejectButton").clicked();
            compare(JSON.stringify(other.mediaController.calls), JSON.stringify(["unmount:/dev/sdc1"]),
                    "another stick ejects");
        } finally {
            controllerFixture.releaseStickJob(root);
        }
        tryCompare(row, "ejectRefusal", "", 5000, "gone with the hold");
        compare(row.ejectToolTip, "Eject ROWHOLD");
        compare(eject.opacity, 1, "Eject on again");
    }
}
