// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The Preferences page, headless. Both things asserted here were real
// bugs (see the "Preferences page has no scrollbar" issue): the page had
// no scroll container at all, and its content column was anchored top and
// left only, so it sized to its own content instead of to the window.
//
// That second one is the subtle half. An unbounded column silently
// disables the two things on this page written to stay inside it -- the
// backup-path Label's elide and the description Label's wrap -- so the
// page ran off the right edge exactly when the user's own backup path was
// long. Neither symptom is visible at a comfortable window size with a
// short path, which is why they are pinned here rather than left to the
// eye. Also saves a screenshot when SEABASS_SCREENSHOT_DIR is set.
TestCase {
    id: testCase
    name: "AppSettingsPage"
    width: 900
    height: 700
    visible: true
    when: windowShown

    // The real controller, not a stand-in, for the reason tst_PagesCompile
    // gives: a fake would have to guess at its properties. Safe to write
    // to because the test run redirects XDG_CONFIG_HOME away from the
    // developer's own settings (see CMakeLists.txt).
    AppSettingsController { id: settings }

    Component {
        id: pageComponent
        AppSettingsPage { appSettingsController: settings }
    }

    // Long enough that an unbounded column would be dragged well past any
    // sane window width. This is the input that actually triggered the
    // overflow: stickBackupDirectory is arbitrary-length user data.
    readonly property string longPath:
        "/home/somebody/Music/DJ/Backups/Seabass/full-stick-archives/2026/september/rehearsal-sets/RV2"

    function make(w, h) {
        return createTemporaryObject(pageComponent, testCase, {width: w, height: h});
    }

    function init() {
        // The "Full stick backups" group is not gated any more (the feature
        // graduated on 2026-09-17); the long path must elide with the flag
        // off, the state most users are in.
        settings.experimentalFeaturesEnabled = false;
        settings.stickBackupDirectory = longPath;
    }

    // The page must never be wider than the window it is in. Before the
    // fix the column took its width from its widest child, so this grew
    // without bound and there was no horizontal scroll to get it back.
    Component {
        id: freshSettingsComponent
        AppSettingsController {}
    }

    // The theme choice is hidden until it works: no radio button offers
    // "Match System Theme", and a value someone stored while it was
    // offered is not applied.
    function test_the_theme_setting_is_not_offered() {
        const page = make(900, 700);
        const block = findChild(page, "themeSetting");
        verify(block !== null, "the block is still there, for later");
        compare(block.visible, false);
    }

    function test_a_stored_system_theme_is_not_applied() {
        const before = controllerFixture.storeRawSetting("useSystemTheme", true);
        const fresh = createTemporaryObject(freshSettingsComponent, testCase);
        controllerFixture.storeRawSetting("useSystemTheme", before);
        compare(fresh.useSystemTheme, false, "a stored true reads back as the app's own palette");
    }

    // Browse's Plays column, off by default and kept across starts.
    function test_show_play_count_is_off_by_default_and_persists() {
        const before = controllerFixture.storeRawSetting("showPlayCount", undefined);
        const fresh = createTemporaryObject(freshSettingsComponent, testCase);
        compare(fresh.showPlayCount, false, "off when nothing is stored");
        fresh.showPlayCount = true;
        const again = createTemporaryObject(freshSettingsComponent, testCase);
        compare(again.showPlayCount, true, "a new controller reads it back");
        compare(controllerFixture.storeRawSetting("showPlayCount", false), true, "stored as showPlayCount");
        const third = createTemporaryObject(freshSettingsComponent, testCase);
        compare(third.showPlayCount, false);
        controllerFixture.storeRawSetting("showPlayCount", before);
    }

    // The checkbox shows the setting and changes it; the line under it
    // says why the number is not to be trusted.
    function test_the_play_count_checkbox_toggles_the_setting() {
        settings.showPlayCount = false;
        const page = make(900, 700);
        const box = findChild(page, "showPlayCountCheckBox");
        verify(box !== null);
        compare(box.text, "Show play count (may be inaccurate)");
        compare(box.checked, false);
        mouseClick(box);
        compare(settings.showPlayCount, true, "a click switches it on");
        mouseClick(box);
        compare(settings.showPlayCount, false, "and off again");
        settings.showPlayCount = true;
        compare(box.checked, true, "the box follows the setting");
        settings.showPlayCount = false;
    }

    // Music: "Copy beat grids/waveforms from rekordbox to Engine when
    // syncing", both on by default (Sebastian, 2026-11-30, #178), also on
    // an install that never stored them; one stored off stays off. Kept
    // across starts under their own keys, and read back from the policy a
    // sync reads (AppSettingsController::applySyncAnalysisPolicy).
    function test_sync_analysis_settings_are_on_by_default_and_persist() {
        const grids = controllerFixture.storeRawSetting("music/copyBeatGridsToEngine", undefined);
        const waveforms = controllerFixture.storeRawSetting("music/copyWaveformsToEngine", undefined);
        const fresh = createTemporaryObject(freshSettingsComponent, testCase);
        compare(fresh.copyBeatGridsOnSync, true, "beat grids on when nothing is stored");
        compare(fresh.copyWaveformsOnSync, true, "waveforms on when nothing is stored");
        fresh.copyBeatGridsOnSync = false;
        const again = createTemporaryObject(freshSettingsComponent, testCase);
        compare(again.copyBeatGridsOnSync, false, "a new controller reads the off back");
        compare(again.copyWaveformsOnSync, true, "the other one is its own");
        compare(controllerFixture.storeRawSetting("music/copyBeatGridsToEngine", false), false,
                "stored as music/copyBeatGridsToEngine");
        again.copyWaveformsOnSync = false;
        compare(controllerFixture.storeRawSetting("music/copyWaveformsToEngine", false), false,
                "stored as music/copyWaveformsToEngine");
        const third = createTemporaryObject(freshSettingsComponent, testCase);
        compare(third.copyBeatGridsOnSync, false, "an off someone set stays off");
        compare(third.copyWaveformsOnSync, false, "an off someone set stays off");
        controllerFixture.storeRawSetting("music/copyBeatGridsToEngine", grids);
        controllerFixture.storeRawSetting("music/copyWaveformsToEngine", waveforms);
    }

    // The two boxes under Music show the settings and change them, in
    // words with no dash, with the line that says what they do.
    function test_the_sync_analysis_boxes_toggle_the_settings() {
        // Experimental: the boxes are there only with the setting on.
        settings.experimentalFeaturesEnabled = true;
        settings.copyBeatGridsOnSync = false;
        settings.copyWaveformsOnSync = false;
        const page = make(900, 700);
        const grids = findChild(page, "copyBeatGridsOnSyncCheck");
        const waveforms = findChild(page, "copyWaveformsOnSyncCheck");
        const line = findChild(page, "syncAnalysisExplanation");
        verify(grids !== null && waveforms !== null && line !== null);
        compare(grids.text, "Copy beat grids from rekordbox to Engine when syncing");
        compare(waveforms.text, "Copy waveforms from rekordbox to Engine when syncing");
        verify(line.text.indexOf("Sync after Rekordbox Export") === 0, line.text);
        // Exactly the workflows that honour the switches.
        verify(line.text.indexOf("Sync Cue Points the tracks whose cues it copies to Engine") > 0, line.text);
        verify(line.text.indexOf("Create Engine Library every track it creates") > 0, line.text);
        verify(line.text.indexOf("kept on the stick first") > 0, line.text);
        verify(line.text.indexOf("Beat Grids & Waveforms page") > 0, line.text);
        for (const text of [grids.text, waveforms.text, line.text]) {
            verify(text.indexOf("\u2014") < 0 && text.indexOf("\u2013") < 0 && text.indexOf("--") < 0, text);
        }
        compare(grids.checked, false);
        compare(waveforms.checked, false);
        // Scrolled into view first: the Music section is below the fold.
        const scroll = findChild(page, "settingsScroll");
        scroll.contentY = Math.max(0, Math.min(scroll.contentHeight - scroll.height,
                                               grids.mapToItem(scroll.contentItem, 0, 0).y - 100));
        wait(50);
        mouseClick(grids);
        compare(settings.copyBeatGridsOnSync, true, "a click switches beat grids on");
        compare(settings.copyWaveformsOnSync, false, "and only beat grids");
        mouseClick(waveforms);
        compare(settings.copyWaveformsOnSync, true);
        mouseClick(grids);
        mouseClick(waveforms);
        compare(settings.copyBeatGridsOnSync, false, "and off again");
        compare(settings.copyWaveformsOnSync, false);
        settings.copyWaveformsOnSync = true;
        compare(waveforms.checked, true, "the box follows the setting");
        settings.copyWaveformsOnSync = false;
    }

    // Experimental (docs/experimental-features.md): with Experimental off
    // the heading, the two boxes and their line are not shown, and the
    // policy every workflow reads is off whatever is stored; the stored
    // choice stays, and comes back with Experimental on.
    function test_the_sync_analysis_switches_are_experimental() {
        settings.experimentalFeaturesEnabled = true;
        settings.copyBeatGridsOnSync = true;
        settings.copyWaveformsOnSync = true;
        compare(JSON.stringify(controllerFixture.syncAnalysisInForce()), JSON.stringify([true, true]));
        const page = make(900, 700);
        const setting = findChild(page, "syncAnalysisSetting");
        verify(setting !== null);
        compare(setting.visible, true);
        settings.experimentalFeaturesEnabled = false;
        compare(setting.visible, false, "hidden with Experimental off");
        compare(findChild(page, "copyBeatGridsOnSyncCheck").visible, false);
        compare(findChild(page, "copyWaveformsOnSyncCheck").visible, false);
        compare(JSON.stringify(controllerFixture.syncAnalysisInForce()), JSON.stringify([false, false]),
                "no effect with Experimental off");
        compare(settings.copyBeatGridsOnSync, true, "the choice is kept");
        compare(settings.copyWaveformsOnSync, true);
        // A controller made with Experimental off stored (a start) obeys it too.
        const fresh = createTemporaryObject(freshSettingsComponent, testCase);
        compare(fresh.copyBeatGridsOnSync, true);
        compare(JSON.stringify(controllerFixture.syncAnalysisInForce()), JSON.stringify([false, false]));
        settings.experimentalFeaturesEnabled = true;
        compare(JSON.stringify(controllerFixture.syncAnalysisInForce()), JSON.stringify([true, true]),
                "back with Experimental on");
        settings.copyBeatGridsOnSync = false;
        settings.copyWaveformsOnSync = false;
        settings.experimentalFeaturesEnabled = false;
    }

    // The tempo range of Seabass's own analysis: 70 to 180 when nothing is
    // stored, kept under music/analysisTempoRange, and only ever one of
    // the ranges on offer, whatever a settings file says.
    function test_the_analysis_tempo_range_defaults_persists_and_refuses_nonsense() {
        const before = controllerFixture.storeRawSetting("music/analysisTempoRange", undefined);
        const fresh = createTemporaryObject(freshSettingsComponent, testCase);
        compare(fresh.analysisTempoRange, "70-180", "the default when nothing is stored");
        compare(fresh.analysisTempoLowBpm, 70);
        compare(fresh.analysisTempoHighBpm, 180);
        compare(JSON.stringify(fresh.analysisTempoRanges), JSON.stringify(["58-115", "70-180", "78-155", "88-175"]));
        fresh.analysisTempoRange = "88-175";
        compare(fresh.analysisTempoLowBpm, 88, "the ends follow the choice");
        compare(fresh.analysisTempoHighBpm, 175);
        compare(controllerFixture.storeRawSetting("music/analysisTempoRange", "88-175"), "88-175",
                "stored as music/analysisTempoRange");
        const again = createTemporaryObject(freshSettingsComponent, testCase);
        compare(again.analysisTempoRange, "88-175", "a new controller reads it back");
        again.analysisTempoRange = "10-900";
        compare(again.analysisTempoRange, "88-175", "a range that is not on offer is not taken");
        controllerFixture.storeRawSetting("music/analysisTempoRange", "nonsense");
        const third = createTemporaryObject(freshSettingsComponent, testCase);
        compare(third.analysisTempoRange, "70-180", "a stored value that is no range reads as the default");
        compare(third.analysisTempoLowBpm, 70);
        controllerFixture.storeRawSetting("music/analysisTempoRange", before);
    }

    // One radio button a range, in words with no dash; a click chooses,
    // and the buttons follow the setting. Experimental: hidden with it
    // off, the choice kept.
    function test_the_analysis_tempo_range_buttons_choose_the_range() {
        settings.experimentalFeaturesEnabled = true;
        settings.analysisTempoRange = "70-180";
        const page = make(900, 700);
        const setting = findChild(page, "analysisTempoRangeSetting");
        const usual = findChild(page, "analysisTempoRange_70-180");
        const octave = findChild(page, "analysisTempoRange_88-175");
        const line = findChild(page, "analysisTempoRangeExplanation");
        verify(setting !== null && usual !== null && octave !== null && line !== null);
        compare(setting.visible, true);
        compare(usual.text, "70 to 180 BPM: suits most music");
        compare(octave.text, "88 to 175 BPM: drum and bass at its faster tempo");
        compare(findChild(page, "analysisTempoRange_78-155").text, "78 to 155 BPM");
        for (const text of [usual.text, octave.text, line.text]) {
            verify(text.indexOf("\u2014") < 0 && text.indexOf("\u2013") < 0 && text.indexOf("--") < 0, text);
        }
        compare(usual.checked, true);
        compare(octave.checked, false);
        const scroll = findChild(page, "settingsScroll");
        scroll.contentY = Math.max(0, Math.min(scroll.contentHeight - scroll.height,
                                               octave.mapToItem(scroll.contentItem, 0, 0).y - 200));
        wait(50);
        mouseClick(octave);
        compare(settings.analysisTempoRange, "88-175", "a click chooses the range");
        compare(usual.checked, false);
        settings.analysisTempoRange = "58-115";
        compare(findChild(page, "analysisTempoRange_58-115").checked, true, "the buttons follow the setting");
        compare(octave.checked, false);
        settings.experimentalFeaturesEnabled = false;
        compare(setting.visible, false, "hidden with Experimental off");
        compare(settings.analysisTempoRange, "58-115", "the choice is kept");
        settings.analysisTempoRange = "70-180";
    }

    // The two choices about the analyser's grids: off when nothing is
    // stored, each kept under its own key, turned on by a click, with an
    // explanation beside it. Experimental: hidden with it off, the choice
    // kept.
    function test_the_analysis_grid_choices_are_off_until_chosen_data() {
        return [{tag: "whole BPM", key: "analysisPreferWholeBpm", other: "analysisStaticGridsOnly"},
                {tag: "static only", key: "analysisStaticGridsOnly", other: "analysisPreferWholeBpm"}];
    }
    function test_the_analysis_grid_choices_are_off_until_chosen(data) {
        const before = controllerFixture.storeRawSetting("music/" + data.key, undefined);
        const fresh = createTemporaryObject(freshSettingsComponent, testCase);
        compare(fresh[data.key], false, "off when nothing is stored");
        fresh[data.key] = true;
        const again = createTemporaryObject(freshSettingsComponent, testCase);
        compare(again[data.key], true, "a new controller reads it back");
        compare(again[data.other], false, "the other one is its own");
        controllerFixture.storeRawSetting("music/" + data.key, undefined);
        const cleared = createTemporaryObject(freshSettingsComponent, testCase);
        compare(cleared[data.key], false, "stored as music/" + data.key);
        controllerFixture.storeRawSetting("music/" + data.key, before);

        settings.experimentalFeaturesEnabled = true;
        settings[data.key] = false;
        const page = make(900, 700);
        const setting = findChild(page, "analysisGridSetting");
        const box = findChild(page, data.key + "Check");
        const info = findChild(page, data.key + "Info");
        verify(setting !== null && box !== null && info !== null);
        compare(setting.visible, true);
        compare(box.checked, false);
        verify(info.x >= box.x + box.width, "the explanation is beside the box");
        for (const text of [box.text, info.explanationTitle, info.explanationText]) {
            verify(text.length > 0 && text.indexOf("\u2014") < 0 && text.indexOf("\u2013") < 0 && text.indexOf("--") < 0, text);
        }
        const scroll = findChild(page, "settingsScroll");
        scroll.contentY = Math.max(0, Math.min(scroll.contentHeight - scroll.height,
                                               box.mapToItem(scroll.contentItem, 0, 0).y - 200));
        wait(50);
        mouseClick(box);
        compare(settings[data.key], true, "a click turns it on");
        compare(settings[data.other], false, "and only it");
        settings.experimentalFeaturesEnabled = false;
        compare(setting.visible, false, "hidden with Experimental off");
        compare(settings[data.key], true, "the choice is kept");
        settings[data.key] = false;
    }

    // Anonymize Library graduated on 2026-11-19: its button is there with
    // Experimental off (init() turns it off), and asks for the page.
    function test_anonymize_library_needs_no_experimental_setting() {
        compare(settings.experimentalFeaturesEnabled, false);
        const page = make(900, 700);
        const button = findChild(page, "anonymizeLibraryButton");
        verify(button !== null);
        compare(button.visible, true, "shown with Experimental off");
        const toggle = findChild(page, "experimentalFeaturesCheck");
        verify(toggle !== null);
        compare(toggle.visible, settings.experimentalBuildSupported, "the toggle only where it is compiled in");
        const spy = createTemporaryObject(anonymizeSpyComponent, testCase, {target: page});
        button.clicked();
        compare(spy.count, 1);
    }
    Component {
        id: anonymizeSpyComponent
        SignalSpy { signalName: "anonymizeLibraryRequested" }
    }

    function test_content_never_exceeds_the_window_width() {
        var page = make(700, 700);
        var scroll = findChild(page, "settingsScroll");
        var column = findChild(page, "settingsColumn");
        wait(50);
        verify(column.width > 0);
        verify(column.width <= scroll.width);
        compare(scroll.contentWidth, scroll.width);
    }

    // Wide enough for the cap to bite, which 700 is not: at 1600 the
    // column must stop at its maximum and sit in the middle, with the
    // scroll bar still on the window's edge rather than floating in
    // beside the text. A page that simply filled the window was where
    // the long lines came from.
    function test_a_wide_window_caps_the_column_and_centres_it() {
        const page = make(1600, 700);
        const scroll = findChild(page, "settingsScroll");
        const column = findChild(page, "settingsColumn");
        wait(50);
        compare(column.width, column.maxWidth, "the column stops at its maximum");
        // Measured against the column's own parent, not the scroll view:
        // PageScrollView insets its content by its padding and leaves a
        // gutter for the scroll bar, so the space the column is centred
        // in is narrower than the view by both.
        const holder = column.parent;
        const leftGap = column.x;
        const rightGap = holder.width - (column.x + column.width);
        verify(leftGap > 0, "and does not sit against the left edge");
        fuzzyCompare(leftGap, rightGap, 1, "with equal space either side");
        compare(scroll.contentWidth, scroll.width,
                "while the scroll view still spans the window, so its bar stays on the edge");
    }

    // The cap must not become a floor: in a window narrower than the
    // maximum the column still fills what there is.
    function test_a_narrow_window_still_fills_the_width() {
        const page = make(500, 700);
        const column = findChild(page, "settingsColumn");
        wait(50);
        verify(column.width < column.maxWidth);
        compare(column.width, column.parent.width, "no cap to apply, so it uses what it is given");
        compare(column.x, 0);
    }

    // elide is a no-op without a bounded width, so this asserts the fix
    // rather than the Label: a long path must actually be shortened to
    // fit instead of pushing the page open.
    function test_long_backup_path_elides_instead_of_widening_the_page() {
        var page = make(700, 700);
        var label = findChild(page, "backupPathLabel");
        wait(50);
        verify(label.visible);
        verify(label.truncated);
        verify(label.width <= findChild(page, "settingsColumn").width);
    }

    // A window too short for the page must be scrollable, and must report
    // itself as such -- PageScrollView is deliberately only interactive
    // when its content actually overflows.
    function test_short_window_can_reach_the_bottom() {
        var page = make(900, 260);
        var scroll = findChild(page, "settingsScroll");
        wait(50);
        verify(scroll.contentHeight > scroll.height);
        verify(scroll.interactive);

        scroll.contentY = scroll.contentHeight - scroll.height;
        wait(50);
        compare(scroll.contentY, scroll.contentHeight - scroll.height);
    }

    // The other half of that rule: a window with room to spare must not
    // be grabbable, or the whole page slides around under the mouse with
    // nowhere to go.
    function test_tall_window_is_not_flickable() {
        // Tall enough to hold the whole page with room to spare. The
        // number was 1400 while the page had four groups; the Music
        // section pushed it past that, and a height picked to be "surely
        // enough" quietly turns this test into a second copy of the one
        // above. So the window is sized from the content instead, and
        // the test asserts the rule rather than a number.
        var page = make(900, 1400);
        var scroll = findChild(page, "settingsScroll");
        wait(50);
        page.height = scroll.contentHeight + 200;
        wait(50);
        verify(scroll.contentHeight <= scroll.height,
               "the window was made tall enough: content " + scroll.contentHeight + " in " + scroll.height);
        verify(!scroll.interactive);
    }

    function test_screenshot() {
        if (!screenshotDir) {
            skip("SEABASS_SCREENSHOT_DIR not set");
        }
        var page = make(700, 520);
        wait(100);
        grabImage(page).save(screenshotDir + "/AppSettingsPage.png");
        // And once wide enough for the cap to show. 900 rather than
        // something larger: this TestCase's own window is 900 across,
        // and an item wider than the window is clipped by it, so a
        // 1600-wide grab would show the left two thirds of a centred
        // column and look like a column pushed right.
        const wide = make(900, 700);
        wait(100);
        grabImage(wide).save(screenshotDir + "/AppSettingsPage-wide.png");
        // The Music section, which is the one with controls rather than
        // radio buttons: two spin boxes in a sentence and a checkbox,
        // each with a "?" beside it. Whether that row still reads as a
        // sentence at this width is not something an assertion can say.
        var scroll = findChild(page, "settingsScroll");
        var music = findChild(page, "exactMatchSpin");
        scroll.contentY = Math.min(scroll.contentHeight - scroll.height,
                                    Math.max(0, music.mapToItem(scroll.contentItem, 0, 0).y - 80));
        wait(100);
        grabImage(page).save(screenshotDir + "/AppSettingsPage-music.png");
        // And the two help popups open, since their whole job is to be
        // read and a wall of Markdown that does not wrap, or that is
        // clipped by the window, looks fine in the source either way.
        var helpButtons = [];
        function collectHelp(item) {
            for (var i = 0; i < item.children.length; ++i) {
                var child = item.children[i];
                if (child.explanationTitle !== undefined) {
                    helpButtons.push(child);
                }
                collectHelp(child);
            }
        }
        collectHelp(page);
        for (var h = 0; h < helpButtons.length; ++h) {
            // clicked() rather than mouseClick(): the buttons sit inside
            // a Flickable, which takes the press for a drag, and a
            // synthetic click on one of them opened nothing at all.
            helpButtons[h].clicked();
            wait(200);
            // The whole window, not the page: a Popup is parented to
            // the window's overlay, so grabbing the page returns the
            // page with the popup neatly absent -- a screenshot that
            // proves nothing while looking like it did.
            grabImage(testCase).save(screenshotDir + "/AppSettingsPage-help-" + h + ".png");
            keyClick(Qt.Key_Escape);
            wait(100);
        }
        // The bottom too: the groups that used to be unreachable, and the
        // long backup path that used to run off the right edge, are both
        // down there and neither shows in a top-of-page shot.
        scroll.contentY = scroll.contentHeight - scroll.height;
        wait(100);
        grabImage(page).save(screenshotDir + "/AppSettingsPage-bottom.png");
    }

    // What the Updates section reads and writes on the real UpdateChecker.
    function fakeUpdateChecker(overrides) {
        const c = {
            automatic: false, includeTesting: false, testingOptionRevealed: false, runningPreRelease: false,
            state: "idle", message: "Not checked yet.", updateAvailable: false, runningWithdrawn: false,
            latestVersion: "", latestChannel: "", latestNote: "", latestNoteLevel: "",
            currentVersion: "0.8.0", currentChannel: "stable", currentCommit: "",
            downloadPage: "https://vizzzion.org/seabass/get-it.html",
            calls: [], checkNow: function() { this.calls.push("checkNow"); },
        };
        for (const key in (overrides || {})) {
            c[key] = overrides[key];
        }
        return c;
    }

    // Check Now answers on the spot: a spinner on the button and
    // "Checking…" beside it, for long enough to be seen even when the
    // answer is instant, and then what came back.
    function test_check_now_shows_it_is_checking_and_then_the_answer() {
        const checker = fakeUpdateChecker({state: "upToDate", message: "Seabass 0.8.8 is the newest release on any channel."});
        const page = createTemporaryObject(pageComponent, testCase, {width: 900, height: 700, updateChecker: checker});
        const button = findChild(page, "checkForUpdatesNow");
        const spinner = findChild(page, "checkForUpdatesSpinner");
        const result = findChild(page, "updateCheckResult");
        compare(spinner.visible, false);
        compare(result.text, "Seabass 0.8.8 is the newest release on any channel.");

        button.clicked();
        compare(spinner.running, true, "the spinner is on the button at once");
        compare(result.text, "Checking…");
        compare(button.enabled, false, "and the button waits");
        // Waited for, not read at once: the spinner widens the button, and
        // the row moves the answer along on a later layout pass. On
        // Windows, whose style sizes the button by its padding, the answer
        // still sat where the narrower button had left it when measured
        // straight after the click.
        tryVerify(() => result.mapToItem(page, 0, 0).x > button.mapToItem(page, 0, 0).x + button.width - 1,
                  2000, "the answer is beside the button");
        const buttonPos = button.mapToItem(page, 0, 0);
        const resultPos = result.mapToItem(page, 0, 0);
        verify(Math.abs((resultPos.y + result.height / 2) - (buttonPos.y + button.height / 2)) < button.height,
               "on the same line");

        tryCompare(spinner, "running", false, 3000);
        compare(result.text, "Seabass 0.8.8 is the newest release on any channel.");
        compare(button.enabled, true);
    }

    function test_the_result_is_said_where_the_check_is_switched_on() {
        const checker = fakeUpdateChecker({updateAvailable: true, state: "updateAvailable", latestVersion: "0.8.1",
                                           latestChannel: "stable",
                                           message: "Seabass 0.8.1 (stable) is available. You have 0.8.0."});
        const page = createTemporaryObject(pageComponent, testCase, {width: 900, height: 700, updateChecker: checker});
        const result = findChild(page, "updateCheckResult");
        verify(result.visible);
        compare(result.text, "Seabass 0.8.1 (stable) is available. You have 0.8.0.");
        verify(Qt.colorEqual(result.color, Theme.good), "good news in the good colour");
        const box = findChild(page, "automaticUpdateCheck");
        // The same section: the result sits under the box that enables it.
        const boxPos = box.mapToItem(page, 0, 0);
        const resultPos = result.mapToItem(page, 0, 0);
        verify(resultPos.y > boxPos.y, "the result follows the checkbox");
        findChild(page, "checkForUpdatesNow").clicked();
        // Through the page: it holds its own reference to the object.
        compare(page.updateChecker.calls.indexOf("checkNow") >= 0, true);
    }


    // The real checker, for the reason the settings controller above is
    // real: the tap sequence and what it reveals live in it, and the
    // settings it writes go to the redirected XDG_CONFIG_HOME.
    Component {
        id: checkerComponent
        UpdateChecker {}
    }

    // A stable build as the page sees it: the tenth tap switches testing
    // on and reveals the box, as UpdateChecker::versionTapped does there.
    // A stand-in because the test binary itself is a development build,
    // where the real checker rightly does nothing (next test). A QtObject
    // rather than a plain object, so the page's bindings hear the change.
    Component {
        id: stableCheckerComponent
        QtObject {
            property bool automatic: false
            property bool includeTesting: false
            property bool testingOptionRevealed: false
            property bool runningPreRelease: false
            property string state: "idle"
            property string message: "Not checked yet."
            property bool updateAvailable: false
            property bool runningWithdrawn: false
            property string currentVersion: "0.8.0"
            property string currentChannel: "stable"
            property string currentCommit: ""
            property string downloadPage: "https://vizzzion.org/seabass/get-it.html"
            property int taps: 0
            function checkNow() {}
            function versionTapped() {
                taps += 1;
                if (taps < 10 || includeTesting) return false;
                includeTesting = true;
                testingOptionRevealed = true;
                return true;
            }
        }
    }

    function scrollIntoView(page, item) {
        // The Updates section is below the fold at this height; bring the
        // item into view, or the taps land outside the window.
        const scroll = findChild(page, "settingsScroll");
        scroll.contentY = Math.max(0, Math.min(scroll.contentHeight - scroll.height,
                                               item.mapToItem(scroll.contentItem, 0, 0).y - 100));
        wait(50);
        const inWindow = item.mapToItem(testCase, 0, item.height / 2);
        verify(inWindow.y > 0 && inWindow.y < testCase.height, "on screen at y " + inWindow.y);
    }

    function test_ten_quick_taps_on_the_version_line_reveal_the_testing_checkbox() {
        const page = createTemporaryObject(pageComponent, testCase,
            {width: 900, height: 700, updateChecker: createTemporaryObject(stableCheckerComponent, testCase)});
        const checker = page.updateChecker;
        const box = findChild(page, "includeTestingUpdates");
        const dialog = findChild(page, "testingRevealedDialog");
        const version = findChild(page, "currentVersionLabel");
        verify(box !== null && dialog !== null && version !== null);
        verify(!box.visible, "nothing on the page says alphas and betas exist");
        verify(version.text.indexOf("Seabass ") === 0, "the version line reads: " + version.text);
        scrollIntoView(page, version);

        for (let i = 0; i < 9; ++i) {
            mouseClick(version, 10, version.height / 2);
        }
        compare(checker.taps, 9, "every tap reaches the checker");
        verify(!box.visible, "nine taps are not ten");
        verify(!dialog.visible);
        mouseClick(version, 10, version.height / 2);
        tryVerify(() => dialog.visible, 1000, "the tenth tap says what happened");
        verify(checker.includeTesting, "and switched testing on");
        tryVerify(() => box.visible, 1000, "and the checkbox is there now");
        verify(box.checked);
        verify(box.enabled, "a stable build gets to switch it off");
        dialog.close();
        tryVerify(() => !dialog.visible && !dialog.opened, 2000, "the popup goes away");

        // Off again through the box, which stays where it is. A real
        // click: toggle() from script never emits toggled.
        scrollIntoView(page, box);
        mouseClick(box);
        tryVerify(() => !checker.includeTesting, 1000, "unticking turns it off");
        verify(box.visible, "once found, the option stays in view");
        verify(checker.testingOptionRevealed);
        mouseClick(box);
        tryVerify(() => checker.includeTesting, 1000, "ticking turns it back on");
        verify(!dialog.visible, "the popup is for the discovery only");
    }

    function test_on_a_development_build_the_taps_claim_nothing() {
        // The real checker, so the build this test binary is decides what
        // is right. A dev build is offered no release at all, so the popup
        // would promise something that never happens (review finding on
        // 4f2cfd21). tools/release.sh runs this suite on an alpha or beta
        // build, which follows the testing channel from its first start:
        // the box is there and ticked, and the taps change nothing, so
        // there is no popup either.
        const checker = createTemporaryObject(checkerComponent, testCase);
        checker.forgetTestingChoice();
        const page = createTemporaryObject(pageComponent, testCase, {width: 900, height: 700, updateChecker: checker});
        const version = findChild(page, "currentVersionLabel");
        scrollIntoView(page, version);
        for (let i = 0; i < 12; ++i) {
            mouseClick(version, 10, version.height / 2);
        }
        wait(100);
        verify(!findChild(page, "testingRevealedDialog").visible, "no popup");
        if (checker.runningPreRelease) {
            verify(checker.currentChannel === "alpha" || checker.currentChannel === "beta",
                   "a pre-release is an alpha or a beta, not " + checker.currentChannel);
            verify(findChild(page, "includeTestingUpdates").visible, "a test build shows the box");
            verify(checker.includeTesting, "a test build follows the testing channel");
        } else {
            compare(checker.currentChannel, "dev", "the suite runs on a dev build or a pre-release");
            verify(!findChild(page, "includeTestingUpdates").visible, "no checkbox");
            verify(!checker.includeTesting);
        }
    }

    function test_the_version_line_is_not_advertised_as_a_switch() {
        const checker = createTemporaryObject(checkerComponent, testCase);
        checker.forgetTestingChoice();
        const page = createTemporaryObject(pageComponent, testCase, {width: 900, height: 700, updateChecker: checker});
        const version = findChild(page, "currentVersionLabel");
        // A plain label: no link, no button, nothing that invites a click.
        compare(version.textFormat, Text.AutoText);
        verify(version.text.indexOf("<a ") < 0);
    }

    // Escape goes back. Settings apply as they are changed, so Escape
    // with any changed on this visit asks to keep them or put them back.
    Component {
        id: stackComponent
        StackView { width: 900; height: 700 }
    }
    Component { id: homeComponent; Item {} }
    Component { id: spyComponent; SignalSpy {} }

    function pushed() {
        const stack = createTemporaryObject(stackComponent, testCase);
        stack.push(homeComponent);
        const page = stack.push(pageComponent);
        tryCompare(stack, "busy", false);
        compare(stack.depth, 2);
        return {stack: stack, page: page};
    }

    function test_escapeWithNothingChangedGoesBack() {
        const s = pushed();
        keyClick(Qt.Key_Escape);
        tryCompare(s.stack, "depth", 1);
    }

    function test_escapeAfterAChangeAsksAndResetPutsItBack() {
        const was = settings.keyNotation;
        const s = pushed();
        settings.keyNotation = was === "camelot" ? "traditional" : "camelot";
        keyClick(Qt.Key_Escape);
        const dialog = findChild(s.page, "changedOnLeaveDialog");
        tryCompare(dialog, "opened", true);
        compare(s.stack.depth, 2, "nothing left yet: the question is open");
        verify(dialog.message.indexOf("changed a setting") >= 0, dialog.message);
        findChild(dialog, "discardButton").clicked();
        tryCompare(s.stack, "depth", 1);
        compare(settings.keyNotation, was, "Reset puts it back the way the page found it");
    }

    // The window's header row asks this page through leaveTo() before it
    // moves on: with a change, the question first, the move after.
    function test_leaveToAsksBeforeLeavingWithAChange() {
        const was = settings.keyNotation;
        const s = pushed();
        compare(s.page.appHeaderPlace, "preferences");
        verify(findChild(s.page, "appHeaderSpace") !== null);
        let left = 0;
        settings.keyNotation = was === "camelot" ? "traditional" : "camelot";
        s.page.leaveTo(() => { left += 1; });
        const dialog = findChild(s.page, "changedOnLeaveDialog");
        tryCompare(dialog, "opened", true);
        compare(left, 0, "not left yet: the question is open");
        findChild(dialog, "discardButton").clicked();
        tryCompare(s.stack, "depth", 2, 5000, "the move is the caller's, not a pop");
        compare(left, 1, "and it follows the answer");
        compare(settings.keyNotation, was, "Reset put it back before leaving");
        s.page.leaveTo(() => { left += 1; });
        compare(left, 2, "nothing changed: straight through");
    }

    function test_escapeAfterAChangeKeepKeepsIt() {
        const was = settings.keyNotation;
        const now = was === "camelot" ? "traditional" : "camelot";
        const s = pushed();
        settings.keyNotation = now;
        keyClick(Qt.Key_Escape);
        const dialog = findChild(s.page, "changedOnLeaveDialog");
        tryCompare(dialog, "opened", true);
        findChild(dialog, "saveButton").clicked();
        tryCompare(s.stack, "depth", 1);
        compare(settings.keyNotation, now, "Keep leaves the change in place");
        settings.keyNotation = was;
    }
}
