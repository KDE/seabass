# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: BSD-2-Clause

qt_add_executable(seabass
    WIN32
    MACOSX_BUNDLE
    main.cpp
)
if(WIN32)
    # App icon (.exe icon + taskbar/Alt-Tab), derived from the mascot the
    # QML UI itself shows (qml/icons/seabass_mascot.png, Nuno's artwork).
    # Regenerate every icon form, from the repository root, with:
    #   python3 tools/make_app_icons.py
    target_sources(seabass PRIVATE win/app_icon.rc)
    # The resource compiler's own dependency scan does not reach the icon
    # an .rc names, so a changed app_icon.ico left the old icon in every
    # incremental build (the generated mark outlived the mascot that
    # replaced it, on Windows, until a clean build). Named here instead.
    # The manifest only goes through the .rc on MinGW, where it is named
    # too.
    set_source_files_properties(win/app_icon.rc PROPERTIES OBJECT_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/win/app_icon.ico;${CMAKE_CURRENT_SOURCE_DIR}/win/app.manifest")
    # UTF-8 as the process ANSI code page (Windows 10 1903+), for the
    # linked code that takes narrow paths: see win/app.manifest. MSVC's
    # linker merges a .manifest source into the one CMake generates;
    # MinGW gets it as an RT_MANIFEST resource through the .rc.
    if(MSVC)
        target_sources(seabass PRIVATE win/app.manifest)
    endif()
endif()
if(APPLE)
    # The same icon as an .icns (also written by tools/make_app_icons.py),
    # copied into the bundle's Resources and named by Info.plist.
    target_sources(seabass PRIVATE mac/app_icon.icns)
    set_source_files_properties(mac/app_icon.icns PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    set_target_properties(seabass PROPERTIES
        MACOSX_BUNDLE_BUNDLE_NAME "Seabass"
        MACOSX_BUNDLE_GUI_IDENTIFIER "org.kde.seabass"
        MACOSX_BUNDLE_ICON_FILE "app_icon.icns"
        # Without these two Qt writes only major.minor, "1.0" for a 1.0.5.
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
        MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
        MACOSX_BUNDLE_COPYRIGHT "© 2026 Sebastian Kügler")
endif()

# `pragma Singleton` alone isn't enough for this Qt version's
# qt_add_qml_module to register Theme.qml as an actual QML singleton.
# Without this, the generated qmldir lists it as a plain component type
# ("Theme 1.0 qml/Theme.qml" instead of "singleton Theme 1.0 ..."), so
# every `Theme.xxx` property access anywhere in the app silently
# evaluates to `undefined` at runtime (QML logs "Unable to assign
# [undefined] to ..." rather than a hard error) instead of throwing a
# clear "Theme is not a type" error, verified via the generated qmldir
# and confirmed live via journalctl. Must be set *before*
# qt_add_qml_module() is called. It reads source file properties at
# call time, not deferred, so setting this afterward has no effect
# (confirmed: moving it after here silently produced the same broken
# non-singleton qmldir entry even after a full clean rebuild).
set_source_files_properties(qml/Theme.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
set_source_files_properties(qml/FormatLabels.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
# The app's one Camelot wheel, which every key badge opens.
set_source_files_properties(qml/CamelotWheelHost.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
set_source_files_properties(qml/RowSizes.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
set_source_files_properties(qml/CamelotWheelPosition.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
# The zoomed waveform that is open, which the Save button goes into (#498).
set_source_files_properties(qml/OpenWaveform.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
# The comment and genre fields that may still hold typed text (#538).
set_source_files_properties(qml/OpenEdits.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
# Where progress is showing, which a toast stays clear of (#122).
set_source_files_properties(qml/ProgressAreas.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
# The way to the window's one message card (#546).
set_source_files_properties(qml/WindowToast.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)

# The app's QML files and C++ sources, shared with seabass_qml_tests
# (top-level CMakeLists.txt) so the test binary registers the very same
# SeabassGui module -- real pages with their real controllers, which is
# what tests/qml-live/ drives against a real stick.
set(SEABASS_GUI_QML_FILES
    qml/common/ActionCard.qml
    qml/common/ArtworkImage.qml
    qml/common/AppHeaderButtons.qml
    qml/common/AppHeaderOverlay.qml
    qml/common/BackBreadcrumb.qml
    qml/common/BigScrollBar.qml
    qml/common/BusyOverlay.qml
    qml/common/Heartbeat.qml
    qml/common/InfoButton.qml
    qml/common/ChangedSinceChosenNote.qml
    qml/common/DamagedAudioBadge.qml
    qml/common/DamagedWaveformBadge.qml
    qml/common/MessageDialog.qml
    qml/common/DedupSaveReport.qml
    qml/common/BackgroundSaveBar.qml
    qml/common/SpeedGraph.qml
    qml/common/SpeedGraphCard.qml
    qml/common/MetadataListToolbar.qml
    qml/common/MetadataTrackDelegate.qml
    qml/common/PlayableCover.qml
    qml/common/ProgressReport.qml
    qml/common/PassiveProgress.qml
    qml/common/ProgressTrack.qml
    qml/common/RowHoverShade.qml
    qml/common/SelectableText.qml
    qml/common/SelectableLine.qml
    qml/common/TabListView.qml
    qml/common/MessagePopup.qml
    qml/common/HealthCheckCard.qml
    qml/common/HealthCheckPage.qml
    qml/common/HomeIcon.qml
    qml/common/CoverUrl.js
    qml/common/FileName.js
    qml/common/RowWaveformUrl.js
    qml/common/HomeModel.js
    qml/common/OtherSticks.js
    qml/common/SaveSummary.js
    qml/common/StackLeave.js
    qml/common/HomeRail.qml
    qml/common/AskStrip.qml
    qml/common/StickOffers.qml
    qml/common/StickOfferStrip.qml
    qml/common/StartWithMusic.qml
    qml/common/HeartIcon.qml
    qml/common/SeabassIcon.qml
    qml/common/IconToolButton.qml
    qml/common/IconLabel.qml
    qml/common/PageTitle.qml
    qml/common/SeabassCheckBox.qml
    qml/common/SeabassDialog.qml
    qml/common/ScrollCollapse.qml
    qml/common/SpaceReclaimBar.qml
    qml/common/CueCoveragePie.qml
    qml/common/UnreferencedFilesNotice.qml
    qml/common/UnusedFilesNotice.qml
    qml/common/StatValue.qml
    qml/common/StatusBadge.qml
    qml/common/StickHeaderRow.qml
    qml/common/StickToolCards.qml
    qml/common/Subtitle.qml
    qml/common/PageSection.qml
    qml/common/EngineSchemaChoice.qml
    qml/common/PanelPopup.qml
    qml/common/Card.qml
    qml/common/WarningBanner.qml
    qml/common/EmptyState.qml
    qml/common/EntranceSlot.qml
    qml/common/GoldenColumn.qml
    qml/common/TableHeaderLabel.qml
    qml/common/SortableTableHeader.qml
    qml/common/ThemePalette.qml
    qml/common/ExperimentalBadge.qml
    qml/common/ReplaceUnreadableDialog.qml
    qml/common/TransferProgressFrame.qml
    qml/common/TypedConfirmDialog.qml
    qml/common/FixedDriveCheck.qml
    qml/common/TransferResultFrame.qml
    qml/common/TransferOverlay.qml
    qml/common/PageScrollView.qml
    qml/common/DjSoftwareRunningDialog.qml
    qml/common/DirectWriteRefusedDialog.qml
    qml/common/EjectHeldDialog.qml
    qml/common/SeabassBusyIndicator.qml
    qml/common/SaveOverlayButton.qml
    qml/common/UnsavedChangesDialog.qml
    qml/common/WatermarkLayer.qml
    qml/common/WatermarkRing.qml
    qml/common/WriteProgressDialog.qml
    qml/common/OperationSummaryDialog.qml
    qml/common/OldRowsLine.qml
    qml/common/CheckmarkCanvas.qml
    qml/common/ConfirmationToast.qml
    qml/common/ToastHost.qml
    qml/common/FadeStackView.qml
    qml/common/ListenCloseGuard.qml
    qml/common/StickJobCloseGuard.qml
    qml/common/QueueCloseGuard.qml
    qml/common/LockedLibraryDialog.qml
    qml/common/StickRemovedDialog.qml
    qml/common/StickGoneDialog.qml
    qml/common/EditSessionHost.qml
    qml/common/HotCueShortcuts.qml
    qml/common/PlayPauseShortcut.qml
    qml/Theme.qml
    qml/FormatLabels.qml
    qml/CamelotWheelPosition.qml
    qml/Main.qml
    qml/MetronomeWindow.qml
    qml/GameWindow.qml
    qml/game/GameView.qml
    qml/game/GameLogic.js
    qml/game/GameLevels.js
    qml/game/GameSprites.js
    qml/game/GameScenery.js
    qml/game/GameEnding.js
    qml/PlaylistPopupWindow.qml
    qml/StickListPage.qml
    qml/ScanPage.qml
    qml/TrackDetailPage.qml
    qml/DuplicatesPage.qml
    qml/CleanupPage.qml
    qml/CoverArtPage.qml
    qml/PendingDeletionsPage.qml
    qml/RecordingsPage.qml
    qml/KeepRecordingForm.qml
    qml/KeepRecordingProgress.qml
    qml/RecordingSaveState.qml
    qml/RecordingSave.js
    qml/PlayheadClock.js
    qml/JunkCuePage.qml
    qml/AlignCuePointsPage.qml
    qml/CueOriginsPage.qml
    qml/AnalysisFilesPage.qml
    qml/CueOriginsSection.qml
    qml/AlignCueTile.qml
    qml/LibraryConsistencyPage.qml
    qml/CuesAtZeroPage.qml
    qml/ImportPromptPage.qml
    qml/PlaylistImportDialog.qml
    qml/SampleRatesPage.qml
    qml/BeatGridsWaveformsPage.qml
    qml/PlaylistSyncPage.qml
    qml/NoPlaylistTracksPage.qml
    qml/CueTablePage.qml
    qml/MovedFilesPage.qml
    qml/AccentNamesPage.qml
    qml/AnalysisFolderPage.qml
    qml/LibraryHealthHubPage.qml
    qml/StickStatisticsPage.qml
    qml/PlaylistDiffPage.qml
    qml/UpdateBackupStickPage.qml
    qml/FolderPlayerPage.qml
    qml/ExportPlaylistPage.qml
    qml/StickPerformancePage.qml
    qml/TreemapView.qml
    qml/EngineLibraryCreatorPage.qml
    qml/LibrariesCreatorPage.qml
    qml/SyncPage.qml
    qml/CueOffsetsSection.qml
    qml/RekordboxExportSyncPage.qml
    qml/BackupsPage.qml
    qml/MetadataBackupPage.qml
    qml/MetadataRestorePage.qml
    qml/FormatToggle.qml
    qml/LibrarySourceToggle.qml
    qml/KeyBadge.qml
    qml/BpmKeyHeatmap.qml
    qml/CamelotWheelPopup.qml
    qml/CamelotWheelHost.qml
    qml/ProgressAreas.qml
    qml/AboutPage.qml
    qml/DonationPage.qml
    qml/PlayerBar.qml
    qml/WaveformView.qml
    qml/RowWaveformStrip.qml
    qml/RowSizes.qml
    qml/RowSizeSlider.qml
    qml/ReanalysisCueStrip.qml
    qml/RestoreOriginalAnalysisMenuItem.qml
    qml/RestoreTrackAnalysisMenuItem.qml
    qml/RestoreOriginalAnalysisDialog.qml
    qml/KeptAnalysisSection.qml
    qml/WaveformZoomPopup.qml
    qml/StickZoomSides.qml
    qml/WaveformMinimap.qml
    qml/CuePad.qml
    qml/CuePadBar.qml
    qml/CuePadNameField.qml
    qml/CuePadPanel.qml
    qml/OpenWaveform.qml
    qml/OpenEdits.qml
    qml/WindowToast.qml
    qml/SavePlace.qml
    qml/TrackTimeLabel.qml
    qml/SettingsPage.qml
    qml/AppSettingsPage.qml
    qml/preferences/PreferencesCategory.qml
    qml/preferences/PreferencesCategoryList.qml
    qml/preferences/PreferencesDisplay.qml
    qml/preferences/PreferencesCuesAndGrids.qml
    qml/preferences/PreferencesAnalysis.qml
    qml/preferences/PreferencesSystem.qml
    qml/AnonymizeLibraryPage.qml
    qml/UsbStickIcon.qml
    qml/StickWriteWarning.qml
    qml/CueFallbackNotice.qml
    qml/TrackWaveformCard.qml
    qml/PlaylistPickerCombo.qml
    qml/WrappingRow.qml
    qml/PlayerTrackRing.qml
    qml/PlaylistRowDelegate.qml
    qml/PlaylistThumbnail.qml
    qml/PlaylistDropGap.qml
    qml/PlaylistListView.qml
    qml/TrackDragItem.qml
    qml/TrackDragArea.qml
    qml/TrackSelectionKeys.qml
    qml/TracksMenu.qml
    qml/MyTagChip.qml
    qml/DragAutoScroller.qml
    qml/PlaylistSummaryPopup.qml
    qml/PlaylistCoverMosaic.qml
    qml/CoverRow.qml
    qml/SummaryBpmStrip.qml
    qml/SummaryKeyPie.qml
    qml/PlaylistSummaryPage.qml
    qml/MatchingPage.qml
    qml/MatchingPopupWindow.qml
    qml/StarRating.qml
    qml/FormatUsbPage.qml
    qml/StickBackupPage.qml
    qml/RestoreStickBackupPage.qml
    qml/CloneStickPage.qml
    qml/TrackDetailPanel.qml
    qml/TrackRatingEditor.qml
    qml/TrackCommentEditor.qml
    qml/SetGenreDialog.qml
    qml/TrackGenreEditor.qml
    qml/TrackRing.qml
    qml/TrackRingFullscreen.qml
)
set(SEABASS_GUI_SOURCES
    media_controller.hpp
    media_controller.cpp
    metronome_track.hpp
    metronome_track.cpp
    metronome_arguments.hpp
    metronome_arguments.cpp
    game_arguments.hpp
    game_arguments.cpp
    game_store.hpp
    game_store.cpp
    waiting_job.hpp
    waiting_job.cpp
    chiptune.hpp
    chiptune.cpp
    game_controller.hpp
    game_controller.cpp
    scan_controller.hpp
    scan_controller.cpp
    track_views.hpp
    track_views.cpp
    listen_passes.hpp
    listen_passes.cpp
    mix_fit_controller.hpp
    mix_fit_controller.cpp
    mix_fit_listen.hpp
    mix_fit_listen.cpp
    duplicates_controller.hpp
    duplicates_controller.cpp
    cleanup_controller.hpp
    cleanup_controller.cpp
    edit/changes/free_up_space_changes.hpp
    edit/changes/free_up_space_changes.cpp
    recordings_controller.hpp
    recordings_controller.cpp
    recordings_changes.hpp
    recordings_changes.cpp
    keep_recording_controller.hpp
    keep_recording_controller.cpp
    add_cue_controller.hpp
    add_cue_controller.cpp
    playlist_edit_controller.hpp
    playlist_edit_controller.cpp
    cue_alignment_controller.hpp
    cue_alignment_controller.cpp
    cue_origins_controller.hpp
    cue_origins_controller.cpp
    analysis_files_controller.hpp
    analysis_files_controller.cpp
    cue_pad_controller.hpp
    cue_pad_controller.cpp
    track_edit_controller.hpp
    track_edit_controller.cpp
    track_import_controller.hpp
    track_import_controller.cpp
    playlist_import_model.hpp
    playlist_import_model.cpp
    edit/playlist_import_look.hpp
    edit/playlist_import_look.cpp
    playlist_export_controller.hpp
    playlist_export_controller.cpp
    track_import_analysis.cpp
    analysis_resources.hpp
    analysis_resources.cpp
    track_import_cover.cpp
    edit/track_import_prepare.hpp
    edit/track_import_prepare.cpp
    edit/playlist_export_prepare.hpp
    edit/playlist_export_prepare.cpp
    edit/sticks_compared.hpp
    edit/sticks_compared.cpp
    edit/track_delete_plan.hpp
    edit/track_delete_plan.cpp
    edit/track_reanalysis_prepare.hpp
    edit/track_reanalysis_prepare.cpp
    edit/analysis_restore_prepare.hpp
    edit/analysis_restore_prepare.cpp
    original_analysis_controller.hpp
    original_analysis_controller.cpp
    original_analysis_view.hpp
    original_analysis_view.cpp
    damaged_audio_view.hpp
    damaged_audio_view.cpp
    damaged_analysis_view.hpp
    damaged_analysis_view.cpp
    library_consistency_controller.hpp
    library_consistency_controller.cpp
    beat_grids_controller.hpp
    beat_grids_controller.cpp
    stick_statistics_controller.hpp
    stick_statistics_controller.cpp
    playlist_diff_controller.hpp
    playlist_diff_controller.cpp
    backup_update_controller.hpp
    backup_update_controller.cpp
    unfinished_save_check.hpp
    unfinished_save_check.cpp
    folder_player_controller.hpp
    folder_player_controller.cpp
    stick_performance_controller.hpp
    stick_performance_controller.cpp
    engine_library_creator_controller.hpp
    engine_library_creator_controller.cpp
    libraries_creator_controller.hpp
    libraries_creator_controller.cpp
    engine_library_creation_task.hpp
    engine_library_creation_task.cpp
    format_usb_controller.hpp
    format_usb_controller.cpp
    home_backups_controller.hpp
    home_backups_controller.cpp
    stick_backup_controller.hpp
    stick_backup_controller.cpp
    restore_stick_backup_controller.hpp
    restore_stick_backup_controller.cpp
    stick_jobs.hpp
    stick_jobs.cpp
    backup_advisor_controller.hpp
    backup_advisor_controller.cpp
    clone_stick_controller.hpp
    clone_stick_controller.cpp
    library_fingerprint_reader.hpp
    library_fingerprint_reader.cpp
    stick_backup_paths.hpp
    target_refusal.hpp
    future_result.hpp
    async_request.hpp
    stick_events.hpp
    stick_events.cpp
    detached_write.hpp
    detached_completion.hpp
    process_end.hpp
    stick_path.hpp
    staged_plan_model.hpp
    staged_cue_edit_controller.hpp
    staged_cue_edit_controller.cpp
    sync_plan_list_model.hpp
    sync_plan_list_model.cpp
    cue_offset_list_model.hpp
    cue_offset_list_model.cpp
    sync_controller.hpp
    sync_controller.cpp
    rekordbox_export_sync_list_model.hpp
    rekordbox_export_sync_list_model.cpp
    rekordbox_export_sync_controller.hpp
    rekordbox_export_sync_controller.cpp
    full_backups_controller.hpp
    full_backups_controller.cpp
    backup_changelog_text.hpp
    backup_changelog_text.cpp
    metadata_backup_controller.hpp
    metadata_backup_proposal_model.hpp
    metadata_backup_controller.cpp
    metadata_backup_proposal_model.cpp
    metadata_restore_controller.hpp
    metadata_restore_controller.cpp
    metadata_restore_proposal_model.hpp
    metadata_restore_proposal_model.cpp
    beat_grid_display.hpp
    beat_grid_display.cpp
    beat_grid_ticks.hpp
    beat_grid_ticks.cpp
    progress_estimator.hpp
    progress_estimator.cpp
    product_names.hpp
    product_names_qml.hpp
    cue_variants.hpp
    playback_controller.hpp
    playback_controller.cpp
    cover_cache.hpp
    cover_cache.cpp
    track_analysis_cache.hpp
    track_analysis_cache.cpp
    drag_carrier.hpp
    drag_carrier.cpp
    cover_image_provider.hpp
    cover_image_provider.cpp
    row_waveform_image_provider.hpp
    row_waveform_image_provider.cpp
    playlist_thumbnail_provider.hpp
    playlist_thumbnail_provider.cpp
    pooled_image_response.hpp
    settings_controller.hpp
    settings_controller.cpp
    app_settings_controller.hpp
    app_settings_controller.cpp
    app_color_scheme.hpp
    app_color_scheme.cpp
    style_color_scheme.hpp
    style_color_scheme.cpp
    controls_style.hpp
    controls_style.cpp
    linux_desktop.hpp
    linux_desktop.cpp
    qt_workarounds.hpp
    qt_workarounds.cpp
    interface_font.hpp
    interface_font.cpp
    download_page.hpp
    unsupported_schema.hpp
    update_decision.hpp
    update_decision.cpp
    update_checker.hpp
    update_checker.cpp
    anonymize_library_controller.hpp
    anonymize_library_controller.cpp
    dj_software_guard_controller.hpp
    dj_software_guard_controller.cpp
    write_guard.hpp
    write_guard.cpp
    qt_progress_reporter.hpp
    stick_catalogs.hpp
    stick_catalogs.cpp
    edit/changed_since_chosen.hpp
    edit/library_edit_session.hpp
    edit/library_edit_session.cpp
    edit/archive_location.hpp
    edit/edit_session_registry.hpp
    edit/write_places.hpp
    edit/edit_session_registry.cpp
    edit/open_page_rows.hpp
    edit/open_page_rows.cpp
    edit/direct_write_hold.hpp
    edit/direct_write_hold.cpp
    edit/stick_return_watch.hpp
    edit/stick_return_watch.cpp
    edit/pulled_task_rerun.hpp
    edit/pulled_task_rerun.cpp
    preferences_categories.hpp
    preferences_category_names.hpp
    system_font_metrics.hpp
    system_font_metrics.cpp
    library_access.hpp
    library_access.cpp
)

# Seabass as a media player on the session bus -- how media keys reach a
# player on a Linux desktop. D-Bus is there already (seabass_edit links
# it on these platforms, for the sleep inhibitor).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND SEABASS_GUI_SOURCES mpris_service.hpp mpris_service.cpp)
endif()
# The Breeze icons the UI draws (common/SeabassIcon.qml), copied by
# tools/update-breeze-icons.sh -- which is also where to add one.
set(SEABASS_GUI_ICONS
    qml/icons/breeze/application-menu.svg
    qml/icons/breeze/document-edit.svg
    qml/icons/breeze/rating.svg
    qml/icons/breeze/rating-unrated.svg
    qml/icons/breeze/archive-insert.svg
    qml/icons/breeze/arrow-down.svg
    qml/icons/breeze/arrow-right.svg
    qml/icons/breeze/arrow-up.svg
    qml/icons/breeze/backup.svg
    qml/icons/breeze/bookmarks.svg
    qml/icons/breeze/checkmark.svg
    qml/icons/breeze/configure.svg
    qml/icons/breeze/deep-history.svg
    qml/icons/breeze/dialog-information.svg
    qml/icons/breeze/dialog-warning.svg
    qml/icons/breeze/document-import.svg
    qml/icons/breeze/document-revert.svg
    qml/icons/breeze/document-save.svg
    qml/icons/breeze/draw-eraser.svg
    qml/icons/breeze/drive-removable-media-usb-pendrive.svg
    qml/icons/breeze/edit-clear-all.svg
    qml/icons/breeze/edit-clear.svg
    qml/icons/breeze/edit-copy.svg
    qml/icons/breeze/edit-delete-shred.svg
    qml/icons/breeze/edit-delete.svg
    qml/icons/breeze/edit-duplicate.svg
    qml/icons/breeze/edit-find.svg
    qml/icons/breeze/edit-undo.svg
    qml/icons/breeze/exchange-positions.svg
    qml/icons/breeze/folder-new.svg
    qml/icons/breeze/folder-open.svg
    qml/icons/breeze/folder.svg
    qml/icons/breeze/go-down.svg
    qml/icons/breeze/go-home.svg
    qml/icons/breeze/go-jump.svg
    qml/icons/breeze/go-next.svg
    qml/icons/breeze/go-previous.svg
    qml/icons/breeze/go-up.svg
    qml/icons/breeze/help-about.svg
    qml/icons/breeze/kt-check-data.svg
    qml/icons/breeze/link.svg
    qml/icons/breeze/list-add.svg
    qml/icons/breeze/media-eject.svg
    qml/icons/breeze/media-flash-sd-mmc.svg
    qml/icons/breeze/media-playback-pause.svg
    qml/icons/breeze/media-playback-start.svg
    qml/icons/breeze/media-record.svg
    qml/icons/breeze/media-seek-backward.svg
    qml/icons/breeze/media-seek-forward.svg
    qml/icons/breeze/media-skip-backward.svg
    qml/icons/breeze/media-skip-forward.svg
    qml/icons/breeze/office-chart-bar.svg
    qml/icons/breeze/server-database.svg
    qml/icons/breeze/sidebar-collapse-left.svg
    qml/icons/breeze/sidebar-expand-left.svg
    qml/icons/breeze/speedometer.svg
    qml/icons/breeze/object-locked.svg
    qml/icons/breeze/thumbs-up.svg
    qml/icons/breeze/view-fullscreen.svg
    qml/icons/breeze/view-list-details.svg
    qml/icons/breeze/view-media-equalizer.svg
    qml/icons/breeze/view-media-visualization.svg
    qml/icons/breeze/view-media-track.svg
    qml/icons/breeze/vcs-diff.svg
    qml/icons/breeze/view-refresh.svg
    qml/icons/breeze/waveform.svg
    qml/icons/breeze/window-close.svg
)
# The three catalog glyphs (LibrarySourceToggle, FormatToggle), subset
# from Noto Sans Symbols2 so they render the same on every platform
# instead of in whatever fallback font the system picks.
set(SEABASS_GUI_FONTS
    qml/fonts/NotoSansSymbols2-Seabass.ttf
)
# Relative here (qt_add_qml_module derives each file's resource path from
# its path relative to the calling directory); the parent gets them
# re-rooted so the test module in the top-level directory resolves them.
set(SEABASS_GUI_QML_FILES_FROM_ROOT ${SEABASS_GUI_QML_FILES})
list(TRANSFORM SEABASS_GUI_QML_FILES_FROM_ROOT PREPEND "src/gui/")
set(SEABASS_GUI_ICONS_FROM_ROOT ${SEABASS_GUI_ICONS})
list(TRANSFORM SEABASS_GUI_ICONS_FROM_ROOT PREPEND "src/gui/")
set(SEABASS_GUI_FONTS_FROM_ROOT ${SEABASS_GUI_FONTS})
list(TRANSFORM SEABASS_GUI_FONTS_FROM_ROOT PREPEND "src/gui/")
set(SEABASS_GUI_SOURCES_FROM_ROOT ${SEABASS_GUI_SOURCES})
list(TRANSFORM SEABASS_GUI_SOURCES_FROM_ROOT PREPEND "src/gui/")
set(SEABASS_GUI_QML_FILES_FROM_ROOT ${SEABASS_GUI_QML_FILES_FROM_ROOT} PARENT_SCOPE)
set(SEABASS_GUI_ICONS_FROM_ROOT ${SEABASS_GUI_ICONS_FROM_ROOT} PARENT_SCOPE)
set(SEABASS_GUI_FONTS_FROM_ROOT ${SEABASS_GUI_FONTS_FROM_ROOT} PARENT_SCOPE)
set(SEABASS_GUI_SOURCES_FROM_ROOT ${SEABASS_GUI_SOURCES_FROM_ROOT} PARENT_SCOPE)

# The app's own Qt Quick Controls style, as its own QML module because
# that is what a style is: a module whose name is the style name, holding
# one file per control it draws. Everything it does not define falls back
# to Basic (QQuickStyle::setFallbackStyle, see controls_style.cpp).
#
# It exists because the alternative is 187 call sites. Every Frame,
# ComboBox, TextField and ToolButton in this app took its background --
# and so its corner radius, its ink and its font -- from whichever style
# happened to be active, and the app's own boxes are drawn at
# Theme.cornerRadius. Under Material those agreed by luck; under Basic
# they did not, and the mismatch showed up one page at a time. A style
# is the one place where "what a control looks like" belongs.
#
# QT_RESOURCE_ALIAS on each file, because a style module is resolved by
# looking for SeabassStyle/<Control>.qml: without the alias these land at
# SeabassStyle/qml/style/<Control>.qml and the style silently does
# nothing, every control quietly falling back.
foreach(style_file Frame Pane Button ToolButton TextField ComboBox ItemDelegate GroupBox ToolTip Menu MenuItem RadioButton Switch Popup PlainIconLabel)
    set_source_files_properties(qml/style/${style_file}.qml
        PROPERTIES QT_RESOURCE_ALIAS ${style_file}.qml)
endforeach()

qt_add_qml_module(seabass_style
    STATIC
    URI SeabassStyle
    VERSION 1.0
    QML_FILES
        qml/style/Frame.qml
        qml/style/Pane.qml
        qml/style/Button.qml
        qml/style/ToolButton.qml
        qml/style/TextField.qml
        qml/style/ComboBox.qml
        qml/style/ItemDelegate.qml
        qml/style/GroupBox.qml
        qml/style/ToolTip.qml
        qml/style/Menu.qml
        qml/style/MenuItem.qml
        qml/style/RadioButton.qml
        qml/style/Switch.qml
        qml/style/Popup.qml
        qml/style/PlainIconLabel.qml
)

qt_add_qml_module(seabass
    URI SeabassGui
    VERSION 1.0
    QML_FILES
        ${SEABASS_GUI_QML_FILES}
    RESOURCES
        qml/icons/seabass_mascot.png
    qml/icons/seabass_icon.png
        qml/icons/kde.svg
        qml/icons/damaged_audio.svg
        qml/images/sebas.png
        ${SEABASS_GUI_ICONS}
        ${SEABASS_GUI_FONTS}
    SOURCES
        ${SEABASS_GUI_SOURCES}
)

if(SEABASS_QML_BYTECODE_ONLY)
    set_target_properties(seabass_style seabass PROPERTIES QT_QMLCACHEGEN_ARGUMENTS "--only-bytecode")
endif()

# TrackRing's and ArtworkImage's fragment shaders, compiled to .qsb at
# build time. Optional: without Qt's shader tools there is no shader in
# the binary, TrackRing reports itself unavailable and its caller shows
# the plain cover art, and covers are drawn square.
# A prefix of its own rather than the QML module's, which differs between
# this target and seabass_qml_tests -- the QML names one URL for both.
if(Qt6ShaderTools_FOUND)
    qt_add_shaders(seabass "seabass_shaders"
        PREFIX "/seabass"
        FILES shaders/track_ring.frag shaders/rounded_art.frag)
else()
    message(STATUS "Qt6 ShaderTools not found: TrackRing falls back to plain cover art")
endif()

# edit/ is on the path too because qmltyperegistrar includes every
# QML_ELEMENT header by bare file name (`__has_include(<x.hpp>)`) and
# silently skips one it cannot find, which then fails much later as
# "'X' is not a member of 'seabass::gui'".
target_include_directories(seabass PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/edit)
target_link_libraries(seabass PRIVATE
    seabass_core
    seabass_edit
    # The app's own controls style; linked so its QML module is found
    # without an import path at run time.
    seabass_styleplugin
    Qt6::Core
    Qt6::Gui
    # QApplication, for the platform's own file dialogs (#222).
    Qt6::Widgets
    Qt6::Qml
    Qt6::Quick
    Qt6::QuickControls2
    Qt6::QuickLayouts
    Qt6::QuickDialogs2
    Qt6::Multimedia
    Qt6::Concurrent
    Qt6::Svg
    # The update check, and nothing else: Seabass makes no other
    # network request. See gui/update_checker.hpp.
    Qt6::Network
)
# See the find_package(Qt6 ...) call in the top-level CMakeLists.txt for
# why these two are conditional: an official (aqtinstall-fetched) Qt kit
# ships only their *Private counterparts, unlike MSYS2's packaging.
if(SEABASS_HAVE_SDL3)
    target_link_libraries(seabass PRIVATE SDL3::SDL3)
    target_compile_definitions(seabass PRIVATE SEABASS_HAVE_SDL3=1)
endif()
if(TARGET Qt6::QuickEffects)
    target_link_libraries(seabass PRIVATE Qt6::QuickEffects)
endif()
if(TARGET Qt6::QuickShapes)
    target_link_libraries(seabass PRIVATE Qt6::QuickShapes)
endif()

# Every QML file is compiled straight into this binary via Qt's qmlcache
# mechanism (see the .rcc/qmlcache/*.cpp objects this target builds) --
# nothing loose to install alongside it.
# On macOS the target is an app bundle; KDE_INSTALL_BUNDLEDIR is what
# Craft passes for where its packager looks for one.
if(NOT DEFINED KDE_INSTALL_BUNDLEDIR)
    set(KDE_INSTALL_BUNDLEDIR "Applications/KDE")
endif()
install(TARGETS seabass
    RUNTIME DESTINATION bin
    BUNDLE DESTINATION ${KDE_INSTALL_BUNDLEDIR})

# A Linux desktop wants a .desktop file and an icon in the hicolor theme:
# menus and launchers find the app through them, a Wayland compositor
# matches the window to its icon by the desktop file's name (see
# setDesktopFileName in main.cpp), and linuxdeploy will not build an
# AppImage without both. The icon is the same SVG the app sets as its
# window icon, installed under the reverse-DNS name the .desktop file uses.
if(UNIX AND NOT APPLE)
    install(FILES org.kde.seabass.desktop DESTINATION share/applications)
    # AppStream: what software centres (Discover, GNOME Software) and
    # Flathub show about the app, and what AppImage tooling reads for its
    # name and summary. Its id and launchable match the desktop file.
    install(FILES org.kde.seabass.metainfo.xml DESTINATION share/metainfo)
    # One file per size hicolor's index.theme lists: an icon in a size
    # directory the theme does not list (1024x1024) is never looked up.
    foreach(size 16 22 24 32 48 64 128 256 512)
        install(FILES linux/hicolor/${size}x${size}.png
            DESTINATION share/icons/hicolor/${size}x${size}/apps
            RENAME org.kde.seabass.png)
    endforeach()
endif()
