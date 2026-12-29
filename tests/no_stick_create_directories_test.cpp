// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// No new create_directories() under a stick root (#308).
//
// A writer that makes its folders with create_directories() makes the stick's root again when the stick was
// pulled, at the mount point, on the computer's own disk, with its files in it; and makes the stick's
// "Seabass" folder in a mount point that stays after the stick went. Every writer that makes folders on a
// stick goes through paths::makeFolderOnStick(folder, stickRoot) (infrastructure/paths/seabass_paths.hpp),
// which refuses unless the root is a stick root now.
//
// A guard on the source, like no_narrow_path_conversions_test: it cannot tell a stick's folder from a local
// one, so it pins what exists. Every file that calls create_directories() or create_directory() is listed
// below with how many calls it has (create_directories, create_directory, QDir::mkpath, mkdir,
// CreateDirectory; lines of comments are not counted). A file that is not listed, or has another number of
// calls than listed, fails: make the folder with makeFolderOnStick() if it is on a stick, or, if it is a local
// folder (a cache, a log of this computer, a scratch folder), list the file here with the new count and a word
// on why in the commit. Fewer than listed fails too, so that a converted call does not leave a free slot
// for a new one in a file that still holds real stick writers.

#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <regex>
#include <sstream>
#include <string>

#include "infrastructure/paths/utf8_path.hpp"

#ifndef SEABASS_SOURCE_DIR
#error "SEABASS_SOURCE_DIR must name the project's source folder"
#endif

namespace fs = std::filesystem;

namespace
{
const std::map<std::string, int> Listed = {
    {"src/application/use_cases/anonymize_library.cpp", 1},
    {"src/application/use_cases/backup_stick.cpp", 1},
    {"src/application/use_cases/open_stick_backup.cpp", 2},
    {"src/cli/main.cpp", 0},
    {"src/gui/anonymize_library_controller.cpp", 1},
    {"src/gui/app_color_scheme.cpp", 1},
    {"src/gui/cover_cache.cpp", 1},
    {"src/gui/game_store.cpp", 1},
    {"src/gui/edit/changes/copy_analysis_change.cpp", 1},
    {"src/gui/edit/changes/import_track_change.cpp", 2},
    {"src/gui/edit/changes/moved_file_changes.cpp", 1},
    {"src/gui/edit/changes/reanalyse_track_change.cpp", 1},
    {"src/gui/edit/failed_flushes.cpp", 1},
    {"src/gui/edit/format_write_session.cpp", 1},
    {"src/gui/edit/save_context.cpp", 1},
    {"src/gui/edit/staged_edits_store.cpp", 1},
    {"src/gui/edit/unfinished_restores.cpp", 2},
    {"src/gui/media_controller.cpp", 1},
    {"src/gui/player_cover_file.hpp", 1},
    {"src/gui/stick_backup_controller.cpp", 1},
    {"src/gui/track_analysis_cache.cpp", 1},
    {"src/gui/track_import_controller.cpp", 1},
    {"src/infrastructure/backup/stick_write_lock.cpp", 1},
    {"src/infrastructure/database_read_copy.hpp", 1},
    {"src/infrastructure/engine/engine_artwork.cpp", 1},
    {"src/infrastructure/engine/libdjinterop_engine_anonymizer.cpp", 1},
    {"src/infrastructure/engine/libdjinterop_engine_cue_writer.cpp", 1},
    {"src/infrastructure/engine/libdjinterop_engine_library_creator.cpp", 3},
    {"src/infrastructure/engine/libdjinterop_engine_reader.cpp", 1},
    {"src/infrastructure/local/alignment_cache.cpp", 1},
    {"src/infrastructure/local/analysis_backup.cpp", 1},
    {"src/infrastructure/local/analysis_ledger_file.cpp", 1},
    {"src/infrastructure/local/beat_grid_ledger_file.cpp", 1},
    {"src/infrastructure/local/browsed_backup_file.cpp", 1},
    {"src/infrastructure/local/cue_origins_file.cpp", 1},
    {"src/infrastructure/local/empty_libraries.cpp", 1},
    {"src/infrastructure/local/duration_cache.cpp", 1},
    {"src/infrastructure/local/engine_folder_marks.cpp", 1},
    {"src/infrastructure/local/file_library_edit_lock_store.cpp", 1},
    {"src/infrastructure/local/kept_engine_analysis_file.cpp", 1},
    {"src/infrastructure/local/local_cue_store.cpp", 1},
    {"src/infrastructure/local/local_keep_recording_files.cpp", 1},
    {"src/infrastructure/local/metadata_cache.cpp", 1},
    {"src/infrastructure/local/metadata_store.cpp", 3},
    {"src/infrastructure/local/mix_cache.cpp", 1},
    {"src/infrastructure/local/playlist_tracks_children_file.cpp", 1},
    {"src/infrastructure/local/rekordbox_baseline_file.cpp", 1},
    {"src/infrastructure/local/silence_cache.cpp", 1},
    {"src/infrastructure/local/stick_performance_history.cpp", 1},
    {"src/infrastructure/local/stick_trouble_history.cpp", 1},
    {"src/infrastructure/local/stick_write_speed_history.cpp", 2},
    {"src/infrastructure/logging/file_operation_log.cpp", 1},
    {"src/infrastructure/own_folder.hpp", 1},
    {"src/infrastructure/paths/seabass_paths.cpp", 2},
    {"src/infrastructure/rekordbox/rekordbox_library_anonymizer.cpp", 2},
    {"src/infrastructure/sqlite_pending_journal.hpp", 1},
    {"src/infrastructure/stick_backup/archive_vacuum.cpp", 1},
    {"src/infrastructure/stick_backup/backup_artwork_lookup.cpp", 1},
    {"src/infrastructure/track_import/verified_file_copy.cpp", 1},
    {"src/infrastructure/zip_archive_reader.cpp", 2},
    {"src/storageprobe/write_probe.cpp", 1},
};
}  // namespace

int main()
{
    const fs::path source = fs::path(SEABASS_SOURCE_DIR);
    const std::regex call(R"(create_directories\(|create_directory\(|mkpath\(|(?:^|[^A-Za-z_:])mkdir\(|::mkdir\(|CreateDirectory[AW]?\()");
    int problems = 0;
    for (const auto &entry : fs::recursive_directory_iterator(source / "src")) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const fs::path extension = entry.path().extension();
        if (extension != ".cpp" && extension != ".hpp" && extension != ".mm") {
            continue;
        }
        std::ifstream in(entry.path());
        int count = 0;
        std::string line;
        while (std::getline(in, line)) {
            const std::size_t first = line.find_first_not_of(" \t");
            if (first != std::string::npos && (line.compare(first, 2, "//") == 0 || line[first] == '*' || line.compare(first, 2, "/*") == 0)) {
                continue;  // a comment says what the call does; it is not one
            }
            for (std::sregex_iterator it(line.begin(), line.end(), call), end; it != end; ++it) {
                ++count;
            }
        }
        if (count == 0) {
            continue;
        }
        const std::string name = seabass::pathToGenericUtf8(fs::relative(entry.path(), source));
        const auto listed = Listed.find(name);
        if (listed == Listed.end() || count != listed->second) {
            ++problems;
            std::cerr << name << ": " << count << " call(s) that make folders, "
                      << (listed == Listed.end() ? "none listed" : std::to_string(listed->second) + " listed")
                      << (listed != Listed.end() && count < listed->second ? " (lower the number here: a stick writer that was converted must not leave a free slot)" : "")
                      << "\n";
        }
    }
    if (problems > 0) {
        std::cerr << "FAIL: a folder on a stick is made with paths::makeFolderOnStick() (see this test)\n";
        return 1;
    }
    std::cout << "no_stick_create_directories_test: no new create_directories()\n";
    return 0;
}
