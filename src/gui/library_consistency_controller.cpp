// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "library_consistency_controller.hpp"
#include "gui/edit/changes/fix_analysis_folder_change.hpp"
#include "gui/product_names.hpp"

#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <numeric>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>

#include "application/path_key.hpp"
#include "gui/stick_events.hpp"
#include "application/phased_progress.hpp"
#include "application/prefetch_registry.hpp"
#include "application/track_file_presence.hpp"
#include "application/use_cases/find_unreferenced_files.hpp"
#include "application/use_cases/stick_track_keys.hpp"
#include "application/use_cases/tracks_to_delete.hpp"
#include "application/use_cases/unreferenced_tracks.hpp"
#include "domain/clustered_cue.hpp"
#include "domain/moved_files.hpp"
#include "gui/edit/changes/moved_file_changes.hpp"
#include "gui/edit/changes/remove_import_leftover_change.hpp"
#include "gui/edit/changes/kept_analysis_save.hpp"
#include "gui/backup_changelog_text.hpp"
#include "gui/unsupported_schema.hpp"
#include "infrastructure/cleanup/audio_file_walk.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/local/metadata_cache.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "domain/junk_cue.hpp"
#include "domain/playlist_tracks_child.hpp"
#include "domain/sync_planning.hpp"
#include "domain/track_scope.hpp"
#include "gui/stick_path.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/stick_trouble_notes.hpp"
#include "gui/media_controller.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/local_file_url.hpp"
#include "infrastructure/engine/libdjinterop_engine_cleanup_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/rekordbox_cleanup_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/delete_orphan_change.hpp"
#include "gui/edit/changes/remove_junk_cue_change.hpp"
#include "gui/edit/changes/repair_artwork_change.hpp"

#include "gui/future_result.hpp"
#include "gui/main_thread_shared.hpp"
#include "infrastructure/media/filesystem_health.hpp"
#include "gui/artwork_rescue_sources.hpp"
#include "gui/edit/changes/fill_sample_rate_change.hpp"
#include "gui/edit/changes/align_playlist_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/changes/delete_tracks_change.hpp"
#include "gui/edit/changes/level_cue_table_change.hpp"
#include "gui/edit/changes/remove_dangling_playlist_entries_change.hpp"
#include "gui/edit/changes/repoint_playlist_entries_change.hpp"
#include "gui/edit/changes/mark_rekordbox_imported_change.hpp"
#ifdef SEABASS_HAVE_TAGLIB
#include "infrastructure/audio/taglib_metadata_probe.hpp"
#endif
#include "gui/app_settings_controller.hpp"
#include "gui/seabass_settings.hpp"
#include "gui/edit/changes/repair_issue_change.hpp"
#include "gui/playlist_scope.hpp"
#include "gui/qt_path.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;
using domain::LibraryConsistencyIssue;

LibraryConsistencyIssueListModel::LibraryConsistencyIssueListModel(QObject *parent) : QAbstractListModel(parent)
{
    // countChanged follows the model's own structural signals rather than
    // being emitted by hand at each mutation site, so a mutation added
    // later cannot forget it -- which is how `count` came to be wrong in
    // the first place, only in QML rather than here.
    connect(this, &QAbstractItemModel::modelReset, this, &LibraryConsistencyIssueListModel::countChanged);
    connect(this, &QAbstractItemModel::rowsInserted, this, &LibraryConsistencyIssueListModel::countChanged);
    connect(this, &QAbstractItemModel::rowsRemoved, this, &LibraryConsistencyIssueListModel::countChanged);
}

int LibraryConsistencyIssueListModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid()) {
        return 0;
    }
    return static_cast<int>(m_issues.size());
}

namespace
{

QVariantMap brokenTrackToMap(const domain::Track &track)
{
    QVariantMap m;
    // Same "side" key every other trackToMap()-style helper in this
    // codebase uses (sync_controller.cpp, duplicates_controller.cpp,
    // cleanup_controller.cpp) -- TrackWaveformCard reads track.side, not
    // track.format, for both its Play wiring and WaveformView's format
    // hint. Unused by this file's own existing callers (the missing-file
    // detail view passes format separately), added now for the new
    // TrackWaveformCard usage in the memory-cue section below.
    m["side"] = QString::fromStdString(track.format);
    m["sourceId"] = QString::fromStdString(track.sourceId);
    m["title"] = QString::fromStdString(track.title);
    m["artist"] = QString::fromStdString(track.artist);
    m["filePath"] = QString::fromStdString(track.filePath);
    m["artworkPath"] = toLocalFileUrl(track.artworkPath);
    m["durationMs"] = track.durationSeconds * 1000.0;
    // What Browse's row shows beside the title: Clean Up Stray Cues lists
    // its tracks the same way, and a streaming track's chip says why its
    // cover has no play key.
    m["bpm"] = track.bpm;
    m["key"] = QString::fromStdString(track.key);
    m["streamingSource"] = QString::fromStdString(track.streamingSource);
    QVariantList cues;
    for (const auto &c : track.cues) {
        QVariantMap cueMap;
        cueMap["kind"] = c.kind == domain::CuePoint::Kind::Hot ? QStringLiteral("hot") : QStringLiteral("memory");
        cueMap["hotCueNumber"] = c.hotCueNumber;
        cueMap["positionMs"] = c.positionMs;
        cueMap["color"] = QString::fromStdString(c.color);
        cues << cueMap;
    }
    m["cues"] = cues;
    // Which playlists this track is in, so the detail view can say where
    // the hole is. "Track X is gone" is not the question a DJ has; "which
    // set am I about to play with a gap in it" is, and the answer was
    // being read off the same track list already (PlaylistNames counts
    // the picker from it) and then dropped at this boundary.
    //
    // Best-effort by contract: Track::playlists is populated where the
    // reader supports it, so an empty list means "not known", never "in
    // no playlist", and the UI has to keep those apart.
    QVariantList playlists;
    for (const auto &membership : track.playlists) {
        QVariantMap entry;
        entry["name"] = QString::fromStdString(membership.name);
        entry["position"] = membership.position;
        playlists << entry;
    }
    m["playlists"] = playlists;
    return m;
}

}  // namespace

QVariant LibraryConsistencyIssueListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || static_cast<size_t>(index.row()) >= m_issues.size()) {
        return {};
    }
    const auto &issue = m_issues[static_cast<size_t>(index.row())];
    switch (role) {
    case KindRole:
        switch (issue.kind) {
        case LibraryConsistencyIssue::Kind::Repairable:
            return QStringLiteral("repairable");
        case LibraryConsistencyIssue::Kind::Conflict:
            return QStringLiteral("conflict");
        case LibraryConsistencyIssue::Kind::Missing:
            return QStringLiteral("missing");
        case LibraryConsistencyIssue::Kind::Held:
            return QStringLiteral("held");
        case LibraryConsistencyIssue::Kind::ChooseCopy:
            return QStringLiteral("choose");
        }
        return {};
    case FormatRole:
        return issueFormat(issue);
    case SurvivorRole:
        return issue.survivor ? brokenTrackToMap(*issue.survivor) : QVariantMap();
    case BrokenTracksRole: {
        QVariantList list;
        for (const auto &t : issue.brokenGroup) {
            list << brokenTrackToMap(t);
        }
        return list;
    }
    case CueMergeNeededRole:
        return !issue.survivorCues.empty();
    case CuesCannotBeLinedUpRole:
        return issue.cuesCannotBeLinedUp;
    case HeldBackRole:
        return QString::fromStdString(issue.heldBack);
    case CopiesRole: {
        QVariantList list;
        for (const auto &copy : issue.copies) {
            list << brokenTrackToMap(copy.front());
        }
        return list;
    }
    case StagedRole:
        return static_cast<size_t>(index.row()) < m_stagedDescriptions.size()
            && !m_stagedDescriptions[static_cast<size_t>(index.row())].isEmpty();
    case StagedDescriptionRole:
        return static_cast<size_t>(index.row()) < m_stagedDescriptions.size()
            ? m_stagedDescriptions[static_cast<size_t>(index.row())] : QString();
    case ChangedSinceChosenRole:
        return changedSinceChosen(index.row());
    default:
        return {};
    }
}

QHash<int, QByteArray> LibraryConsistencyIssueListModel::roleNames() const
{
    return {
        {KindRole, "kind"},
        {FormatRole, "format"},
        {SurvivorRole, "survivor"},
        {BrokenTracksRole, "brokenTracks"},
        {CueMergeNeededRole, "cueMergeNeeded"},
        {CuesCannotBeLinedUpRole, "cuesCannotBeLinedUp"},
        {HeldBackRole, "heldBack"},
        {CopiesRole, "copies"},
        {StagedRole, "staged"},
        {StagedDescriptionRole, "stagedDescription"},
        {ChangedSinceChosenRole, "changedSinceChosen"},
    };
}

QStringList LibraryConsistencyIssueListModel::markKeysAt(int index) const
{
    QStringList keys;
    if (index < 0 || static_cast<size_t>(index) >= m_issues.size()) {
        return keys;
    }
    const auto &issue = m_issues[static_cast<size_t>(index)];
    // With the library: the ids of two libraries are the same numbers.
    const auto keyOf = [](const domain::Track &track) {
        return QString::fromStdString(track.format + ":" + track.sourceId);
    };
    if (issue.survivor) {
        keys << keyOf(*issue.survivor);
    }
    for (const auto &track : issue.brokenGroup) {
        keys << keyOf(track);
    }
    return keys;
}

bool LibraryConsistencyIssueListModel::changedSinceChosen(int index) const
{
    return !m_changed.isEmpty() && index >= 0 && static_cast<size_t>(index) < m_issues.size()
        && m_stagedDescriptions[static_cast<size_t>(index)].isEmpty() && m_changed.hasAny(markKeysAt(index));
}

void LibraryConsistencyIssueListModel::markChangedSinceChosen(int index)
{
    m_changed.add(markKeysAt(index));
    repaintChangedSinceChosen();
}

void LibraryConsistencyIssueListModel::forgetChangedSinceChosen(int index)
{
    if (!m_changed.isEmpty() && m_changed.forget(markKeysAt(index))) {
        repaintChangedSinceChosen();
    }
}

void LibraryConsistencyIssueListModel::clearChangedSinceChosen()
{
    if (!m_changed.isEmpty()) {
        m_changed.clear();
        repaintChangedSinceChosen();
    }
}

int LibraryConsistencyIssueListModel::repairableChangedSinceChosen() const
{
    int n = 0;
    for (int i = 0; !m_changed.isEmpty() && i < count(); ++i) {
        if (m_issues[static_cast<size_t>(i)].kind == LibraryConsistencyIssue::Kind::Repairable && changedSinceChosen(i)) {
            n++;
        }
    }
    return n;
}

void LibraryConsistencyIssueListModel::repaintChangedSinceChosen()
{
    if (!m_issues.empty()) {
        emit dataChanged(index(0), index(count() - 1), {ChangedSinceChosenRole});
    }
}

void LibraryConsistencyIssueListModel::clear()
{
    beginResetModel();
    m_issues.clear();
    m_stagedDescriptions.clear();
    endResetModel();
}

void LibraryConsistencyIssueListModel::appendIssues(std::vector<domain::LibraryConsistencyIssue> issues)
{
    if (issues.empty()) {
        return;
    }
    int first = static_cast<int>(m_issues.size());
    int last = first + static_cast<int>(issues.size()) - 1;
    beginInsertRows(QModelIndex(), first, last);
    m_stagedDescriptions.resize(m_issues.size() + issues.size());
    m_issues.insert(m_issues.end(), std::make_move_iterator(issues.begin()), std::make_move_iterator(issues.end()));
    endInsertRows();
}

void LibraryConsistencyIssueListModel::removeIssueAt(int index)
{
    if (index < 0 || static_cast<size_t>(index) >= m_issues.size()) {
        return;
    }
    beginRemoveRows(QModelIndex(), index, index);
    m_issues.erase(m_issues.begin() + index);
    m_stagedDescriptions.erase(m_stagedDescriptions.begin() + index);
    endRemoveRows();
}

void LibraryConsistencyIssueListModel::chooseCopy(int index, int copy)
{
    if (index < 0 || static_cast<size_t>(index) >= m_issues.size() || copy < 0
        || static_cast<size_t>(copy) >= m_issues[static_cast<size_t>(index)].copies.size()) {
        return;
    }
    domain::LibraryConsistencyChecker::chooseCopy(m_issues[static_cast<size_t>(index)], static_cast<size_t>(copy));
    emit dataChanged(this->index(index), this->index(index));
}

void LibraryConsistencyIssueListModel::setStaged(int index, bool staged, const QString &description)
{
    if (index < 0 || static_cast<size_t>(index) >= m_issues.size()) {
        return;
    }
    m_stagedDescriptions[static_cast<size_t>(index)] = staged ? description : QString();
    emit dataChanged(this->index(index), this->index(index),
                     {StagedRole, StagedDescriptionRole, ChangedSinceChosenRole});
}

void LibraryConsistencyIssueListModel::clearStaged()
{
    if (m_issues.empty()) {
        return;
    }
    std::fill(m_stagedDescriptions.begin(), m_stagedDescriptions.end(), QString());
    emit dataChanged(index(0), index(static_cast<int>(m_issues.size()) - 1),
                     {StagedRole, StagedDescriptionRole, ChangedSinceChosenRole});
}

JunkCueIssueListModel::JunkCueIssueListModel(QObject *parent) : QAbstractListModel(parent)
{
    // countChanged follows the model's own structural signals rather than
    // being emitted by hand at each mutation site, so a mutation added
    // later cannot forget it -- which is how `count` came to be wrong in
    // the first place, only in QML rather than here.
    connect(this, &QAbstractItemModel::modelReset, this, &JunkCueIssueListModel::countChanged);
    connect(this, &QAbstractItemModel::rowsInserted, this, &JunkCueIssueListModel::countChanged);
    connect(this, &QAbstractItemModel::rowsRemoved, this, &JunkCueIssueListModel::countChanged);
}

int JunkCueIssueListModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid()) {
        return 0;
    }
    return static_cast<int>(m_issues.size());
}

QVariant JunkCueIssueListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || static_cast<size_t>(index.row()) >= m_issues.size()) {
        return {};
    }
    const auto &issue = m_issues[static_cast<size_t>(index.row())];
    switch (role) {
    case FormatRole:
        return QString::fromStdString(issue.track.format);
    case TitleRole:
        return QString::fromStdString(issue.track.title);
    case ArtistRole:
        return QString::fromStdString(issue.track.artist);
    case TrackRole:
        return brokenTrackToMap(issue.track);
    case StagedRole:
        return static_cast<size_t>(index.row()) < m_staged.size() && m_staged[static_cast<size_t>(index.row())];
    case ReasonRole:
        return QString::fromStdString(issue.reason);
    case PositionMsRole:
        return issue.cue.positionMs;
    case CueLabelRole:
        return issue.cue.kind == domain::CuePoint::Kind::Hot
            ? QStringLiteral("Hot cue %1").arg(issue.cue.hotCueNumber)
            : QStringLiteral("Memory cue");
    case FirstOfTrackRole:
        return index.row() == 0
            || junkKeyFor(m_issues[static_cast<size_t>(index.row()) - 1].track) != junkKeyFor(issue.track);
    default:
        return {};
    }
}

QHash<int, QByteArray> JunkCueIssueListModel::roleNames() const
{
    return {
        {FormatRole, "format"},
        {TitleRole, "title"},
        {ArtistRole, "artist"},
        {TrackRole, "track"},
        {StagedRole, "staged"},
        {ReasonRole, "reason"},
        {PositionMsRole, "positionMs"},
        {CueLabelRole, "cueLabel"},
        {FirstOfTrackRole, "firstOfTrack"},
    };
}

void JunkCueIssueListModel::clear()
{
    beginResetModel();
    m_issues.clear();
    m_staged.clear();
    endResetModel();
}

void JunkCueIssueListModel::appendIssues(std::vector<domain::JunkCueIssue> issues)
{
    if (issues.empty()) {
        return;
    }
    // A track's rows together, in the order the tracks first appear: the
    // start-cue rule and the clustered-hot-cue rule each add their rows
    // in their own pass, so a track's rows could sit far apart.
    std::vector<QString> keys;
    keys.reserve(issues.size());
    std::map<QString, size_t> firstSeen;
    for (const auto &issue : issues) {
        keys.push_back(junkKeyFor(issue.track));
        firstSeen.emplace(keys.back(), keys.size() - 1);
    }
    std::vector<size_t> order(issues.size());
    std::iota(order.begin(), order.end(), size_t{0});
    std::stable_sort(order.begin(), order.end(),
                     [&](size_t a, size_t b) { return firstSeen[keys[a]] < firstSeen[keys[b]]; });
    std::vector<domain::JunkCueIssue> grouped;
    grouped.reserve(issues.size());
    for (size_t i : order) {
        grouped.push_back(std::move(issues[i]));
    }
    issues = std::move(grouped);

    int first = static_cast<int>(m_issues.size());
    int last = first + static_cast<int>(issues.size()) - 1;
    beginInsertRows(QModelIndex(), first, last);
    m_staged.resize(m_issues.size() + issues.size(), false);
    m_issues.insert(m_issues.end(), std::make_move_iterator(issues.begin()), std::make_move_iterator(issues.end()));
    endInsertRows();
}

void JunkCueIssueListModel::removeAt(int index)
{
    if (index < 0 || static_cast<size_t>(index) >= m_issues.size()) {
        return;
    }
    beginRemoveRows(QModelIndex(), index, index);
    m_issues.erase(m_issues.begin() + index);
    m_staged.erase(m_staged.begin() + index);
    endRemoveRows();
    // The row that moved up may be its track's first now.
    if (static_cast<size_t>(index) < m_issues.size()) {
        emit dataChanged(this->index(index, 0), this->index(index, 0), {FirstOfTrackRole});
    }
}

void JunkCueIssueListModel::setStaged(int index, bool staged)
{
    if (index < 0 || static_cast<size_t>(index) >= m_issues.size()) {
        return;
    }
    m_staged[static_cast<size_t>(index)] = staged;
    emit dataChanged(this->index(index), this->index(index), {StagedRole});
}

std::string JunkCueIssueListModel::fileKeyOf(const domain::Track &track)
{
    return track.filePath.empty() ? track.format + "\n" + track.sourceId : application::normalizedPathKey(track.filePath);
}

int JunkCueIssueListModel::trackCount() const
{
    std::set<std::string> files;
    for (const auto &issue : m_issues) {
        files.insert(fileKeyOf(issue.track));
    }
    return static_cast<int>(files.size());
}

void JunkCueIssueListModel::clearStaged()
{
    if (m_issues.empty()) {
        return;
    }
    std::fill(m_staged.begin(), m_staged.end(), false);
    emit dataChanged(index(0), index(static_cast<int>(m_issues.size()) - 1), {StagedRole});
}

namespace
{

std::vector<domain::Track> scanTracks(const QString &format, const QString &path,
                                       application::ProgressReporter &progress,
                                       application::CancellationToken cancel = application::CancellationToken::none(),
                                       std::string *playlistsUnread = nullptr)
{
    // No explicit format check here -- LibraryCatalogCache::tracksFor()
    // already throws for anything unrecognized (see its own realScan()),
    // caught by the same catch (const std::exception &) below either way.
    auto &cache = LibraryCatalogCache::instance();
    LibraryCatalogCache::StagedTracks read = cache.stagedTracksFor(format.toStdString(), path.toStdString(),
                                                                   LibraryCatalogCache::Detail::Full, progress, cancel);
    if (playlistsUnread != nullptr && !read.enginePlaylistsUnread.empty()) {
        *playlistsUnread = std::move(read.enginePlaylistsUnread);
    }
    return std::move(read.tracks);
}

// What one leg of the scan will announce, from the catalogs' row counts:
// the cache's own passes, then the per-row checks this file runs on top
// (see runScanTask). The Engine leg's "Reading cover images" has no
// cheap count and is left out; a plan short by a few rows costs the bar
// a moment at the end, not a restart.
std::optional<size_t> planLeg(const QString &format, const QString &path,
                              LibraryConsistencyController::ScanDepth depth,
                              const application::CancellationToken &cancel)
{
    LibraryCatalogCache &cache = LibraryCatalogCache::instance();
    const std::string fmt = format.toStdString();
    const std::string at = path.toStdString();
    // Each count is the cache's (see countTracks()): made once per state
    // of the catalog file, so the second and third ask here cost nothing,
    // and only after a look at the token, so a stop waits for one count
    // at most (#58).
    const auto read = cache.plannedUnits(fmt, at, LibraryCatalogCache::Detail::Full, cancel);
    if (!read) {
        return std::nullopt;
    }
    size_t units = *read;
    if (depth == LibraryConsistencyController::Full && format == QStringLiteral("onelibrary")) {
        const auto rows = cache.countTracks(fmt, at, cancel);
        if (!rows) {
            return std::nullopt;
        }
        return units + *rows;  // "Checking OneLibrary cue tables"
    }
    if (depth != LibraryConsistencyController::Full || format != QStringLiteral("engine")) {
        return units;
    }
    const auto rows = cache.countTracks(fmt, at, cancel);
    if (!rows) {
        return std::nullopt;
    }
    units += *rows;  // "Checking cover art"
    units += 1;      // "Counting tracks the player will analyse"
    units += *rows;  // "Checking sample rates"
    return units;
}

// Throws application::OperationCancelled when `cancel` is set between
// two counts.
ScanChainPlan planChain(const QStringList &formats, const QString &rekordboxPath, const QString &enginePath,
                        LibraryConsistencyController::ScanDepth depth, application::CancellationToken cancel)
{
    ScanChainPlan plan;
    plan.formats = formats;
    plan.known = true;
    for (const QString &format : formats) {
        const QString path = format == QStringLiteral("engine") ? enginePath : rekordboxPath;
        const auto units = planLeg(format, path, depth, cancel);
        plan.unitsPerLeg.push_back(units.value_or(0));
        if (!units) {
            plan.known = false;
        }
    }
    return plan;
}

}  // namespace

size_t ScanChainPlan::total() const
{
    size_t sum = 0;
    for (size_t units : unitsPerLeg) {
        sum += units;
    }
    return sum;
}

size_t ScanChainPlan::offsetOf(const QString &format) const
{
    size_t offset = 0;
    for (qsizetype i = 0; i < formats.size() && i < static_cast<qsizetype>(unitsPerLeg.size()); ++i) {
        if (formats[i] == format) {
            return offset;
        }
        offset += unitsPerLeg[static_cast<size_t>(i)];
    }
    return offset;
}

size_t ScanChainPlan::unitsOf(const QString &format) const
{
    for (qsizetype i = 0; i < formats.size() && i < static_cast<qsizetype>(unitsPerLeg.size()); ++i) {
        if (formats[i] == format) {
            return unitsPerLeg[static_cast<size_t>(i)];
        }
    }
    return 0;
}

namespace
{

// How many runScanTask calls are running right now, in any controller.
// Read by the tests that check leaving a page leaves no scan behind.
std::atomic_int &runningScanTasks()
{
    static std::atomic_int running{0};
    return running;
}

// Runs entirely on a background thread (see LibraryConsistencyController::
// scanNextPendingFormat()) - no access to the controller itself. Scans
// exactly one format; the controller chains one of these per present
// catalog to get the progressive, format-at-a-time behavior. playlistName
// empty scans/checks the whole format's library, same as before this
// parameter existed; a real name scopes both the junk-cue list and the
// consistency check to just that playlist's tracks, via domain::TrackScope
// -- same seam SyncController::runAnalyzeTask already uses. `depth`
// CuesOnly stops at the stray-cue finders (see ScanDepth).
//
// `chain` is the whole scan's plan (ScanChainPlan): empty on the first
// leg, which counts it here, on this thread, and hands it back in the
// result; the legs after it get it from the controller and continue the
// one bar at their own offset. `chainFormats`, `rekordboxPath` and
// `enginePath` are for that count.
// Holds back each repair OneLibrary would refuse (#444): one that takes a
// broken row out of OneLibrary, by path from a rekordbox repair or by id from
// a OneLibrary one, while OneLibrary's entry of the copy to keep is missing,
// belongs to another file or cannot be read. Such a repair becomes Held, its
// reason on its row, and Repair All leaves it. The save asks again.
void holdRepairsOneLibraryRefuses(std::vector<domain::LibraryConsistencyIssue> &issues, const QString &format,
                                  const QString &path)
{
    using Kept = infrastructure::onelibrary::KeptRowInPlus;
    if (format != QLatin1String("rekordbox") && format != QLatin1String("onelibrary")) {
        return;
    }
    const std::string root = path.toStdString();
    std::optional<bool> there;
    // On a copy of the database, read-only: the scan leaves the stick as it
    // was, also while a backup holds it.
    std::unique_ptr<infrastructure::onelibrary::OneLibraryCueWriter> plus;
    // Why keeping `keep` would be held back, empty where it would not.
    const auto whyHeld = [&](const domain::LibraryConsistencyIssue &issue, const std::string &keep) -> std::string {
        if (keep.empty()) {
            return {};
        }
        Kept answer = Kept::Fine;
        try {
            if (!plus) {
                plus = infrastructure::onelibrary::OneLibraryCueWriter::lookingAt(root);
            }
            for (const auto &broken : issue.brokenGroup) {
                if (format == QLatin1String("rekordbox")) {
                    if (broken.filePath.empty()) {
                        continue;
                    }
                    answer = plus->keptRowFor(broken.filePath, keep);
                } else {
                    answer = plus->keptRowForId(std::stoll(broken.sourceId), keep);
                }
                if (keptRowInPlusHolds(answer)) {
                    break;
                }
            }
        } catch (const std::exception &) {
            answer = Kept::CannotTell;  // the database did not open
        }
        if (!keptRowInPlusHolds(answer)) {
            return {};
        }
        return (keptRowInPlusProblem(answer)
                + QStringLiteral(", so removing the broken rows could lose the track there. ")
                + keptRowInPlusRemedy(answer, true))
            .toStdString();
    };
    for (auto &issue : issues) {
        // Every copy the person could choose is asked about here, so that
        // choosing one never opens the database (#449).
        const bool choice = issue.copies.size() > 1;
        const bool repair = issue.kind == domain::LibraryConsistencyIssue::Kind::Repairable && issue.survivor;
        if (!choice && !repair) {
            continue;
        }
        if (!there) {
            there = infrastructure::onelibrary::OneLibraryCueWriter::existsFor(root);
        }
        if (!*there) {
            return;
        }
        std::string held;
        if (choice) {
            issue.copiesHeldBack.clear();
            for (const auto &copy : issue.copies) {
                issue.copiesHeldBack.push_back(whyHeld(issue, copy.front().filePath));
                if (repair && copy.front().sourceId == issue.survivor->sourceId) {
                    held = issue.copiesHeldBack.back();
                }
            }
        } else {
            held = whyHeld(issue, issue.survivor->filePath);
        }
        if (!held.empty()) {
            issue.kind = domain::LibraryConsistencyIssue::Kind::Held;
            issue.heldBack = held;
        }
    }
}

LibraryConsistencyScanResult runScanTask(QString format, QString path, QString playlistName,
                                          LibraryConsistencyController::ScanDepth depth,
                                          std::shared_ptr<QtProgressReporter> reporter,
                                          application::CancellationToken cancel,
                                          infrastructure::engine::ArtworkSourceByTrackFile artSources,
                                          QString backupDirectory, ScanChainPlan chain, QStringList chainFormats,
                                          QString rekordboxPath, QString enginePath,
                                          std::vector<domain::Track> priorMissing,
                                          std::vector<domain::Track> priorOtherAccentForm,
                                          std::optional<domain::TrackScope> scope)
{
    runningScanTasks().fetch_add(1);
    struct Running
    {
        ~Running() { runningScanTasks().fetch_sub(1); }
    } running;
    LibraryConsistencyScanResult result;
    // One bar for the chain (#58): announced by the first leg with the
    // whole scan's total, continued by the rest from where the leg
    // before left it. Every stretch below, the cache's passes included,
    // lands on it end to end with its own label.
    const bool firstLeg = chain.empty();
    if (firstLeg) {
        try {
            chain = planChain(chainFormats, rekordboxPath, enginePath, depth, cancel);
        } catch (const application::OperationCancelled &) {
            result.cancelled = true;
            return result;
        }
        result.plan = chain;
    }
    const size_t total = chain.known ? chain.total() : 0;
    const bool lastLeg = !chain.formats.isEmpty() && chain.formats.last() == format;
    application::PhasedProgress progress(*reporter, "Checking the library", total, chain.offsetOf(format),
                                         /*announce=*/firstLeg, /*endsOperation=*/lastLeg);
    try {
        std::string enginePlaylistsUnread;
        auto tracks = scanTracks(format, path, progress, cancel, &enginePlaylistsUnread);
        cancel.throwIfCancelled();

        result.playlists.count(tracks);
        if (!playlistName.isEmpty()) {
            if (!scope) {
                scope = domain::TrackScope::playlist(playlistName.toStdString());
            }
            scope->see(tracks);
            result.scope = scope;
            if (scope->ambiguous()) {
                return result;
            }
        }
        const bool full = depth == LibraryConsistencyController::Full;

        if (full && lastLeg) {
            // Playlists across the libraries, once all of them are read.
            // The other catalogs come from the cache the earlier legs
            // filled, so this reads nothing again. Unscoped: a playlist
            // that differs is a fact about the stick, whatever playlist
            // the page is showing.
            try {
                std::vector<domain::PlaylistCatalog> catalogs;
                for (const QString &f : chain.formats) {
                    const QString at = f == QStringLiteral("engine") ? enginePath : rekordboxPath;
                    auto rows = f == format ? tracks
                                            : scanTracks(f, at, application::NullProgressReporter::instance(), cancel,
                                                         &enginePlaylistsUnread);
                    catalogs.push_back({f.toStdString(), std::move(rows)});
                }
                // Every playlist would be called missing in Engine, and each
                // track there one in no playlist (#643).
                if (!enginePlaylistsUnread.empty()) {
                    LibraryCatalogCache::instance().invalidate("engine", enginePath.toStdString());
                    throw std::runtime_error(
                        enginePlaylistsUnreadMessage(enginePlaylistsUnread,
                                                     QStringLiteral("Seabass did not compare the playlists: every one "
                                                                    "would look as if it were missing in Engine"))
                            .toStdString());
                }
                // #361: a "<name> tracks" playlist Seabass made on the
                // Pioneer side holds the own tracks of the Engine playlist
                // "<name>": compared as that playlist, never as one of its
                // own that a repair would make in Engine.
                const std::vector<domain::Track> *engineTracks = nullptr;
                for (const auto &catalog : catalogs) {
                    if (catalog.format == "engine") {
                        engineTracks = &catalog.tracks;
                    }
                }
                // #411: a renamed one Seabass cannot tell is still that
                // playlist is a conflict, in place of the findings for it
                // and for Engine's playlist: nothing is offered there.
                std::vector<domain::UnsureTracksChild> unsure;
                for (auto &catalog : catalogs) {
                    foldPairedTracksChildren(catalog.tracks, catalog.format, rekordboxPath.toStdString(), engineTracks,
                                             enginePath.toStdString(), &unsure);
                }
                // Two files of one path key are two tracks here (#475), and
                // one that cannot be told from another has no key: it is
                // neither added nor taken out. The rows name their files in
                // full, so there is no root to put before them.
                std::vector<std::string> spelled;
                for (const auto &catalog : catalogs) {
                    for (const auto &t : catalog.tracks) {
                        if (t.streamingSource.empty()) {
                            spelled.push_back(t.filePath);
                        }
                    }
                }
                const application::StickTrackKeys trackKeys({}, spelled, {});
                const auto key = [&trackKeys](const std::string &file) {
                    return trackKeys.unsure().empty() || !trackKeys.unsure().contains(application::normalizedPathKey(file))
                               ? trackKeys.keyOf(file)
                               : std::string();
                };
                // The rekordbox playlist's files, for the rule that
                // OneLibrary gains only what rekordbox's copy holds.
                const domain::PlaylistCatalog *rekordbox = nullptr;
                for (const auto &c : catalogs) {
                    if (c.format == "rekordbox") {
                        rekordbox = &c;
                    }
                }
                // Indexed once: spelling every path of three catalogs is
                // the cost here, and doing it per playlist and per
                // library took ten seconds and ignored a stop.
                const domain::PlaylistIndex index(catalogs, [&cancel, &key](const std::string &file) {
                    cancel.throwIfCancelled();
                    return key(file);
                });
                const auto stopBetween = [&cancel]() { cancel.throwIfCancelled(); };
                auto differences = domain::findPlaylistDifferences(index, stopBetween);
                std::map<std::string, QString> heldBy;
                // Each library's playlist tree, read only when a repair
                // would create a playlist somewhere (#327).
                std::map<std::string, PlaylistPathsRead> trees;
                // What the conflicts say to do, and what waits for them, goes
                // by what every library has.
                const bool accents = std::any_of(differences.begin(), differences.end(), [](const auto &d) { return holdsAccents(d.name); });
                std::error_code pairsUnknown;
                const bool pairs = !differences.empty() && !rekordboxPath.isEmpty()
                    && std::filesystem::exists(
                        infrastructure::paths::stickPlaylistTracksChildren(pathFromUtf8(
                            infrastructure::paths::normalStickRootForCatalogPath(rekordboxPath.toStdString()))),
                        pairsUnknown);
                const PairedPlaylists stick = unsure.empty() && !accents && !pairs
                                                  ? PairedPlaylists{}
                                                  : PairedPlaylists::read(rekordboxPath, enginePath);
                heldBy = tracksChildrenFurtherDown(stick);
                for (const TracksChildConflict &conflict : tracksChildConflicts(unsure, stick)) {
                    for (const auto &path : conflict.holds) {
                        heldBy[path] = QStringLiteral("Seabass cannot make the libraries match here yet: the conflict for "
                                                      "\"%1\" is about \"%2\" too. Settle that one first, "
                                                      "then check the library again.")
                                           .arg(QString::fromStdString(conflict.enginePath), QString::fromStdString(path));
                    }
                    std::erase_if(differences, [&](const auto &d) { return conflict.covers.contains(d.name); });
                    PlaylistFinding finding;
                    finding.difference.name = conflict.enginePath;
                    finding.conflict = conflict.text;
                    result.playlistFindings.push_back(std::move(finding));
                }
                // #421: one playlist, in another folder in some libraries.
                // One row, in place of those that would call it missing
                // where it is and make it a second time.
                std::vector<PlaylistApart> apart;
                for (MovedPlaylist &playlist : movedPlaylists(catalogs, rekordboxPath.toStdString(),
                                                              enginePath.toStdString(), unsure, nullptr, &apart)) {
                    const std::string name = SettleMovedPlaylistChange::nameOf(playlist);
                    for (const auto &path : playlist.inside) {
                        heldBy[path] = insideMovedPlaylistText(name);
                    }
                    std::erase_if(differences, [&](const auto &d) { return playlist.paths.contains(d.name); });
                    PlaylistFinding finding;
                    finding.difference.name = name;
                    finding.moved = std::move(playlist);
                    result.playlistFindings.push_back(std::move(finding));
                }
                // #502: one that may be in another place in Engine, or not
                // be the same any more: asked, before anything inside it.
                for (const PlaylistApart &question : apart) {
                    for (const auto &path : question.inside) {
                        heldBy[path] = heldByPlaylistApart(question, path);
                    }
                    std::erase_if(differences, [&](const auto &d) { return question.paths.contains(d.name); });
                    PlaylistFinding finding;
                    finding.difference.name = question.name;
                    finding.conflict = question.text;
                    result.playlistFindings.push_back(std::move(finding));
                }
                // #443: names that look the same and are stored in two
                // ways. One row, in place of two that look the same and would
                // each make the other a second time.
                std::vector<std::string> open;
                for (const auto &d : differences) {
                    if (!heldBy.contains(d.name)) {
                        open.push_back(d.name);
                    }
                }
                for (const AccentConflict &conflict : accentConflicts(open, stick)) {
                    std::erase_if(differences, [&](const auto &d) { return conflict.covers.contains(d.name); });
                    PlaylistFinding finding;
                    finding.difference.name = conflict.path;
                    finding.conflict = conflict.text;
                    result.playlistFindings.push_back(std::move(finding));
                }
                // Read once, and only when there is something to align:
                // the paths several playlists spell in each library.
                const PlaylistTwins twins =
                    differences.empty() ? PlaylistTwins{} : twinnedPlaylistPaths(rekordboxPath, enginePath);
                const auto titlesIn = [&](const std::string &library,
                                          const std::string &name) -> std::vector<std::string> {
                    auto tree = trees.find(library);
                    if (tree == trees.end()) {
                        const QString at = library == "engine" ? enginePath : rekordboxPath;
                        tree = trees.emplace(library, playlistPathsIn(library, at.toStdString())).first;
                        // Unread, no titles follow: say why here, not
                        // later as a save that finds no folder.
                        if (!tree->second.error.empty() && result.playlistsError.empty()) {
                            result.playlistsError = tree->second.error;
                        }
                    }
                    const std::vector<std::string> *found = nullptr;
                    for (const auto &node : tree->second.nodes) {
                        if (node.path == name) {
                            if (found != nullptr) {
                                return {};  // twins: no one node to follow
                            }
                            found = &node.titles;
                        }
                    }
                    return found != nullptr ? *found : std::vector<std::string>{};
                };
                // Engine's playlist nodes, read once and only when a
                // twinned path needs one.
                std::optional<std::vector<domain::EnginePlaylistInfo>> engineNodes;
                // The alignments from the one Engine playlist `titles`
                // name, when they name exactly one and its tracks carry its
                // id: the index keys members by path, so two Engine
                // playlists that spell it would be merged (#324). Without
                // that the plan stays the union and the twins still refuse.
                const auto planFromOneEngineList = [&](const domain::PlaylistDifference &difference,
                                                       const std::string &reference,
                                                       const std::vector<std::string> &titles)
                    -> std::optional<std::pair<std::vector<domain::PlaylistAlignment>, std::int64_t>> {
                    if (titles.empty() || reference == "engine" || enginePath.isEmpty()) {
                        return std::nullopt;
                    }
                    try {
                        if (!engineNodes) {
                            engineNodes = infrastructure::engine::listEnginePlaylists(enginePath.toStdString());
                        }
                    } catch (const std::exception &) {
                        return std::nullopt;
                    }
                    const std::int64_t id = domain::engineIdNamedBy(*engineNodes, titles);
                    if (id == 0) {
                        return std::nullopt;
                    }
                    auto alignments = domain::alignFromOneEnginePlaylist(
                        catalogs, difference, reference, id, [&cancel, &key](const std::string &file) {
                            cancel.throwIfCancelled();
                            return key(file);
                        });
                    if (!alignments) {
                        return std::nullopt;
                    }
                    return std::pair{std::move(*alignments), id};
                };
                for (auto &difference : differences) {
                    cancel.throwIfCancelled();
                    PlaylistFinding finding;
                    if (const auto held = heldBy.find(difference.name); held != heldBy.end()) {
                        finding.heldBy = held->second;
                    }
                    if (const auto twin = twins.find(difference.name); twin != twins.end()) {
                        finding.twinsAtScan = twin->second;
                    }
                    std::set<std::string> inRekordbox;
                    if (rekordbox != nullptr) {
                        for (const auto &t : rekordbox->tracks) {
                            for (const auto &m : t.playlists) {
                                if (m.name == difference.name && !t.filePath.empty()) {  // path-ok: two of this path are refused at Save
                                    inRekordbox.insert(key(t.filePath));
                                }
                            }
                        }
                    }
                    for (const auto &side : difference.sides) {
                        if (!side.hasPlaylist) {
                            continue;
                        }
                        int leftOut = 0;
                        std::vector<domain::PlaylistAlignment> kept;
                        auto alignments = domain::alignTo(difference, side.format, index);
                        std::vector<std::string> engineTitles;
                        if (finding.twinsAtScan.contains("engine") && finding.twinsAtScan.at("engine") > 1) {
                            engineTitles = titlesIn(side.format, difference.name);
                            if (auto one = planFromOneEngineList(difference, side.format, engineTitles)) {
                                alignments = std::move(one->first);
                                finding.enginePlannedById[side.format] = one->second;
                            } else {
                                engineTitles.clear();
                            }
                        }
                        // What rekordbox's copy will hold after this repair:
                        // what it holds, and what the repair adds to it
                        // (export.pdb takes appended entries since #62).
                        std::set<std::string> rekordboxAfter = inRekordbox;
                        for (const auto &a : alignments) {
                            if (a.format == "rekordbox") {
                                for (const auto &t : a.add) {
                                    rekordboxAfter.insert(key(t.filePath));
                                }
                            }
                        }
                        for (auto alignment : alignments) {
                            if (alignment.format == "onelibrary" && rekordbox != nullptr) {
                                // OneLibrary gains only what rekordbox's
                                // copy holds, so the two stay one library.
                                // A dropped addition takes the old copy it
                                // would have replaced with it: removing
                                // that alone would drop the song.
                                std::vector<domain::Track> allowed;
                                for (auto &t : alignment.add) {
                                    if (rekordboxAfter.contains(key(t.filePath))) {
                                        allowed.push_back(std::move(t));
                                        continue;
                                    }
                                    ++leftOut;
                                    const auto paired = std::find_if(
                                        alignment.remove.begin(), alignment.remove.end(),
                                        [&](const domain::Track &old) { return domain::sameSong(old, t); });
                                    if (paired != alignment.remove.end()) {
                                        alignment.remove.erase(paired);
                                        --alignment.replacements;
                                    }
                                }
                                alignment.add = std::move(allowed);
                            }
                            if (!alignment.add.empty() || !alignment.remove.empty()) {
                                kept.push_back(std::move(alignment));
                            }
                        }
                        if (!engineTitles.empty()) {
                            finding.titlesByReference[side.format] = std::move(engineTitles);
                        } else if (!kept.empty()) {
                            // What the save tells the playlist by (#324).
                            auto titles = side.titles.empty() ? titlesIn(side.format, difference.name) : side.titles;
                            if (!titles.empty()) {
                                finding.titlesByReference[side.format] = std::move(titles);
                            }
                        }
                        if (std::any_of(kept.begin(), kept.end(),
                                        [](const auto &a) { return a.create && a.format != "engine"; })) {
                            auto titles = finding.titlesByReference.count(side.format) > 0
                                              ? finding.titlesByReference[side.format]
                                              : titlesIn(side.format, difference.name);
                            // Each library's tree read once: those it creates
                            // in, and Engine's, whose playlist may hold others.
                            for (const auto &a : kept) {
                                titlesIn(a.format, difference.name);
                            }
                            if (!enginePath.isEmpty()) {
                                titlesIn("engine", difference.name);
                            }
                            const auto formats = pioneerTracksChildFormats(kept, titles, trees);
                            if (!formats.empty()) {
                                finding.tracksChildByReference[side.format] = formats;
                            }
                        }
                        finding.byReference[side.format] = std::move(kept);
                        finding.leftOutByReference[side.format] = leftOut;
                    }
                    finding.twoFiles = static_cast<int>(
                        std::count_if(difference.unsurePaths.begin(), difference.unsurePaths.end(),
                                      [&trackKeys](const std::string &file) { return trackKeys.unsureAndAllThere(file); }));
                    finding.difference = std::move(difference);
                    result.playlistFindings.push_back(std::move(finding));
                }
                if (!enginePath.isEmpty()) {
                    result.danglingPlaylistEntries = infrastructure::engine::danglingPlaylistEntries(enginePath.toStdString());
                    result.unresolvedPlaylistEntries =
                        infrastructure::engine::unresolvedPlaylistEntries(enginePath.toStdString());
                }
                result.noPlaylist = application::tracksInNoPlaylist(catalogs, {}, stopBetween);
                result.playlistsChecked = true;
            } catch (const application::OperationCancelled &) {
                throw;
            } catch (const std::exception &e) {
                result.playlistsError = userFacingReadError(QString::fromUtf8(e.what())).toStdString();
            }
        }

        if (full && format == QStringLiteral("onelibrary")) {
            // #57: each row's cue table beside the analysis file its cues
            // came from.
            // One query for every table, compared row by row; planLeg
            // counts the rows.
            progress.start("Checking OneLibrary cue tables", tracks.size());
            try {
                const infrastructure::onelibrary::OneLibraryCueTables tables(path.toStdString());
                size_t done = 0;
                result.cueTables = domain::auditCueTables(tracks, [&](const domain::Track &t) {
                    cancel.throwIfCancelled();
                    progress.tick(++done);
                    return tables.of(std::stoll(t.sourceId));
                });
                result.cueTablesChecked = true;
            } catch (const application::OperationCancelled &) {
                throw;
            } catch (const std::exception &e) {
                result.cueTablesError = userFacingReadError(QString::fromUtf8(e.what())).toStdString();
            }
        }

        if (full && format != QStringLiteral("engine")) {
            for (const domain::Track &track : tracks) {
                if (track.cuesDamaged && !track.filePath.empty()) {
                    std::error_code ec;
                    result.damagedAnalysis.push_back({track.filePath, track.title, track.artist,
                                                      std::filesystem::exists(pathFromUtf8(track.filePath), ec)});
                }
            }
        }

        if (full && format == QStringLiteral("rekordbox")) {
            // What this catalog holds per audio file, for the Engine pass
            // that follows: Engine keeps its own copies of the art, so
            // when one of those is lost this is the only source still on
            // the stick.
            for (const domain::Track &track : tracks) {
                if (track.artworkPath.empty() || track.filePath.empty()) {
                    continue;
                }
                result.artSources.emplace(infrastructure::engine::artworkSourceKey(track.filePath),
                                          track.artworkPath);
            }
        }

        if (full && format == QStringLiteral("engine")) {
            // Cover art, checked while this format's library is open
            // anyway: one read of Track/AlbumArt and a stat per image,
            // nothing next to the scan itself.
            // The rescue sources outlive the scan: the repair that
            // follows asks the same object for the bytes, so each
            // backup's library is read once rather than once per cover.
            //
            // Each audit checks the token per row, and the scan checks it
            // between them: the controller's destructor waits for this
            // task, so how quickly a stop lands is how quickly Back leaves.
            result.rescue = std::make_shared<ArtworkRescueSources>(
                backupDirectory.toStdString(),
                pathToUtf8(pathFromQString(path).parent_path()));
            result.artwork = infrastructure::engine::auditArtwork(path.toStdString(), artSources,
                                                                  result.rescue->probe(), cancel, progress);
            result.artwork.backupProblem = result.rescue->backupProblem();
            cancel.throwIfCancelled();
            // The same pass asks each row for its sample rate, and each
            // file whose row cannot say. A library where nothing is
            // missing costs nothing. One where much is costs a file open
            // per row: measured on 50 MP3s, about 0.1 ms each from the page
            // cache and 0.65 ms cold from an SSD, reading 128 KiB and 12
            // read calls per file (see TagLibMetadataProbe). On a USB stick
            // that is minutes for a few thousand rows, which is why the
            // stray-cue pages scan at CuesOnly and never get here.
            // #38: one count query against Track, no file reads, so it
            // costs nothing next to the two audits around it. Reported as
            // one step all the same, so the phase the page shows is this
            // one and not the audit before it.
            progress.start("Counting tracks the player will analyse", 1);
            result.analysisState = infrastructure::engine::auditAnalysisState(path.toStdString());
            progress.tick(1);
            cancel.throwIfCancelled();
            result.sampleRates = infrastructure::engine::auditSampleRates(
                path.toStdString(), [](const std::string &audioFile) -> double {
#ifdef SEABASS_HAVE_TAGLIB
                    infrastructure::audio::TagLibMetadataProbe probe;
                    const auto metadata = probe.read(audioFile);
                    return metadata ? static_cast<double>(metadata->sampleRate) : 0.0;
#else
                    (void)audioFile;
                    return 0.0;
#endif
                },
                cancel, progress);
            cancel.throwIfCancelled();
        }

        if (scope) {
            tracks = domain::filterByScope(tracks, *scope);
        }

        // Junk-cue detection doesn't care about file existence at all,
        // computed on the full (post-scope) track list before the
        // healthy/broken split below moves tracks out of it. Streaming
        // tracks are excluded here too, same "never touch these" policy
        // as every other consistency action in this class (see Track::
        // streamingSource's own doc comment).
        for (auto &issue : domain::JunkCueFinder::find(tracks)) {
            if (issue.track.streamingSource.empty() && !issue.track.cuesDamaged) {
                result.junkCues.push_back(std::move(issue));
            }
        }
        // The other shape of cue nobody set: three or more hot cues
        // crowded into the first two seconds, which is what an earlier
        // write path left behind when it touched one cue list and not
        // the other (#33, #41). They join the same list, because what a
        // user does about one is what they do about the other: look at
        // it, and stage its removal or leave it. Each row carries its own
        // reason, so the page does not have to describe a cue at 1.2 s
        // as being at the start of the track.
        //
        // removableClusterCues() leaves out any the rule above already
        // offered, so the same cue cannot be staged from two rows.
        for (const auto &cluster : domain::ClusteredCueFinder::find(tracks)) {
            if (!cluster.track.streamingSource.empty() || cluster.track.cuesDamaged) {
                continue;
            }
            const std::string reason = "one of " + std::to_string(cluster.cluster.size())
                + " hot cues in the first two seconds, which is not a pattern anyone plays";
            for (const auto &cue : domain::removableClusterCues(cluster)) {
                result.junkCues.push_back(domain::JunkCueIssue{cluster.track, cue, reason});
            }
        }

        if (!full) {
            // The stray-cue pages are done: what follows stats every
            // track's file, one round trip per track on a USB stick, for
            // the missing-file issues those pages never show.
            return result;
        }

        std::vector<domain::Track> healthy;
        std::vector<domain::Track> broken;
        // Neither, and still a copy: a missing row beside one is held (#477).
        std::vector<domain::UnsureTrack> unsure;
        const auto keepUnsure = [&unsure](const domain::Track &t, const std::string &why) {
            unsure.push_back({t, "The copy it could be repaired from may be there, and Seabass cannot be sure of its file, "
                                 "so nothing is removed. " + why + "."});
        };
        infrastructure::paths::FolderNames folders;
        const std::string root = infrastructure::paths::stickRootForCatalogPath(pathToUtf8(pathFromQString(path)));
        infrastructure::NameListings namesListed;
        std::set<std::string> named;
        for (const auto &t : tracks) {
            named.insert(infrastructure::paths::spellingBelowStickRoot(root, t.filePath).value_or(t.filePath));
        }
        for (auto &t : tracks) {
            // Streaming tracks (Engine/TIDAL) have no real local file by
            // design, neither healthy nor broken, just not a local-
            // file consistency concern at all. See
            // domain::Track::streamingSource's own doc comment.
            if (!t.streamingSource.empty()) {
                continue;
            }
            // A name this Mac cannot tell from another, or cannot open: no
            // copy to repair from, and no row to repair or remove (#477).
            if (const std::error_code trouble = infrastructure::nameTroubleAt(t.filePath, &namesListed)) {
                result.namesInDoubt.push_back({t.filePath, trouble.message()});
                keepUnsure(t, t.filePath + ": " + trouble.message());
                continue;
            }
            // is_regular_file, via the shared rule: a directory at a
            // track's path exists() but cannot be played, and calling it
            // healthy is how an unreadable file was reported as fine.
            std::string why;
            switch (application::trackFilePresence(t, &why)) {
            case infrastructure::Presence::There:
                // On a Mac the name may open its file and still not be how
                // the stick stores it: no player finds it then (#501).
                if (!infrastructure::paths::storedAccentForm(t.filePath, root, folders).files.empty()) {
                    result.otherAccentForm.push_back(t);
                }
                healthy.push_back(std::move(t));
                break;
            case infrastructure::Presence::NotThere: {
                // A Mac may have written the path as it lists the name, an
                // accent stored another way than on the stick (#501): the
                // file is there, and its row must not go as a missing one's.
                // Not the file another entry names just so: that is its own.
                auto other = infrastructure::paths::otherAccentForms(t.filePath, root, folders);
                std::erase_if(other.files, [&](const std::string &file) {
                    return named.contains(infrastructure::paths::spellingBelowStickRoot(root, file).value_or(file));
                });
                if (!other.files.empty()) {
                    keepUnsure(t, t.filePath + ": the stick has a file whose name differs only in how an accented letter is "
                                               "written. Settle that name in Library Health first, then scan again");
                    result.otherAccentForm.push_back(std::move(t));
                } else if (other.cannotTell) {
                    result.uncheckedFiles.push_back({t.filePath, "a folder on the way could not be read"});
                    keepUnsure(t, t.filePath + ": a folder on the way could not be read. Check the stick, then scan again");
                } else {
                    broken.push_back(std::move(t));
                }
                break;
            }
            case infrastructure::Presence::CannotTell:
                // Neither a copy to repair from nor a row to remove.
                if (t.pathUnread) {
                    // No path to name it by: the track, and what to do.
                    const std::vector<application::CatalogTracks::UnreadPath> one{{t.format, &t}};
                    std::string said = application::unreadPathProblem(one);
                    said.front() = 'T';
                    result.unreadEntries.push_back(
                        {t.format + "/" + t.sourceId, said + ". " + application::unreadPathRemedy(one)});
                    keepUnsure(t, said);
                } else {
                    result.uncheckedFiles.push_back({t.filePath, why});
                    keepUnsure(t, t.filePath + ": " + why + ". Check the stick, then scan again");
                }
                break;
            }
        }
        result.issues = domain::LibraryConsistencyChecker::check(
            healthy, broken, [](const std::string &file) { return application::normalizedPathKey(file); }, unsure);
        holdRepairsOneLibraryRefuses(result.issues, format, path);

        // Every catalog's rows, unscoped, from the cache the legs filled: a
        // file is unreferenced only when no row anywhere names it, whatever
        // playlist the page is showing.
        const auto everyLibrary = [&] {
            application::CatalogTracks catalogs;
            for (const QString &f : chain.formats) {
                const QString at = f == QStringLiteral("engine") ? enginePath : rekordboxPath;
                auto rows = scanTracks(f, at, application::NullProgressReporter::instance(), cancel);
                if (f == QStringLiteral("rekordbox")) {
                    catalogs.rekordbox = std::move(rows);
                } else if (f == QStringLiteral("engine")) {
                    catalogs.engine = std::move(rows);
                } else {
                    catalogs.oneLibrary = std::move(rows);
                }
            }
            return catalogs;
        };
        if (lastLeg) {
            std::vector<domain::Track> otherForm = std::move(priorOtherAccentForm);
            otherForm.insert(otherForm.end(), result.otherAccentForm.begin(), result.otherAccentForm.end());
            if (!otherForm.empty()) {
                try {
                    result.accentNames = application::findAccentRespellings(
                        otherForm, everyLibrary(), root, [&cancel](const std::string &file) -> std::optional<application::FileMetadata> {
                            cancel.throwIfCancelled();
#ifdef SEABASS_HAVE_TAGLIB
                            return infrastructure::audio::TagLibMetadataProbe().read(file);
#else
                            (void)file;
                            return std::nullopt;
#endif
                        });
                } catch (const application::OperationCancelled &) {
                    throw;
                } catch (const std::exception &e) {
                    result.accentNamesError = userFacingReadError(QString::fromUtf8(e.what())).toStdString();
                }
            }
            // #551: analysis files outside the folder their track's path
            // gives. Rows and paths only: no analysis file is opened.
            if (!rekordboxPath.isEmpty()) {
                try {
                    const application::CatalogTracks catalogs = everyLibrary();
                    std::set<std::uint32_t> fromCollection;
                    const std::string pioneer = rekordboxPath.toStdString();
                    if (std::filesystem::exists(pathFromUtf8(pioneer) / "rekordbox" / "export.pdb")) {
                        fromCollection = infrastructure::rekordbox::trackIdsFromRekordboxCollection(pioneer);
                    }
                    result.misplacedAnalysis = findMisplacedAnalysis(root, catalogs.rekordbox.value_or(std::vector<domain::Track>{}),
                                                                    catalogs.oneLibrary.value_or(std::vector<domain::Track>{}), fromCollection);
                    result.analysisFoldersChecked = true;
                } catch (const application::OperationCancelled &) {
                    throw;
                } catch (const std::exception &e) {
                    result.analysisFolderError = userFacingReadError(QString::fromUtf8(e.what())).toStdString();
                }
            }
            // #103: the rows every leg found missing (the earlier legs'
            // came with the request, this leg's are above), beside the
            // audio files no catalog names. The stick is walked only
            // when something is missing: a library with every file in
            // place pays nothing here.
            try {
                std::vector<domain::Track> missing = std::move(priorMissing);
                for (const auto &issue : result.issues) {
                    if (issue.kind != domain::LibraryConsistencyIssue::Kind::Missing) {
                        continue;
                    }
                    missing.insert(missing.end(), issue.brokenGroup.begin(), issue.brokenGroup.end());
                }
                std::vector<MovedFileEntry> entries;
                if (!missing.empty()) {
                    const application::CatalogTracks catalogs = everyLibrary();
                    // A row whose path could not be read may name any of
                    // the files that look unnamed: none is offered.
                    if (const auto unread = catalogs.unreadPaths(); !unread.empty()) {
                        std::string said = application::unreadPathProblem(unread);
                        said.front() = 'T';
                        result.movedFilesError = said + ", so which files are still in use is unknown. No moved files "
                                                        "are offered. "
                            + application::unreadPathRemedy(unread) + ", then scan again.";
                    } else {
                        const std::string stickRoot =
                            infrastructure::paths::stickRootForCatalogPath(pathToUtf8(pathFromQString(path)));
                        progress.start("Looking for the files of missing tracks", 1);
                        // Follow: in a library whose Contents is a link every
                        // row already names its file through it, so refusing
                        // the link would only find nothing. What is found is
                        // offered two ways: pointing the rows at the file
                        // (a catalog write, nothing on disk moves), and
                        // moving the file back where the rows expect it.
                        // Moving back renames and may make a folder, so it
                        // refuses a file or folder that is not the stick's
                        // own (RelocateMovedFileChange). Nothing here deletes;
                        // a deletion goes through the pending-deletion
                        // applier, which refuses a file reached through a link.
                        const auto walk = infrastructure::cleanup::walkAudioFiles(
                            pathToUtf8(pathFromUtf8(stickRoot) / "Contents"), cancel,
                            infrastructure::cleanup::LinkedRoot::Follow);
                        progress.tick(1);
                        const auto unreferenced = application::findUnreferencedFiles(walk.files, catalogs);
                        std::vector<domain::Track> files;
                        if (unreferenced.usable) {
                            // Each stray file as a Track: its name and size
                            // for every file, its tags where they can be
                            // read (cached on the stick, as Clean Up's scan
                            // caches them), so a file whose tags cannot be
                            // read is still found by its name.
                            infrastructure::local::MetadataCache cache(stickRoot);
    #ifdef SEABASS_HAVE_TAGLIB
                            infrastructure::audio::TagLibMetadataProbe probe;
    #else
                            application::NullTrackMetadataProbe probe;
    #endif
                            progress.start("Reading the files no library names", unreferenced.unreferenced.size());
                            size_t done = 0;
                            for (const auto &file : unreferenced.unreferenced) {
                                cancel.throwIfCancelled();
                                auto read = application::unreferencedFilesAsTracks({file}, probe, &cache, cancel);
                                if (!read.empty()) {
                                    files.push_back(std::move(read.front()));
                                } else {
                                    domain::Track bare;
                                    bare.format = "disk";
                                    bare.isUnreferenced = true;
                                    bare.sourceId = file.filePath;
                                    bare.filePath = file.filePath;
                                    bare.filename = pathToUtf8(pathFromUtf8(file.filePath).filename());
                                    bare.fileSizeBytes = file.fileSizeBytes;
                                    files.push_back(std::move(bare));
                                }
                                progress.tick(++done);
                            }
                            cache.save();
                        }
                        const auto key = [](const std::string &p) { return application::normalizedPathKey(p); };
                        for (auto &finding : domain::findMovedFiles(missing, files, key)) {
                            cancel.throwIfCancelled();
                            MovedFileEntry entry;
                            if (const auto *one = finding.only()) {
                                entry.relinkRefusal = relinkRefusalFor(rekordboxPath, finding, one->file.filePath);
                            }
                            entry.finding = std::move(finding);
                            entries.push_back(std::move(entry));
                        }
                    }
                }
                result.movedFiles = std::move(entries);
                result.movedFilesChecked = result.movedFilesError.empty();
            } catch (const application::OperationCancelled &) {
                throw;
            } catch (const std::exception &e) {
                result.movedFilesError = userFacingReadError(QString::fromUtf8(e.what())).toStdString();
            }
            // What interrupted imports left under Contents: read only, a
            // walk of the folder imports copy into. Every leftover is
            // checked again when its removal is saved.
            try {
                const std::string stickRoot =
                    infrastructure::paths::stickRootForCatalogPath(pathToUtf8(pathFromQString(path)));
                if (!stickRoot.empty()) {
                    progress.start("Looking for files an interrupted import left", 1);
                    result.importLeftovers =
                        infrastructure::track_import::findImportLeftovers(pathFromUtf8(stickRoot), cancel);
                    result.importLeftoverStickRoot = stickRoot;
                    result.importLeftoversChecked = true;
                }
            } catch (const application::OperationCancelled &) {
                throw;
            } catch (const std::exception &e) {
                result.importLeftoversError = userFacingReadError(QString::fromUtf8(e.what())).toStdString();
            }
        }
    } catch (const application::OperationCancelled &) {
        result.cancelled = true;
    } catch (const std::exception &e) {
        // A pull says so (#232 S7c).
        result.errorMessage = stickReadError(QString::fromStdString(e.what()), path);
    }
    return result;
}

// An issue's identity across rescans: its format, survivor and broken
// row ids. Also the staged change's key.
}  // namespace

LibraryConsistencyController::LibraryConsistencyController(QObject *parent) : QObject(parent)
{
    connect(&m_repairWatcher, &QFutureWatcher<infrastructure::media::FilesystemRepairResult>::finished, this,
            &LibraryConsistencyController::onFilesystemRepairFinished);
    connect(&m_analysisFolderLookWatcher, &QFutureWatcher<std::map<std::string, AnalysisFolderLook>>::finished, this, [this]() {
        QString thrown;
        std::map<std::string, AnalysisFolderLook> looks = takeResult(m_analysisFolderLookWatcher, &thrown);
        if (!thrown.isEmpty()) {
            // The look only says more of each row; the rows stand without it.
            qWarning() << "analysis folders could not be looked at:" << thrown;
            return;
        }
        // A scan that finished while it ran brought another list: look again.
        const bool everyRow = std::all_of(m_analysisFolders.begin(), m_analysisFolders.end(),
                                          [&](const MisplacedAnalysis &one) { return looks.contains(one.dat); });
        if (!everyRow) {
            if (m_analysisFolderLookWanted) {
                startAnalysisFolderLook();
            }
            return;
        }
        m_analysisFolderLooks = std::move(looks);
        m_analysisFoldersLooked = true;
        emit analysisFoldersChanged();
    });
    connect(&m_troubleWatcher, &QFutureWatcher<QString>::finished, this, [this]() {
        QString thrown;
        const QString trouble = gui::takeResult(m_troubleWatcher, &thrown);
        if (thrown.isEmpty() && trouble != m_stickTrouble) {
            m_stickTrouble = trouble;
            emit stickHealthChanged();
        }
    });
    connect(&m_importStateWatcher, &QFutureWatcher<infrastructure::engine::RekordboxImportState>::finished, this,
            [this]() {
                QString thrown;
                m_importState = gui::takeResult(m_importStateWatcher, &thrown);
                if (!thrown.isEmpty()) {
                    m_importState.error = thrown.toStdString();
                }
                emit importStateChanged();
            });
    connect(&m_deleteLookupWatcher, &QFutureWatcher<PlaylistWhereabouts>::finished, this,
            &LibraryConsistencyController::onDeleteLookupFinished);
    connect(&StickEvents::instance(), &StickEvents::stickGone, this, [this](const QString &mountPoint) {
        const std::string root = mountPoint.toStdString();
        if (application::pathIsAtOrUnder(m_rekordboxPath.toStdString(), root)
            || application::pathIsAtOrUnder(m_enginePath.toStdString(), root)) {
            endStickReads();
        }
    });
    // Where this computer keeps full stick backups: read once, the same
    // way and from the same key AppSettingsController writes it, so a
    // cover lost from the stick can be looked for in them.
    QSettings settings = openSeabassSettings();
    m_backupDirectory = settings.value(QStringLiteral("stickBackupDirectory"),
                                       AppSettingsController::defaultStickBackupDirectory())
                            .toString();
}

// Leaving a page destroys its controller, and nothing this controller
// started may outlive it.
//
// A scan is stopped and waited for. Left running, it kept the Engine
// database and export.pdb open for a page that had gone: an eject
// straight after met "device busy", a save on another page met a
// database still being read, and coming back started a second scan
// alongside the first. Every leg checks the token at row grain (the
// catalog readers, each Engine audit), so
// the wait is the time to the next row, not the rest of the scan. The one
// step it cannot cut short is OneLibrary's key derivation on open, a
// single SQLCipher call of about 0.13 s. tst_ScanLifetime measures it.
//
// The filesystem repair is this controller's one write of its own (the
// fixes it stages are written by the edit session, which outlives it).
// It unmounts, checks and remounts the stick, and cannot be cancelled,
// so it is waited for to the end: abandoned, the stick would come back
// with nobody here to read how it went or to rescan it. The page that
// starts it keeps Back disabled while it runs, so this wait is for the
// window closing under it.
LibraryConsistencyController::~LibraryConsistencyController()
{
    // The scan is m_scan's: cancelled and let go. The repair is a write,
    // and is waited for.
    m_pendingScanFormats.clear();
    endStickReads();
    awaitQuietly(m_repairWatcher);
    awaitQuietly(m_troubleWatcher);
    awaitQuietly(m_importStateWatcher);
    awaitQuietly(m_deleteLookupWatcher);
    awaitQuietly(m_analysisFolderLookWatcher);
}

void LibraryConsistencyController::forgetPlaylistTitlesForTesting(const QString &playlist, const QString &reference)
{
    for (auto &f : m_playlistFindings) {
        if (f.difference.name == playlist.toStdString()) {
            f.titlesByReference.erase(reference.toStdString());
        }
    }
}

QStringList LibraryConsistencyController::playlistTitlesForTesting(const QString &playlist,
                                                                   const QString &reference) const
{
    QStringList out;
    for (const auto &f : m_playlistFindings) {
        if (f.difference.name != playlist.toStdString()) {
            continue;
        }
        const auto titles = f.titlesByReference.find(reference.toStdString());
        if (titles != f.titlesByReference.end()) {
            for (const auto &t : titles->second) {
                out << QString::fromStdString(t);
            }
        }
    }
    return out;
}

void LibraryConsistencyController::endStickReads()
{
    m_stickReads.cancel();
    m_stickReads = application::CancellationToken();
}

int LibraryConsistencyController::runningScanTasksForTesting()
{
    return runningScanTasks().load();
}

void LibraryConsistencyController::setMovedFilesForTesting(const QString &rekordboxPath, const QString &enginePath,
                                                           std::vector<MovedFileEntry> entries)
{
    m_rekordboxPath = rekordboxPath;
    m_enginePath = enginePath;
    m_movedFiles = std::move(entries);
    m_movedFilesChecked = true;
    m_movedFilesError.clear();
    emit movedFilesChanged();
}

std::shared_ptr<QtProgressReporter> LibraryConsistencyController::makeReporter()
{
    // Speaks only for the leg started right after it, while that leg is
    // the one outstanding: a superseded leg reports until it notices.
    auto reporter = makeMainThreadShared<QtProgressReporter>();
    const auto current = m_scan.speaksForNext();
    // One announcement for the whole chain, from its first leg; the
    // phases name the stretch, and the count only ever goes up.
    connect(reporter.get(), &QtProgressReporter::started, this, [this, current](const QString &, int total) {
        if (current()) {
            setScanProgress(0, total);
        }
    });
    connect(reporter.get(), &QtProgressReporter::phaseChanged, this, [this, current](const QString &label) {
        if (current()) {
            setScanPhase(label);
        }
    });
    connect(reporter.get(), &QtProgressReporter::progressed, this, [this, current](int done) {
        if (current()) {
            setScanProgress(done, m_scanTotal);
        }
    });
    return reporter;
}

QString LibraryConsistencyController::pathForFormat(const QString &format) const
{
    return format == "engine" ? m_enginePath : m_rekordboxPath;
}

int LibraryConsistencyController::artworkImportedCount() const
{
    return static_cast<int>(std::count_if(m_artwork.unreadable.begin(), m_artwork.unreadable.end(),
                                          [](const infrastructure::engine::ArtworkEntry &entry) {
                                              return entry.storage
                                                  == infrastructure::engine::ArtworkStorage::ImportedPath;
                                          }));
}

int LibraryConsistencyController::artworkCoverUnknownCount() const
{
    return static_cast<int>(std::count_if(m_artwork.unreadable.begin(), m_artwork.unreadable.end(),
                                          [](const infrastructure::engine::ArtworkEntry &entry) {
                                              return entry.storage
                                                  == infrastructure::engine::ArtworkStorage::ImportedPathCoverUnknown;
                                          }));
}

int LibraryConsistencyController::artworkOtherCoverCount() const
{
    return static_cast<int>(std::count_if(m_artwork.unreadable.begin(), m_artwork.unreadable.end(),
                                          [](const infrastructure::engine::ArtworkEntry &entry) {
                                              return entry.storage
                                                  == infrastructure::engine::ArtworkStorage::ImportedPathOtherCover;
                                          }));
}

int LibraryConsistencyController::artworkMissingFileCount() const
{
    return static_cast<int>(std::count_if(m_artwork.unreadable.begin(), m_artwork.unreadable.end(),
                                          [](const infrastructure::engine::ArtworkEntry &entry) {
                                              return entry.storage
                                                  == infrastructure::engine::ArtworkStorage::CachedFileMissing;
                                          }));
}

int LibraryConsistencyController::artworkEmptyFileCount() const
{
    return static_cast<int>(std::count_if(m_artwork.unreadable.begin(), m_artwork.unreadable.end(),
                                          [](const infrastructure::engine::ArtworkEntry &entry) {
                                              return entry.storage
                                                  == infrastructure::engine::ArtworkStorage::CachedFileUnreadable;
                                          }));
}

int LibraryConsistencyController::artworkBrokenRowCount() const
{
    return static_cast<int>(std::count_if(m_artwork.unreadable.begin(), m_artwork.unreadable.end(),
                                          [](const infrastructure::engine::ArtworkEntry &entry) {
                                              return entry.storage
                                                  == infrastructure::engine::ArtworkStorage::RowWithoutHash;
                                          }));
}

int LibraryConsistencyController::artworkEmptyInDatabaseCount() const
{
    return static_cast<int>(std::count_if(m_artwork.unreadable.begin(), m_artwork.unreadable.end(),
                                          [](const infrastructure::engine::ArtworkEntry &entry) {
                                              return entry.storage
                                                  == infrastructure::engine::ArtworkStorage::InDatabaseUnreadable;
                                          }));
}

void LibraryConsistencyController::scan(const QString &rekordboxPath, const QString &enginePath,
                                          const QString &playlistName)
{
    startScanChain(rekordboxPath, enginePath, playlistName, false);
}

void LibraryConsistencyController::rescanAfterWrite()
{
    // What a scan still running read is from before the write: this one
    // starts afresh rather than being answered by it. It used to be
    // dropped when a scan was running, with the rescan flag already
    // cleared, and the page showed issues the save had just fixed.
    startScanChain(m_rekordboxPath, m_enginePath, m_currentPlaylistName, true);
}

void LibraryConsistencyController::startScanChain(const QString &rekordboxPath, const QString &enginePath,
                                                  const QString &playlistName, bool restart)
{
    // The depth is part of the request: a Full scan asked for while a
    // CuesOnly one runs is not answered by it.
    const QString scope = rekordboxPath + QLatin1Char('\n') + enginePath + QLatin1Char('\n') + playlistName
        + QLatin1Char('\n') + QString::number(m_scanDepth);
    // The same scope again while it is read: that scan answers it.
    if (!restart && busy() && scope == m_scanScope) {
        return;
    }
    m_scanScope = scope;
    // Every leg of this chain reads at the depth it was asked for, even if
    // the page changes it before the last leg starts.
    m_chainDepth = m_scanDepth;
    if (rekordboxPath != m_rekordboxPath || enginePath != m_enginePath) {
        endStickReads();
    }
    m_rekordboxPath = rekordboxPath;
    m_enginePath = enginePath;
    m_currentPlaylistName = playlistName;
    // Which stick this scan reads, for certain when the system can tell:
    // the filesystem repair checks the stick at the same path still is
    // this one before it writes (#290).
    m_stickStrongIdAtScan = EditSessionRegistry::instance()->strongStickIdentityAt(
        EditSessionRegistry::instance()->mountPointForPath(enginePath.isEmpty() ? rekordboxPath : enginePath));
    m_model.clear();
    m_junkCueModel.clear();
    // The cover-art counts belong to the scan that produced them. Left
    // standing, a rescan showed the previous run's headline beside an
    // emptied issue list, and an Engine leg that then errored left those
    // counts on screen for as long as the page lived.
    m_artwork = {};
    m_sampleRates = {};
    m_analysisState = {};
    m_playlistFindings.clear();
    ++m_playlistGeneration;
    m_danglingPlaylistEntries.clear();
    m_unresolvedPlaylistEntries.clear();
    m_playlistsChecked = false;
    m_playlistsError.clear();
    m_noPlaylist = {};
    emit playlistsChanged();
    m_cueTables = {};
    m_cueTablesChecked = false;
    m_cueTablesError.clear();
    m_damagedAnalysis.clear();
    emit damagedAnalysisChanged();
    m_uncheckedFiles.clear();
    m_namesInDoubt.clear();
    m_otherAccentForm.clear();
    m_accentNames.clear();
    m_accentNamesError.clear();
    if (!m_session || !m_session->writing()) {
        if (m_session && !m_stagedAccentNames.empty()) {
            m_session->unstage(RespellAccentsChange::changeId());
        }
        m_stagedAccentNames.clear();
    }
    emit accentNamesChanged();
    m_analysisFolders.clear();
    m_analysisFolderError.clear();
    m_analysisFoldersChecked = false;
    m_analysisFolderLooks.clear();
    m_analysisFoldersLooked = false;
    if (!m_session || !m_session->writing()) {
        if (m_session && !m_stagedAnalysisFolders.empty()) {
            m_session->unstage(analysisFolderChangeId());
        }
        m_stagedAnalysisFolders.clear();
        m_tickedAnalysisFolders.clear();
    }
    emit analysisFoldersChanged();
    m_unreadEntries.clear();
    emit uncheckedFilesChanged();
    m_movedFiles.clear();
    m_movedFilesChecked = false;
    m_movedFilesError.clear();
    // Unstaged like the cue table repair below, and for the same reason:
    // the findings are gone until the scan lists them again.
    if (!m_session || !m_session->writing()) {
        for (const auto &[key, kind] : m_stagedMovedFiles) {
            if (m_session) {
                m_session->unstage("moved-file:" + QString::fromStdString(key));
            }
        }
        m_stagedMovedFiles.clear();
    }
    emit movedFilesChanged();
    m_importLeftovers.clear();
    m_importLeftoversChecked = false;
    m_importLeftoversError.clear();
    if (!m_session || !m_session->writing()) {
        for (const auto &key : m_stagedImportLeftovers) {
            if (m_session) {
                m_session->unstage(removeImportLeftoverChangeId(key));
            }
        }
        m_stagedImportLeftovers.clear();
    }
    emit importLeftoversChanged();
    // Unlike the fixes above, the cue table repair is unstaged here: its
    // rows are gone until the scan lists them again, and a staged repair
    // must never outlive the row it was staged from. Not while a save
    // runs: that save settles it (changeApplied), and clearing the rows
    // here without the change would let the two disagree.
    if (!m_session || !m_session->writing()) {
        if (m_session && !m_stagedCueTables.empty()) {
            m_session->unstage(LevelCueTableChange::idFor());
        }
        m_stagedCueTables.clear();
    }
    emit cueTablesChanged();
    // A sqlite row and 24 bytes of a pdb header: cheap enough to read
    // with the scan rather than behind its own button. Not on this thread,
    // though: it may wait for another thread's recovery of m.db, or copy a
    // pulled stick's m.db aside first.
    m_importState = {};
    emit importStateChanged();
    if (m_chainDepth == Full) {
        m_importStateWatcher.setFuture(
            QtConcurrent::run([engine = m_enginePath.toStdString(), rekordbox = m_rekordboxPath.toStdString(),
                               cancel = m_stickReads]() {
                const application::ReadingFor reading(cancel, "Library Health");
                return infrastructure::engine::readRekordboxImportState(engine, rekordbox);
            }));
    }
    // The staged fill is NOT cleared here, for the same reason the staged
    // artwork is not: a rescan re-reads the library, it does not unstage
    // what someone asked for. Clearing the flag while the change stayed
    // in the session left a fix that could not be taken back and would
    // still be written by Save.
    emit sampleRatesChanged();
    emit analysisStateChanged();
    m_artSources.clear();
    emit artworkChanged();
    const QString stickRoot =
        pathToQString(pathFromQString(m_enginePath.isEmpty() ? m_rekordboxPath : m_enginePath).parent_path());
    const bool wasReadOnly = m_stickReadOnly;
    m_stickReadOnly = !stickRoot.isEmpty()
        && infrastructure::media::isMountedReadOnly(stickRoot.toStdString());
    if (m_stickReadOnly != wasReadOnly) {
        emit stickHealthChanged();
    }
    readStickTrouble(stickRoot);
    // Deliberately NOT clearing m_playlistNames/m_playlistTrackCounts
    // here: this scan() call is itself reachable synchronously from
    // inside PlaylistPickerCombo's own row-delegate onClicked handler
    // (JunkCuePage.qml's onPlaylistPicked calls straight back into
    // scan() before that handler's own next line, popup.close(), runs).
    // Clearing them here used to fire issuesChanged() synchronously mid-
    // click, which re-evaluated JunkCuePage.qml's playlistPickerModel
    // and reset the combo's own popup model out from under the very
    // delegate item whose click handler was still executing -- Quick
    // then crashed on a later frame's polishItems() pass, dereferencing
    // that now-destroyed item (confirmed via gdb: SIGSEGV in
    // QQuickItem::setY -> QQuickWindowPrivate::polishItems(), and the
    // popup visibly failing to close, both symptoms of the corrupted
    // item tree). These two never actually needed clearing mid-page-
    // lifetime anyway: rekordboxPath/enginePath don't change within one
    // page's life, only playlistName does, and a playlist's existence/
    // track count doesn't change from a cue repair -- see this
    // property's own doc comment ("picking one never shrinks the
    // picker's own list of choices"), which this now actually holds
    // for every scan() call, not just the first.
    emit issuesChanged();
    setErrorMessage({});
    setStatusMessage({});
    setScanProgress(0, 0);

    attachSession();
    m_pendingScanFormats.clear();
    if (!rekordboxPath.isEmpty()) {
        m_pendingScanFormats.push_back("rekordbox");
    }
    if (!enginePath.isEmpty()) {
        m_pendingScanFormats.push_back("engine");
    }
    if (!rekordboxPath.isEmpty() &&
        infrastructure::onelibrary::OneLibraryCueWriter::existsFor(rekordboxPath.toStdString())) {
        m_pendingScanFormats.push_back("onelibrary");
    }
    // The chain's bar is counted by its first leg (see runScanTask).
    m_chainPlan = {};
    m_chainScope.reset();
    m_chainFormats.clear();
    for (const QString &format : m_pendingScanFormats) {
        m_chainFormats << format;
    }

    // A scan still running for another scope is superseded by the first
    // leg of this one; its answer, whenever it comes, is dropped.
    scanNextPendingFormat(restart);
}

void LibraryConsistencyController::scanNextPendingFormat(bool restart)
{
    if (m_pendingScanFormats.empty()) {
        setScanningFormat({});
        setScanPhase({});
        return;
    }
    // The bar carries over from the leg before: it is the chain's, and
    // this leg continues it from where that one stopped (#58). The
    // phase does not: the last leg's step would otherwise be shown over
    // this one until its first stretch begins (and for good, when the
    // reader answers from its cache).
    setScanPhase({});
    QString format = m_pendingScanFormats.front();
    m_pendingScanFormats.erase(m_pendingScanFormats.begin());
    setScanningFormat(format);
    const QString path = pathForFormat(format);
    const QString playlist = m_currentPlaylistName;
    const auto artSources = m_artSources;
    const QString backupDirectory = m_backupDirectory;
    const ScanDepth depth = m_chainDepth;
    auto reporter = makeReporter();
    const ScanChainPlan chain = m_chainPlan;
    const QStringList chainFormats = m_chainFormats;
    const QString rekordboxPath = m_rekordboxPath;
    const QString enginePath = m_enginePath;
    // The rows the legs before this one found missing, for the last leg's
    // moved-file check (#103): it pairs them with the stray files once
    // every catalog is read, without stat-ing every track again.
    std::vector<domain::Track> priorMissing;
    if (m_pendingScanFormats.empty()) {
        for (const auto &issue : m_model.issues()) {
            if (issue.kind == domain::LibraryConsistencyIssue::Kind::Missing) {
                priorMissing.insert(priorMissing.end(), issue.brokenGroup.begin(), issue.brokenGroup.end());
            }
        }
    }
    AsyncRequest<LibraryConsistencyScanResult>::Work work =
        [format, path, playlist, depth, reporter, artSources, backupDirectory, chain, chainFormats, rekordboxPath,
         enginePath, priorMissing, priorOtherAccentForm = m_otherAccentForm, scope = m_chainScope](application::CancellationToken cancel) {
            return runScanTask(format, path, playlist, depth, reporter, cancel, artSources, backupDirectory, chain,
                               chainFormats, rekordboxPath, enginePath, priorMissing, priorOtherAccentForm, scope);
        };
    AsyncRequest<LibraryConsistencyScanResult>::Ending ending{
        [this](LibraryConsistencyScanResult &&result) { onScanFinished(std::move(result)); },
        // The read itself failed or its stick went away: the legs still
        // queued would read the same stick, so they go too.
        [this](const QString &message) {
            m_pendingScanFormats.clear();
            setScanningFormat({});
            setScanPhase({});
            setErrorMessage(message);
        },
        [this]() { endScanCancelled(); },
    };
    const QString key = m_scanScope + QLatin1Char('\n') + format;
    const QString stickRoot = stickRootOf(path);
    if (restart) {
        m_scan.restart(key, stickRoot, std::move(work), std::move(ending));
    } else {
        m_scan.start(key, stickRoot, std::move(work), std::move(ending));
    }
}

void LibraryConsistencyController::cancelScan()
{
    if (scanCancellable()) {
        m_scan.cancel();
    }
}

void LibraryConsistencyController::endScanCancelled()
{
    // Whatever earlier formats contributed stays on screen (it is
    // complete for those formats); the rest of the queue is dropped.
    m_pendingScanFormats.clear();
    setScanningFormat({});
    setScanPhase({});
    emit scanCancelled();
}

void LibraryConsistencyController::onScanFinished(LibraryConsistencyScanResult &&result)
{
    if (!result.plan.empty()) {
        m_chainPlan = result.plan;
    }
    if (result.cancelled) {
        endScanCancelled();
        return;
    }
    if (!result.errorMessage.isEmpty()) {
        setErrorMessage(result.errorMessage);
    } else if (result.scope && result.scope->ambiguous()) {
        // What an earlier leg listed is of one of them, and not known to be
        // the one that was meant. The picker keeps every name read so far.
        m_pendingScanFormats.clear();
        m_model.clear();
        m_junkCueModel.clear();
        mergePlaylists(result.playlists);
        m_playlistRefusal = ambiguousPlaylistText(m_currentPlaylistName, *result.scope);
        setErrorMessage(m_playlistRefusal);
        emit issuesChanged();
    } else {
        m_chainScope = std::move(result.scope);
        m_model.appendIssues(std::move(result.issues));
        m_junkCueModel.appendIssues(std::move(result.junkCues));
        if (!result.artSources.empty()) {
            m_artSources = std::move(result.artSources);
        }
        if (result.rescue) {
            m_rescue = result.rescue;
        }
        if (result.artwork.tracksWithArt > 0 || !result.artwork.error.empty()) {
            m_artwork = std::move(result.artwork);
            emit artworkChanged();
        }
        if (result.sampleRates.tracksChecked > 0 || !result.sampleRates.error.empty()) {
            m_sampleRates = std::move(result.sampleRates);
            emit sampleRatesChanged();
        }
        if (result.playlistsChecked || !result.playlistsError.empty()) {
            m_playlistFindings = std::move(result.playlistFindings);
            ++m_playlistGeneration;
            m_danglingPlaylistEntries = std::move(result.danglingPlaylistEntries);
            m_unresolvedPlaylistEntries = std::move(result.unresolvedPlaylistEntries);
            m_playlistsChecked = result.playlistsChecked;
            m_playlistsError = QString::fromStdString(result.playlistsError);
            m_noPlaylist = std::move(result.noPlaylist);
            emit playlistsChanged();
        }
        if (result.cueTablesChecked || !result.cueTablesError.empty()) {
            m_cueTables = std::move(result.cueTables);
            m_cueTablesChecked = result.cueTablesChecked;
            m_cueTablesError = QString::fromStdString(result.cueTablesError);
            emit cueTablesChanged();
        }
        if (!result.damagedAnalysis.empty()) {
            for (DamagedAnalysisTrack &track : result.damagedAnalysis) {
                const std::string key = application::normalizedPathKey(track.filePath);
                m_damagedAnalysis.emplace(key, std::move(track));
            }
            emit damagedAnalysisChanged();
        }
        if (!result.uncheckedFiles.empty()) {
            for (const auto &[file, why] : result.uncheckedFiles) {
                m_uncheckedFiles.emplace(application::normalizedPathKey(file),
                                         QString::fromStdString(file + " (" + why + ")"));
            }
            emit uncheckedFilesChanged();
        }
        if (!result.namesInDoubt.empty()) {
            for (const auto &[file, why] : result.namesInDoubt) {
                m_namesInDoubt.emplace(file, QString::fromStdString(file + ": " + why));
            }
            emit uncheckedFilesChanged();
        }
        if (!result.otherAccentForm.empty()) {
            m_otherAccentForm.insert(m_otherAccentForm.end(), result.otherAccentForm.begin(), result.otherAccentForm.end());
            emit accentNamesChanged();
        }
        if (!result.accentNames.empty() || !result.accentNamesError.empty()) {
            m_accentNames = std::move(result.accentNames);
            m_accentNamesError = QString::fromStdString(result.accentNamesError);
            emit accentNamesChanged();
        }
        if (result.analysisFoldersChecked || !result.analysisFolderError.empty()) {
            m_analysisFolders = std::move(result.misplacedAnalysis);
            m_analysisFoldersChecked = result.analysisFoldersChecked;
            m_analysisFolderError = QString::fromStdString(result.analysisFolderError);
            // Nothing is ticked by a scan: a tick is the staging (#551).
            m_analysisFolderLooks.clear();
            m_analysisFoldersLooked = false;
            emit analysisFoldersChanged();
            if (m_analysisFolderLookWanted) {
                startAnalysisFolderLook();
            }
        }
        if (!result.unreadEntries.empty()) {
            for (const auto &[key, said] : result.unreadEntries) {
                m_unreadEntries.emplace(key, QString::fromStdString(said));
            }
            emit uncheckedFilesChanged();
        }
        if (result.movedFilesChecked || !result.movedFilesError.empty()) {
            m_movedFiles = std::move(result.movedFiles);
            m_movedFilesChecked = result.movedFilesChecked;
            m_movedFilesError = QString::fromStdString(result.movedFilesError);
            emit movedFilesChanged();
        }
        if (result.importLeftoversChecked || !result.importLeftoversError.empty()) {
            m_importLeftovers = std::move(result.importLeftovers);
            m_importLeftoverStickRoot = std::move(result.importLeftoverStickRoot);
            m_importLeftoversChecked = result.importLeftoversChecked;
            m_importLeftoversError = QString::fromStdString(result.importLeftoversError);
            emit importLeftoversChanged();
        }
        // Same rule as the two above: a leg that read nothing must not
        // wipe what a leg that did read left behind. hasColumn is part
        // of the test because an Engine 1.x library legitimately reports
        // zero tracks checked and is still a real answer.
        if (result.analysisState.libraryPresent || result.analysisState.tracksChecked > 0
            || result.analysisState.hasColumn || !result.analysisState.error.empty()) {
            m_analysisState = std::move(result.analysisState);
            emit analysisStateChanged();
        }
        // Rows staged before this rescan keep their mark if they are
        // still listed (the change itself lives in the session).
        for (const auto &[key, info] : m_stagedIssues) {
            int index = indexOfIssueKey(key);
            if (index < 0) {
                index = chooseAsStaged(key);
            }
            if (index >= 0) {
                m_model.setStaged(index, true, info.description);
            }
        }
        // The other library's row of a staged repair's missing file keeps
        // the same copy, as it did before the rescan (#449).
        if (!m_stagedIssues.empty()) {
            const auto others = otherLibraryRows();
            for (std::size_t i = 0; i < m_model.issues().size(); ++i) {
                const auto &issue = m_model.issues()[i];
                if (issue.survivor && m_stagedIssues.count(issueKeyFor(issue)) != 0) {
                    chooseInOtherLibrary(others[i], application::normalizedPathKey(issue.survivor->filePath));
                }
            }
        }
        for (const auto &[key, changeId] : m_stagedJunk) {
            int index = indexOfJunkKey(key);
            if (index >= 0) {
                m_junkCueModel.setStaged(index, true);
            }
        }
        mergePlaylists(result.playlists);
        emit issuesChanged();
    }
    scanNextPendingFormat(false);
}

void LibraryConsistencyController::mergePlaylists(const domain::PlaylistNames &playlists)
{
    m_playlists.merge(playlists);
    listPlaylists(m_playlists, m_playlistNames, m_playlistTrackCounts);
}

int LibraryConsistencyIssueListModel::repairableUnstaged() const
{
    int n = 0;
    for (std::size_t i = 0; i < m_issues.size(); ++i) {
        const bool staged = i < m_stagedDescriptions.size() && !m_stagedDescriptions[i].isEmpty();
        if (!staged && m_issues[i].kind == LibraryConsistencyIssue::Kind::Repairable
            && !changedSinceChosen(static_cast<int>(i))) {
            n++;
        }
    }
    return n;
}

int JunkCueIssueListModel::unstagedCount() const
{
    int n = 0;
    for (std::size_t i = 0; i < m_issues.size(); ++i) {
        if (i >= m_staged.size() || !m_staged[i]) {
            n++;
        }
    }
    return n;
}

int LibraryConsistencyController::repairableCount() const
{
    int n = 0;
    for (const auto &issue : m_model.issues()) {
        if (issue.kind == LibraryConsistencyIssue::Kind::Repairable) {
            n++;
        }
    }
    return n;
}

int LibraryConsistencyController::chooseCount() const
{
    int n = 0;
    for (const auto &issue : m_model.issues()) {
        if (issue.kind == LibraryConsistencyIssue::Kind::ChooseCopy) {
            n++;
        }
    }
    return n;
}

bool LibraryConsistencyController::writing() const
{
    return m_session && m_session->writing();
}

bool LibraryConsistencyController::canUndo() const
{
    return m_session && m_session->canUndo();
}

int LibraryConsistencyController::indexOfIssueKey(const QString &issueKey) const
{
    const auto &issues = m_model.issues();
    for (size_t i = 0; i < issues.size(); ++i) {
        if (issueKeyFor(issues[i]) == issueKey) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// A rescan forgets which copy the person chose: the row is undecided again,
// or back on the copy that was picked for them. The staged repair's key names
// the chosen one, so choose it again.
int LibraryConsistencyController::chooseAsStaged(const QString &issueKey)
{
    const auto &issues = m_model.issues();
    for (size_t i = 0; i < issues.size(); ++i) {
        if (issues[i].copies.size() < 2) {
            continue;
        }
        for (size_t copy = 0; copy < issues[i].copies.size(); ++copy) {
            const domain::Track &keep = issues[i].copies[copy].front();
            // The cheap look first: choosing plans the cues.
            if (!issueKey.startsWith(QString::fromStdString(keep.format + ":" + keep.sourceId + "+"))) {
                continue;
            }
            LibraryConsistencyIssue named;
            named.brokenGroup = issues[i].brokenGroup;
            named.survivor = keep;
            if (issueKeyFor(named) == issueKey) {
                m_model.chooseCopy(static_cast<int>(i), static_cast<int>(copy));
                return static_cast<int>(i);
            }
        }
    }
    return -1;
}

std::vector<std::vector<std::size_t>> LibraryConsistencyController::otherLibraryRows() const
{
    return domain::LibraryConsistencyChecker::otherLibraryRows(
        m_model.issues(), [](const std::string &path) { return application::normalizedPathKey(path); });
}

std::vector<std::pair<int, int>>
LibraryConsistencyController::sameChoiceElsewhere(const std::vector<std::size_t> &others, const std::string &file) const
{
    const auto &issues = m_model.issues();
    std::vector<std::pair<int, int>> out;
    for (const std::size_t other : others) {
        const auto &copies = issues[other].copies;
        for (std::size_t copy = 0; copies.size() > 1 && copy < copies.size(); ++copy) {
            if (application::normalizedPathKey(copies[copy].front().filePath) == file) {
                out.emplace_back(static_cast<int>(other), static_cast<int>(copy));
                break;
            }
        }
    }
    return out;
}

void LibraryConsistencyController::chooseInOtherLibrary(const std::vector<std::size_t> &others, const std::string &file)
{
    for (const auto &[other, copy] : sameChoiceElsewhere(others, file)) {
        if (m_stagedIssues.count(issueKeyFor(m_model.issues()[static_cast<std::size_t>(other)])) == 0) {
            m_model.chooseCopy(other, copy);
        }
    }
}

int LibraryConsistencyController::indexOfJunkKey(const QString &junkKey) const
{
    const auto &issues = m_junkCueModel.issues();
    for (size_t i = 0; i < issues.size(); ++i) {
        if (junkKeyFor(issues[i].track) == junkKey) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void LibraryConsistencyController::attachSession()
{
    auto *registry = EditSessionRegistry::instance();
    const QString &any = m_rekordboxPath.isEmpty() ? m_enginePath : m_rekordboxPath;
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(any));
    if (session != m_session) {
        if (m_session) {
            disconnect(m_session, nullptr, this, nullptr);
            m_model.clearChangedSinceChosen();  // another stick's
        }
        m_session = session;
        // The session may have a save to undo already, one kept from a page
        // since left (#79): its own canUndoChanged went before this listened.
        emit canUndoChanged();
        if (m_session) {
            connect(m_session, &LibraryEditSession::stateChanged, this, &LibraryConsistencyController::writingChanged);
            connect(m_session, &LibraryEditSession::canUndoChanged, this,
                    &LibraryConsistencyController::canUndoChanged);
            connect(m_session, &LibraryEditSession::changeApplied, this, [this](const QString &changeId) {
                if (changeId == QStringLiteral("undo:last-save")) {
                    rescanAfterWrite();
                    return;
                }
                if (changeId == MarkRekordboxImportedChange::idFor()) {
                    m_importMarkStaged = false;
                    m_rescanAfterSave = true;
                    clearStagedStatusIfNothingStaged();
                    emit importStateChanged();
                    return;
                }
                if (auto staged = m_stagedPlaylists.find(changeId); staged != m_stagedPlaylists.end()) {
                    m_stagedPlaylists.erase(staged);
                    m_rescanAfterSave = true;
                    clearStagedStatusIfNothingStaged();
                    emit playlistsChanged();
                    return;
                }
                if (changeId == DeleteTracksChange::idFor()) {
                    m_stagedNoPlaylistFiles.clear();
                    m_rescanAfterSave = true;
                    clearStagedStatusIfNothingStaged();
                    emit playlistsChanged();
                    return;
                }
                if (changeId == LevelCueTableChange::idFor()) {
                    m_stagedCueTables.clear();
                    m_rescanAfterSave = true;
                    clearStagedStatusIfNothingStaged();
                    emit cueTablesChanged();
                    return;
                }
                if (changeId.startsWith(QStringLiteral("import-leftover:"))) {
                    std::erase_if(m_stagedImportLeftovers, [&changeId](const std::string &key) {
                        return removeImportLeftoverChangeId(key) == changeId;
                    });
                    m_rescanAfterSave = true;
                    clearStagedStatusIfNothingStaged();
                    emit importLeftoversChanged();
                    return;
                }
                if (changeId.startsWith(QStringLiteral("moved-file:"))) {
                    m_stagedMovedFiles.erase(changeId.mid(QStringLiteral("moved-file:").size()).toStdString());
                    m_rescanAfterSave = true;
                    clearStagedStatusIfNothingStaged();
                    emit movedFilesChanged();
                    return;
                }
                if (changeId.startsWith(QStringLiteral("library-health:analysis-folder:"))) {
                    m_stagedAnalysisFolders.clear();
                    m_tickedAnalysisFolders.clear();
                    m_rescanAfterSave = true;
                    clearStagedStatusIfNothingStaged();
                    emit analysisFoldersChanged();
                    return;
                }
                if (changeId == RespellAccentsChange::changeId()) {
                    m_stagedAccentNames.clear();
                    m_rescanAfterSave = true;
                    clearStagedStatusIfNothingStaged();
                    emit accentNamesChanged();
                    return;
                }
                if (changeId == RemoveDanglingPlaylistEntriesChange::idFor()) {
                    m_danglingFixStaged = false;
                    m_rescanAfterSave = true;
                    clearStagedStatusIfNothingStaged();
                    emit playlistsChanged();
                    return;
                }
                if (changeId == RepointPlaylistEntriesChange::idFor()) {
                    m_unresolvedFixStaged = false;
                    m_rescanAfterSave = true;
                    clearStagedStatusIfNothingStaged();
                    emit playlistsChanged();
                    return;
                }
                if (auto staged = m_stagedSampleRates.find(changeId); staged != m_stagedSampleRates.end()) {
                    // Counted like the cover art: the numbers come from
                    // the database this just wrote, so they are re-read
                    // once the whole save is done.
                    m_stagedSampleRates.erase(staged);
                    m_sampleRateFillStaged = !m_stagedSampleRates.empty();
                    m_rescanAfterSave = true;
                    clearStagedStatusIfNothingStaged();
                    emit sampleRatesChanged();
                    return;
                }
                if (auto staged = m_stagedArtwork.find(changeId); staged != m_stagedArtwork.end()) {
                    // The counts come from the database this just wrote, so
                    // they are re-read once the whole save is done rather
                    // than guessed at per track.
                    m_stagedArtwork.erase(staged);
                    m_rescanAfterSave = true;
                    clearStagedStatusIfNothingStaged();
                    emit artworkChanged();
                    return;
                }
                for (auto it = m_stagedIssues.begin(); it != m_stagedIssues.end(); ++it) {
                    if (it->second.changeId == changeId) {
                        // A rekordbox repair also writes its cue merge
                        // and row removal into OneLibrary -- no longer
                        // best-effort (2137fcd4: a mirror it cannot
                        // write fails the change), but a mirror write
                        // that DOES land stales an already-listed
                        // OneLibrary issue just the same, in ways only a
                        // fresh check across every format could catch:
                        // re-scan once the save is done (see
                        // saveFinished below).
                        // One the save left alone is still broken, and
                        // worked out from cues that have changed (#425):
                        // looked at again too.
                        if (changeId.startsWith(QStringLiteral("repair:rekordbox:"))
                            || m_session->lastSkippedIds().contains(changeId)) {
                            m_rescanAfterSave = true;
                        }
                        int index = indexOfIssueKey(it->first);
                        m_stagedIssues.erase(it);
                        if (index >= 0) {
                            // Changed on the stick since it was chosen:
                            // known again when it is read below (#425).
                            if (m_session->lastChangedSinceStagedIds().contains(changeId)) {
                                m_model.markChangedSinceChosen(index);
                            }
                            m_model.removeIssueAt(index);
                        }
                        clearStagedStatusIfNothingStaged();
                        emit issuesChanged();
                        return;
                    }
                }
                for (auto it = m_stagedJunk.begin(); it != m_stagedJunk.end(); ++it) {
                    if (it->second == changeId) {
                        // Removing a memory cue at 0:00 can't change file
                        // existence or which broken row matches which
                        // survivor, so the rows just go (a re-scan after
                        // every removal was the entire cost of "removing
                        // stray cues is slow"). Every row of the track:
                        // one row is one cue, one change is one track and
                        // strips all of its stray cues (stageJunkCue marks
                        // them all staged for the same reason). Taking only
                        // the first row out left a track's second cue
                        // listed, unstaged, after the save had written it
                        // off the stick: the list Sebastian saw still full
                        // after Save on 2026-10-17 (TESTSHARK, 409 cues).
                        // One the save skipped may still be there: only a
                        // fresh look tells (#425).
                        if (m_session->lastSkippedIds().contains(changeId)) {
                            m_rescanAfterSave = true;
                        }
                        const QString key = it->first;
                        m_stagedJunk.erase(it);
                        for (int index = indexOfJunkKey(key); index >= 0; index = indexOfJunkKey(key)) {
                            m_junkCueModel.removeAt(index);
                        }
                        clearStagedStatusIfNothingStaged();
                        emit issuesChanged();
                        return;
                    }
                }
            });
            connect(m_session, &LibraryEditSession::saveFinished, this, [this](const QVariantMap &) {
                // A rescan asked for during the save kept the staged rows
                // for the save to settle; whatever it did not apply is
                // still staged, and what it applied went in changeApplied.
                if (!m_stagedCueTables.empty() && !m_session->hasChange(LevelCueTableChange::idFor())) {
                    m_stagedCueTables.clear();
                    emit cueTablesChanged();
                }
                if (std::erase_if(m_stagedMovedFiles, [this](const auto &staged) {
                        return !m_session->hasChange("moved-file:" + QString::fromStdString(staged.first));
                    }) > 0) {
                    emit movedFilesChanged();
                }
                if (!m_stagedAccentNames.empty() && !m_session->hasChange(RespellAccentsChange::changeId())) {
                    m_stagedAccentNames.clear();
                    emit accentNamesChanged();
                }
                if (!m_stagedAnalysisFolders.empty() && !m_session->hasChange(analysisFolderChangeId())) {
                    m_stagedAnalysisFolders.clear();
                    m_tickedAnalysisFolders.clear();
                    emit analysisFoldersChanged();
                }
                if (std::erase_if(m_stagedImportLeftovers, [this](const std::string &key) {
                        return !m_session->hasChange(removeImportLeftoverChangeId(key));
                    }) > 0) {
                    emit importLeftoversChanged();
                }
                if (m_rescanAfterSave) {
                    m_rescanAfterSave = false;
                    rescanAfterWrite();
                }
            });
            connect(m_session, &LibraryEditSession::changesDiscarded, this, [this]() {
                cancelPendingDelete(QString());
                m_stagedIssues.clear();
                m_stagedJunk.clear();
                m_stagedArtwork.clear();
                m_stagedSampleRates.clear();
                m_sampleRateFillStaged = false;
                m_stagedPlaylists.clear();
                m_danglingFixStaged = false;
                m_unresolvedFixStaged = false;
                m_stagedNoPlaylistFiles.clear();
                emit playlistsChanged();
                m_stagedCueTables.clear();
                emit cueTablesChanged();
                m_stagedMovedFiles.clear();
                emit movedFilesChanged();
                m_stagedAccentNames.clear();
                emit accentNamesChanged();
                m_stagedAnalysisFolders.clear();
                m_tickedAnalysisFolders.clear();
                emit analysisFoldersChanged();
                m_stagedImportLeftovers.clear();
                emit importLeftoversChanged();
                m_importMarkStaged = false;
                emit importStateChanged();
                emit sampleRatesChanged();
                m_model.clearStaged();
                m_junkCueModel.clearStaged();
                clearStagedStatusIfNothingStaged();
                emit artworkChanged();
                emit issuesChanged();
            });
        }
    }
    if (m_session) {
        m_session->setLibraryPaths(m_rekordboxPath, m_enginePath);
    }
}

bool LibraryConsistencyController::ensureSessionForStaging()
{
    if (!m_session) {
        attachSession();
        if (!m_session) {
            setErrorMessage("This stick's library could not be identified; nothing was changed.");
            return false;
        }
    }
    if (m_session->writing()) {
        setErrorMessage(m_session->writeRefusalText());
        return false;
    }
    return true;
}

// How many database writes this save may make against `format`'s
// catalog (drives the scratch-copy decision): every listed Repairable
// issue of that format, the most that could be staged.
int LibraryConsistencyController::repairItemCountHint(const QString &format) const
{
    int count = 0;
    for (const auto &issue : m_model.issues()) {
        if (issue.kind == LibraryConsistencyIssue::Kind::Repairable && issueFormat(issue) == format) {
            count += static_cast<int>(issue.brokenGroup.size()) + (issue.survivorCues.empty() ? 0 : 1);
        }
    }
    return count;
}

bool LibraryConsistencyController::stageIssue(int index)
{
    const auto &issues = m_model.issues();
    if (index < 0 || static_cast<size_t>(index) >= issues.size()) {
        return false;
    }
    const auto &issue = issues[static_cast<size_t>(index)];
    QString format = issueFormat(issue);
    std::unique_ptr<PendingChange> change;
    if (issue.kind == LibraryConsistencyIssue::Kind::Repairable) {
        change = std::make_unique<RepairIssueChange>(pathForFormat(format), issue, repairItemCountHint(format));
    } else if (issue.kind == LibraryConsistencyIssue::Kind::Missing && format == "onelibrary") {
        change = std::make_unique<DeleteOrphanChange>(m_rekordboxPath, issue);
    } else {
        return false;
    }
    for (const auto &row : issue.brokenGroup) {
        if (noPlaylistDeleteHolds(application::normalizedPathKey(row.filePath))) {
            setErrorMessage(QStringLiteral("\"%1\" is staged for deletion as a track in no playlist, so it cannot be "
                                           "repaired in the same save. Unstage that delete first, or save it first.")
                                .arg(QString::fromStdString(row.title.empty() ? row.filePath : row.title)));
            return false;
        }
    }
    // The repair moves the broken rows' playlist entries and cues onto the
    // survivor: with the survivor's rows deleted first, it would fail at
    // Save and take the whole save back with it.
    if (issue.survivor && noPlaylistDeleteHolds(application::normalizedPathKey(issue.survivor->filePath))) {
        const auto &survivor = *issue.survivor;
        setErrorMessage(QStringLiteral("\"%1\" is staged for deletion as a track in no playlist, and this repair would "
                                       "move another copy's playlist entries and cues onto it. Unstage that delete "
                                       "first, or save it first.")
                            .arg(QString::fromStdString(survivor.title.empty() ? survivor.filePath : survivor.title)));
        return false;
    }
    const std::string library = issue.brokenGroup.empty() ? std::string() : issue.brokenGroup.front().format;
    std::set<std::string> missing;
    for (const auto &row : issue.brokenGroup) {
        if (!row.filePath.empty()) {
            missing.insert(application::normalizedPathKey(row.filePath));
        }
    }
    const std::string keeps =
        issue.survivor ? application::normalizedPathKey(issue.survivor->filePath) : std::string();
    // rekordbox's repair takes OneLibrary's entry to the copy it keeps too, so
    // the two keep one file where both list the missing one (#449). Asked of
    // what is staged: its row need not be listed.
    for (const auto &[stagedKey, info] : m_stagedIssues) {
        const bool otherOfThePair = (library == "rekordbox" && info.library == "onelibrary")
            || (library == "onelibrary" && info.library == "rekordbox");
        if (!otherOfThePair || keeps.empty() || info.keeps.empty() || info.keeps == keeps) {
            continue;
        }
        if (std::any_of(missing.begin(), missing.end(),
                        [&](const std::string &file) { return info.missing.count(file) != 0; })) {
            const auto &row = issue.brokenGroup.front();
            setErrorMessage(QStringLiteral("\"%1\" is not staged: %2 lists the same missing file, and its repair is "
                                           "staged to keep another copy. Unstage that repair first.")
                                .arg(QString::fromStdString(row.title.empty() ? row.filePath : row.title),
                                     formatLabel(info.library)));
            return false;
        }
    }
    if (!ensureSessionForStaging()) {
        return false;
    }
    QString key = issueKeyFor(issue);
    QString changeId = change->id();
    QString description = change->description();
    if (!m_session->stage(std::move(change))) {
        return false;  // the session reported the lock refusal; the page shows it
    }
    std::set<std::string> files;
    for (const auto &row : issue.brokenGroup) {
        files.insert(application::normalizedPathKey(row.filePath));
    }
    // A repair also changes its survivor's rows: they take the broken rows'
    // playlist entries and cues.
    if (issue.survivor) {
        files.insert(application::normalizedPathKey(issue.survivor->filePath));
    }
    m_stagedIssues[key] = {changeId, description, std::move(files), library, std::move(missing), keeps};
    m_model.forgetChangedSinceChosen(index);
    m_model.setStaged(index, true, description);
    emit issuesChanged();
    return true;
}

std::set<std::string> LibraryConsistencyController::filesWithStagedRowChanges() const
{
    std::set<std::string> keys = m_stagedAccentNames;
    for (const auto &[key, kind] : m_stagedMovedFiles) {
        if (kind == QLatin1String("relink")) {
            keys.insert(key);
        }
    }
    for (const MisplacedAnalysis &one : m_analysisFolders) {
        if (m_stagedAnalysisFolders.contains(one.dat)) {
            keys.insert(application::normalizedPathKey(analysisFolderTrackFile(one)));
        }
    }
    // Kept with the staged change: its row may not be listed, or be listed
    // with another copy, while a rescan runs.
    for (const auto &[key, info] : m_stagedIssues) {
        keys.insert(info.files.begin(), info.files.end());
    }
    return keys;
}

bool LibraryConsistencyController::noPlaylistDeleteHolds(const std::string &fileKey) const
{
    return std::any_of(m_stagedNoPlaylistFiles.begin(), m_stagedNoPlaylistFiles.end(),
                       [&](const std::string &file) { return application::normalizedPathKey(file) == fileKey; });
}

void LibraryConsistencyController::repairAll()
{
    if (busy()) {
        return;
    }
    setErrorMessage({});
    setStatusMessage({});
    int staged = 0;
    // Each refusal says why in errorMessage, and the next overwrites it:
    // keep the first, and say how many were left out.
    int refused = 0;
    QString firstRefusal;
    const size_t count = m_model.issues().size();
    const auto others = otherLibraryRows();
    int apart = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto &issue = m_model.issues()[i];
        if (issue.kind != LibraryConsistencyIssue::Kind::Repairable || m_stagedIssues.count(issueKeyFor(issue))) {
            continue;
        }
        // Changed on the stick since it was chosen: on its own, once it
        // has been looked at (#425).
        if (m_model.changedSinceChosen(static_cast<int>(i))) {
            continue;
        }
        // Nor one whose other library keeps another copy of the missing file,
        // or has yet to be told which: staging it would decide that (#449).
        const std::string keeps = application::normalizedPathKey(issue.survivor->filePath);
        if (std::any_of(others[i].begin(), others[i].end(), [&](std::size_t other) {
                const auto &row = m_model.issues()[other];
                return row.kind == LibraryConsistencyIssue::Kind::ChooseCopy
                    || (row.survivor && application::normalizedPathKey(row.survivor->filePath) != keeps);
            })) {
            apart++;
            continue;
        }
        if (stageIssue(static_cast<int>(i))) {
            staged++;
        } else if (m_session && !m_session->lockHeld()) {
            return;  // refused at the first one; no point trying the rest
        } else {
            refused++;
            if (firstRefusal.isEmpty()) {
                firstRefusal = errorMessage();
            }
        }
    }
    if (refused > 1 && !firstRefusal.isEmpty()) {
        setErrorMessage(QStringLiteral("%1 repairs were not staged. The first of them: %2").arg(refused).arg(firstRefusal));
    }
    const QString apartText = apart == 0 ? QString()
        : apart == 1
        ? QStringLiteral("1 row waits because rekordbox and OneLibrary do not yet keep the same copy of the missing "
                         "file. Choose the same copy in both, or repair just that row.")
        : QStringLiteral("%1 rows wait because rekordbox and OneLibrary do not yet keep the same copy of the missing "
                         "file. Choose the same copy in both, or repair just one of each pair.")
              .arg(apart);
    if (staged == 0 && apart > 0) {
        setStatusMessage(apartText);
    }
    if (staged > 0) {
        // Not staged and not refused: each says why on its row (#444).
        const auto held = std::count_if(m_model.issues().begin(), m_model.issues().end(), [](const auto &issue) {
            return issue.kind == LibraryConsistencyIssue::Kind::Held;
        });
        const int choose = chooseCount();
        const int left = m_model.repairableChangedSinceChosen();
        setStagedStatusMessage(
            QStringLiteral("Staged %1 repair(s). Press Save to write them to the stick.").arg(staged)
            + (held == 0 ? QString()
                         : QStringLiteral(" %1 held back, each row says why.").arg(held))
            + (choose == 0 ? QString()
                           : QStringLiteral(" I left %1 %2 for you, because more than one copy could replace the missing "
                                            "file. Open each one and choose the copy to keep.")
                                 .arg(choose)
                                 .arg(choose == 1 ? QStringLiteral("row") : QStringLiteral("rows")))
            + (apart == 0 ? QString() : QStringLiteral(" ") + apartText)
            + (left == 0   ? QString()
               : left == 1 ? QStringLiteral(" 1 changed on the stick since you chose it. Look at it, then stage it on its own.")
                           : QStringLiteral(" %1 changed on the stick since you chose them. Look at them, then stage each "
                                            "on its own.")
                                 .arg(left)));
    }
}

void LibraryConsistencyController::chooseCopy(int index, int copy)
{
    if (busy() || writing()) {
        return;
    }
    const auto &issues = m_model.issues();
    if (index < 0 || static_cast<size_t>(index) >= issues.size()
        || m_stagedIssues.count(issueKeyFor(issues[static_cast<size_t>(index)])) != 0) {
        return;
    }
    const auto &copies = issues[static_cast<size_t>(index)].copies;
    if (copy < 0 || static_cast<size_t>(copy) >= copies.size()) {
        return;
    }
    setErrorMessage({});
    // rekordbox and OneLibrary list one missing file once each, and both must
    // keep the same copy (#449).
    const std::string file = application::normalizedPathKey(copies[static_cast<size_t>(copy)].front().filePath);
    const auto others = otherLibraryRows()[static_cast<size_t>(index)];
    for (const auto &[other, otherCopy] : sameChoiceElsewhere(others, file)) {
        const auto &row = issues[static_cast<size_t>(other)];
        if (m_stagedIssues.count(issueKeyFor(row)) != 0 && row.survivor
            && application::normalizedPathKey(row.survivor->filePath) != file) {
            setErrorMessage(QStringLiteral("%1 lists the same missing file, and its repair is staged with another "
                                           "copy. Unstage that repair, then choose again.")
                                .arg(formatLabel(row.brokenGroup.front().format)));
            return;
        }
    }
    m_model.chooseCopy(index, copy);
    chooseInOtherLibrary(others, file);
    emit issuesChanged();
}

void LibraryConsistencyController::repairOne(int index)
{
    if (busy()) {
        return;
    }
    setErrorMessage({});
    setStatusMessage({});
    if (!stageIssue(index)) {
        return;
    }
    // rekordbox's repair takes OneLibrary's entry to its copy even where
    // OneLibrary shows another one for the missing file (#449).
    const auto &issues = m_model.issues();
    const auto &issue = issues[static_cast<size_t>(index)];
    if (issueFormat(issue) != QLatin1String("rekordbox") || !issue.survivor) {
        return;
    }
    const std::string keeps = application::normalizedPathKey(issue.survivor->filePath);
    const auto others = otherLibraryRows()[static_cast<size_t>(index)];
    if (std::any_of(others.begin(), others.end(), [&](std::size_t other) {
            const auto &row = issues[other];
            return issueFormat(row) == QLatin1String("onelibrary") && row.kind != LibraryConsistencyIssue::Kind::ChooseCopy
                && row.survivor && application::normalizedPathKey(row.survivor->filePath) != keeps;
        })) {
        setStagedStatusMessage(QStringLiteral("OneLibrary's entry goes to this copy too."));
    }
}

void LibraryConsistencyController::deleteOrphan(int index)
{
    if (busy()) {
        return;
    }
    setErrorMessage({});
    setStatusMessage({});
    stageIssue(index);
}

void LibraryConsistencyController::unstageIssue(int index)
{
    const auto &issues = m_model.issues();
    if (index < 0 || static_cast<size_t>(index) >= issues.size()) {
        return;
    }
    auto it = m_stagedIssues.find(issueKeyFor(issues[static_cast<size_t>(index)]));
    if (it == m_stagedIssues.end()) {
        return;
    }
    if (m_session) {
        m_session->unstage(it->second.changeId);
    }
    m_stagedIssues.erase(it);
    m_model.setStaged(index, false, QString());
    clearStagedStatusIfNothingStaged();
    emit issuesChanged();
}

void LibraryConsistencyController::stageJunkCue(int index)
{
    const auto &issues = m_junkCueModel.issues();
    if (index < 0 || static_cast<size_t>(index) >= issues.size()) {
        return;
    }
    const domain::Track &track = issues[static_cast<size_t>(index)].track;
    if (!ensureSessionForStaging()) {
        return;
    }
    QString key = junkKeyFor(track);
    // Every cue this track has a row for that isJunkCue() cannot see --
    // the clustered hot cues, which sit past the first second. The
    // change strips what it is handed rather than re-deriving it, so a
    // row the user staged cannot survive the rewrite while the counters
    // say it went.
    std::vector<domain::CuePoint> alsoRemove;
    for (const auto &issue : issues) {
        if (junkKeyFor(issue.track) == key && !domain::isJunkCue(issue.cue)) {
            alsoRemove.push_back(issue.cue);
        }
    }
    auto change = std::make_unique<RemoveJunkCueChange>(pathForFormat(QString::fromStdString(track.format)), track,
                                                         std::move(alsoRemove));
    QString changeId = change->id();
    if (!m_session->stage(std::move(change))) {
        return;
    }
    m_stagedJunk[key] = changeId;
    // Every row of that track, not just the one clicked. One row is one
    // CUE, one change is one TRACK, and the change removes every stray
    // cue the track carries (cuesWithoutJunk). Marking only the clicked
    // row left the others reading as unstaged although their cues were
    // going: the list showed work still to do, unstagedJunkCueCount()
    // never reached zero, so the button that goes quiet once it has
    // staged everything it can offer never went quiet, and the staged
    // count below undercounted the cues by one per extra cue on a track.
    for (size_t row = 0; row < issues.size(); ++row) {
        if (junkKeyFor(issues[row].track) == key) {
            m_junkCueModel.setStaged(static_cast<int>(row), true);
        }
    }
    emit issuesChanged();
}

void LibraryConsistencyController::removeJunkCue(int index)
{
    if (busy()) {
        return;
    }
    setErrorMessage({});
    setStatusMessage({});
    stageJunkCue(index);
}

std::set<std::string> LibraryConsistencyController::filesWithClusteredCues() const
{
    std::set<std::string> files;
    for (const auto &issue : m_junkCueModel.issues()) {
        if (!domain::isJunkCue(issue.cue)) {
            files.insert(JunkCueIssueListModel::fileKeyOf(issue.track));
        }
    }
    return files;
}

int LibraryConsistencyController::removeAllCueCount() const
{
    const std::set<std::string> clustered = filesWithClusteredCues();
    const auto &issues = m_junkCueModel.issues();
    int n = 0;
    for (std::size_t i = 0; i < issues.size(); ++i) {
        if (!m_junkCueModel.isStaged(static_cast<int>(i)) && !clustered.count(JunkCueIssueListModel::fileKeyOf(issues[i].track))) {
            ++n;
        }
    }
    return n;
}

int LibraryConsistencyController::removeAllLeavesCueCount() const
{
    return m_junkCueModel.unstagedCount() - removeAllCueCount();
}

void LibraryConsistencyController::removeAllJunkCues()
{
    if (busy()) {
        return;
    }
    setErrorMessage({});
    setStatusMessage({});
    // Two numbers, and the sentence needs the first: cues are what the
    // user is looking at and what Save reports having written, tracks are
    // how the work is carried (one change each). A real stick made the
    // difference visible -- 185 stray cues on 173 tracks -- and the
    // message said 173 while 185 cues went.
    //
    // The cues at 0:00 only, which is what the button says (#447). Hot
    // cues crowded into the first two seconds are a guess at what nobody
    // set, and their track stays whole in the list, in every library, to
    // be staged one by one: one change per track takes all of its rows,
    // so its cues at 0:00 stay with them, and a rekordbox change writes
    // OneLibrary's list too.
    const std::set<std::string> clustered = filesWithClusteredCues();
    int tracksStaged = 0;
    int cuesStaged = 0;
    bool refused = false;
    const size_t count = m_junkCueModel.issues().size();
    for (size_t i = 0; i < count; ++i) {
        const QString key = junkKeyFor(m_junkCueModel.issues()[i].track);
        if (m_stagedJunk.count(key) || clustered.count(JunkCueIssueListModel::fileKeyOf(m_junkCueModel.issues()[i].track))) {
            continue;
        }
        stageJunkCue(static_cast<int>(i));
        if (!m_stagedJunk.count(key)) {
            // Staging was refused (no session, or the lock has gone).
            // Counting it here would report work that is not staged.
            refused = true;
            break;
        }
        tracksStaged++;
        for (size_t row = i; row < count; ++row) {
            if (junkKeyFor(m_junkCueModel.issues()[row].track) == key) {
                cuesStaged++;
            }
        }
        if (m_session && !m_session->lockHeld()) {
            return;
        }
    }
    int leftCues = 0;
    std::set<std::string> leftTracks;
    for (size_t i = 0; i < count; ++i) {
        const domain::Track &track = m_junkCueModel.issues()[i].track;
        const std::string file = JunkCueIssueListModel::fileKeyOf(track);
        if (clustered.count(file) && !m_stagedJunk.count(junkKeyFor(track))) {
            ++leftCues;
            leftTracks.insert(file);
        }
    }
    const QString left = leftCues == 0 ? QString()
        : QStringLiteral("%1 on %2 with hot cues crowded into the first two seconds %3 left in the list, to stage "
                         "one by one.")
              .arg(leftCues == 1 ? QStringLiteral("1 cue") : QStringLiteral("%1 cues").arg(leftCues),
                   leftTracks.size() == 1 ? QStringLiteral("1 track")
                                          : QStringLiteral("%1 tracks").arg(leftTracks.size()),
                   leftCues == 1 ? QStringLiteral("is") : QStringLiteral("are"));
    if (cuesStaged > 0) {
        QString said = QStringLiteral("Staged removing %1 stray cue(s) on %2 track(s). Press Save to write "
                                      "it to the stick.")
                           .arg(cuesStaged)
                           .arg(tracksStaged);
        if (!left.isEmpty()) {
            said += QLatin1Char(' ') + left;
        }
        setStagedStatusMessage(said);
    } else if (!refused && !left.isEmpty()) {
        setStatusMessage(QStringLiteral("Nothing at 0:00 was left to stage. ") + left);
    }
}

namespace
{
std::function<infrastructure::media::FilesystemRepairResult(const std::string &)> &filesystemRepairOverride()
{
    static std::function<infrastructure::media::FilesystemRepairResult(const std::string &)> repair;
    return repair;
}
}  // namespace

void LibraryConsistencyController::setFilesystemRepairForTesting(
    std::function<infrastructure::media::FilesystemRepairResult(const std::string &)> repair)
{
    filesystemRepairOverride() = std::move(repair);
}

void LibraryConsistencyController::readStickTrouble(const QString &stickRoot)
{
    if (stickRoot.isEmpty()) {
        return;
    }
    QString label;
    bool isSdCard = false;
    if (auto *media = qobject_cast<MediaController *>(EditSessionRegistry::instance()->mediaController())) {
        for (const application::DetectedStick &stick : media->sticksModel()->sticks()) {
            if (stick.mounted && qtPathFromUtf8(stick.mountPoint) == stickRoot) {
                label = QString::fromStdString(stick.label);
                isSdCard = stick.isSdCard;
            }
        }
    }
    m_troubleWatcher.setFuture(
        QtConcurrent::run([root = pathToUtf8(pathFromQString(stickRoot)), label = label.toStdString(), isSdCard]() {
            return MediaController::troubleWord(stickTroubleNow(root, label, isSdCard));
        }));
}

void LibraryConsistencyController::repairStickFilesystem()
{
    if (m_repairingFilesystem) {
        return;
    }
    if (busy()) {
        // "Remove Lock" re-runs a refused repair (retryLockedAction);
        // while a scan is running that re-run used to go nowhere without
        // a word.
        setErrorMessage(QStringLiteral("A scan is running. Start the repair once it has finished."));
        return;
    }
    const std::string stickRoot =
        pathToUtf8(pathFromQString(m_enginePath.isEmpty() ? m_rekordboxPath : m_enginePath).parent_path());
    if (stickRoot.empty()) {
        return;
    }
    // The one direct write that went without the hold (#250): the check
    // unmounts the stick and repairs the whole drive, so it must not run
    // beside a save, a recording being kept as FLAC, or another Seabass
    // having the stick open. Same exclusive hold, and the same refusal
    // dialog, as every other direct write. The hold is taken on the
    // library id, not the mount path, so it still names the stick when it
    // comes back under another path, and its cookie lives in local app
    // data, never on the stick, so it neither keeps the stick from being
    // unmounted nor stays behind on it.
    const QString libraryId =
        EditSessionRegistry::instance()->libraryIdForPath(pathToQString(pathFromUtf8(stickRoot)));
    // The write goes to the stick root, and it must still be the one the
    // scan read: another stick mounted at the same path since then is
    // refused, not repaired (#290).
    const QString stickRootPath = pathToQString(pathFromUtf8(stickRoot));
    m_filesystemRepairHold.setActivity(QStringLiteral("repair"));
    if (auto refusal = m_filesystemRepairHold.acquire({libraryId}, QString(), [this] { repairStickFilesystem(); },
                                                      {stickRootPath}, {m_stickStrongIdAtScan},
                                                      DirectWriteHold::Kind::Exclusive)) {
        if (refusal->showsLockedDialog()) {
            emit lockRefused(refusal->holder, m_filesystemRepairHold.refusedLibraryId());
        } else if (refusal->kind == DirectWriteHold::Refusal::Kind::NotTheStick) {
            setErrorMessage(refusal->message);
        }
        // A refusal beside another task of this window has already been
        // said by the registry's directWriteRefused (Main.qml shows it).
        return;
    }
    setErrorMessage({});
    setStatusMessage({});
    m_repairingFilesystem = true;
    m_filesystemMessage.clear();
    emit stickHealthChanged();
    // The check unmounts, repairs and mounts again: minutes on a full
    // stick, and none of it belongs on the UI thread.
    auto repair = filesystemRepairOverride();
    m_repairWatcher.setFuture(QtConcurrent::run([stickRoot, repair]() {
        const auto stick = stickWriteKeyFor(stickRoot, {});
        const auto result = repair ? repair(stickRoot) : infrastructure::media::repairFilesystem(stickRoot);
        if (result.checked && !result.declined) {
            noteStickTrouble(stick, result.repaired ? domain::StickTroubleNote::Event::Repaired
                                                    : domain::StickTroubleNote::Event::RepairFailed);
        }
        return result;
    }));
}

void LibraryConsistencyController::retryLockedAction()
{
    m_filesystemRepairHold.retryLockedAction();
}

void LibraryConsistencyController::onFilesystemRepairFinished()
{
    // The repair is over, however it went: finished, failed or declined,
    // and whether the stick came back, stayed away or under another path.
    // The message goes somewhere. takeResult() without it swallows the
    // exception and hands back a default result -- repaired false,
    // declined false, message empty -- so a repair that THREW came out
    // the other side as setErrorMessage("") and the user was told
    // nothing at all. Every other takeResult in this file passes it;
    // this was the one that did not.
    QString thrown;
    const auto result = gui::takeResult(m_repairWatcher, &thrown);
    // The hold goes now, and not when the page does: it is keyed by the
    // library id, so the unmount did not end it.
    // A declined prompt ran nothing, so the hold lets go without touching
    // the pulled-write mark.
    if (thrown.isEmpty() && result.declined) {
        m_filesystemRepairHold.releaseNothingWritten();
    } else {
        m_filesystemRepairHold.release(thrown.isEmpty() && result.repaired);
    }
    m_repairingFilesystem = false;
    m_filesystemMessage = thrown.isEmpty() ? QString::fromStdString(result.message) : thrown;
    const std::string stickRoot =
        pathToUtf8(pathFromQString(m_enginePath.isEmpty() ? m_rekordboxPath : m_enginePath).parent_path());
    m_stickReadOnly = infrastructure::media::isMountedReadOnly(stickRoot);
    emit stickHealthChanged();
    readStickTrouble(pathToQString(pathFromUtf8(stickRoot)));
    const bool worked = result.repaired && !m_stickReadOnly;
    emit filesystemRepairFinished(worked, result.declined, m_filesystemMessage);
    if (result.declined) {
        return;  // the user said no; not a fault to report as one
    }
    if (worked) {
        setStatusMessage(m_filesystemMessage);
        // Everything found before was found on a stick that could not be
        // written to; read it again now that it can.
        rescanAfterWrite();
    } else {
        setErrorMessage(m_filesystemMessage);
    }
}

void LibraryConsistencyController::repairArtwork()
{
    if (busy() || artworkRepairStaged()) {
        return;
    }
    setErrorMessage({});
    setStatusMessage({});
    std::vector<infrastructure::engine::ArtworkEntry> repairable;
    for (const auto &entry : m_artwork.unreadable) {
        // Whatever the scan found a source for -- art beside it on the
        // stick, the track's own tags, a backup. Filtering on the on-stick
        // file alone made the page promise a count it then refused to act
        // on, which is the one thing a count must never do.
        if (!entry.imageOnStick.empty() || entry.otherSource) {
            repairable.push_back(entry);
        }
    }
    if (repairable.empty()) {
        setErrorMessage(m_artwork.backupProblem.empty()
                            ? QStringLiteral("No copy of these covers was found on this stick, in the tracks "
                                             "themselves, or in a backup, so there is nothing to put back.")
                            : QStringLiteral("No copy of these covers was found. ") + artworkBackupProblem());
        return;
    }
    if (!ensureSessionForStaging()) {
        return;
    }
    // One change per track, the unit the save summary counts and the
    // progress bar ticks. The hint tells the first of them how many are
    // coming, so the whole run goes through one scratch copy of m.db.
    //
    // Staged in one call: a thousand separate stage() calls is quadratic
    // twice over -- a duplicate-id scan per change, and a pendingChanged()
    // per change that has QML rebuild the whole pending-description list
    // for the Save button's tooltip -- which froze the window on one press
    // of a button whose whole job is to be pressed once.
    const int count = static_cast<int>(repairable.size());
    std::vector<std::unique_ptr<PendingChange>> changes;
    changes.reserve(repairable.size());
    std::set<QString> ids;
    for (const auto &entry : repairable) {
        // Only the first declares the database, so the save takes one
        // checkpoint copy of it rather than one per track: see
        // RepairArtworkChange::filesToBackup().
        changes.push_back(
            std::make_unique<RepairArtworkChange>(m_enginePath, entry, count, changes.empty(), m_rescue));
        ids.insert(RepairArtworkChange::idFor(entry.trackId));
    }
    if (!m_session->stageAll(std::move(changes))) {
        return;  // the session reported the refusal; the page shows it
    }
    m_stagedArtwork = std::move(ids);
    emit artworkChanged();
    setStagedStatusMessage(
        QStringLiteral("Staged cover art for %1 track(s). Press Save to write it to the stick.").arg(count));
}

void LibraryConsistencyController::embedPlayerOnlyArtwork()
{
    if (busy() || m_artwork.playerOnly.empty()) {
        return;
    }
    setErrorMessage({});
    setStatusMessage({});
    if (!ensureSessionForStaging()) {
        return;
    }
    // The same change the repair stages, for the same reason it is one
    // call: see repairArtwork(). An entry already staged (the repair ran
    // first) is left to it.
    std::vector<std::unique_ptr<PendingChange>> changes;
    std::set<QString> ids = m_stagedArtwork;
    int added = 0;
    for (const auto &entry : m_artwork.playerOnly) {
        const QString id = RepairArtworkChange::idFor(entry.trackId);
        if (entry.imageOnStick.empty() || ids.contains(id)) {
            continue;
        }
        ++added;
    }
    const int count = added;
    for (const auto &entry : m_artwork.playerOnly) {
        const QString id = RepairArtworkChange::idFor(entry.trackId);
        if (entry.imageOnStick.empty() || ids.contains(id)) {
            continue;
        }
        changes.push_back(std::make_unique<RepairArtworkChange>(m_enginePath, entry, count, changes.empty(), m_rescue));
        ids.insert(id);
    }
    if (changes.empty()) {
        return;
    }
    if (!m_session->stageAll(std::move(changes))) {
        return;
    }
    m_stagedArtwork = std::move(ids);
    emit artworkChanged();
    setStagedStatusMessage(
        QStringLiteral("Staged copying the covers of %1 track(s) into the Engine library. Press Save to write it.")
            .arg(count));
}

void LibraryConsistencyController::fillSampleRates()
{
    if (busy() || m_sampleRateFillStaged) {
        return;
    }
    setErrorMessage({});
    setStatusMessage({});
    std::vector<infrastructure::engine::SampleRateEntry> writable;
    for (const auto &entry : m_sampleRates.missing) {
        if (entry.sampleRateFromFile > 0.0) {
            writable.push_back(entry);
        }
    }
    if (writable.empty()) {
        setErrorMessage("None of these tracks' files could say what sample rate they are, so there is nothing to "
                        "write.");
        return;
    }
    if (!ensureSessionForStaging()) {
        return;
    }
    const int count = static_cast<int>(writable.size());
    // One change per track, the unit the save summary counts and the
    // progress bar ticks, staged in one call for the same reason the
    // artwork repair is: a thousand separate stage() calls is quadratic
    // twice over.
    std::vector<std::unique_ptr<PendingChange>> changes;
    std::set<QString> ids;
    changes.reserve(writable.size());
    for (const auto &entry : writable) {
        changes.push_back(
            std::make_unique<FillSampleRateChange>(m_enginePath, entry, count, changes.empty()));
        ids.insert(FillSampleRateChange::idFor(entry.trackId));
    }
    if (!m_session->stageAll(std::move(changes))) {
        return;  // the session reported the refusal; the page shows it
    }
    m_stagedSampleRates = std::move(ids);
    m_sampleRateFillStaged = true;
    emit sampleRatesChanged();
    setStagedStatusMessage(
        QStringLiteral("Staged the sample rate for %1 track(s). Press Save to write it to the stick.").arg(count));
}

void LibraryConsistencyController::markRekordboxImported()
{
    if (busy() || m_importMarkStaged || !m_importState.playerWillOfferImport()) {
        return;
    }
    setErrorMessage({});
    setStatusMessage({});
    if (!ensureSessionForStaging()) {
        return;
    }
    if (!m_session->stage(
            std::make_unique<MarkRekordboxImportedChange>(m_enginePath, m_importState.librarySequence))) {
        return;  // the session reported the refusal; the page shows it
    }
    m_importMarkStaged = true;
    emit importStateChanged();
    setStagedStatusMessage(
        QStringLiteral("Staged marking this stick's rekordbox library as imported. Press Save to write it."));
}

void LibraryConsistencyController::unstageRekordboxImportMark()
{
    if (!m_importMarkStaged) {
        return;
    }
    if (m_session) {
        m_session->unstage(MarkRekordboxImportedChange::idFor());
    }
    m_importMarkStaged = false;
    emit importStateChanged();
    clearStagedStatusIfNothingStaged();
}

void LibraryConsistencyController::unstageSampleRateFill()
{
    if (!m_sampleRateFillStaged) {
        return;
    }
    if (m_session) {
        QStringList staged;
        for (const QString &id : m_stagedSampleRates) {
            staged << id;
        }
        m_session->unstageAll(staged);
    }
    m_stagedSampleRates.clear();
    m_sampleRateFillStaged = false;
    emit sampleRatesChanged();
    clearStagedStatusIfNothingStaged();
}

namespace
{
QString libraryNameOf(const std::string &format)
{
    if (format == "rekordbox") {
        return QStringLiteral("rekordbox");
    }
    if (format == "onelibrary") {
        return QStringLiteral("OneLibrary");
    }
    return productName(domain::product_names::kEngineDj);
}

// "rekordbox", "rekordbox and Engine DJ", "rekordbox, OneLibrary and Engine DJ".
QString spokenList(const QStringList &items)
{
    if (items.size() < 2) {
        return items.join(QString());
    }
    return items.mid(0, items.size() - 1).join(QStringLiteral(", ")) + QStringLiteral(" and ") + items.last();
}

QStringList titleList(const std::vector<std::string> &titles)
{
    QStringList list;
    for (const auto &title : titles) {
        list << QString::fromStdString(title);
    }
    return list;
}

QStringList titlesOf(const std::vector<domain::Track> &tracks)
{
    QStringList titles;
    for (const auto &t : tracks) {
        const QString title = QString::fromStdString(t.title.empty() ? t.filename : t.title);
        titles << (t.artist.empty() ? title : title + QStringLiteral(", ") + QString::fromStdString(t.artist));
    }
    return titles;
}
}  // namespace

// The libraries whose playlist is another one than `reference`'s that only
// reads the same (#324): following it leaves them alone.
static QStringList leftAloneBy(const domain::PlaylistDifference &difference, const std::string &reference)
{
    QStringList names;
    if (const domain::PlaylistSide *followed = difference.side(reference)) {
        for (const auto &side : difference.sides) {
            if (domain::anotherPlaylist(*followed, side)) {
                names << libraryNameOf(side.format);
            }
        }
    }
    return names;
}

QVariantList LibraryConsistencyController::playlistDifferences() const
{
    QVariantList list;
    for (const auto &finding : m_playlistFindings) {
        const auto &d = finding.difference;
        QVariantMap m;
        m["name"] = QString::fromStdString(d.name);
        m["missingSomewhere"] = d.missingSomewhere();
        m["conflict"] = finding.conflict;
        m["heldBy"] = finding.heldBy;
        m["unsureTracks"] = d.unsureTracks;
        m["twoFiles"] = finding.twoFiles;
        QVariantList sides;
        for (const auto &side : d.sides) {
            QVariantMap sm;
            sm["format"] = QString::fromStdString(side.format);
            sm["library"] = libraryNameOf(side.format);
            sm["hasPlaylist"] = side.hasPlaylist;
            sm["members"] = side.members;
            sm["lacking"] = titlesOf(side.lacking);
            sm["extra"] = titlesOf(side.extra);
            sm["notInEveryLibrary"] = side.notInEveryLibrary;
            sides << sm;
        }
        // Each library's folder for it, and what moving the others there
        // does (#421).
        QVariantList places;
        if (finding.moved) {
            for (const auto &[format, titles] : finding.moved->places) {
                const auto earlier = std::find_if(places.begin(), places.end(), [&, &titles = titles](const QVariant &p) {
                    return p.toMap()["titles"].toStringList() == titleList(titles);
                });
                if (earlier != places.end()) {
                    QVariantMap same = earlier->toMap();
                    same["libraries"] = same["libraries"].toStringList() << libraryNameOf(format);
                    *earlier = same;
                    continue;
                }
                QStringList moves;
                for (const auto &[other, theirs] : finding.moved->places) {
                    if (theirs != titles) {
                        moves << libraryNameOf(other);
                    }
                }
                places << QVariantMap{{"format", QString::fromStdString(format)},
                                      {"libraries", QStringList{libraryNameOf(format)}},
                                      {"titles", titleList(titles)},
                                      {"folder", titleList({titles.begin(), titles.end() - 1}).join(QStringLiteral(" / "))},
                                      {"moves", moves}};
            }
        }
        m["places"] = places;
        m["tracksDiffer"] = finding.moved && finding.moved->tracksDiffer;
        m["sides"] = sides;
        QVariantList references;
        for (const auto &[format, alignments] : finding.byReference) {
            int adds = 0;
            int removes = 0;
            int swaps = 0;
            QStringList creates;
            int createdTracks = 0;
            for (const auto &a : alignments) {
                adds += static_cast<int>(a.add.size());
                removes += static_cast<int>(a.remove.size());
                swaps += a.replacements;
                if (a.create) {
                    creates << libraryNameOf(a.format);
                    createdTracks = std::max(createdTracks, static_cast<int>(a.add.size()));
                }
            }
            const auto left = finding.leftOutByReference.find(format);
            QStringList tracksChildIn;
            if (const auto child = finding.tracksChildByReference.find(format);
                child != finding.tracksChildByReference.end()) {
                for (const auto &library : child->second) {
                    tracksChildIn << libraryNameOf(library);
                }
            }
            references << QVariantMap{{"format", QString::fromStdString(format)},
                                      {"library", libraryNameOf(format)},
                                      {"adds", adds - swaps},
                                      {"removes", removes - swaps},
                                      {"swaps", swaps},
                                      {"leftOut", left == finding.leftOutByReference.end() ? 0 : left->second},
                                      {"leavesAlone", leftAloneBy(d, format)},
                                      {"creates", creates},
                                      {"createdTracks", createdTracks},
                                      {"tracksChildIn", tracksChildIn},
                                      {"tracksChildName",
                                       QString::fromStdString(domain::playlistTracksChildName(
                                           finding.titlesByReference.count(format) > 0
                                                   && !finding.titlesByReference.at(format).empty()
                                               ? finding.titlesByReference.at(format).back()
                                               : d.name))}};
        }
        m["references"] = references;
        auto staged = m_stagedPlaylists.find(AlignPlaylistChange::idFor(d.name));
        if (staged == m_stagedPlaylists.end()) {
            staged = m_stagedPlaylists.find(DeletePlaylistChange::idFor(d.name));
        }
        if (staged == m_stagedPlaylists.end()) {
            staged = m_stagedPlaylists.find(SettleMovedPlaylistChange::idFor(d.name));
        }
        m["staged"] = staged == m_stagedPlaylists.end() ? QString() : staged->second;
        list << m;
    }
    return list;
}

int LibraryConsistencyController::danglingPlaylistEntryCount() const
{
    int count = 0;
    for (const auto &d : m_danglingPlaylistEntries) {
        count += d.entries;
    }
    return count;
}

QVariantList LibraryConsistencyController::danglingPlaylists() const
{
    QVariantList list;
    for (const auto &d : m_danglingPlaylistEntries) {
        list << QVariantMap{{"playlist", QString::fromStdString(d.playlist)}, {"entries", d.entries}};
    }
    return list;
}

int LibraryConsistencyController::unresolvedPlaylistEntryCount() const
{
    int count = 0;
    for (const auto &u : m_unresolvedPlaylistEntries) {
        count += u.entries;
    }
    return count;
}

QVariantList LibraryConsistencyController::unresolvedPlaylists() const
{
    QVariantList list;
    for (const auto &u : m_unresolvedPlaylistEntries) {
        list << QVariantMap{{"playlist", QString::fromStdString(u.playlist)}, {"entries", u.entries}};
    }
    return list;
}

void LibraryConsistencyController::repairUnresolvedPlaylistEntries()
{
    const int count = unresolvedPlaylistEntryCount();
    if (busy() || m_unresolvedFixStaged || count == 0 || m_enginePath.isEmpty()) {
        return;
    }
    setErrorMessage({});
    setStatusMessage({});
    if (!ensureSessionForStaging()) {
        return;
    }
    if (!m_session->stage(std::make_unique<RepointPlaylistEntriesChange>(m_enginePath, count))) {
        return;
    }
    m_unresolvedFixStaged = true;
    emit playlistsChanged();
    setStagedStatusMessage(QStringLiteral("Staged making %1 Engine playlist entr(ies) the player cannot see visible "
                                          "again. Press Save to write it.")
                               .arg(count));
}

void LibraryConsistencyController::unstageUnresolvedPlaylistEntries()
{
    if (!m_unresolvedFixStaged) {
        return;
    }
    if (m_session) {
        m_session->unstage(RepointPlaylistEntriesChange::idFor());
    }
    m_unresolvedFixStaged = false;
    emit playlistsChanged();
    clearStagedStatusIfNothingStaged();
}

void LibraryConsistencyController::alignPlaylist(const QString &playlist, const QString &reference)
{
    if (busy()) {
        return;
    }
    const std::string name = playlist.toStdString();
    const std::string ref = reference.toStdString();
    const PlaylistFinding *finding = nullptr;
    for (const auto &f : m_playlistFindings) {
        if (f.difference.name == name) {
            finding = &f;
        }
    }
    if (finding == nullptr) {
        return;
    }
    if (!finding->conflict.isEmpty()) {
        setErrorMessage(finding->conflict);
        return;
    }
    if (!finding->heldBy.isEmpty()) {
        setErrorMessage(finding->heldBy);
        return;
    }
    if (finding->moved) {
        if (!finding->moved->places.contains(ref)) {
            return;
        }
        setErrorMessage({});
        setStatusMessage({});
        if (!ensureSessionForStaging()) {
            return;
        }
        auto change = std::make_unique<SettleMovedPlaylistChange>(m_rekordboxPath, m_enginePath, *finding->moved, ref);
        const QString id = change->id();
        const QString what = change->description();
        if (!m_session->stage(std::move(change))) {
            emit playlistsChanged();
            return;
        }
        m_stagedPlaylists[id] = reference;
        emit playlistsChanged();
        setStagedStatusMessage(QStringLiteral("Staged: %1. Press Save to write it.").arg(what));
        return;
    }
    const auto alignments = finding->byReference.find(ref);
    if (alignments == finding->byReference.end() || alignments->second.empty()) {
        return;
    }
    setErrorMessage({});
    setStatusMessage({});
    // A create the save would refuse (no titles to tell a folder from a
    // "/" in a name, #324) is refused here, before the save's backups.
    const auto titles = finding->titlesByReference.find(ref);
    const std::vector<std::string> noTitles;
    const std::vector<std::string> &spelled = titles == finding->titlesByReference.end() ? noTitles : titles->second;
    for (const auto &a : alignments->second) {
        if (const std::string refusal = a.create ? createRefusalFor(name, spelled) : std::string(); !refusal.empty()) {
            setErrorMessage(QString::fromStdString(refusal));
            return;
        }
    }
    if (!ensureSessionForStaging()) {
        return;
    }
    const QString id = AlignPlaylistChange::idFor(name);
    // Staged first (it replaces a match staged before): refused, the
    // choice made before, staged or being read, stays as it was.
    auto staged = domain::twinsForStaging(finding->twinsAtScan, finding->enginePlannedById, ref);
    if (!m_session->stage(std::make_unique<AlignPlaylistChange>(
            m_rekordboxPath, m_enginePath, name, ref, alignments->second, 1, std::move(staged.twins),
            spelled, staged.engineId))) {
        emit playlistsChanged();
        return;
    }
    cancelPendingDelete(playlist);
    const QString deleteId = DeletePlaylistChange::idFor(name);
    if (m_stagedPlaylists.erase(deleteId) > 0) {
        m_session->unstage(deleteId);
    }
    m_stagedPlaylists[id] = reference;
    emit playlistsChanged();
    QString status =
        QStringLiteral("Staged matching \"%1\" to %2. Press Save to write it.").arg(playlist, libraryNameOf(ref));
    if (const QStringList others = leftAloneBy(finding->difference, ref); !others.isEmpty()) {
        status += QStringLiteral(" In %1 it is another playlist, with other folders and another name that only read "
                                 "the same, and it stays.")
                      .arg(spokenList(others));
    }
    setStagedStatusMessage(status);
}

// The other resolution of a playlist only some libraries have, beside
// following one of them (Sebastian 2026-10-17: "I wanted to get rid of
// those playlists"): out of every library that has it, through Browse's
// own DeletePlaylistChange, owned by this page's session.
void LibraryConsistencyController::deletePlaylistEverywhere(const QString &playlist)
{
    // One lookup at a time: a second click while one reads is not a
    // second read.
    if (busy() || m_deleteLookupWatcher.isRunning() || !m_deletingPlaylist.isEmpty()) {
        return;
    }
    const std::string name = playlist.toStdString();
    const PlaylistFinding *finding = nullptr;
    for (const auto &f : m_playlistFindings) {
        if (f.difference.name == name) {
            finding = &f;
        }
    }
    if (finding == nullptr) {
        return;
    }
    if (!finding->conflict.isEmpty()) {
        setErrorMessage(finding->conflict);
        return;
    }
    QStringList formats;
    for (const auto &side : finding->difference.sides) {
        if (side.hasPlaylist) {
            formats << QString::fromStdString(side.format);
        }
    }
    // Nor one in different folders (#421): it has no sides, it is moved.
    if (formats.isEmpty()) {
        return;
    }
    setErrorMessage({});
    setStatusMessage({});
    // Where the node at that path is a folder, or a playlist holding
    // others, is read from the stick: export.pdb whole, OneLibrary's
    // database, Engine's twice. Not on this thread.
    m_deleteLookup = {playlist, formats, m_rekordboxPath, m_enginePath, m_playlistGeneration};
    m_deletingPlaylist = playlist;
    emit playlistsChanged();
    m_deleteLookupWatcher.setFuture(
        QtConcurrent::run([rekordboxPath = m_rekordboxPath, enginePath = m_enginePath, name, cancel = m_stickReads]() {
            const application::ReadingFor reading(cancel, "Library Health");
            return playlistWhereabouts(rekordboxPath, enginePath, name);
        }));
}

void LibraryConsistencyController::onDeleteLookupFinished()
{
    const DeleteLookup asked = m_deleteLookup;
    m_deleteLookup = {};
    m_deletingPlaylist.clear();
    QString thrown;
    const PlaylistWhereabouts where = gui::takeResult(m_deleteLookupWatcher, &thrown);
    emit playlistsChanged();
    // A later choice for the playlist, or a discard, came first.
    if (asked.cancelled) {
        return;
    }
    const QString &playlist = asked.playlist;
    // Asked of findings a scan has since cleared or replaced, or of
    // another stick: what it read is no longer about what the page lists.
    if (asked.rekordboxPath != m_rekordboxPath || asked.enginePath != m_enginePath) {
        setStatusMessage(QStringLiteral("\"%1\" is not deleted: another stick was opened while Seabass read it. "
                                        "Choose Delete Playlist again on that stick if you still want it gone.")
                             .arg(playlist));
        return;
    }
    if (asked.generation != m_playlistGeneration) {
        setStatusMessage(QStringLiteral("\"%1\" is not deleted: the stick was checked again while Seabass read it. "
                                        "Choose Delete Playlist again if you still want it gone.")
                             .arg(playlist));
        return;
    }
    const std::string name = playlist.toStdString();
    if (!thrown.isEmpty()) {
        setErrorMessage(QStringLiteral("\"%1\" is not deleted: the stick's playlists could not be read (%2).")
                            .arg(playlist, thrown));
        return;
    }
    const auto spoken = [](const QStringList &list) {
        QStringList names;
        for (const QString &format : list) {
            names << libraryNameOf(format.toStdString());
        }
        return spokenList(names);
    };
    // Not known whether it is a folder there: deleting from the others
    // would be a guess about that one.
    if (!where.unreadable.isEmpty()) {
        setErrorMessage(QStringLiteral("\"%1\" is not deleted: Seabass could not read the playlists of %2 on this "
                                       "stick. Check the stick, then try again.")
                            .arg(playlist, spoken(where.unreadable)));
        return;
    }
    // Save leaves a library alone where the node at that path is a folder,
    // or a playlist holding others (DeletePlaylistChange): not named as
    // deleted from, and said to stay.
    PlaylistWhereabouts listed = where;
    listed.having = asked.formats;
    const PlaylistReach reach = playlistReach(listed, std::nullopt);
    // The findings go by the name alone: two playlists that only read the
    // same are one entry here, and which is meant is not known (#324).
    if (!reach.undecided.isEmpty()) {
        setErrorMessage(QStringLiteral("\"%1\" is not deleted: the playlists of that name in %2 are not all the same "
                                       "one, they only read the same. Delete the one you mean in Browse.")
                            .arg(playlist, spoken(reach.undecided)));
        return;
    }
    const QStringList &deletedFrom = reach.libraries;
    const QStringList &folders = reach.folders;
    const QStringList &holding = reach.holding;
    QStringList stays;
    if (!folders.isEmpty()) {
        stays << QStringLiteral("In %1 it is a folder, not a playlist, and it stays with everything in it.")
                     .arg(spoken(folders));
    }
    if (!holding.isEmpty()) {
        stays << QStringLiteral("In %1 it holds other playlists, and it stays with them. To delete it there, "
                                "delete or move those and Save first.")
                     .arg(spoken(holding));
    }
    if (deletedFrom.isEmpty()) {
        setErrorMessage(QStringLiteral("\"%1\" is not deleted. %2").arg(playlist, stays.join(QLatin1Char(' '))));
        return;
    }
    // Without them Save would delete whatever the path finds by then.
    if (!reach.path) {
        setErrorMessage(QStringLiteral("\"%1\" is not deleted: Seabass could not read which folders it lies in, so it "
                                       "cannot tell it from another playlist that reads the same. Delete it in Browse.")
                            .arg(playlist));
        return;
    }
    if (!ensureSessionForStaging()) {
        return;
    }
    unstagePlaylistResolution(name);
    // This session's owner, as AlignPlaylistChange's: the session refuses
    // a change of Browse's ("addcue") into Library Health's batch.
    auto change = std::make_unique<DeletePlaylistChange>(m_rekordboxPath, m_enginePath, name, deletedFrom,
                                                         QStringLiteral("library-health"));
    change->onlyOf(reach.path);
    change->sayLeftAlone(folders, holding);
    if (!m_session->stage(std::move(change))) {
        emit playlistsChanged();
        return;
    }
    m_stagedPlaylists[DeletePlaylistChange::idFor(name)] = QStringLiteral("delete");
    emit playlistsChanged();
    stays.prepend(QStringLiteral("Staged deleting \"%1\" from %2. Press Save to write it.")
                      .arg(playlist, spoken(deletedFrom)));
    setStagedStatusMessage(stays.join(QLatin1Char(' ')));
}

void LibraryConsistencyController::cancelPendingDelete(const QString &playlist)
{
    // m_deletingPlaylist, not the watcher: a read done on its worker is
    // still pending until onDeleteLookupFinished runs.
    if (!m_deletingPlaylist.isEmpty() && (playlist.isEmpty() || m_deleteLookup.playlist == playlist)) {
        m_deleteLookup.cancelled = true;
    }
}

bool LibraryConsistencyController::unstagePlaylistResolution(const std::string &playlist)
{
    bool any = false;
    for (const QString &id : {AlignPlaylistChange::idFor(playlist), DeletePlaylistChange::idFor(playlist),
                              SettleMovedPlaylistChange::idFor(playlist)}) {
        if (!m_stagedPlaylists.contains(id)) {
            continue;
        }
        if (m_session) {
            m_session->unstage(id);
        }
        m_stagedPlaylists.erase(id);
        any = true;
    }
    return any;
}

void LibraryConsistencyController::unstagePlaylist(const QString &playlist)
{
    cancelPendingDelete(playlist);
    if (!unstagePlaylistResolution(playlist.toStdString())) {
        return;
    }
    emit playlistsChanged();
    clearStagedStatusIfNothingStaged();
}

QVariantList LibraryConsistencyController::noPlaylistTracks() const
{
    QVariantList out;
    for (const auto &t : m_noPlaylist.tracks) {
        QStringList libraries;
        for (const auto &row : t.rows) {
            const QString name = libraryNameOf(row.format);
            if (!libraries.contains(name)) {
                libraries << name;
            }
        }
        QVariantMap m;
        m["filePath"] = QString::fromStdString(t.filePath);
        m["title"] = QString::fromStdString(t.title);
        m["artist"] = QString::fromStdString(t.artist);
        m["libraries"] = libraries.join(QStringLiteral(", "));
        m["staged"] = m_stagedNoPlaylistFiles.count(t.filePath) > 0;
        out << m;
    }
    return out;
}

void LibraryConsistencyController::deleteTracksInNoPlaylist(const QStringList &filePaths)
{
    if (busy() || !m_noPlaylist.stickHasPlaylists) {
        return;
    }
    std::set<std::string> wanted;
    for (const QString &f : filePaths) {
        wanted.insert(f.toStdString());
    }
    // A file whose rows a relink, a repair or an orphan's delete staged here
    // changes is left out, and said: by the delete's turn at Save its rows
    // would be gone or point elsewhere, and the whole save would fail.
    const std::set<std::string> changing = filesWithStagedRowChanges();
    std::vector<DeleteTracksChange::Entry> entries;
    std::set<std::string> staged;
    QStringList leftOut;
    QStringList unsure;    // whose file cannot be told from another one (#473)
    QStringList twoFiles;  // the same, with both files there
    QStringList cannotOpen;  // whose file this Mac cannot open (#477)
    for (const auto &t : m_noPlaylist.tracks) {
        if (wanted.count(t.filePath)) {
            if (t.fileUnsure) {
                (t.cannotOpen ? cannotOpen : t.twoFiles ? twoFiles : unsure) << QString::fromStdString(t.title.empty() ? t.filePath : t.title);
                continue;
            }
            if (changing.count(application::normalizedPathKey(t.filePath)) != 0) {
                leftOut << QString::fromStdString(t.title.empty() ? t.filePath : t.title);
                continue;
            }
            entries.push_back({t.filePath, t.title, t.artist, t.rows, {}, t.otherFiles});
            staged.insert(t.filePath);
        }
    }
    setErrorMessage({});
    setStatusMessage({});
    if (!m_stagedNoPlaylistFiles.empty()) {
        unstageTracksInNoPlaylist();
    }
    QString leftOutWords =
        leftOut.isEmpty() ? QString()
        : leftOut.size() == 1
            ? QStringLiteral("\"%1\" is not deleted: a repair staged on this page changes its rows. Save that "
                             "first, then delete it.")
                  .arg(leftOut.front())
            : QStringLiteral("%1 tracks are not deleted: a repair staged on this page changes their rows. Save that "
                             "first, then delete them.")
                  .arg(leftOut.size());
    if (!unsure.isEmpty()) {
        leftOutWords += (leftOutWords.isEmpty() ? QString() : QStringLiteral(" "))
            + (unsure.size() == 1
                   ? QStringLiteral("\"%1\" is not deleted: the stick may have more than one file of this name, with "
                                    "other accents or capitals, and Seabass cannot tell which one each library means.\n"
                                    "1. If a file is missing, copy it back to its folder, or settle it in Library "
                                    "Health and Save.\n"
                                    "2. Check the stick again, then delete the track.\n"
                                    "You can also delete it in rekordbox or Engine DJ, where the library was made.")
                         .arg(unsure.front())
                   : QStringLiteral("%1 tracks are not deleted: the stick may have more than one file of their names, "
                                    "with other accents or capitals, and Seabass cannot tell which one each library "
                                    "means.\n"
                                    "1. If a file is missing, copy it back to its folder, or settle it in Library "
                                    "Health and Save.\n"
                                    "2. Check the stick again, then delete the tracks.\n"
                                    "You can also delete them in rekordbox or Engine DJ, where the library was made.")
                         .arg(unsure.size()));
    }
    if (!cannotOpen.isEmpty()) {
        leftOutWords += (leftOutWords.isEmpty() ? QString() : QStringLiteral("\n"))
            + (cannotOpen.size() == 1 ? QStringLiteral("\"%1\" stays: ").arg(cannotOpen.front())
                                      : QStringLiteral("%1 tracks stay, the first of them \"%2\": ")
                                            .arg(cannotOpen.size())
                                            .arg(cannotOpen.front()))
            + QString::fromStdString(infrastructure::nameTroubleCode(infrastructure::NameTrouble::Unopenable).message())
            + QLatin1Char('.');
    }
    // Renamed or removed, a file leaves an entry pointing at nothing, which
    // would count as the other file's: that is settled before the delete.
    if (!twoFiles.isEmpty()) {
        leftOutWords += (leftOutWords.isEmpty() ? QString() : QStringLiteral("\n"))
            + (twoFiles.size() == 1
                   ? QStringLiteral("\"%1\" stays: two files on the stick have almost the same name, and Seabass cannot "
                                    "tell which one it means.\n"
                                    "1. Rename or remove one of them %2.\n"
                                    "2. Check the stick again, settle what Library Health lists as missing, and Save.\n"
                                    "3. Then delete the track.")
                         .arg(twoFiles.front(), QLatin1String(infrastructure::paths::RenameTwinWhere))
                   : QStringLiteral("%1 tracks stay: for each, two files on the stick have almost the same name, and "
                                    "Seabass cannot tell which one it means.\n"
                                    "1. Rename or remove one of the two %2.\n"
                                    "2. Check the stick again, settle what Library Health lists as missing, and Save.\n"
                                    "3. Then delete the tracks.")
                         .arg(twoFiles.size())
                         .arg(QLatin1String(infrastructure::paths::RenameTwinWhere)));
    }
    if (entries.empty()) {
        if (!leftOutWords.isEmpty()) {
            setErrorMessage(leftOutWords);
        }
        return;
    }
    if (!ensureSessionForStaging()) {
        return;
    }
    if (!m_session->stage(std::make_unique<DeleteTracksChange>(m_rekordboxPath, m_enginePath, std::move(entries)))) {
        emit playlistsChanged();
        return;
    }
    m_stagedNoPlaylistFiles = std::move(staged);
    emit playlistsChanged();
    setStagedStatusMessage(QStringLiteral("Staged deleting %1 track(s) that are in no playlist. Press Save to write it.")
                               .arg(m_stagedNoPlaylistFiles.size())
                           + (leftOutWords.isEmpty() ? QString() : QStringLiteral(" ") + leftOutWords));
}

void LibraryConsistencyController::unstageTracksInNoPlaylist()
{
    if (m_stagedNoPlaylistFiles.empty()) {
        return;
    }
    if (m_session) {
        m_session->unstage(DeleteTracksChange::idFor());
    }
    m_stagedNoPlaylistFiles.clear();
    emit playlistsChanged();
    clearStagedStatusIfNothingStaged();
}

QVariantList LibraryConsistencyController::cueTableRows() const
{
    QVariantList out;
    for (const auto &e : m_cueTables.excess) {
        QVariantMap m;
        m["contentId"] = QString::fromStdString(e.row.sourceId);
        m["title"] = QString::fromStdString(e.row.title);
        m["artist"] = QString::fromStdString(e.row.artist);
        m["filePath"] = QString::fromStdString(e.row.filePath);
        m["extra"] = QString::fromStdString(domain::describeCuePlaces(domain::cuesOf(e.notInFile)));
        m["fileCues"] = e.row.cues.empty() ? QStringLiteral("none")
                                           : QString::fromStdString(domain::describeCuePlaces(e.row.cues));
        m["staged"] = cueTableRowStaged(std::stoll(e.row.sourceId));
        out << m;
    }
    return out;
}

QStringList LibraryConsistencyController::uncheckedFiles() const
{
    QStringList out;
    for (const auto &[key, file] : m_uncheckedFiles) {
        out << file;
    }
    return out;
}

QStringList LibraryConsistencyController::namesInDoubt() const
{
    QStringList out;
    for (const auto &[path, said] : m_namesInDoubt) {
        out << said;
    }
    return out;
}

QStringList LibraryConsistencyController::otherAccentForm() const
{
    std::map<std::string, QString> files;
    for (const domain::Track &row : m_otherAccentForm) {
        files.emplace(application::normalizedPathKey(row.filePath), QString::fromStdString(row.filePath));
    }
    QStringList out;
    for (const auto &[key, file] : files) {
        out << file;
    }
    return out;
}

// ---- Names with an accent stored another way (#501) ----------------------

int LibraryConsistencyController::accentNameOfferedCount() const
{
    return static_cast<int>(std::count_if(m_accentNames.begin(), m_accentNames.end(),
                                          [](const application::AccentRespelling &one) { return one.offered(); }));
}

int LibraryConsistencyController::accentNameOnlyDeviceLibraryCount() const
{
    return static_cast<int>(std::count_if(m_accentNames.begin(), m_accentNames.end(), [](const application::AccentRespelling &one) {
        return one.onlyDeviceLibrary;
    }));
}

int LibraryConsistencyController::unstagedAccentNameOneClickCount() const
{
    return static_cast<int>(
        std::count_if(m_accentNames.begin(), m_accentNames.end(), [this](const application::AccentRespelling &one) {
            return one.offered() && one.finding.oneClick() && !accentNameStaged(one);
        }));
}

int LibraryConsistencyController::accentNameStagedCount() const
{
    return static_cast<int>(std::count_if(m_accentNames.begin(), m_accentNames.end(),
                                          [this](const application::AccentRespelling &one) { return accentNameStaged(one); }));
}

bool LibraryConsistencyController::accentNameStaged(const application::AccentRespelling &one) const
{
    return m_stagedAccentNames.contains(application::normalizedPathKey(one.finding.expectedPath)) && m_session
        && m_session->hasChange(RespellAccentsChange::changeId());
}

// ---- Analysis in the wrong folder (#551) ----------------------------------

QString LibraryConsistencyController::analysisFolderChangeId() const
{
    return QStringLiteral("library-health:analysis-folder:") + m_rekordboxPath;
}

std::string LibraryConsistencyController::analysisFolderTrackFile(const MisplacedAnalysis &one) const
{
    const std::string root = infrastructure::paths::stickRootForCatalogPath(pathToUtf8(pathFromQString(m_rekordboxPath)));
    return pathToUtf8(pathFromUtf8(root) / pathFromUtf8(one.trackPath).relative_path());
}

QVariantList LibraryConsistencyController::analysisFolders() const
{
    const bool changeStaged = m_session && m_session->hasChange(analysisFolderChangeId());
    QVariantList list;
    for (const MisplacedAnalysis &one : m_analysisFolders) {
        QVariantMap m;
        m["key"] = QString::fromStdString(one.dat);
        m["title"] = QString::fromStdString(one.title);
        m["artist"] = QString::fromStdString(one.artist);
        m["path"] = QString::fromStdString(one.trackPath);
        m["folder"] = QString::fromStdString(one.dat.substr(0, one.dat.find_last_of('/')));  // path-ok: a file's folder, shown only
        m["rekordboxOwn"] = one.fromRekordbox;
        m["rekordbox"] = one.rekordbox;
        m["oneLibrary"] = one.oneLibrary;
        m["seabassMade"] = one.rekordbox && !one.fromRekordbox;
        m["ticked"] = m_tickedAnalysisFolders.contains(one.dat);
        m["staged"] = changeStaged && m_stagedAnalysisFolders.contains(one.dat);
        const auto look = m_analysisFolderLooks.find(one.dat);
        m["place"] = look == m_analysisFolderLooks.end() ? QString() : look->second.place;
        m["ourCues"] = look == m_analysisFolderLooks.end() ? QString() : look->second.ourCues;
        m["theirCues"] = look == m_analysisFolderLooks.end() ? QString() : look->second.theirCues;
        m["why"] = look == m_analysisFolderLooks.end() ? QString() : look->second.why;
        m["differs"] = look == m_analysisFolderLooks.end() ? QString() : look->second.differs;
        list << m;
    }
    return list;
}

int LibraryConsistencyController::analysisFolderCount() const
{
    return static_cast<int>(m_analysisFolders.size());
}

int LibraryConsistencyController::analysisFolderTickedCount() const
{
    return static_cast<int>(m_tickedAnalysisFolders.size());
}

int LibraryConsistencyController::analysisFolderStagedCount() const
{
    if (!m_session || !m_session->hasChange(analysisFolderChangeId())) {
        return 0;
    }
    return static_cast<int>(m_stagedAnalysisFolders.size());
}

bool LibraryConsistencyController::restageAnalysisFolders(std::set<std::string> wanted)
{
    std::vector<AnalysisFolderFix> fixes;
    std::set<std::string> keys;
    for (const MisplacedAnalysis &one : m_analysisFolders) {
        if (!wanted.contains(one.dat)) {
            continue;
        }
        const std::string file = analysisFolderTrackFile(one);
        const QString name = one.title.empty() ? QString::fromStdString(one.trackPath.substr(one.trackPath.find_last_of('/') + 1))  // path-ok: a file name
                                               : QString::fromStdString(one.title);
        if (noPlaylistDeleteHolds(application::normalizedPathKey(file))) {
            setErrorMessage(QStringLiteral("\"%1\" is staged for deletion as a track in no playlist, so its analysis cannot be "
                                           "moved in the same save. Unstage that delete first, or save it first.")
                                .arg(name));
            return false;
        }
        // Ticking a conflict row is choosing the analysis the library
        // names; the other set is backed up and named in the summary.
        const auto look = m_analysisFolderLooks.find(one.dat);
        const AnalysisMoveChoice choice = look != m_analysisFolderLooks.end() && look->second.place == QLatin1String("conflict")
                                              ? AnalysisMoveChoice::UseNamed
                                              : AnalysisMoveChoice::LeaveConflict;
        fixes.push_back({one.trackPath, one.dat, one.rekordbox, one.oneLibrary, choice, name});
        keys.insert(one.dat);
    }
    const int count = static_cast<int>(fixes.size());
    if (fixes.empty()) {
        if (m_session) {
            m_session->unstage(analysisFolderChangeId());
        }
    } else if (!ensureSessionForStaging()
               || !m_session->stage(std::make_unique<FixAnalysisFolderChange>(m_rekordboxPath, std::move(fixes)))) {
        return false;  // the session reported the lock refusal; the page shows it
    }
    m_stagedAnalysisFolders = keys;
    m_tickedAnalysisFolders = std::move(keys);
    emit analysisFoldersChanged();
    if (count > 0) {
        setStagedStatusMessage(QStringLiteral("Staged moving the analysis of %1 track(s). Press Save to write it.").arg(count));
    } else {
        clearStagedStatusIfNothingStaged();
    }
    return true;
}

void LibraryConsistencyController::setAnalysisFolderTicked(const QString &key, bool ticked)
{
    if (busy()) {
        return;
    }
    setErrorMessage({});
    std::set<std::string> wanted = m_tickedAnalysisFolders;
    if (ticked) {
        wanted.insert(key.toStdString());
    } else {
        wanted.erase(key.toStdString());
    }
    if (!restageAnalysisFolders(std::move(wanted))) {
        emit analysisFoldersChanged();  // the box goes back to what is so
    }
}

bool LibraryConsistencyController::analysisFolderSeabassMade(const MisplacedAnalysis &one) const
{
    if (!one.rekordbox || one.fromRekordbox) {
        return false;
    }
    const auto look = m_analysisFolderLooks.find(one.dat);
    return look != m_analysisFolderLooks.end()
        && (look->second.place == QLatin1String("free") || look->second.place == QLatin1String("player")
            || look->second.place == QLatin1String("same"));
}

int LibraryConsistencyController::analysisFolderSeabassMadeCount() const
{
    return static_cast<int>(std::count_if(m_analysisFolders.begin(), m_analysisFolders.end(),
                                          [this](const MisplacedAnalysis &one) { return analysisFolderSeabassMade(one); }));
}

bool LibraryConsistencyController::analysisFolderSeabassMadeStaged() const
{
    if (analysisFolderSeabassMadeCount() == 0 || !m_session || !m_session->hasChange(analysisFolderChangeId())) {
        return false;
    }
    return std::all_of(m_analysisFolders.begin(), m_analysisFolders.end(), [this](const MisplacedAnalysis &one) {
        return !analysisFolderSeabassMade(one) || m_stagedAnalysisFolders.contains(one.dat);
    });
}

void LibraryConsistencyController::setAllSeabassMadeAnalysisFolders(bool ticked)
{
    if (busy()) {
        return;
    }
    setErrorMessage({});
    std::set<std::string> wanted = m_tickedAnalysisFolders;
    for (const MisplacedAnalysis &one : m_analysisFolders) {
        if (analysisFolderSeabassMade(one)) {
            if (ticked) {
                wanted.insert(one.dat);
            } else {
                wanted.erase(one.dat);
            }
        }
    }
    if (!restageAnalysisFolders(std::move(wanted))) {
        emit analysisFoldersChanged();
    }
}

void LibraryConsistencyController::lookAtAnalysisFolders()
{
    m_analysisFolderLookWanted = true;
    if (!m_analysisFoldersLooked && !m_analysisFolderLookWatcher.isRunning()) {
        startAnalysisFolderLook();
    }
}

void LibraryConsistencyController::stopLookingAtAnalysisFolders()
{
    m_analysisFolderLookWanted = false;
}

void LibraryConsistencyController::startAnalysisFolderLook()
{
    if (m_analysisFolders.empty() || m_rekordboxPath.isEmpty()) {
        m_analysisFoldersLooked = !m_analysisFolders.empty() || m_analysisFoldersChecked;
        emit analysisFoldersChanged();
        return;
    }
    if (m_analysisFolderLookWatcher.isRunning()) {
        return;  // finished() starts it again for the new list
    }
    const std::string pioneer = pathToUtf8(pathFromQString(m_rekordboxPath));
    const std::string root = infrastructure::paths::stickRootForCatalogPath(pioneer);
    std::vector<std::pair<std::string, std::string>> rows;  // track path, .DAT
    for (const MisplacedAnalysis &one : m_analysisFolders) {
        rows.emplace_back(one.trackPath, one.dat);
    }
    m_analysisFolderLookWatcher.setFuture(QtConcurrent::run([pioneer, root, rows = std::move(rows)]() {
        std::map<std::string, AnalysisFolderLook> looks;
        std::function<bool(const std::string &)> names;
        std::function<bool(const std::string &)> listed;
        try {
            names = libraryRowsNaming(pioneer);
            listed = libraryFilesListed(pioneer);
        } catch (const std::exception &) {
            names = [](const std::string &) { return true; };
            listed = [](const std::string &) { return true; };
        }
        for (const auto &[trackPath, dat] : rows) {
            AnalysisFolderLook look;
            try {
                const AnalysisFolderPlace place = placeForAnalysis(root, trackPath, dat, names, listed);
                using Kind = AnalysisFolderPlace::Kind;
                switch (place.kind) {
                case Kind::Free: look.place = QStringLiteral("free"); break;
                case Kind::PlayerFile: look.place = QStringLiteral("player"); break;
                case Kind::SameCopy: look.place = QStringLiteral("same"); break;
                case Kind::Conflict: look.place = QStringLiteral("conflict"); break;
                case Kind::PlayerFileKept: look.place = QStringLiteral("kept"); break;
                case Kind::CannotTell: look.place = QStringLiteral("cannottell"); break;
                case Kind::NoFolder: look.place = QStringLiteral("nofolder"); break;
                case Kind::NothingToMove: look.place = QStringLiteral("nothing"); break;
                case Kind::AnotherSongs: look.place = QStringLiteral("another"); break;
                }
                const auto said = [](const std::optional<std::vector<domain::CuePoint>> &cues) {
                    return !cues ? QStringLiteral("cue points that could not be read")
                                 : cues->empty() ? QStringLiteral("no cue points") : describeCues(*cues);
                };
                look.ourCues = said(place.ourCues);
                look.theirCues = place.theirCues || place.kind == Kind::Conflict ? said(place.theirCues) : QString();
                look.why = QString::fromStdString(place.why);
                look.differs = QString::fromStdString(place.differs);
            } catch (const std::exception &e) {
                look.place = QStringLiteral("cannottell");
                look.why = QString::fromUtf8(e.what());
            }
            looks.emplace(dat, std::move(look));
        }
        return looks;
    }));
}

namespace
{
QString megabytes(std::uint64_t bytes)
{
    return QStringLiteral("%1 MB").arg(static_cast<double>(bytes) / (1024.0 * 1024.0), 0, 'f', 1);
}

// What each library stores of the file's size beside what it is. In bytes
// where they would read the same in MB.
QString sizesOf(const domain::MovedFileFinding &finding, std::uint64_t file)
{
    const bool inBytes = std::any_of(finding.rows.begin(), finding.rows.end(), [&](const domain::Track &row) {
        return row.catalogFileBytes > 0 && row.catalogFileBytes != file && megabytes(row.catalogFileBytes) == megabytes(file);
    });
    const auto said = [&](std::uint64_t bytes) {
        return inBytes ? QStringLiteral("%1 bytes").arg(bytes) : megabytes(bytes);
    };
    QStringList parts;
    for (const domain::Track &row : finding.rows) {
        const QString part = libraryNameOf(row.format)
            + (row.catalogFileBytes > 0 ? QStringLiteral(" has ") + said(row.catalogFileBytes) : QStringLiteral(" stores no size"));
        if (!parts.contains(part)) {
            parts << part;
        }
    }
    return parts.join(QStringLiteral(", ")) + QStringLiteral(", the file has ") + said(file) + QStringLiteral(".");
}
}  // namespace

QVariantList LibraryConsistencyController::accentNames() const
{
    QVariantList out;
    for (const application::AccentRespelling &one : m_accentNames) {
        QStringList libraries;
        for (const auto *rows : {&one.staying, &one.finding.rows}) {
            for (const domain::Track &row : *rows) {
                if (const QString name = libraryNameOf(row.format); !libraries.contains(name)) {
                    libraries << name;
                }
            }
        }
        const domain::MovedFileFinding titled = one.finding.rows.empty()
            ? domain::MovedFileFinding{one.finding.expectedPath, one.staying, {}}
            : one.finding;
        const auto *file = one.finding.only();
        QVariantMap m;
        m["expectedPath"] = QString::fromStdString(one.finding.expectedPath);
        m["title"] = QString::fromStdString(titled.title());
        m["artist"] = QString::fromStdString(titled.artist());
        m["libraries"] = libraries.join(QStringLiteral(", "));
        m["file"] = file != nullptr ? QString::fromStdString(file->file.filePath) : QString();
        m["reason"] = file != nullptr ? QString::fromStdString(file->reason) : QString();
        m["fileTitle"] = file != nullptr ? QString::fromStdString(file->file.title) : QString();
        m["fileArtist"] = file != nullptr ? QString::fromStdString(file->file.artist) : QString();
        m["sizes"] = file != nullptr ? sizesOf(one.finding, file->file.fileSizeBytes) : QString();
        m["difference"] = file != nullptr
            ? QString::fromStdString(application::howNamesDiffer(one.finding.expectedPath, file->file.filePath))
            : QString();
        m["whyNot"] = QString::fromStdString(one.whyNot);
        m["whatNext"] = QString::fromStdString(one.whatNext);
        m["onlyDeviceLibrary"] = one.onlyDeviceLibrary;
        m["oneClick"] = one.offered() && one.finding.oneClick();
        m["oneToConfirm"] = one.offered() && one.finding.oneToConfirm();
        m["staysInDeviceLibrary"] = one.offered() && !one.staying.empty();
        m["staged"] = accentNameStaged(one);
        out << m;
    }
    return out;
}

bool LibraryConsistencyController::restageAccentNames(std::set<std::string> wanted)
{
    std::vector<RespellAccentsChange::Item> items;
    std::set<std::string> keys;
    for (const application::AccentRespelling &one : m_accentNames) {
        const std::string key = application::normalizedPathKey(one.finding.expectedPath);
        if (!wanted.contains(key) || !one.offered() || one.finding.only() == nullptr) {
            continue;
        }
        if (noPlaylistDeleteHolds(key)) {
            setErrorMessage(QStringLiteral("\"%1\" is staged for deletion as a track in no playlist, so its name cannot be "
                                           "put right in the same save. Unstage that delete first, or save it first.")
                                .arg(QString::fromStdString(one.finding.title().empty() ? one.finding.expectedPath
                                                                                       : one.finding.title())));
            return false;
        }
        items.push_back({one.finding, one.finding.oneToConfirm()});
        keys.insert(key);
    }
    if (items.empty()) {
        if (m_session) {
            m_session->unstage(RespellAccentsChange::changeId());
        }
    } else if (!ensureSessionForStaging()
               || !m_session->stage(std::make_unique<RespellAccentsChange>(m_rekordboxPath, m_enginePath, std::move(items)))) {
        return false;  // the session reported the lock refusal; the page shows it
    }
    m_stagedAccentNames = std::move(keys);
    emit accentNamesChanged();
    if (const int staged = accentNameStagedCount(); staged > 0) {
        setStagedStatusMessage(QStringLiteral("Staged putting %1 name(s) right. Press Save to write it.").arg(staged));
    } else {
        clearStagedStatusIfNothingStaged();
    }
    return true;
}

void LibraryConsistencyController::putAccentRight(const QString &expectedPath)
{
    if (busy()) {
        return;
    }
    setErrorMessage({});
    std::set<std::string> wanted = m_stagedAccentNames;
    wanted.insert(application::normalizedPathKey(expectedPath.toStdString()));
    restageAccentNames(std::move(wanted));
}

void LibraryConsistencyController::putAllAccentsRight()
{
    if (busy()) {
        return;
    }
    setErrorMessage({});
    std::set<std::string> wanted = m_stagedAccentNames;
    for (const application::AccentRespelling &one : m_accentNames) {
        const std::string key = application::normalizedPathKey(one.finding.expectedPath);
        // One waiting to be deleted is left out, not in the others' way.
        if (one.offered() && one.finding.oneClick() && !noPlaylistDeleteHolds(key)) {
            wanted.insert(key);
        }
    }
    restageAccentNames(std::move(wanted));
}

void LibraryConsistencyController::unstageAccentName(const QString &expectedPath)
{
    if (busy()) {
        return;
    }
    std::set<std::string> wanted = m_stagedAccentNames;
    wanted.erase(application::normalizedPathKey(expectedPath.toStdString()));
    restageAccentNames(std::move(wanted));
}

void LibraryConsistencyController::unstageAccentNames()
{
    if (!busy()) {
        restageAccentNames({});
    }
}

QStringList LibraryConsistencyController::unreadEntries() const
{
    QStringList out;
    for (const auto &[key, said] : m_unreadEntries) {
        out << said;
    }
    return out;
}

QVariantList LibraryConsistencyController::damagedAnalysisTracks() const
{
    QVariantList out;
    for (const auto &[key, track] : m_damagedAnalysis) {
        const std::string name = pathToUtf8(pathFromUtf8(track.filePath).filename());
        out << QVariantMap{{QStringLiteral("title"), QString::fromStdString(track.title.empty() ? name : track.title)},
                           {QStringLiteral("artist"), QString::fromStdString(track.artist)},
                           {QStringLiteral("filePath"), QString::fromStdString(track.filePath)},
                           {QStringLiteral("audioThere"), track.audioThere}};
    }
    return out;
}

int LibraryConsistencyController::cueTableStagedCount() const
{
    int staged = 0;
    for (const auto &e : m_cueTables.excess) {
        staged += cueTableRowStaged(std::stoll(e.row.sourceId)) ? 1 : 0;
    }
    return staged;
}

bool LibraryConsistencyController::cueTableRowStaged(int64_t contentId) const
{
    // Asked of the session too, so the page never shows a repair staged
    // that the session does not hold.
    return m_stagedCueTables.count(contentId) > 0 && m_session && m_session->hasChange(LevelCueTableChange::idFor());
}

bool LibraryConsistencyController::restageCueTables(std::set<int64_t> wanted)
{
    // Only rows the page lists: a staged repair never outlives its row.
    std::vector<LevelCueTableChange::Row> rows;
    std::set<int64_t> staged;
    for (const auto &e : m_cueTables.excess) {
        const int64_t contentId = std::stoll(e.row.sourceId);
        if (wanted.count(contentId)) {
            rows.push_back({contentId, e.row.filePath, e.row.title, e.row.bpm});
            staged.insert(contentId);
        }
    }
    if (rows.empty()) {
        if (m_session) {
            m_session->unstage(LevelCueTableChange::idFor());
        }
        m_stagedCueTables.clear();
        emit cueTablesChanged();
        return true;
    }
    // Staging the same id replaces what was staged; a refusal leaves it.
    if (!m_session->stage(std::make_unique<LevelCueTableChange>(m_rekordboxPath, std::move(rows)))) {
        setErrorMessage(QStringLiteral("The cue table repair could not be staged; what was staged before stays."));
        emit cueTablesChanged();
        return false;
    }
    m_stagedCueTables = std::move(staged);
    emit cueTablesChanged();
    return true;
}

bool LibraryConsistencyController::cueTableStagingAllowed()
{
    if (stickReadOnly()) {
        return false;
    }
    setErrorMessage({});
    setStatusMessage({});
    // Refused while a save runs, and said so (ensureSessionForStaging):
    // the save settles what is staged, through changeApplied.
    return !busy() && ensureSessionForStaging();
}

void LibraryConsistencyController::repairCueTables(const QStringList &contentIds)
{
    if (!cueTableStagingAllowed()) {
        return;
    }
    std::set<int64_t> wanted = m_stagedCueTables;
    for (const auto &e : m_cueTables.excess) {
        if (contentIds.isEmpty() || contentIds.contains(QString::fromStdString(e.row.sourceId))) {
            wanted.insert(std::stoll(e.row.sourceId));
        }
    }
    if (restageCueTables(std::move(wanted)) && !m_stagedCueTables.empty()) {
        setStagedStatusMessage(QStringLiteral("Staged removing the cues only the OneLibrary cue table holds, for %1 "
                                              "track(s). Press Save to write it.")
                                   .arg(m_stagedCueTables.size()));
    }
}

void LibraryConsistencyController::unstageCueTable(const QString &contentId)
{
    const int64_t id = contentId.toLongLong();
    if (!m_stagedCueTables.count(id) || !cueTableStagingAllowed()) {
        return;
    }
    std::set<int64_t> wanted = m_stagedCueTables;
    wanted.erase(id);
    restageCueTables(std::move(wanted));
    clearStagedStatusIfNothingStaged();
}

void LibraryConsistencyController::unstageCueTables()
{
    if (m_stagedCueTables.empty() || !cueTableStagingAllowed()) {
        return;
    }
    restageCueTables({});
    clearStagedStatusIfNothingStaged();
}

void LibraryConsistencyController::removeDanglingPlaylistEntries()
{
    const int count = danglingPlaylistEntryCount();
    if (busy() || m_danglingFixStaged || count == 0 || m_enginePath.isEmpty()) {
        return;
    }
    setErrorMessage({});
    setStatusMessage({});
    if (!ensureSessionForStaging()) {
        return;
    }
    if (!m_session->stage(std::make_unique<RemoveDanglingPlaylistEntriesChange>(m_enginePath, count))) {
        return;
    }
    m_danglingFixStaged = true;
    emit playlistsChanged();
    setStagedStatusMessage(QStringLiteral("Staged removing %1 Engine playlist entr(ies) that point at no track. Press "
                                          "Save to write it.")
                               .arg(count));
}

void LibraryConsistencyController::unstageDanglingPlaylistEntries()
{
    if (!m_danglingFixStaged) {
        return;
    }
    if (m_session) {
        m_session->unstage(RemoveDanglingPlaylistEntriesChange::idFor());
    }
    m_danglingFixStaged = false;
    emit playlistsChanged();
    clearStagedStatusIfNothingStaged();
}

void LibraryConsistencyController::unstageArtworkRepair()
{
    if (m_stagedArtwork.empty()) {
        return;
    }
    if (m_session) {
        QStringList ids;
        for (const QString &staged : m_stagedArtwork) {
            ids << staged;
        }
        m_session->unstageAll(ids);
    }
    m_stagedArtwork.clear();
    emit artworkChanged();
    // One way of clearing the staged line, shared with the other two:
    // clearing it here by hand would keep working while the mechanism
    // rotted, and a test of this path would prove nothing.
    clearStagedStatusIfNothingStaged();
}

void LibraryConsistencyController::unstageJunkCue(int index)
{
    const auto &issues = m_junkCueModel.issues();
    if (index < 0 || static_cast<size_t>(index) >= issues.size()) {
        return;
    }
    const QString key = junkKeyFor(issues[static_cast<size_t>(index)].track);
    auto it = m_stagedJunk.find(key);
    if (it == m_stagedJunk.end()) {
        return;
    }
    if (m_session) {
        m_session->unstage(it->second);
    }
    m_stagedJunk.erase(it);
    // Every row of that track, the way staging set them. One change
    // covers all of a track's stray cues, so clearing only the row that
    // was clicked left its neighbours badged "staged" with an Unstage
    // button that does nothing -- their key is gone from m_stagedJunk,
    // so this function returns above -- for work that will never be
    // written. It also left unstagedJunkCueCount() too low, which is
    // what decides whether "Remove All" still has anything to offer.
    for (size_t row = 0; row < issues.size(); ++row) {
        if (junkKeyFor(issues[row].track) == key) {
            m_junkCueModel.setStaged(static_cast<int>(row), false);
        }
    }
    clearStagedStatusIfNothingStaged();
    emit issuesChanged();
}

void LibraryConsistencyController::ignoreJunkCue(int index)
{
    unstageJunkCue(index);  // a dismissed row must not be written after all
    m_junkCueModel.removeAt(index);
}

void LibraryConsistencyController::ignoreAllJunkCues()
{
    for (int i = static_cast<int>(m_junkCueModel.issues().size()) - 1; i >= 0; --i) {
        unstageJunkCue(i);
    }
    m_junkCueModel.clear();
}

void LibraryConsistencyController::undoLastOperation()
{
    if (busy() || !m_session) {
        return;
    }
    setErrorMessage({});
    setStatusMessage({});
    m_session->undoLastSave();
}


void LibraryConsistencyController::setScanProgress(int current, int total)
{
    if (m_scanCurrent == current && m_scanTotal == total) {
        return;
    }
    m_scanCurrent = current;
    m_scanTotal = total;
    emit scanProgressChanged();
}

void LibraryConsistencyController::setScanDepth(ScanDepth depth)
{
    if (m_scanDepth == depth) {
        return;
    }
    m_scanDepth = depth;
    emit scanDepthChanged();
}

void LibraryConsistencyController::setScanningFormat(const QString &format)
{
    if (m_scanningFormat == format) {
        return;
    }
    m_scanningFormat = format;
    emit scanningFormatChanged();
}

void LibraryConsistencyController::setScanPhase(const QString &phase)
{
    if (m_scanPhase == phase) {
        return;
    }
    m_scanPhase = phase;
    emit scanPhaseChanged();
}

void LibraryConsistencyController::setErrorMessage(const QString &message)
{
    if (m_errorMessage == message) {
        return;
    }
    m_errorMessage = message;
    emit errorMessageChanged();
}

void LibraryConsistencyController::setStagedStatusMessage(const QString &message)
{
    setStatusMessage(message);
    m_statusIsAboutStaging = !message.isEmpty();
}

void LibraryConsistencyController::clearStagedStatusIfNothingStaged()
{
    if (m_statusIsAboutStaging && m_stagedIssues.empty() && m_stagedJunk.empty() && m_stagedArtwork.empty()
        && !m_sampleRateFillStaged && m_stagedPlaylists.empty() && !m_danglingFixStaged && !m_unresolvedFixStaged
        && !m_importMarkStaged
        && m_stagedNoPlaylistFiles.empty() && m_stagedCueTables.empty() && m_stagedMovedFiles.empty() && m_stagedAccentNames.empty()
        && m_stagedAnalysisFolders.empty()
        && m_stagedImportLeftovers.empty()) {
        setStatusMessage({});
    }
}

// ---- Import leftovers -----------------------------------------------------
int LibraryConsistencyController::importLeftoverStagedCount() const
{
    if (!m_session) {
        return 0;
    }
    return static_cast<int>(std::count_if(m_stagedImportLeftovers.begin(), m_stagedImportLeftovers.end(),
                                          [this](const std::string &key) {
                                              return m_session->hasChange(removeImportLeftoverChangeId(key));
                                          }));
}

QVariantList LibraryConsistencyController::importLeftovers() const
{
    QVariantList list;
    for (const auto &leftover : m_importLeftovers) {
        const std::string key = application::normalizedPathKey(pathToUtf8(leftover.path));
        // The track's own name: the suffixes off, both of a copy ahead's
        // temporary file ("x.mp3.seabass-import-ok.seabass-import-tmp").
        std::string name = pathToUtf8(leftover.path.filename());
        for (const std::string suffix : {infrastructure::track_import::ImportTempSuffix,
                                         infrastructure::track_import::ImportVerifiedSuffix}) {
            if (name.size() > suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
                name.resize(name.size() - suffix.size());
            }
        }
        QVariantMap entry;
        entry["path"] = pathToQString(leftover.path);
        entry["name"] = QString::fromStdString(name);
        entry["folder"] = pathToQString(leftover.path.parent_path());
        entry["whole"] = leftover.whole;
        entry["bytes"] = static_cast<qulonglong>(leftover.bytes);
        entry["staged"] = m_stagedImportLeftovers.count(key) != 0 && m_session
                          && m_session->hasChange(removeImportLeftoverChangeId(key));
        list.push_back(entry);
    }
    return list;
}

void LibraryConsistencyController::removeImportLeftovers()
{
    if (busy() || m_importLeftovers.empty()) {
        return;
    }
    setErrorMessage({});
    // The save backs every file up on the stick before it removes it, so
    // Undo can put it back: the stick needs room for all of them at once.
    std::uint64_t backupBytes = 0;
    for (const auto &leftover : m_importLeftovers) {
        backupBytes += leftover.bytes;
    }
    constexpr std::uint64_t InHand = 16ull * 1024 * 1024;  // the backup's record, the folders
    if (const auto available = stickBytesAvailable(m_importLeftoverStickRoot);
        available && *available < backupBytes + InHand) {
        setErrorMessage(QStringLiteral("Seabass did not stage removing these files. Before it removes a file, it "
                                       "keeps a backup of it on the stick so Undo can put it back, and the stick "
                                       "has %1 free where these backups need %2. Make room on the stick, for "
                                       "example by pruning the backups of earlier saves under Free Up Space, then "
                                       "try again.")
                            .arg(humanBytes(*available), humanBytes(backupBytes + InHand)));
        return;
    }
    if (!ensureSessionForStaging()) {
        return;
    }
    for (const auto &leftover : m_importLeftovers) {
        const std::string path = pathToUtf8(leftover.path);
        const std::string key = application::normalizedPathKey(path);
        if (m_stagedImportLeftovers.count(key) != 0 && m_session->hasChange(removeImportLeftoverChangeId(key))) {
            continue;
        }
        if (!m_session->stage(std::make_unique<RemoveImportLeftoverChange>(
                qtPathFromUtf8(m_importLeftoverStickRoot), pathToQString(leftover.path)))) {
            break;  // the session reported the lock refusal; the page shows it
        }
        m_stagedImportLeftovers.insert(key);
    }
    emit importLeftoversChanged();
    if (importLeftoverStagedCount() > 0) {
        setStagedStatusMessage(QStringLiteral("Staged removing %1 file(s) an interrupted import left. Press Save to "
                                              "remove them; Undo puts them back.")
                                   .arg(importLeftoverStagedCount()));
    }
}

void LibraryConsistencyController::unstageImportLeftovers()
{
    if (m_stagedImportLeftovers.empty()) {
        return;
    }
    for (const auto &key : m_stagedImportLeftovers) {
        if (m_session) {
            m_session->unstage(removeImportLeftoverChangeId(key));
        }
    }
    m_stagedImportLeftovers.clear();
    emit importLeftoversChanged();
    clearStagedStatusIfNothingStaged();
}

// ---- Moved files (#103) --------------------------------------------------

int LibraryConsistencyController::movedFileFoundCount() const
{
    return static_cast<int>(std::count_if(m_movedFiles.begin(), m_movedFiles.end(), [](const MovedFileEntry &e) {
        return !e.finding.candidates.empty();
    }));
}

int LibraryConsistencyController::movedFileOneClickCount() const
{
    return static_cast<int>(std::count_if(m_movedFiles.begin(), m_movedFiles.end(),
                                          [](const MovedFileEntry &e) { return e.finding.oneClick(); }));
}

int LibraryConsistencyController::unstagedMovedFileOneClickCount() const
{
    return static_cast<int>(std::count_if(m_movedFiles.begin(), m_movedFiles.end(), [this](const MovedFileEntry &e) {
        return e.finding.oneClick() && !movedFileStaged(e);
    }));
}

int LibraryConsistencyController::movedFileStagedCount() const
{
    return static_cast<int>(std::count_if(m_movedFiles.begin(), m_movedFiles.end(),
                                          [this](const MovedFileEntry &e) { return movedFileStaged(e); }));
}

bool LibraryConsistencyController::movedFileStaged(const MovedFileEntry &entry) const
{
    // Asked of the session too, so the page never shows a repair staged
    // that the session does not hold.
    const auto staged = m_stagedMovedFiles.find(application::normalizedPathKey(entry.finding.expectedPath));
    return staged != m_stagedMovedFiles.end() && m_session
        && m_session->hasChange(movedFileChangeId(entry.finding.expectedPath));
}

QVariantList LibraryConsistencyController::movedFiles() const
{
    QVariantList out;
    for (const auto &entry : m_movedFiles) {
        const auto &finding = entry.finding;
        QStringList libraries;
        for (const auto &row : finding.rows) {
            const QString name = libraryNameOf(row.format);
            if (!libraries.contains(name)) {
                libraries << name;
            }
        }
        QVariantList candidates;
        for (const auto &candidate : finding.candidates) {
            QVariantMap c;
            c["filePath"] = QString::fromStdString(candidate.file.filePath);
            c["confidence"] = candidate.confidence == domain::MovedFileCandidate::Confidence::High
                ? QStringLiteral("high")
                : QStringLiteral("confirm");
            c["reason"] = QString::fromStdString(candidate.reason);
            candidates << c;
        }
        QVariantMap m;
        m["expectedPath"] = QString::fromStdString(finding.expectedPath);
        m["title"] = QString::fromStdString(finding.title());
        m["artist"] = QString::fromStdString(finding.artist());
        m["libraries"] = libraries.join(QStringLiteral(", "));
        m["candidates"] = candidates;
        m["severalFiles"] = finding.severalFiles();
        m["oneClick"] = finding.oneClick();
        m["oneToConfirm"] = finding.oneToConfirm();
        m["relinkRefusal"] = QString::fromStdString(entry.relinkRefusal);
        const auto staged = m_stagedMovedFiles.find(application::normalizedPathKey(finding.expectedPath));
        m["staged"] = movedFileStaged(entry) ? staged->second : QString();
        out << m;
    }
    return out;
}

const MovedFileEntry *LibraryConsistencyController::movedFileEntry(const QString &expectedPath) const
{
    const std::string key = application::normalizedPathKey(expectedPath.toStdString());
    for (const auto &entry : m_movedFiles) {
        if (application::normalizedPathKey(entry.finding.expectedPath) == key) {
            return &entry;
        }
    }
    return nullptr;
}

bool LibraryConsistencyController::stageMovedFile(const MovedFileEntry &entry, bool relink)
{
    const auto *one = entry.finding.only();
    if (one == nullptr && entry.finding.severalFiles()) {
        setErrorMessage(QStringLiteral("Nothing is offered for \"%1\": a library has two files here whose names differ only "
                                       "in how an accent is stored, and one file cannot be both. Copy them back to "
                                       "their folder, then check the library again.")
                            .arg(QString::fromStdString(entry.finding.title())));
        return false;
    }
    if (one == nullptr) {
        setErrorMessage(QStringLiteral("\"%1\" has %2 on the stick, so nothing is offered for it.")
                            .arg(QString::fromStdString(entry.finding.title()),
                                 entry.finding.candidates.empty() ? QStringLiteral("no matching file")
                                                                   : QStringLiteral("more than one file that could be it")));
        return false;
    }
    if (relink && noPlaylistDeleteHolds(application::normalizedPathKey(entry.finding.expectedPath))) {
        setErrorMessage(QStringLiteral("\"%1\" is staged for deletion as a track in no playlist, so the library "
                                       "cannot be pointed at %2 in the same save. Unstage that delete first, or save it "
                                       "first.")
                            .arg(QString::fromStdString(entry.finding.title().empty() ? entry.finding.expectedPath
                                                                                      : entry.finding.title()),
                                 QString::fromStdString(one->file.filePath)));
        return false;
    }
    if (relink && !entry.relinkRefusal.empty()) {
        setErrorMessage(QStringLiteral("The library cannot be pointed at %1: %2")
                            .arg(QString::fromStdString(one->file.filePath),
                                 QString::fromStdString(entry.relinkRefusal)));
        return false;
    }
    // One file goes back to one place: a file staged for another finding
    // is refused for this one, whichever repair either is. Two findings
    // share a file only when it needs confirming for both
    // (domain::findMovedFiles), and confirming both would move it twice,
    // or point two tracks at one file.
    const std::string fileKey = application::normalizedPathKey(one->file.filePath);
    const std::string thisKey = application::normalizedPathKey(entry.finding.expectedPath);
    const auto nameOf = [](const domain::MovedFileFinding &finding) {
        const std::string title = finding.title();
        return QString::fromStdString(title.empty() ? pathToUtf8(pathFromUtf8(finding.expectedPath).filename())
                                                    : title);
    };
    for (const auto &other : m_movedFiles) {
        const auto *theirs = other.finding.only();
        if (theirs == nullptr || application::normalizedPathKey(other.finding.expectedPath) == thisKey
            || application::normalizedPathKey(theirs->file.filePath) != fileKey || !movedFileStaged(other)) {
            continue;
        }
        setErrorMessage(QStringLiteral("%1 is already staged for \"%2\", so it cannot be used for \"%3\" too. "
                                       "Unstage it there first.")
                            .arg(QString::fromStdString(one->file.filePath), nameOf(other.finding),
                                 nameOf(entry.finding)));
        return false;
    }
    if (!ensureSessionForStaging()) {
        return false;
    }
    std::unique_ptr<PendingChange> change;
    if (relink) {
        change = std::make_unique<RelinkMovedFileChange>(m_rekordboxPath, m_enginePath, entry.finding, one->file);
    } else {
        change = std::make_unique<RelocateMovedFileChange>(entry.finding, one->file,
                                                           m_rekordboxPath.isEmpty() ? m_enginePath : m_rekordboxPath);
    }
    if (!m_session->stage(std::move(change))) {
        return false;  // the session reported the lock refusal; the page shows it
    }
    m_stagedMovedFiles[application::normalizedPathKey(entry.finding.expectedPath)] =
        relink ? QStringLiteral("relink") : QStringLiteral("move");
    return true;
}

void LibraryConsistencyController::moveFileBack(const QString &expectedPath)
{
    const MovedFileEntry *entry = movedFileEntry(expectedPath);
    if (busy() || entry == nullptr) {
        return;
    }
    setErrorMessage({});
    if (!stageMovedFile(*entry, false)) {
        return;
    }
    emit movedFilesChanged();
    setStagedStatusMessage(QStringLiteral("Staged moving %1 file(s) back where the library expects them. Press Save "
                                          "to write it.")
                               .arg(movedFileStagedCount()));
}

void LibraryConsistencyController::moveAllFilesBack()
{
    if (busy()) {
        return;
    }
    setErrorMessage({});
    int staged = 0;
    for (const auto &entry : m_movedFiles) {
        if (!entry.finding.oneClick() || movedFileStaged(entry)) {
            continue;
        }
        if (!stageMovedFile(entry, false)) {
            break;
        }
        ++staged;
    }
    emit movedFilesChanged();
    if (staged > 0) {
        setStagedStatusMessage(QStringLiteral("Staged moving %1 file(s) back where the library expects them. Press "
                                              "Save to write it.")
                                   .arg(movedFileStagedCount()));
    }
}

void LibraryConsistencyController::relinkMovedFile(const QString &expectedPath)
{
    const MovedFileEntry *entry = movedFileEntry(expectedPath);
    if (busy() || entry == nullptr) {
        return;
    }
    setErrorMessage({});
    if (!stageMovedFile(*entry, true)) {
        return;
    }
    emit movedFilesChanged();
    setStagedStatusMessage(QStringLiteral("Staged repairing %1 moved file(s). Press Save to write it.")
                               .arg(movedFileStagedCount()));
}

void LibraryConsistencyController::unstageMovedFile(const QString &expectedPath)
{
    const std::string key = application::normalizedPathKey(expectedPath.toStdString());
    const auto staged = m_stagedMovedFiles.find(key);
    if (staged == m_stagedMovedFiles.end()) {
        return;
    }
    if (m_session) {
        m_session->unstage("moved-file:" + QString::fromStdString(key));
    }
    m_stagedMovedFiles.erase(staged);
    emit movedFilesChanged();
    clearStagedStatusIfNothingStaged();
}

void LibraryConsistencyController::unstageMovedFiles()
{
    if (m_stagedMovedFiles.empty()) {
        return;
    }
    if (m_session) {
        for (const auto &[key, kind] : m_stagedMovedFiles) {
            m_session->unstage("moved-file:" + QString::fromStdString(key));
        }
    }
    m_stagedMovedFiles.clear();
    emit movedFilesChanged();
    clearStagedStatusIfNothingStaged();
}

void LibraryConsistencyController::setStatusMessage(const QString &message)
{
    m_statusIsAboutStaging = false;
    if (m_statusMessage == message) {
        return;
    }
    m_statusMessage = message;
    emit statusMessageChanged();
}

}  // namespace seabass::gui
