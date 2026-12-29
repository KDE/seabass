// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The one inventory of the pages in src/gui/qml, shared by every
// page-level test (tst_PagesCompile, tst_PageControlSizes): a page added
// to the app is added here once and every page test sees it.
//
// The controllers are passed in, not referenced by id, so this file can
// live outside the TestCase: c keys are media, playback, appSettings,
// scan, advisor, formatUsb, restore, clone, stickBackup, recordings and
// keepRecording, each the real QML_ELEMENT controller the test builds.
//
// Paths point nowhere on purpose. A page handed a stick that is not
// there must still build; if it cannot, that is worth knowing, and it
// keeps the suite off the filesystem.
.pragma library

// Exported as functions rather than top-level constants: a .pragma
// library only exposes its functions through the import namespace.
function qmlDir() {
    return "qrc:/qt/qml/SeabassGui/src/gui/qml/";
}

function stick() {
    return {
        stickLabel: "TESTSTICK",
        rekordboxPath: "/nonexistent/TESTSTICK/PIONEER",
        enginePath: "/nonexistent/TESTSTICK/Engine Library",
    };
}

// Main is an ApplicationWindow rather than a Page: it owns the stack and
// the media controller, so instantiating it would start the application
// rather than test a page. Compile-only, deliberately.
function windowPages() {
    return ["Main"];
}

function props(extra) {
    const out = {width: 880, height: 660};
    for (const key in extra) {
        out[key] = extra[key];
    }
    return out;
}

function stickProps(extra) {
    const out = props(stick());
    for (const key in extra) {
        out[key] = extra[key];
    }
    return out;
}

function pageSpecs(c) {
    return [
        {name: "AboutPage", props: props({})},
        {name: "DonationPage", props: props({})},
        {name: "AppSettingsPage", props: props({appSettingsController: c.appSettings})},
        {name: "AnonymizeLibraryPage", props: props({mediaController: c.media, appSettingsController: c.appSettings})},
        {name: "FormatUsbPage", props: props({controller: c.formatUsb})},
        {name: "RestoreStickBackupPage", props: props({controller: c.restore, appSettingsController: c.appSettings})},
        {name: "CloneStickPage", props: props({controller: c.clone})},
        {name: "SettingsPage", props: props({stickLabel: stick().stickLabel, pioneerRoot: stick().rekordboxPath})},
        {name: "EngineLibraryCreatorPage", props: props({stickLabel: stick().stickLabel, rekordboxPath: stick().rekordboxPath,
            mediaController: c.media})},
        {name: "LibrariesCreatorPage", props: props({stickLabel: stick().stickLabel, mountPoint: "/nonexistent/BLANK",
            mediaController: c.media})},
        {name: "StickListPage", props: props({mediaController: c.media, playbackController: c.playback,
            appSettingsController: c.appSettings, backupAdvisor: c.advisor})},
        {name: "JunkCuePage", props: stickProps({appSettingsController: c.appSettings})},
        {name: "BackupsPage", props: {controller: ({backupDirectory: "/tmp", currentArchivePath: "", openArchivePaths: [], backups: [], totalBytes: 0, listing: false, deleting: false, errorMessage: "", statusMessage: "", refresh: function() {}, deleteBackup: function(p) {}, browsedArchiveFor: function(r) { return ""; }, isOpen: function(p) { return false; }})}},
        {name: "PendingDeletionsPage", props: stickProps({})},
        {name: "RecordingsPage", props: stickProps({controller: c.recordings, playbackController: c.playback, keepController: c.keepRecording, keepEnabled: true})},
        {name: "MetadataBackupPage", props: stickProps({libraryId: "", appSettingsController: c.appSettings})},
        {name: "MetadataRestorePage", props: stickProps({libraryId: ""})},
        {name: "LibraryHealthHubPage", props: stickProps({playbackController: c.playback})},
        {name: "LibraryConsistencyPage", props: stickProps({playbackController: c.playback})},
        {name: "CoverArtPage", props: stickProps({})},
        {name: "CuesAtZeroPage", props: stickProps({playbackController: c.playback})},
        {name: "ImportPromptPage", props: stickProps({})},
        {name: "SampleRatesPage", props: stickProps({})},
        {name: "BeatGridsWaveformsPage", props: stickProps({})},
        {name: "SyncPage", props: stickProps({playbackController: c.playback, appSettingsController: c.appSettings})},
        {name: "RekordboxExportSyncPage", props: stickProps({appSettingsController: c.appSettings})},
        {name: "ScanPage", props: stickProps({playbackController: c.playback, appSettingsController: c.appSettings})},
        {name: "DuplicatesPage", props: stickProps({playbackController: c.playback, appSettingsController: c.appSettings})},
        {name: "CleanupPage", props: stickProps({playbackController: c.playback, appSettingsController: c.appSettings})},
        {name: "StickStatisticsPage", props: stickProps({playbackController: c.playback, appSettingsController: c.appSettings})},
        {name: "StickPerformancePage", props: stickProps({})},
        {name: "UpdateBackupStickPage", props: stickProps({mediaController: c.media})},
        {name: "PlaylistDiffPage", props: stickProps({appSettingsController: c.appSettings})},
        {name: "FolderPlayerPage", props: props({folderPath: "/nonexistent/MUSIC", playbackController: c.playback,
            appSettingsController: c.appSettings})},
        {name: "StickBackupPage", props: stickProps({appSettingsController: c.appSettings, controller: c.stickBackup})},
        {name: "TrackDetailPage", props: props({scanController: c.scan, trackIndex: -1, format: "rekordbox",
            libraryPath: stick().rekordboxPath, playbackController: c.playback, appSettingsController: c.appSettings})},
        {name: "MatchingPage", props: props({scanController: c.scan, keyNotation: "standard", anchorSourceId: "1",
            anchorTitle: "T", anchorArtist: "A", anchorKey: "Am", anchorBpm: 128.0, anchorArtworkPath: "",
            anchorPlaylistNames: [], browseSelectedPlaylistIndex: -1})},
    ];
}

// The pages tst_PagesCompile has always built, plus the ones it did not:
// the health-check pages behind Library Health, the export-to-another-
// stick page and the preferences categories. dir is set for the ones
// that live in a subdirectory.
function allPageSpecs(c) {
    return pageSpecs(c).concat([
        {name: "AlignCuePointsPage", props: stickProps({appSettingsController: c.appSettings, playbackController: c.playback})},
        {name: "AnalysisFilesPage", props: stickProps({})},
        {name: "CueOriginsPage", props: stickProps({appSettingsController: c.appSettings, playbackController: c.playback})},
        {name: "CueTablePage", props: stickProps({})},
        {name: "MovedFilesPage", props: stickProps({})},
        {name: "AccentNamesPage", props: stickProps({})},
        {name: "AnalysisFolderPage", props: stickProps({})},
        {name: "NoPlaylistTracksPage", props: stickProps({})},
        {name: "PlaylistSyncPage", props: stickProps({})},
        {name: "PlaylistSummaryPage", props: props({})},
        {name: "ExportPlaylistPage", props: props({
            sourceLabel: "A", sourceRekordboxPath: "/nonexistent/A/PIONEER", sourceEnginePath: "/nonexistent/A/Engine Library",
            playlist: "Warm-Up",
            targetLabel: "B", targetRekordboxPath: "/nonexistent/B/PIONEER", targetEnginePath: "/nonexistent/B/Engine Library",
            controller: ({busy: false, overview: ({ready: true, rows: [], playlistExists: false}), cancel: function() {}}),
        })},
        {name: "PreferencesDisplay", dir: "preferences/", props: props({appSettingsController: c.appSettings})},
        {name: "PreferencesCuesAndGrids", dir: "preferences/", props: props({appSettingsController: c.appSettings})},
        {name: "PreferencesAnalysis", dir: "preferences/", props: props({appSettingsController: c.appSettings})},
        {name: "PreferencesSystem", dir: "preferences/", props: props({appSettingsController: c.appSettings})},
    ]);
}
