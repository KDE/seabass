// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/sticks_compared.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "application/path_key.hpp"
#include "application/phased_progress.hpp"
#include "application/use_cases/collapse_catalog_rows.hpp"
#include "application/use_cases/compared_library.hpp"
#include "application/use_cases/fill_file_sizes.hpp"
#include "domain/stick_track_matching.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/files_by_place.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/local/analysis_digests.hpp"
#include "infrastructure/local/backup_stick_note_file.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

namespace
{

std::string pathKey(const std::string &path)
{
    return application::normalizedPathKey(path);
}

// Why nothing can be said of the track whose file this is, or empty.
std::string doubtAbout(const std::string &file, infrastructure::NameListings &listings)
{
    if (const std::error_code trouble = infrastructure::nameTroubleAt(file, &listings)) {
        return trouble.message();
    }
    try {
        const infrastructure::Looked looked = infrastructure::lookAt(pathFromUtf8(file));
        if (looked.notThere()) {
            return "its file is not on the stick";
        }
        if (looked.cannotTell()) {
            return "its file could not be looked at (" + looked.error.message() + ")";
        }
        return looked.isFile() ? std::string() : "there is no file at its place";
    } catch (const std::exception &) {
        return "its file's name cannot be used on this computer";
    }
}

std::set<std::string> placesOf(const std::map<std::string, std::string> &reasons)
{
    std::set<std::string> places;
    for (const auto &[place, why] : reasons) {
        places.insert(place);
    }
    return places;
}

// What readStickToCompare() announces: the libraries, then twice a row, for
// its analysis and for its file. Nothing when one cannot be counted.
std::optional<std::size_t> plannedUnits(const std::string &libraryPath, const application::CancellationToken &cancel)
{
    std::optional<std::size_t> units = plannedUnitsForAllStickCatalogs(libraryPath, cancel);
    for (const std::string &format : stickLibrariesPresent(libraryPath)) {
        const std::optional<std::size_t> rows =
            LibraryCatalogCache::instance().countTracks(format, catalogPathForFormat(libraryPath, format), cancel);
        units = units && rows ? std::optional<std::size_t>(*units + 2 * *rows) : std::nullopt;
    }
    return units;
}

std::string nameOfStick(const application::StickIdentity &stick, const std::string &root, const char *unnamed = "the stick at ")
{
    return stick.label.empty() ? unnamed + root : stick.label;
}

// Whether the last save to the stick finished, by its note there: of one by
// an earlier run of Seabass no session may know. Half of a save would read
// as the DJ's work. With no record left Undo Last Save is not offered, so
// that is not refused for good.
void askWhetherWhole(const std::string &root, const std::string &name)
{
    const std::string backups = infrastructure::backup::backupDirForStickRoot(root);
    const auto note = infrastructure::backup::readInterruptedSaveNote(backups);
    if (note.readFailed && !infrastructure::lookAt(pathFromUtf8(root)).notThere()) {
        throw std::runtime_error("Seabass could not read whether the last save to " + name
                                 + " finished. Compare again, and if it stays like this, check that stick.");
    }
    const infrastructure::backup::FilesystemBackupStore store(backups);
    if (std::any_of(note.ids.begin(), note.ids.end(), [&](const std::string &id) { return store.isRestorable(id); })) {
        throw std::runtime_error("The last save to " + name + " did not finish, so its library may be half written. Open "
                                 + name + ", press Undo Last Save there, then compare again.");
    }
}

}  // namespace

StickToCompare readStickToCompare(const std::string &libraryPath, application::ProgressReporter &progress,
                                  const application::CancellationToken &cancel)
{
    StickToCompare stick;
    stick.root = infrastructure::paths::stickRootForCatalogPath(libraryPath);
    const StickCatalogRead read = readAllStickCatalogs(libraryPath, progress, cancel);
    for (const std::string &format : read.failed) {
        stick.libraries[format].unreadable = true;
    }
    std::vector<domain::Track> rows;
    const std::pair<const char *, const std::optional<std::vector<domain::Track>> *> catalogs[] = {
        {"rekordbox", &read.catalogs.rekordbox}, {"onelibrary", &read.catalogs.oneLibrary}, {"engine", &read.catalogs.engine}};
    // Both of rekordbox's libraries name the same analysis files.
    infrastructure::local::AnalysisFileDigests files(catalogPathForFormat(libraryPath, "rekordbox"));
    std::optional<infrastructure::local::EngineAnalysisDigests> engine;
    if (read.catalogs.engine) {
        engine.emplace(catalogPathForFormat(libraryPath, "engine"));
    }
    std::size_t rowCount = 0;
    for (const auto &[format, catalog] : catalogs) {
        rowCount += *catalog ? (*catalog)->size() : 0;
    }
    progress.start("Reading the analysis of the tracks", rowCount);
    std::size_t looked = 0;
    for (const auto &[format, catalog] : catalogs) {
        if (!*catalog) {
            continue;
        }
        cancel.throwIfCancelled();
        const PlaylistPathsRead playlists = playlistPathsIn(format, catalogPathForFormat(libraryPath, format));
        std::vector<application::PlaylistNode> nodes;
        for (const PlaylistPathsRead::Node &node : playlists.nodes) {
            nodes.push_back({node.titles, node.folder, node.id});
        }
        domain::ComparedLibrary library = application::comparedLibrary(**catalog, nodes, stick.root, [&](const domain::Track &row) {
            cancel.throwIfCancelled();
            progress.tick(++looked);
            return row.format == "engine" && engine ? engine->of(row) : files.of(row);
        });
        library.playlistsUnread = library.playlistsUnread || !playlists.error.empty()
            || (std::string_view(format) == "engine" && !read.enginePlaylistsUnread.empty());
        stick.libraries[format] = std::move(library);
        rows.insert(rows.end(), (*catalog)->begin(), (*catalog)->end());
    }
    progress.finish();

    stick.files = application::collapseCatalogRows(rows);
    // A file is named by one row or more: the bar counts rows throughout.
    progress.start("Looking for the files", rowCount);
    looked = 0;
    infrastructure::NameListings listings;
    for (domain::Track &file : stick.files) {
        progress.tick(rowCount * ++looked / stick.files.size());
        file.fileSizeBytes = 0;
        const std::string place = domain::stickPlaceKey(file.filePath, stick.root, pathKey);
        if (place.empty() || !file.streamingSource.empty()) {
            continue;
        }
        cancel.throwIfCancelled();
        if (std::string why = doubtAbout(file.filePath, listings); !why.empty()) {
            stick.inDoubt.emplace(place, std::move(why));
        } else {
            file.fileSizeBytes = application::fileSizeOnDisk(file.filePath).value_or(0);
        }
    }
    progress.finish();
    return stick;
}

SticksCompared compareTwoSticks(const std::string &mainLibrary, const application::StickIdentity &mainStick,
                                const std::string &backupLibrary, const application::StickIdentity &backupStick,
                                application::ProgressReporter &reporter, const application::CancellationToken &cancel)
{
    // Said before a slow stick is asked anything.
    reporter.phase("Looking at the two sticks");
    const std::string mainRoot = infrastructure::paths::stickRootForCatalogPath(mainLibrary);
    const std::string backupRoot = infrastructure::paths::stickRootForCatalogPath(backupLibrary);
    const std::string mainName = nameOfStick(mainStick, mainRoot);
    const std::string backupName = nameOfStick(backupStick, backupRoot);
    askWhetherWhole(mainRoot, mainName);
    askWhetherWhole(backupRoot, backupName);
    const std::optional<std::size_t> onMainStick = plannedUnits(mainLibrary, cancel);
    const std::optional<std::size_t> onBackupStick = plannedUnits(backupLibrary, cancel);
    application::PhasedProgress progress(reporter, "Reading both sticks",
                                         onMainStick && onBackupStick ? *onMainStick + *onBackupStick : 0);
    SticksCompared result;
    result.main = readStickToCompare(mainLibrary, progress, cancel);
    result.backup = readStickToCompare(backupLibrary, progress, cancel);
    cancel.throwIfCancelled();
    // Two sticks with nothing on them would be alike.
    for (const StickToCompare *stick : {&result.main, &result.backup}) {
        if (stick->libraries.empty()) {
            throw std::runtime_error("No library was found at " + stick->root + ".");
        }
    }

    result.note = infrastructure::local::readBackupStickNote(pathFromUtf8(result.backup.root), &result.noteTrouble,
                                                             &result.noteNewer);
    if (result.note && !application::noteCounts(*result.note, mainStick, backupStick)) {
        result.note.reset();
    }
    const domain::SticksInCommon *inCommon = result.note ? &result.note->inCommon : nullptr;

    const FilesByPlace onMain(result.main.files);
    FilesByPlace onBackup(result.backup.files);
    domain::PlaceSpellings spellings = placeSpellings(onMain, result.main.root, onBackup, result.backup.root);
    // Playlist Export's, about a playlist to add the track to by hand.
    spellings.advice.clear();
    result.paired = domain::pairSticks(result.main.files, result.main.root, placesOf(result.main.inDoubt), result.backup.files,
                                       result.backup.root, placesOf(result.backup.inDoubt), pathKey, inCommon, nullptr,
                                       spellings);
    cancel.throwIfCancelled();
    result.comparison =
        domain::compareSticks(result.main.libraries, result.backup.libraries, result.paired.pairing, inCommon);
    // A stick pulled near the end reads as one whose files are gone.
    for (const auto &[stick, library, identity] : {std::tuple(&result.main, &mainLibrary, &mainStick),
                                                   std::tuple(&result.backup, &backupLibrary, &backupStick)}) {
        const std::vector<std::string> present = stickLibrariesPresent(*library);
        for (const auto &[format, read] : stick->libraries) {
            if (std::find(present.begin(), present.end(), format) == present.end()) {
                throw std::runtime_error(nameOfStick(*identity, stick->root, "The stick at ") + " was removed while it was being read. Compare again.");
            }
        }
    }
    return result;
}

}  // namespace seabass::gui
