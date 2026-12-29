// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/playlist_import_look.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <memory>
#include <set>

#include "application/path_key.hpp"
#include "domain/playlist_file.hpp"
#include "domain/sync_planning.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/cleanup/audio_file_walk.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/playlist_file_reader.hpp"

namespace seabass::gui
{

namespace
{

std::string keyOf(const std::string &path)
{
    return application::normalizedPathKey(path);
}

// The stick's top-level playlists and folders, one per name, a folder
// where any library has a folder of that name; and per playlist name
// the keys of the tracks every library holding it lists in it. A
// library without that playlist leaves it empty: the import still has
// something to add there.
struct StickPlaylists
{
    std::string error;
    std::vector<StickPlaylistNode> topLevel;
    std::map<std::string, std::set<std::string>> contents;
};

StickPlaylists stickPlaylistsOf(const PlannedImport &planned)
{
    StickPlaylists stick;
    std::map<std::string, bool> folderByName;
    std::vector<std::string> order;
    std::map<std::string, std::map<std::string, std::set<std::string>>> byLibrary;  // name -> library -> keys
    std::map<std::string, std::set<std::string>> librariesHolding;
    for (const QString &library : planned.target.libraries) {
        const std::string format = library.toStdString();
        const QString &root = format == "engine" ? planned.target.enginePath : planned.target.pioneerRoot;
        const PlaylistPathsRead read = playlistPathsIn(format, root.toStdString());
        if (!read.error.empty()) {
            stick.error = "The playlists of " + domain::catalogDisplayName(format) + " could not be read: " + read.error;
            return stick;
        }
        for (const PlaylistPathsRead::Node &node : read.nodes) {
            if (node.titles.size() != 1) {
                continue;
            }
            const std::string &name = node.titles.front();
            if (folderByName.emplace(name, node.folder).second) {
                order.push_back(name);
            } else {
                folderByName[name] = folderByName[name] || node.folder;
            }
            librariesHolding[name].insert(format);
            byLibrary[name][format];
        }
    }
    const std::pair<const char *, const std::optional<std::vector<domain::Track>> *> catalogs[] = {
        {"rekordbox", &planned.read.catalogs.rekordbox},
        {"onelibrary", &planned.read.catalogs.oneLibrary},
        {"engine", &planned.read.catalogs.engine}};
    for (const auto &[format, rows] : catalogs) {
        if (!*rows) {
            continue;
        }
        for (const domain::Track &row : **rows) {
            for (const domain::PlaylistMembership &membership : row.playlists) {
                const bool topLevel = membership.titles.empty() ? true : membership.titles.size() == 1;
                const std::string name = membership.titles.empty() ? membership.name : membership.titles.front();
                if (topLevel && !row.filePath.empty() && librariesHolding[name].count(format) > 0) {
                    byLibrary[name][format].insert(keyOf(row.filePath));
                }
            }
        }
    }
    for (const std::string &name : order) {
        stick.topLevel.push_back({name, folderByName[name],
                                  std::vector<std::string>(librariesHolding[name].begin(), librariesHolding[name].end())});
        // In every library that holds the playlist.
        std::set<std::string> every;
        bool first = true;
        for (const auto &[format, keys] : byLibrary[name]) {
            if (first) {
                every = keys;
                first = false;
                continue;
            }
            std::set<std::string> both;
            for (const std::string &key : every) {
                if (keys.count(key) > 0) {
                    both.insert(key);
                }
            }
            every = std::move(both);
        }
        // A library that does not have the playlist has none of its tracks.
        if (librariesHolding[name].size() < static_cast<std::size_t>(planned.target.libraries.size())) {
            every.clear();
        }
        stick.contents[name] = std::move(every);
    }
    return stick;
}

}  // namespace

PlaylistImportLook lookForPlaylists(const ImportRequest &request, const application::CancellationToken &cancel,
                                    const ImportProgressSink &progress)
{
    PlaylistImportLook look;
    look.request = request;
    // The playlist files, and the audio they are resolved against.
    std::vector<std::string> candidates;
    std::vector<std::string> roots;
    for (const std::string &offered : request.offered) {
        cancel.throwIfCancelled();
        std::error_code ec;
        if (std::filesystem::is_directory(infrastructure::longPathSafe(pathFromUtf8(offered)), ec)) {
            const infrastructure::cleanup::ImportFileWalkResult walked =
                infrastructure::cleanup::walkImportFiles(offered, cancel, infrastructure::cleanup::LinkedRoot::Follow);
            roots.push_back(offered);
            for (const application::AudioFileOnDisk &file : walked.tree.files) {
                candidates.push_back(file.filePath);
            }
            for (const application::AudioFileOnDisk &file : walked.playlistFiles) {
                look.playlistFiles.push_back(file.filePath);
            }
        } else if (domain::isPlaylistFileExtension(offered)) {
            look.playlistFiles.push_back(offered);
        }
    }
    if (look.playlistFiles.empty()) {
        return look;
    }
    const domain::ResolveFacts facts = infrastructure::diskResolveFacts(candidates, roots, keyOf);
    std::vector<FoundPlaylist> found;
    for (const std::string &file : look.playlistFiles) {
        cancel.throwIfCancelled();
        FoundPlaylist playlist;
        playlist.parsed = infrastructure::readPlaylistFile(file);
        playlist.resolved = domain::resolvePlaylist(file, playlist.parsed, facts);
        found.push_back(std::move(playlist));
    }

    // The plan, asked about the folders as the import offers them and
    // about every track the playlists name that no folder holds.
    ImportRequest asked = request;
    asked.playlist.reset();
    asked.foundPlaylists.clear();
    std::set<std::string> walked;
    for (const std::string &file : candidates) {
        walked.insert(keyOf(file));
    }
    // Every member, ticked or not: the dialog may tick it later.
    const PlaylistImportSection unplanned(found, {}, keyOf);
    for (const PlaylistImportRow &row : unplanned.rows()) {
        for (const PlaylistImportMember &member : row.members) {
            if (walked.insert(keyOf(member.path)).second) {
                asked.offered.push_back(member.path);
            }
        }
    }
    // The stick is read under its write lock: a save or a copy writing it
    // now would leave playlists half written, and a clash missed. A stick
    // without Seabass's backups folder has never been written by Seabass,
    // and a save makes that folder before it locks: it is read without the
    // lock and nothing is made on it, so a read-only or a full stick can be
    // looked at too. What the look found is only a question: the save
    // checks every clash again under its own lock before it writes.
    std::vector<std::unique_ptr<infrastructure::backup::StickWriteLock>> lock;
    const QString anyLibrary = request.rekordboxPath.isEmpty() ? request.enginePath : request.rekordboxPath;
    const std::string backups =
        anyLibrary.isEmpty() ? std::string() : infrastructure::backup::backupDirForCatalogPath(anyLibrary.toStdString());
    std::error_code noBackups;
    if (!backups.empty()
        && std::filesystem::is_directory(infrastructure::longPathSafe(pathFromUtf8(backups)), noBackups)) {
        try {
            lock = infrastructure::backup::acquireStickLocks({backups});
        } catch (const infrastructure::backup::StickBusyError &) {
            look.refusal = "Another Seabass task is writing to this stick. Look for playlists again once it has "
                           "finished.";
            return look;
        } catch (const infrastructure::backup::StickGoneError &) {
            look.refusal = "The stick is not there any more, so its playlists were not read. Check that the stick is "
                           "connected and drop the folder again.";
            return look;
        } catch (const std::exception &) {
            look.refusal = "Seabass could not open its lock file on the stick, so the stick's playlists were not "
                           "read: the stick may be read only or full. Check that the stick is connected and can be "
                           "written to, then drop the folder again.";
            return look;
        }
    }
    const PlannedImport planned = planTrackImportFor(asked, cancel, progress);
    if (!planned.refusal.empty()) {
        look.refusal = planned.refusal;
        return look;
    }
    if (std::string unread = playlistsUnreadRefusal(planned.read); !unread.empty()) {
        look.refusal = std::move(unread);
        return look;
    }
    const StickPlaylists stick = stickPlaylistsOf(planned);
    if (!stick.error.empty()) {
        look.refusal = stick.error;
        return look;
    }
    cancel.throwIfCancelled();
    // Each member by the path the plan was asked about it by (a folder's
    // file as walked, a member from outside as named): the plan's own
    // spelling of a file reached through a link onto the stick is another.
    // A member the plan has no entry for stays unanswered: not imported,
    // and counted as not found.
    look.section.emplace(std::move(found), stick.topLevel, keyOf);
    look.section->takePlanAnswers([&](const std::string &path) -> std::optional<domain::ImportPlanEntry> {
        const auto entry = planned.entryOf.find(path);
        return entry == planned.entryOf.end() ? std::nullopt
                                              : std::optional<domain::ImportPlanEntry>(planned.plan.entries[entry->second]);
    });
    look.section->takeStickPlaylistContents(stick.contents, planned.rootText);
    return look;
}

ImportRequest importRequestWithPlaylists(const ImportRequest &looked, const PlaylistImportSection &section)
{
    ImportRequest request = looked;
    request.playlist.reset();
    request.foundPlaylists.clear();
    for (std::string &outside : section.outsidePathsTicked()) {
        if (std::find(request.offered.begin(), request.offered.end(), outside) == request.offered.end()) {
            request.offered.push_back(std::move(outside));
        }
    }
    for (PlaylistToWrite &write : section.playlistsToWrite()) {
        ImportPlaylist list;
        list.path = write.name;
        list.titles = {write.name};
        list.sources = std::move(write.sources);
        if (write.addToStick) {
            list.createWhereMissing = true;
        } else {
            list.create = true;
            list.mustBeNew = true;
        }
        request.foundPlaylists.push_back(std::move(list));
    }
    return request;
}

}  // namespace seabass::gui
