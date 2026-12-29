// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/delete_tracks_change.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>

#include <QDate>

#include "application/path_key.hpp"
#include "application/use_cases/find_unreferenced_files.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "application/use_cases/tracks_to_delete.hpp"
#include "domain/sync_planning.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/moved_tag_links.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/library_catalog_cache.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/engine_tag_tree.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"

namespace seabass::gui
{

namespace
{

constexpr const char *Label = "delete-unplaylisted-tracks";

// What the tracks deleted by themselves share, so that a cancel keeps all
// of them or none (unitKeys()).
constexpr const char *TogetherKey = "addcue:delete-tracks-together";

// The files this save deleted already, by normalizedPathKey: one track and
// the tracks of a deleted playlist can name the same file.
constexpr const char *DeletedKey = "delete-tracks:deleted";
using DeletedFiles = std::multimap<std::string, std::string>;

// The tracks this save deletes by themselves (forTrack()), gathered before
// it writes anything, and what the summary said of their files.
constexpr const char *ChosenKey = "delete-tracks:chosen";
struct ChosenTracks
{
    std::vector<DeleteTracksChange *> changes;  // in the save's order, the save's own
    std::set<std::string> files;  // in every spelling a library has
    infrastructure::paths::FolderNames folders;  // for the look before the save
    bool saidUntilFreeUp = false;
    bool saidForNow = false;
};
ChosenTracks &chosenTracks(SaveContext &ctx)
{
    return ctx.sharedForWholeSave<ChosenTracks>(ChosenKey, [] { return std::make_unique<ChosenTracks>(); });
}

// What the summary says of the files, once for all of them. `forNow`:
// another file has almost the same name and its track stays, and Free Up
// Space goes by the path key, which the two share.
void sayFilesStay(SaveContext &ctx, bool forNow)
{
    ChosenTracks &chosen = chosenTracks(ctx);
    const bool several = chosen.changes.size() > 1;
    if (!chosen.saidUntilFreeUp && (several || !forNow)) {
        chosen.saidUntilFreeUp = true;
        ctx.addSummaryInfo(several ? QStringLiteral("The files of the deleted tracks stay on the stick until you run Free Up Space.")
                                   : QStringLiteral("The file of a deleted track stays on the stick until you run Free Up Space."),
                           several ? QStringLiteral("the files stay until you run Free Up Space")
                                   : QStringLiteral("the file stays until you run Free Up Space"));
    }
    if (forNow && !chosen.saidForNow) {
        chosen.saidForNow = true;
        ctx.addSummaryInfo(several ? QStringLiteral("Free Up Space keeps a file for now while a track that is still on the stick "
                                                    "has almost the same file name.")
                                   : QStringLiteral("The file of a deleted track stays on the stick for now: Free Up Space keeps "
                                                    "it while another track has almost the same file name."),
                           several ? QStringLiteral("some of them longer") : QStringLiteral("the file stays for now"));
    }
}

// A library's rows as the save starts, by the key of their path: read once
// for every track to be deleted.
struct RowsBefore
{
    struct Row
    {
        std::string filePath;
        std::vector<std::string> playlists;
    };
    std::map<std::string, std::vector<Row>> byKey;
    std::vector<domain::Track> unread;  // those whose path could not be read
};
// Throws only for a cancel: a library that does not read is said in the
// log, once, and has no rows here.
RowsBefore &rowsBefore(SaveContext &ctx, const std::string &format, const std::string &path)
{
    return ctx.sharedForWholeSave<RowsBefore>("delete-tracks:before:" + format + "\n" + path, [&] {
        auto rows = std::make_unique<RowsBefore>();
        try {
            for (domain::Track &row : LibraryCatalogCache::instance().tracksFor(
                     format, path, LibraryCatalogCache::Detail::Tracks, application::NullProgressReporter::instance(),
                     ctx.cancel())) {
                if (row.pathUnread && row.streamingSource.empty()) {
                    rows->unread.push_back(std::move(row));
                    continue;
                }
                RowsBefore::Row one{row.filePath, {}};
                for (const auto &membership : row.playlists) {
                    one.playlists.push_back(membership.name);
                }
                rows->byKey[application::normalizedPathKey(row.filePath)].push_back(std::move(one));
            }
        } catch (const application::OperationCancelled &) {
            throw;
        } catch (const std::exception &e) {
            // Only what the summary says hangs on this: a library that does
            // not read fails the delete itself, in apply().
            rows = std::make_unique<RowsBefore>();
            ctx.log().record(std::string(Label) + ": the playlists of the tracks to delete in " + format
                             + " could not be read before the save: " + e.what());
        }
        return rows;
    });
}

// `entry`'s file is one of `deleted`, by what the stick says: not when it
// cannot tell, nor when it said they are two and can no longer say.
bool deletedAlready(const DeletedFiles &deleted, const DeleteTracksChange::Entry &entry, infrastructure::paths::FolderNames &folders)
{
    const auto [first, last] = deleted.equal_range(application::normalizedPathKey(entry.filePath));
    return std::any_of(first, last, [&](const auto &one) {
        const std::string &path = one.second;
        return std::find(entry.otherFiles.begin(), entry.otherFiles.end(), path) == entry.otherFiles.end()
               && infrastructure::paths::isRowOfFile(path, entry.filePath, folders) == std::optional<bool>(true);
    });
}

// `playlist` (an id of export.pdb) as Browse spells it, for a message.
std::string spelledPlaylist(const infrastructure::rekordbox::PdbRowWriter &pdb, uint32_t playlist)
{
    std::map<uint32_t, infrastructure::rekordbox::PdbRowWriter::PlaylistTreeNode> byId;
    for (auto &node : pdb.playlistTree()) {
        byId[node.id] = node;
    }
    std::string path;
    int guard = 0;
    for (auto node = byId.find(playlist); node != byId.end() && guard < 64; node = byId.find(node->second.parentId), ++guard) {
        path = path.empty() ? node->second.name : node->second.name + "/" + path;
    }
    return path;
}

std::string exportPdbOf(const std::string &pioneerRoot)
{
    return pathToUtf8(pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb");
}

std::string engineDbOf(const std::string &enginePath)
{
    return pathToUtf8(pathFromUtf8(enginePath) / "Database2" / "m.db");
}

// normalizedPathKey of the path `readersPath` makes, as a reader spells a
// stored path; empty when it cannot be made (bytes that are not UTF-8,
// which the reader could not have listed either).
template<typename ReadersPath>
std::string keyOf(ReadersPath &&readersPath)
{
    try {
        return application::normalizedPathKey(readersPath());
    } catch (const std::exception &) {
        return {};
    }
}

// `entry` as the stick had it, for the note that it was deleted: by
// rekordbox's row where there is one, since rekordbox's next export is what
// it is held against.
domain::DeletedTrack deletedTrackOf(const DeleteTracksChange::Entry &entry, const std::string &stickRoot)
{
    domain::DeletedTrack track;
    track.date = QDate::currentDate().toString(Qt::ISODate).toStdString();
    track.artist = entry.artist;
    track.title = entry.title;
    std::string file = entry.filePath;
    bool read = false;
    for (const char *format : {"rekordbox", "onelibrary", "engine"}) {
        for (const domain::Track &row : entry.rows) {
            const bool standIn = std::find(entry.standIns.begin(), entry.standIns.end(), row.format) != entry.standIns.end();
            if (row.format != format || standIn || row.filePath.empty()) {
                continue;
            }
            if (!read) {
                track.artist = row.artist;
                track.title = row.title;
                file = row.filePath;
                read = true;
            }
            if (track.lengthSeconds <= 0.0) {
                track.lengthSeconds = row.durationSeconds;
            }
        }
    }
    track.stickRelativePath = application::stickRelativePathOf(file, stickRoot);
    return track;
}

// The ids `byKey` holds for `key`, none when it holds none.
template<typename ByKey>
typename ByKey::mapped_type rowsOf(const ByKey &byKey, const std::string &key)
{
    const auto found = byKey.find(key);
    return found == byKey.end() ? typename ByKey::mapped_type() : found->second;
}

}  // namespace

DeleteTracksChange::DeleteTracksChange(QString pioneerRoot, QString enginePath, std::vector<Entry> entries)
    : m_pioneerRoot(std::move(pioneerRoot)), m_enginePath(std::move(enginePath)), m_entries(std::move(entries))
{
}

std::unique_ptr<DeleteTracksChange> DeleteTracksChange::forPlaylist(QString pioneerRoot, QString enginePath, std::string playlist,
                                                                    std::vector<Entry> entries)
{
    auto change = std::make_unique<DeleteTracksChange>(std::move(pioneerRoot), std::move(enginePath), std::move(entries));
    change->m_playlist = std::move(playlist);
    return change;
}

std::unique_ptr<DeleteTracksChange> DeleteTracksChange::forTrack(QString pioneerRoot, QString enginePath, Entry entry,
                                                                 std::set<std::string> playlistsNamed)
{
    auto change = std::make_unique<DeleteTracksChange>(std::move(pioneerRoot), std::move(enginePath),
                                                       std::vector<Entry>{std::move(entry)});
    change->m_playlistsNamed = std::move(playlistsNamed);
    return change;
}

QString DeleteTracksChange::idFor()
{
    return QStringLiteral("library-health:delete-unplaylisted");
}

QString DeleteTracksChange::idForPlaylist(const std::string &playlist)
{
    return QStringLiteral("addcue:delete-playlist-tracks:") + QString::fromStdString(playlist);
}

QString DeleteTracksChange::idForTrack(const std::string &filePath, bool ofTwo)
{
    const QString id = QStringLiteral("addcue:delete-track:") + QString::fromStdString(application::normalizedPathKey(filePath));
    return ofTwo ? id + PlaylistFileSeparator + QString::fromStdString(filePath) : id;
}

QString DeleteTracksChange::id() const
{
    if (m_playlistsNamed) {
        return idForTrack(m_entries.front().filePath, !m_entries.front().otherFiles.empty());
    }
    return m_playlist.empty() ? idFor() : idForPlaylist(m_playlist);
}

QString DeleteTracksChange::owner() const
{
    return m_playlist.empty() && !m_playlistsNamed ? QStringLiteral("library-health") : QStringLiteral("addcue");
}

QString DeleteTracksChange::description() const
{
    if (m_playlistsNamed) {
        return QStringLiteral("Delete \"%1\" from the stick").arg(QString::fromStdString(m_entries.front().title));
    }
    if (!m_playlist.empty()) {
        const QString playlist = QString::fromStdString(m_playlist);
        return m_entries.size() == 1
                   ? QStringLiteral("Delete \"%1\", the track of \"%2\" that no other playlist holds")
                         .arg(QString::fromStdString(m_entries[0].title), playlist)
                   : QStringLiteral("Delete the %1 tracks of \"%2\" that no other playlist holds").arg(m_entries.size()).arg(playlist);
    }
    return m_entries.size() == 1 ? QStringLiteral("Delete \"%1\", which is in no playlist").arg(QString::fromStdString(m_entries[0].title))
                                 : QStringLiteral("Delete %1 tracks that are in no playlist").arg(m_entries.size());
}

QString DeleteTracksChange::subject() const
{
    if (!m_playlist.empty()) {
        return QStringLiteral("The tracks of \"%1\"").arg(QString::fromStdString(m_playlist));
    }
    return m_entries.size() == 1 ? QString::fromStdString(m_entries[0].title) : QStringLiteral("Tracks not in any playlist");
}

QString DeleteTracksChange::unit() const
{
    return QStringLiteral("tracks");
}

QString DeleteTracksChange::verb() const
{
    return QStringLiteral("deleted");
}

int DeleteTracksChange::unitsWritten() const
{
    return m_playlistsNamed ? 1 : m_deleted;
}

bool DeleteTracksChange::has(const std::string &format) const
{
    for (const auto &e : m_entries) {
        for (const auto &r : e.rows) {
            if (r.format == format) {
                return true;
            }
        }
    }
    return false;
}

QStringList DeleteTracksChange::formatsTouched() const
{
    QStringList formats;
    for (const char *f : {"rekordbox", "onelibrary", "engine"}) {
        if (has(f)) {
            formats << QString::fromLatin1(f);
        }
    }
    return formats;
}

std::vector<BackupTarget> DeleteTracksChange::filesToBackup(SaveContext &ctx) const
{
    std::vector<BackupTarget> targets;
    const std::string pioneer = m_pioneerRoot.toStdString();
    if (has("rekordbox")) {
        targets.push_back({exportPdbOf(pioneer), Label});
        // By the ids the plan read: apply() copies it aside itself where the
        // rows have others by then.
        std::vector<std::string> ids;
        for (const Entry &e : m_entries) {
            for (const domain::Track &row : e.rows) {
                if (row.format == "rekordbox") {
                    ids.push_back(row.sourceId);
                }
            }
        }
        if (const auto tags = tagFileToBackup(ctx, pioneer, ids)) {
            targets.push_back({*tags, Label});
        }
    }
    if (has("onelibrary")) {
        targets.push_back({infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), Label});
    }
    if (has("engine")) {
        targets.push_back({engineDbOf(m_enginePath.toStdString()), Label});
    }
    BackupTarget noted{pathToUtf8(infrastructure::paths::stickRekordboxBaselineMore(stickRootPath())), Label};
    noted.removeOnRestoreIfAbsent = true;
    targets.push_back(std::move(noted));
    return targets;
}

std::filesystem::path DeleteTracksChange::stickRootPath() const
{
    return pathFromUtf8((m_pioneerRoot.isEmpty() ? m_enginePath : m_pioneerRoot).toStdString()).parent_path();
}

void DeleteTracksChange::beforeSave(SaveContext &ctx)
{
    m_playlistsNotNamed.clear();
    m_unreadRows.clear();
    m_doneWithOthers = false;
    if (!m_playlistsNamed) {
        return;
    }
    const std::string &file = m_entries.front().filePath;
    ChosenTracks &chosen = chosenTracks(ctx);
    if (std::find(chosen.changes.begin(), chosen.changes.end(), this) == chosen.changes.end()) {
        chosen.changes.push_back(this);
    }
    chosen.files.insert(file);
    for (const domain::Track &row : m_entries.front().rows) {
        chosen.files.insert(row.filePath);
    }
    const std::string key = application::normalizedPathKey(file);
    for (const char *format : {"rekordbox", "onelibrary", "engine"}) {
        if (!has(format)) {
            continue;
        }
        const QString &path = std::string(format) == "engine" ? m_enginePath : m_pioneerRoot;
        const RowsBefore &rows = rowsBefore(ctx, format, path.toStdString());
        m_unreadRows.insert(m_unreadRows.end(), rows.unread.begin(), rows.unread.end());
        const auto same = rows.byKey.find(key);
        if (same == rows.byKey.end()) {
            continue;
        }
        try {
            for (const RowsBefore::Row &row : same->second) {
                if (infrastructure::paths::isRowOfFile(row.filePath, file, chosen.folders) != std::optional<bool>(true)) {
                    continue;
                }
                for (const std::string &playlist : row.playlists) {
                    if (m_playlistsNamed->count(playlist) == 0) {
                        m_playlistsNotNamed.insert(playlist);
                    }
                }
            }
        } catch (const std::exception &e) {
            ctx.log().record(std::string(Label) + ": the playlists of \"" + file + "\" in " + format
                             + " could not be looked up before the save: " + e.what());
        }
    }
}

ChangeOutcome DeleteTracksChange::outcome() const
{
    return m_deleted > 0 || m_deletedBefore ? ChangeOutcome::success() : ChangeOutcome::skip();
}

ChangeOutcome DeleteTracksChange::apply(SaveContext &ctx)
{
    if (m_doneWithOthers) {
        return outcome();
    }
    // Every track chosen by itself goes with the first of them: each library
    // is then read once and written once, not once a track.
    std::vector<DeleteTracksChange *> together{this};
    if (m_playlistsNamed) {
        const auto &chosen = chosenTracks(ctx).changes;
        if (std::find(chosen.begin(), chosen.end(), this) != chosen.end()) {
            together.clear();
            std::copy_if(chosen.begin(), chosen.end(), std::back_inserter(together), [this](const DeleteTracksChange *one) {
                return !one->m_doneWithOthers && one->m_pioneerRoot == m_pioneerRoot && one->m_enginePath == m_enginePath;
            });
        }
    }
    return deleteTogether(ctx, together);
}

ChangeOutcome DeleteTracksChange::deleteTogether(SaveContext &ctx, const std::vector<DeleteTracksChange *> &together)
{
    const std::string pioneer = m_pioneerRoot.toStdString();
    const std::string engine = m_enginePath.toStdString();
    const auto anyHas = [&together](const char *format) {
        return std::any_of(together.begin(), together.end(), [format](const DeleteTracksChange *one) { return one->has(format); });
    };
    std::size_t entries = 0;
    for (DeleteTracksChange *one : together) {
        one->m_deleted = 0;
        one->m_deletedBefore = false;
        entries += one->m_entries.size();
    }
    // Those Browse chose that had their rows looked for, for the summary.
    std::vector<DeleteTracksChange *> lookedFor;
    try {
        if (together.size() > 1) {
            ctx.status(QStringLiteral("Looking up %1 tracks").arg(together.size()));
            ctx.noteWorkOfMany();
            // The save has copied aside what this change writes, not yet what
            // the others do.
            std::set<std::string> files;
            for (const DeleteTracksChange *one : together) {
                for (const BackupTarget &target : one->filesToBackup(ctx)) {
                    files.insert(target.file);
                }
            }
            for (const std::string &file : files) {
                ctx.protectForThisChange(file);
            }
        }
        std::unique_ptr<infrastructure::rekordbox::PdbRowWriter> pdb;
        FormatWriteSession *pdbSession = nullptr;
        if (anyHas("rekordbox")) {
            pdbSession = &sharedFormatWriteSession(ctx, "rekordbox", pioneer, static_cast<int>(entries), Label);
            pdb = std::make_unique<infrastructure::rekordbox::PdbRowWriter>(exportPdbOf(pdbSession->writeRoot()));
        }
        infrastructure::onelibrary::OneLibraryCueWriter *oneLibrary = nullptr;
        if (anyHas("onelibrary")) {
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), Label);
            oneLibrary = &sharedOneLibraryWriter(ctx, pioneer);
        }
        FormatWriteSession *engineSession = nullptr;
        std::set<std::int64_t> engineListed;
        // A tag is no playlist (#369): a track only the My Tags hold is in none.
        std::set<std::int64_t> engineTags;
        if (anyHas("engine")) {
            engineSession = &sharedFormatWriteSession(ctx, "engine", engine, static_cast<int>(entries), Label);
            // Only the other two callers ask who is in a playlist.
            if (!m_playlistsNamed) {
                engineTags = infrastructure::engine::engineTagLists(engine, engineSession->writeRoot()).ids();
                for (const std::int64_t id :
                     infrastructure::engine::engineTracksInAnyPlaylist(engineSession->writeRoot(), engineTags)) {
                    engineListed.insert(id);
                }
            }
        }

        // Every row looked up again now: ids from the scan could name other
        // tracks by now (a re-export renumbers them). Each library's rows
        // are keyed the way the plan grouped what it read, by
        // normalizedPathKey of the path that library's reader makes of the
        // stored one, so a row is found here exactly when the plan would
        // have listed it for the file: a stored path with a doubled
        // separator, a "." or another letter case is the same file there
        // as here. export.pdb and Engine through the lookups every change
        // finds a file's rows by (PdbRowWriter::trackIdsForFile(),
        // EngineTrackFileIndex), OneLibrary by its rows' paths here. All
        // three take a row in another spelling only while the stick says it
        // is the file's (paths::isRowOfFile(), #473): one of another file is
        // left out, and where that cannot be told the track is left alone
        // and named.
        //
        // One rule for all three libraries, before anything is removed:
        // every row found is the file, however many spellings a library has
        // of it. The file stays when any of them is in a playlist, and goes
        // from all of them otherwise. A stand-in row
        // (Browse names the file in every library on the stick, see
        // Entry::standIns) with no row of the key now has nothing to
        // remove; a library the plan read a row from that has none now
        // fails the save.
        const std::string readersStickRoot =
            pioneer.empty() ? std::string() : infrastructure::paths::normalStickRootForCatalogPath(pioneer);
        // OneLibrary's reader joins a stored path as export.pdb's does:
        // each row by the key of that path, with the path.
        std::map<std::string, std::vector<std::pair<std::int64_t, std::string>>> oneLibraryByKey;
        if (oneLibrary) {
            for (const auto &row : oneLibrary->contentPaths()) {
                if (row.second.empty()) {
                    continue;
                }
                std::string joined;
                const std::string key = keyOf([&] {
                    joined = infrastructure::rekordbox::trackFilePathOnStick(readersStickRoot, row.second);
                    return joined;
                });
                if (!key.empty()) {
                    oneLibraryByKey[key].emplace_back(row.first, std::move(joined));
                }
            }
        }
        // OneLibrary's rows of a file, by the other two lookups' rule.
        infrastructure::paths::AskWhoseRow ask;
        const auto isRowOf = [&ask](const std::string &rowFile, const std::string &file) {
            return infrastructure::paths::isRowOfFile(rowFile, file, ask.folders);
        };
        const auto oneLibraryRowsOf = [&](const std::string &key, const std::string &file) {
            std::vector<std::int64_t> ids;
            for (const auto &[id, joined] : rowsOf(oneLibraryByKey, key)) {
                const std::optional<bool> same = isRowOf(joined, file);
                ask.unsure = ask.unsure || !same;
                if (same == std::optional<bool>(true)) {
                    ids.push_back(id);
                }
            }
            return ids;
        };
        struct Resolved
        {
            DeleteTracksChange *change = nullptr;
            const Entry *entry = nullptr;
            std::set<uint32_t> rekordboxIds;
            std::set<std::int64_t> oneLibraryIds;
            std::set<std::int64_t> engineIds;
        };
        // One library's rows found for a file may be two tracks, one of
        // which has lost its file (application::mayBeTwoFiles()): by their
        // paths, joined as that library's reader joins them. Asked only
        // where a library has more than one row, which is rare.
        const auto mayBeTwo = [&](const Resolved &r) {
            const auto differ = [&ask](const auto &ids, const auto &rows, const auto &join) {
                std::vector<std::string> paths;
                for (const auto &[id, stored] : rows) {
                    if (ids.count(id) > 0) {
                        paths.push_back(join(stored));
                    }
                }
                return application::mayBeTwoFiles(paths, {}, ask.folders);
            };
            const auto onStick = [&](const std::string &stored) {
                return infrastructure::rekordbox::trackFilePathOnStick(readersStickRoot, stored);
            };
            const auto besideEngine = [&](const std::string &stored) {
                return pathToUtf8((pathFromUtf8(engine) / pathFromUtf8(stored)).lexically_normal());
            };
            return (r.rekordboxIds.size() > 1 && differ(r.rekordboxIds, pdb->trackFilePaths(), onStick))
                || (r.oneLibraryIds.size() > 1 && differ(r.oneLibraryIds, oneLibrary->contentPaths(), onStick))
                || (r.engineIds.size() > 1
                    && differ(r.engineIds, infrastructure::engine::engineTrackPaths(engineSession->writeRoot()), besideEngine));
        };
        const auto changedSince = [](const Entry &e, const std::string &format) {
            return std::runtime_error(domain::catalogDisplayName(format) + " no longer lists \"" + e.filePath
                                      + "\" since Seabass read the stick, so nothing was saved. "
                                        "Check the stick again, then delete the tracks again.");
        };
        auto &deletedFiles = ctx.sharedForWholeSave<DeletedFiles>(DeletedKey, [] { return std::make_unique<DeletedFiles>(); });
        std::vector<Resolved> doomed;
        DeletedFiles going;  // the files of `doomed`
        QStringList leftAlone;
        QStringList notTaken;  // moved or added to a playlist that did not take them
        std::set<std::string> meantForPlaylists;
        bool meantForGone = true;
        infrastructure::NameListings namesListed;  // nothing is written before the loop ends
        std::vector<std::pair<DeleteTracksChange *, const Entry *>> all;
        for (DeleteTracksChange *one : together) {
            for (const Entry &e : one->m_entries) {
                all.emplace_back(one, &e);
            }
        }
        // While they are looked up, a cancel keeps all of them.
        const auto cancelled = [&] { return m_playlistsNamed && ctx.cancel().cancelled() && !ctx.unitBegun(); };
        for (const auto &[change, asked] : all) {
            if (cancelled()) {
                return ChangeOutcome::cancel();
            }
            const Entry &e = *asked;
            if (deletedAlready(deletedFiles, e, ask.folders) || deletedAlready(going, e, ask.folders)) {
                change->m_deletedBefore = true;
                continue;
            }
            Resolved r;
            r.change = change;
            r.entry = &e;
            // Chosen on another computer, maybe: this Mac cannot tell the file
            // from another by its name, or cannot open it (#477).
            if (const std::error_code trouble = infrastructure::nameTroubleAt(e.filePath, &namesListed)) {
                ctx.log().record(std::string(Label) + ": \"" + e.filePath + "\" left alone: " + trouble.message());
                leftAlone << QStringLiteral("\"%1\" was not deleted: %2.")
                                 .arg(QString::fromStdString(e.title.empty() ? e.filePath : e.title),
                                      QString::fromStdString(trouble.message()));
                continue;
            }
            // The files the plan told apart are still apart, and the
            // spellings it took for one file still are one.
            ask.unsure = std::any_of(e.otherFiles.begin(), e.otherFiles.end(),
                                     [&](const std::string &other) {
                                         return isRowOf(other, e.filePath) != std::optional<bool>(false);
                                     })
                || std::any_of(e.rows.begin(), e.rows.end(), [&](const domain::Track &row) {
                       return !row.filePath.empty() && isRowOf(row.filePath, e.filePath) != std::optional<bool>(true);
                   });
            for (const auto &row : e.rows) {
                if (ask.unsure) {
                    break;
                }
                if (row.filePath.empty()) {
                    continue;
                }
                const std::string key = application::normalizedPathKey(row.filePath);
                const bool standIn = std::find(e.standIns.begin(), e.standIns.end(), row.format) != e.standIns.end();
                bool found = true;
                if (row.format == "rekordbox" && pdb) {
                    const auto ids = pdb->trackIdsForFile(pioneer, row.filePath, &ask);
                    found = !ids.empty();
                    r.rekordboxIds.insert(ids.begin(), ids.end());
                } else if (row.format == "onelibrary" && oneLibrary) {
                    const auto ids = oneLibraryRowsOf(key, row.filePath);
                    found = !ids.empty();
                    r.oneLibraryIds.insert(ids.begin(), ids.end());
                } else if (row.format == "engine" && engineSession) {
                    infrastructure::engine::EngineTrackFileIndex::Spellings spellings;
                    const auto ids = sharedEngineTrackFiles(ctx, *engineSession).idsForFile(row.filePath, spellings, &ask);
                    found = !ids.empty();
                    r.engineIds.insert(ids.begin(), ids.end());
                }
                if (!found && !standIn && !ask.unsure && !m_playlistsNamed) {
                    throw changedSince(e, row.format);
                }
            }
            ask.unsure = ask.unsure || mayBeTwo(r);
            if (ask.unsure) {
                ctx.log().record(std::string(Label) + ": \"" + e.filePath
                                 + "\" cannot be told from another file of its path key, left alone");
                leftAlone << QStringLiteral("\"%1\" was not deleted: the stick may have another file of almost the "
                                            "same name, and Seabass cannot tell which of the two each library "
                                            "means. Check the stick again: Seabass then shows whether the track "
                                            "can be deleted, and what to do first if not.")
                                 .arg(QString::fromStdString(e.title.empty() ? e.filePath : e.title));
                continue;
            }
            if (m_playlistsNamed) {
                lookedFor.push_back(change);
                if (!r.rekordboxIds.empty() || !r.oneLibraryIds.empty() || !r.engineIds.empty()) {
                    going.emplace(application::normalizedPathKey(e.filePath), e.filePath);
                }
                doomed.push_back(std::move(r));
                continue;
            }
            bool listed = std::any_of(r.rekordboxIds.begin(), r.rekordboxIds.end(),
                                      [&](uint32_t id) { return pdb->trackInAnyPlaylist(id); })
                          || std::any_of(r.engineIds.begin(), r.engineIds.end(),
                                         [&](std::int64_t id) { return engineListed.count(id) > 0; });
            listed = listed
                     || (!r.oneLibraryIds.empty()
                         && oneLibrary->isAnyInPlaylist(std::vector<std::int64_t>(r.oneLibraryIds.begin(), r.oneLibraryIds.end())));
            if (listed) {
                ctx.log().record(std::string(Label) + ": \"" + e.filePath + "\" is in a playlist now, left alone");
            } else if (const auto meantFor = AddToPlaylistChange::notTakenBy(ctx, e.filePath, m_playlist)) {
                ctx.log().record(std::string(Label) + ": \"" + e.filePath + "\" left alone: this save was to add it to \""
                                 + meantFor->playlist + "\", which did not take it");
                notTaken << QString::fromStdString(e.title.empty() ? e.filePath : e.title);
                meantForPlaylists.insert(meantFor->playlist);
                meantForGone = meantForGone && meantFor->gone;
            } else {
                doomed.push_back(std::move(r));
            }
        }
        if (together.size() > 1 && !doomed.empty()) {
            ctx.status(QStringLiteral("Deleting %1 tracks").arg(doomed.size()));
        }
        // From here on it keeps none.
        if (cancelled()) {
            return ChangeOutcome::cancel();
        }
        for (const QString &note : leftAlone) {
            ctx.addSummaryNote(note);
        }
        if (!notTaken.isEmpty()) {
            const bool one = notTaken.size() == 1;
            const QString what = one ? QStringLiteral("\"%1\"").arg(notTaken.first()) : QStringLiteral("%1 tracks").arg(notTaken.size());
            const QString with = m_playlist.empty() ? QString() : QStringLiteral(" with \"%1\"").arg(QString::fromStdString(m_playlist));
            const QString where = meantForPlaylists.size() == 1
                ? QStringLiteral("\"%1\"").arg(QString::fromStdString(*meantForPlaylists.begin()))
                : QStringLiteral("other playlists");
            const QString why = !meantForGone ? (one ? QStringLiteral(", and this save could not add it there. ")
                                                     : QStringLiteral(", and this save could not add them there. "))
                : meantForPlaylists.size() == 1 ? QStringLiteral(", which is no longer on the stick. ")
                                                : QStringLiteral(", which are no longer on the stick. ");
            ctx.addSummaryNote(what + (one ? QStringLiteral(" was not deleted") : QStringLiteral(" were not deleted")) + with
                               + (one ? QStringLiteral(": it was to go to ") : QStringLiteral(": they were to go to ")) + where + why
                               + (one ? QStringLiteral("It is in no playlist now: add it to one, or delete it, in Browse Library.")
                                      : QStringLiteral("They are in no playlist now: add them to one, or delete them, in Browse Library.")));
        }
        const auto allDone = [&together, this] {
            for (DeleteTracksChange *one : together) {
                one->m_doneWithOthers = one != this;
            }
        };
        if (doomed.empty()) {
            allDone();
            return outcome();
        }

        // The pending-deletions list is put back with the databases if this
        // change fails partway.
        const std::filesystem::path stickRoot = stickRootPath();
        const std::string manifestPath = pathToUtf8(infrastructure::paths::stickPendingDeletions(stickRoot));
        ctx.protectForThisChange(manifestPath);
        infrastructure::cleanup::PendingDeletionManifest manifest(manifestPath, pathToUtf8(stickRoot));

        std::set<uint32_t> pdbIds;
        std::set<std::int64_t> oneLibraryIds;
        std::set<std::int64_t> engineIds;
        for (const Resolved &r : doomed) {
            pdbIds.insert(r.rekordboxIds.begin(), r.rekordboxIds.end());
            oneLibraryIds.insert(r.oneLibraryIds.begin(), r.oneLibraryIds.end());
            engineIds.insert(r.engineIds.begin(), r.engineIds.end());
        }
        std::set<uint32_t> pdbRemoved;
        if (!pdbIds.empty()) {
            // Only tracks chosen by themselves (forTrack()) get here with any.
            // Each playlist is written again once, whatever number it loses:
            // its old rows stay in the file as gaps.
            for (const auto &[playlist, leaving] : pdb->playlistsHoldingAnyOf(pdbIds)) {
                try {
                    pdb->removePlaylistEntries(playlist, leaving);
                } catch (const infrastructure::rekordbox::PdbPageFull &full) {
                    ctx.log().record(std::string(Label) + ": " + std::to_string(leaving.size()) + " not taken out of playlist "
                                     + std::to_string(playlist) + ": " + full.what());
                    const QString spelled = QString::fromStdString(spelledPlaylist(*pdb, playlist));
                    if (together.size() > 1) {
                        return ChangeOutcome::failure(
                            QStringLiteral("None of the %1 tracks was deleted: DeviceLibrary has no room to write the "
                                           "playlist \"%2\" again without those it holds, so nothing was saved. Select "
                                           "the tracks of that playlist and choose Keep in their menu, then Save again "
                                           "to delete the others and save your other edits.")
                                .arg(QString::number(together.size()), spelled));
                    }
                    return ChangeOutcome::failure(
                        QStringLiteral("\"%1\" was not deleted: DeviceLibrary has no room to write the playlist \"%2\" "
                                       "again without it, so nothing was saved. Choose Keep on Stick for the track, "
                                       "then Save again to save your other edits.")
                            .arg(QString::fromStdString(doomed.front().entry->title), spelled));
                }
            }
            pdbRemoved = pdb->removeTracks(pdbIds);
            removeTagLinksAtTheEnd(ctx, pioneer, pdbRemoved, Label);
        }
        if (!oneLibraryIds.empty()) {
            oneLibrary->removeTracksByContentIds(std::vector<std::int64_t>(oneLibraryIds.begin(), oneLibraryIds.end()));
        }
        if (!pdbRemoved.empty()) {
            if (!pdb->commit()) {
                return ChangeOutcome::failure(QString::fromStdString(pdb->notWrittenText()));
            }
            pdbSession->noteItemApplied();
        }
        if (!engineIds.empty()) {
            const std::vector<std::int64_t> leaving(engineIds.begin(), engineIds.end());
            int removed = 0;
            if (m_playlistsNamed) {
                // Their playlist entries with them, which removeEngineTracks()
                // refuses.
                std::string error;
                removed = infrastructure::engine::removeEngineTrackRows(engineDbOf(engineSession->writeRoot()), leaving, &error);
                if (removed < 0) {
                    throw std::runtime_error("engine: could not remove the tracks: " + error);
                }
            } else {
                removed = infrastructure::engine::removeEngineTracks(engineSession->writeRoot(), leaving, engineTags);
            }
            if (removed != static_cast<int>(leaving.size())) {
                return ChangeOutcome::failure(QStringLiteral("Engine did not remove every track it was asked to"));
            }
            engineSession->noteItemApplied();
        }

        std::vector<domain::DeletedTrack> noted;
        // Each file whose rows actually went, on the list for Delete
        // Orphaned Files, naming the backup of a database it came out of.
        std::vector<infrastructure::cleanup::PendingDeletion> waiting;
        for (const Resolved &r : doomed) {
            const Entry *e = r.entry;
            const bool fromPdb = std::any_of(r.rekordboxIds.begin(), r.rekordboxIds.end(),
                                             [&](uint32_t id) { return pdbRemoved.count(id) > 0; });
            const std::string removedFrom = fromPdb ? "rekordbox"
                : !r.oneLibraryIds.empty()          ? "onelibrary"
                : !r.engineIds.empty()              ? "engine"
                                                    : "";
            if (removedFrom.empty()) {
                ctx.log().record(std::string(Label) + ": \"" + e->filePath + "\" had no row left to remove");
                continue;
            }
            infrastructure::cleanup::PendingDeletion pending;
            pending.format = removedFrom == "engine" ? "engine" : "rekordbox";
            pending.filePath = e->filePath;
            pending.title = e->title;
            pending.artist = e->artist;
            pending.backupId = ctx.backupIdOf(removedFrom == "engine"       ? engineDbOf(engine)
                                              : removedFrom == "onelibrary" ? infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer)
                                                                            : exportPdbOf(pioneer));
            waiting.push_back(std::move(pending));
            if (m_playlistsNamed) {
                const std::set<std::string> &chosenFiles = chosenTracks(ctx).files;
                sayFilesStay(ctx, std::any_of(e->otherFiles.begin(), e->otherFiles.end(),
                                              [&](const std::string &other) { return chosenFiles.count(other) == 0; }));
            }
            deletedFiles.emplace(application::normalizedPathKey(e->filePath), e->filePath);
            ++r.change->m_deleted;
            if (auto track = deletedTrackOf(*e, pathToUtf8(stickRoot)); !track.stickRelativePath.empty()) {
                noted.push_back(std::move(track));
            }
            ctx.log().record(std::string(Label) + ": removed \"" + e->title + "\" (" + e->filePath
                             + ") from every library that listed it; the file waits on the pending-deletions list");
        }
        manifest.append(std::move(waiting));

        // For Sync after rekordbox Export, when rekordbox puts them back.
        // The tracks are deleted either way, so a note that cannot be
        // written is said and fails nothing.
        allDone();
        std::string why;
        if (!noted.empty() && !noteThatTheyWereDeleted(ctx, stickRoot, noted, Label, &why)) {
            ctx.log().record(std::string(Label) + ": not noted as deleted: " + why);
            ctx.addSummaryNote(QStringLiteral("Seabass could not note on the stick what you deleted. If rekordbox exports it "
                                              "again, Sync after rekordbox Export offers it as a new track: untick it there."));
        }
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    std::vector<const DeleteTracksChange *> unsure;
    for (const DeleteTracksChange *one : lookedFor) {
        one->sayWhatWasNotExpected(ctx);
        if (one->m_deleted > 0 && !one->m_unreadRows.empty()) {
            unsure.push_back(one);
        }
    }
    sayWhatWasUnread(ctx, unsure);
    return outcome();
}

void DeleteTracksChange::sayWhatWasNotExpected(SaveContext &ctx) const
{
    const QString title = QString::fromStdString(m_entries.front().title);
    if (m_deleted == 0) {
        ctx.addSummaryNote(QStringLiteral("\"%1\" was already gone: no library on the stick lists it any more, so there "
                                          "was nothing to delete.")
                               .arg(title));
        return;
    }
    if (!m_playlistsNotNamed.empty()) {
        QStringList names;
        for (const std::string &playlist : m_playlistsNotNamed) {
            names << QStringLiteral("\"%1\"").arg(QString::fromStdString(playlist));
        }
        ctx.addSummaryNote(QStringLiteral("\"%1\" had got into %2 since you chose to delete it, and was taken out of there "
                                          "too. Undo Last Save brings it back.")
                               .arg(title, names.join(QStringLiteral(", "))));
    }
}

void DeleteTracksChange::sayWhatWasUnread(SaveContext &ctx, const std::vector<const DeleteTracksChange *> &deleted)
{
    if (deleted.empty()) {
        return;
    }
    // Each has the unread rows of every library it is in: the most any has.
    const DeleteTracksChange *most = *std::max_element(
        deleted.begin(), deleted.end(), [](const DeleteTracksChange *a, const DeleteTracksChange *b) {
            return a->m_unreadRows.size() < b->m_unreadRows.size();
        });
    std::vector<application::CatalogTracks::UnreadPath> unread;
    for (const domain::Track &row : most->m_unreadRows) {
        unread.push_back({row.format, &row});
    }
    const QString problem = QString::fromStdString(application::unreadPathProblem(unread));
    const QString remedy = QString::fromStdString(application::unreadPathRemedy(unread));
    if (deleted.size() == 1) {
        ctx.addSummaryNote(QStringLiteral("\"%1\" was deleted, but %2, so Seabass could not check whether that one is the "
                                          "same track. %3.")
                               .arg(QString::fromStdString(most->m_entries.front().title), problem, remedy));
        return;
    }
    ctx.addSummaryNote(QStringLiteral("%1 tracks were deleted, but %2, so Seabass could not check whether that one is the "
                                      "same track as one of them. %3.")
                           .arg(QString::number(deleted.size()), problem, remedy));
}

QStringList DeleteTracksChange::unitKeys() const
{
    return m_playlistsNamed ? QStringList{id(), QString::fromLatin1(TogetherKey)} : QStringList{id()};
}

int DeleteTracksChange::deletedTogetherIn(const std::vector<std::shared_ptr<PendingChange>> &changes)
{
    return static_cast<int>(std::count_if(changes.begin(), changes.end(), [](const auto &change) {
        // An OwnedChange puts its owner in front.
        const QStringList keys = change->unitKeys();
        return std::any_of(keys.begin(), keys.end(), [](const QString &key) { return key.endsWith(QLatin1String(TogetherKey)); });
    }));
}

}  // namespace seabass::gui
