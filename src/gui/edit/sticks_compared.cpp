// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/sticks_compared.hpp"

#include <exception>
#include <set>
#include <system_error>
#include <utility>

#include "application/path_key.hpp"
#include "application/use_cases/collapse_catalog_rows.hpp"
#include "application/use_cases/compared_library.hpp"
#include "application/use_cases/fill_file_sizes.hpp"
#include "domain/stick_track_matching.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/files_by_place.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/fs_remove.hpp"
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
        domain::ComparedLibrary library = application::comparedLibrary(**catalog, nodes, stick.root);
        library.playlistsUnread = library.playlistsUnread || !playlists.error.empty();
        stick.libraries[format] = std::move(library);
        rows.insert(rows.end(), (*catalog)->begin(), (*catalog)->end());
    }

    stick.files = application::collapseCatalogRows(rows);
    infrastructure::NameListings listings;
    for (domain::Track &file : stick.files) {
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
    return stick;
}

SticksCompared compareTwoSticks(const std::string &mainLibrary, const application::StickIdentity &mainStick,
                                const std::string &backupLibrary, const application::StickIdentity &backupStick,
                                application::ProgressReporter &progress, const application::CancellationToken &cancel)
{
    SticksCompared result;
    result.main = readStickToCompare(mainLibrary, progress, cancel);
    result.backup = readStickToCompare(backupLibrary, progress, cancel);
    cancel.throwIfCancelled();

    result.note = infrastructure::local::readBackupStickNote(pathFromUtf8(result.backup.root), &result.noteTrouble,
                                                             &result.noteNewer);
    if (result.note && !application::noteCounts(*result.note, mainStick, backupStick)) {
        result.note.reset();
    }
    const domain::SticksInCommon *inCommon = result.note ? &result.note->inCommon : nullptr;

    const FilesByPlace onMain(result.main.files);
    FilesByPlace onBackup(result.backup.files);
    result.paired = domain::pairSticks(result.main.files, result.main.root, placesOf(result.main.inDoubt), result.backup.files,
                                       result.backup.root, placesOf(result.backup.inDoubt), pathKey, inCommon, nullptr,
                                       placeSpellings(onMain, result.main.root, onBackup, result.backup.root));
    cancel.throwIfCancelled();
    result.comparison =
        domain::compareSticks(result.main.libraries, result.backup.libraries, result.paired.pairing, inCommon);
    return result;
}

}  // namespace seabass::gui
