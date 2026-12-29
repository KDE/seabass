// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "scan_controller.hpp"

#include "gui/async_request.hpp"
#include "gui/cue_variants.hpp"
#include "gui/future_result.hpp"
#include "gui/main_thread_shared.hpp"
#include "gui/unsupported_schema.hpp"

#include <QDateTime>
#include <QDebug>
#include <QHash>
#include <QSettings>
#include <QUrl>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <filesystem>
#include <numeric>
#include <optional>
#include <set>
#include <stdexcept>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "domain/camelot_key.hpp"
#include "domain/matching_policy.hpp"
#include "domain/mix_fit.hpp"
#include "domain/track_matching.hpp"
#include "domain/track_scope.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/seabass_settings.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/local_file_url.hpp"
#include "gui/qt_path.hpp"
#include "application/path_key.hpp"
#include "gui/playlist_thumbnail_provider.hpp"
#include "application/phased_progress.hpp"
#include "gui/qt_progress_reporter.hpp"
#include "gui/recordings_changes.hpp"
#include "gui/stick_path.hpp"
#include "infrastructure/audio/exact_sample_count.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/local/browsed_backup_root.hpp"
#include "infrastructure/paths/read_access.hpp"

namespace seabass::gui
{

namespace
{

// Whether this is a membership of the playlist listed as `name`. The scan
// gives two playlists of one path names that differ (nameMemberships()).
bool listedAs(const domain::PlaylistMembership &membership, const std::string &name)
{
    return membership.name == name;  // path-ok: the listed name, one playlist's alone
}

// `name` under `aliases` ({scanned path: path shown}, every renamed path
// spelled out, as ScanController::treeAliases() makes it): its new path,
// or unchanged. Never by a prefix: a title may hold a "/" (#324).
QString aliasedPlaylistName(const QVariantMap &aliases, const QString &name)
{
    const auto it = aliases.constFind(name);
    return it == aliases.constEnd() ? name : it->toString();
}

// For each recording listed, the one of `flacs` (files of the library on
// the stick) that holds its audio, or "": a FLAC as long as the WAV to
// the sample, at its rate. Save as FLAC proves its FLAC sample for
// sample, and the import copies the file as it is, so a recording saved
// and added is found by its length alone, after a restart too. A WAV the
// player did not finish states no usable length: its FLAC holds the whole
// frames the file holds, so that is its
// length here. One without audio matches nothing; each FLAC stands for
// one recording. Reads the files' headers: not for the GUI thread.
std::vector<std::string> libraryCopiesOf(const RecordingsListResult &listed, const std::vector<std::string> &flacs)
{
    std::vector<std::string> copies(listed.listing.recordings.size());
    if (flacs.empty()) {
        return copies;
    }
    std::vector<std::optional<infrastructure::audio::ExactSampleCount>> lengths;
    lengths.reserve(flacs.size());
    for (const std::string &flac : flacs) {
        lengths.push_back(infrastructure::audio::readExactSampleCount(flac));
    }
    std::vector<bool> taken(flacs.size(), false);
    for (std::size_t i = 0; i < copies.size(); ++i) {
        const RecordingListModel::HeaderState *state = i < listed.states.size() ? &listed.states[i] : nullptr;
        if (state && state->holdsNoAudio) {
            continue;
        }
        std::optional<infrastructure::audio::ExactSampleCount> wav;
        if (state && state->unfinished) {
            if (state->framesHeld > 0 && state->sampleRateHz > 0) {
                wav = infrastructure::audio::ExactSampleCount{state->framesHeld, state->sampleRateHz, {}};
            }
        } else {
            wav = infrastructure::audio::readExactSampleCount(listed.listing.recordings[i].path);
        }
        if (!wav || wav->samples == 0) {
            continue;
        }
        for (std::size_t f = 0; f < flacs.size(); ++f) {
            if (!taken[f] && lengths[f] && lengths[f]->samples == wav->samples
                && std::abs(lengths[f]->sampleRateHz - wav->sampleRateHz) < 0.5) {
                taken[f] = true;
                copies[i] = flacs[f];
                break;
            }
        }
    }
    return copies;
}

}  // namespace

TrackListModel::TrackListModel(QObject *parent) : QAbstractListModel(parent) {}

int TrackListModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid()) {
        return 0;
    }
    return static_cast<int>(m_tracks.size());
}

QVariant TrackListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || static_cast<size_t>(index.row()) >= m_tracks.size()) {
        return {};
    }
    const auto &track = m_tracks[static_cast<size_t>(index.row())];
    switch (role) {
    case SourceIdRole:
        return QString::fromStdString(track.sourceId);
    case TitleRole:
        return QString::fromStdString(track.title);
    case ArtistRole:
        return QString::fromStdString(track.artist);
    case DurationSecondsRole:
        return track.durationSeconds;
    case CueCountRole:
        return static_cast<int>(track.cues.size());
    case PlayCountRole:
        return track.playCount ? *track.playCount : -1;
    case FilePathRole:
        return QString::fromStdString(track.filePath);
    case ArtworkPathRole:
        // A row whose catalog names no art at all shows the borrowed art
        // outright, as it did before the fallback existed; one whose art
        // is named but missing on the stick gets it from ArtworkImage.
        return artworkFor(track);
    case FallbackArtworkPathRole:
        return fallbackArtworkFor(track);
    case PendingAdditionRole:
        return m_pendingAdditions.count(track.sourceId) > 0;
    case PendingMoveRole:
        return m_pendingMoves.count(track.sourceId) > 0;
    case PendingImportRole:
        return m_importNewTracks.count(track.sourceId) > 0;
    case ImportChangeIdRole: {
        const auto it = m_importChangeIds.find(track.sourceId);
        return it == m_importChangeIds.end() ? QString() : it->second;
    }
    case AwaitingReadRole:
        return m_importAwaitingRead.count(track.sourceId) > 0;
    case UnreadableRole:
        return m_importNewTracks.count(track.sourceId) > 0 || m_importAwaitingRead.count(track.sourceId) > 0;
    case BpmRole:
        return track.bpm;
    case KeyRole:
        return QString::fromStdString(track.key);
    case CuesRole:
        return cuesToVariant(track.cues);
    case PlaylistNamesRole: {
        QStringList names;
        for (const auto &p : track.playlists) {
            names << aliasedPlaylistName(m_playlistAliases, QString::fromStdString(p.name));
        }
        return names;
    }
    case StreamingSourceRole:
        return QString::fromStdString(track.streamingSource);
    case RatingRole:
        return track.rating ? *track.rating : -1;
    case BitrateRole:
        // 0 means "this format does not record one" as much as it means
        // "unknown" -- Engine stores no bitrate at all -- so the panel
        // hides the field rather than showing "0 kbps".
        return track.bitrate;
    case CommentRole:
        return QString::fromStdString(track.comment);
    case AlbumRole:
        return QString::fromStdString(track.album);
    case GenreRole:
        return QString::fromStdString(track.genre);
    case RecordingRole:
        return m_recordingRows.count(track.sourceId) > 0;
    case RecordedAtRole: {
        const auto it = m_recordingRows.find(track.sourceId);
        return it == m_recordingRows.end() || it->second.modifiedUnix <= 0
            ? QDateTime() : QDateTime::fromSecsSinceEpoch(it->second.modifiedUnix);
    }
    case RecordingSizeBytesRole: {
        const auto it = m_recordingRows.find(track.sourceId);
        return it == m_recordingRows.end() ? qlonglong(0) : static_cast<qlonglong>(it->second.sizeBytes);
    }
    case RecordingUnfinishedRole: {
        const auto it = m_recordingRows.find(track.sourceId);
        return it != m_recordingRows.end() && it->second.unfinished;
    }
    case RecordingHoldsNoAudioRole: {
        const auto it = m_recordingRows.find(track.sourceId);
        return it != m_recordingRows.end() && it->second.holdsNoAudio;
    }
    case RecordingInLibraryAsRole: {
        const auto it = m_recordingRows.find(track.sourceId);
        return it == m_recordingRows.end() ? QString() : QString::fromStdString(it->second.inLibraryAs);
    }
    case FolderPlaylistRole: {
        const auto it = m_folderPlaylists.find(track.sourceId);
        return it == m_folderPlaylists.end() ? QString() : it->second;
    }
    case MyTagNamesRole: {
        QStringList names;
        for (const domain::MyTag &tag : track.myTags.tags) {
            names << QString::fromStdString(tag.name);
        }
        if (track.myTags.unread()) {
            names << (names.isEmpty() ? QStringLiteral("Not read") : QStringLiteral("not all read"));
        }
        return names.join(QStringLiteral(", "));
    }
    case SelectedRole:
        return m_selected.contains(track.sourceId);
    default:
        return {};
    }
}

QHash<int, QByteArray> TrackListModel::roleNames() const
{
    return {
        {SourceIdRole, "sourceId"},
        {TitleRole, "title"},
        {ArtistRole, "artist"},
        {DurationSecondsRole, "durationSeconds"},
        {CueCountRole, "cueCount"},
        {PlayCountRole, "playCount"},
        {FilePathRole, "filePath"},
        {ArtworkPathRole, "artworkPath"},
        {BpmRole, "bpm"},
        {KeyRole, "key"},
        {CuesRole, "cues"},
        {PlaylistNamesRole, "playlistNames"},
        {StreamingSourceRole, "streamingSource"},
        {RatingRole, "rating"},
        {BitrateRole, "bitrate"},
        {CommentRole, "comment"},
        {AlbumRole, "album"},
        {GenreRole, "genre"},
        {FallbackArtworkPathRole, "fallbackArtworkPath"},
        {PendingAdditionRole, "pendingAddition"},
        {PendingMoveRole, "pendingMove"},
        {PendingImportRole, "pendingImport"},
        {ImportChangeIdRole, "importChangeId"},
        {AwaitingReadRole, "awaitingRead"},
        {UnreadableRole, "unreadable"},
        {RecordingRole, "recording"},
        {RecordedAtRole, "recordedAt"},
        {RecordingSizeBytesRole, "recordingSizeBytes"},
        {RecordingUnfinishedRole, "recordingUnfinished"},
        {RecordingHoldsNoAudioRole, "recordingHoldsNoAudio"},
        {RecordingInLibraryAsRole, "recordingInLibraryAs"},
        {FolderPlaylistRole, "folderPlaylist"},
        {MyTagNamesRole, "myTagNames"},
        {SelectedRole, "selected"},
    };
}

void TrackListModel::setTracks(std::vector<domain::Track> tracks)
{
    beginResetModel();
    m_tracks = std::move(tracks);
    // Before the view asks for the rows again.
    const bool deselected = cutSelectionToRows();
    endResetModel();
    if (deselected) {
        emit selectionChanged();
    }
}

void TrackListModel::updateTracks(std::vector<domain::Track> tracks)
{
    // The same tracks, a few more or fewer, or a new list? By sourceId,
    // which is unique within one catalog; a repeated one makes the moves
    // below ambiguous, so it counts as a new list too.
    std::unordered_set<std::string> before;
    before.reserve(m_tracks.size());
    bool sameKind = true;
    for (const auto &track : m_tracks) {
        sameKind = sameKind && before.insert(track.sourceId).second;
    }
    std::unordered_set<std::string> after;
    after.reserve(tracks.size());
    for (const auto &track : tracks) {
        sameKind = sameKind && after.insert(track.sourceId).second;
    }
    // A staged add or two shows as rows coming and going in place (the
    // view slides the others aside); anything bigger is a new list.
    constexpr size_t FewRows = 8;
    size_t changed = 0;
    for (const auto &id : before) {
        changed += after.count(id) == 0 ? 1 : 0;
    }
    for (const auto &id : after) {
        changed += before.count(id) == 0 ? 1 : 0;
    }
    if (!sameKind || changed > FewRows) {
        setTracks(std::move(tracks));
        return;
    }

    // The rows going, last first.
    for (size_t i = m_tracks.size(); i-- > 0;) {
        if (after.count(m_tracks[i].sourceId) == 0) {
            beginRemoveRows(QModelIndex(), static_cast<int>(i), static_cast<int>(i));
            m_tracks.erase(m_tracks.begin() + static_cast<std::ptrdiff_t>(i));
            endRemoveRows();
        }
    }
    // Into the new order one move at a time (a sort by cues reorders when
    // the cues land, a staged move within the playlist shown moves a row),
    // a new row inserted where it goes: a move keeps the delegate, where a
    // layout change would make the view rebuild every row. Nothing moves
    // when the order held.
    for (size_t i = 0; i < tracks.size(); ++i) {
        if (i < m_tracks.size() && m_tracks[i].sourceId == tracks[i].sourceId) {
            continue;
        }
        size_t from = i + 1;
        while (from < m_tracks.size() && m_tracks[from].sourceId != tracks[i].sourceId) {
            ++from;
        }
        if (from < m_tracks.size()) {
            beginMoveRows(QModelIndex(), static_cast<int>(from), static_cast<int>(from), QModelIndex(),
                          static_cast<int>(i));
            std::rotate(m_tracks.begin() + static_cast<std::ptrdiff_t>(i),
                        m_tracks.begin() + static_cast<std::ptrdiff_t>(from),
                        m_tracks.begin() + static_cast<std::ptrdiff_t>(from) + 1);
            endMoveRows();
        } else {
            beginInsertRows(QModelIndex(), static_cast<int>(i), static_cast<int>(i));
            m_tracks.insert(m_tracks.begin() + static_cast<std::ptrdiff_t>(i), tracks[i]);
            endInsertRows();
        }
    }
    m_tracks = std::move(tracks);
    const bool deselected = cutSelectionToRows();
    if (!m_tracks.empty()) {
        emit dataChanged(index(0), index(static_cast<int>(m_tracks.size()) - 1));
    }
    if (deselected) {
        emit selectionChanged();
    }
}

std::string TrackListModel::importPathKey(const domain::Track &track)
{
    return track.sourceId.starts_with("import:") && !track.filePath.empty()
        ? application::normalizedPathKey(track.filePath) : std::string();
}

void TrackListModel::selectOnly(const QString &sourceId)
{
    const int row = indexOfSourceId(sourceId);
    if (row < 0) {
        return;
    }
    const domain::Track &track = m_tracks[static_cast<size_t>(row)];
    m_rangeStartId = track.sourceId;
    takeSelection(Selection{{track.sourceId, importPathKey(track)}}, track.sourceId);
}

void TrackListModel::toggleSelected(const QString &sourceId)
{
    const int row = indexOfSourceId(sourceId);
    if (row < 0) {
        return;
    }
    const domain::Track &track = m_tracks[static_cast<size_t>(row)];
    Selection selected = m_selected;
    if (selected.erase(track.sourceId) == 0) {
        selected.emplace(track.sourceId, importPathKey(track));
    }
    m_rangeStartId = track.sourceId;
    takeSelection(std::move(selected), track.sourceId);
}

void TrackListModel::selectRangeTo(const QString &sourceId, bool add)
{
    const int to = indexOfSourceId(sourceId);
    if (to < 0) {
        return;
    }
    int from = indexOfSourceId(QString::fromStdString(m_rangeStartId));
    if (from < 0) {
        from = indexOfSourceId(QString::fromStdString(m_currentId));
    }
    if (from < 0) {
        from = to;
    }
    m_rangeStartId = m_tracks[static_cast<size_t>(from)].sourceId;
    Selection selected = add ? m_selected : Selection();
    for (int row = std::min(from, to); row <= std::max(from, to); ++row) {
        const domain::Track &track = m_tracks[static_cast<size_t>(row)];
        selected.emplace(track.sourceId, importPathKey(track));
    }
    takeSelection(std::move(selected), m_tracks[static_cast<size_t>(to)].sourceId);
}

void TrackListModel::selectAll()
{
    if (m_tracks.empty()) {
        return;
    }
    Selection selected;
    selected.reserve(m_tracks.size());
    for (const domain::Track &track : m_tracks) {
        selected.emplace(track.sourceId, importPathKey(track));
    }
    const std::string current = selected.contains(m_currentId) ? m_currentId : m_tracks.front().sourceId;
    takeSelection(std::move(selected), current);
}

QVariantList TrackListModel::selectedTracks() const
{
    static const std::vector<std::pair<int, QString>> given{
        {SourceIdRole, QStringLiteral("sourceId")},
        {FilePathRole, QStringLiteral("filePath")},
        {TitleRole, QStringLiteral("title")},
        {PlaylistNamesRole, QStringLiteral("playlistNames")},
        {StreamingSourceRole, QStringLiteral("streamingSource")},
        {PendingAdditionRole, QStringLiteral("pendingAddition")},
        {PendingMoveRole, QStringLiteral("pendingMove")},
        {PendingImportRole, QStringLiteral("pendingImport")},
        {ImportChangeIdRole, QStringLiteral("importChangeId")},
        {AwaitingReadRole, QStringLiteral("awaitingRead")},
        {UnreadableRole, QStringLiteral("unreadable")},
        {RecordingRole, QStringLiteral("recording")},
    };
    QVariantList tracks;
    for (size_t i = 0; i < m_tracks.size(); ++i) {
        if (!m_selected.contains(m_tracks[i].sourceId)) {
            continue;
        }
        QVariantMap track;
        for (const auto &[role, name] : given) {
            track.insert(name, data(index(static_cast<int>(i)), role));
        }
        tracks.append(QVariant(track));
    }
    return tracks;
}

void TrackListModel::takeSelection(Selection selected, const std::string &current)
{
    if (selected == m_selected && current == m_currentId) {
        return;
    }
    const Selection before = std::exchange(m_selected, std::move(selected));
    m_currentId = current;
    repaintSelection(before);
    emit selectionChanged();
}

void TrackListModel::clearSelection()
{
    if (m_selected.empty()) {
        return;
    }
    const Selection before = std::exchange(m_selected, {});
    repaintSelection(before);
    emit selectionChanged();
}

void TrackListModel::setSelectionScope(const QString &scope)
{
    if (m_selectionScopeHeld) {
        m_selectionScopeWhileHeld = scope;
        return;
    }
    if (m_selectionScope == scope) {
        return;
    }
    m_selectionScope = scope;
    m_rangeStartId.clear();
    if (m_selected.empty() && m_currentId.empty()) {
        return;
    }
    const Selection before = std::exchange(m_selected, {});
    m_currentId.clear();
    repaintSelection(before);
    emit selectionChanged();
}

void TrackListModel::holdSelectionScope()
{
    if (!m_selectionScopeHeld) {
        m_selectionScopeHeld = true;
        m_selectionScopeWhileHeld = m_selectionScope;
    }
}

void TrackListModel::releaseSelectionScope()
{
    if (!m_selectionScopeHeld) {
        return;
    }
    m_selectionScopeHeld = false;
    if (m_selectionScopeWhileHeld != m_selectionScope) {
        setSelectionScope(m_selectionScopeWhileHeld);
        return;
    }
    const Selection before = m_selected;
    const std::string currentBefore = m_currentId;
    findImportedRows();
    cutSelectionToRows();
    if (m_selected != before || m_currentId != currentBefore) {
        repaintSelection(before);
        emit selectionChanged();
    }
}

void TrackListModel::moveSelectionScope(const QString &from, const QString &to)
{
    if (m_selectionScope == from) {
        m_selectionScope = to;
    }
}

void TrackListModel::findImportedRows()
{
    // Its file as a path key, and the id it was selected under.
    std::unordered_map<std::string, std::string> wanted;
    for (const auto &[id, pathKey] : m_selected) {
        if (!pathKey.empty() && indexOfSourceId(QString::fromStdString(id)) < 0) {
            wanted.emplace(pathKey, id);
        }
    }
    // The keys of a whole library are only made for these.
    for (size_t i = 0; i < m_tracks.size() && !wanted.empty(); ++i) {
        const domain::Track &track = m_tracks[i];
        if (track.filePath.empty()) {
            continue;
        }
        const auto it = wanted.find(application::normalizedPathKey(track.filePath));
        if (it == wanted.end()) {
            continue;
        }
        m_selected.erase(it->second);
        m_selected.emplace(track.sourceId, importPathKey(track));
        if (m_currentId == it->second) {
            m_currentId = track.sourceId;
        }
        if (m_rangeStartId == it->second) {
            m_rangeStartId = track.sourceId;
        }
        wanted.erase(it);
    }
}

bool TrackListModel::cutSelectionToRows()
{
    // Held: the rows and the list's name do not belong together yet.
    if (m_selectionScopeHeld || (m_selected.empty() && m_currentId.empty())) {
        return false;
    }
    Selection listed;
    bool currentListed = m_currentId.empty();
    bool rangeStartListed = m_rangeStartId.empty();
    for (const domain::Track &track : m_tracks) {
        if (currentListed && rangeStartListed && listed.size() == m_selected.size()) {
            break;
        }
        currentListed = currentListed || track.sourceId == m_currentId;
        rangeStartListed = rangeStartListed || track.sourceId == m_rangeStartId;
        if (m_selected.contains(track.sourceId)) {
            listed.emplace(track.sourceId, importPathKey(track));
        }
    }
    const bool changed = !currentListed || listed.size() != m_selected.size();
    m_selected = std::move(listed);
    if (!currentListed) {
        m_currentId.clear();
    }
    if (!rangeStartListed) {
        m_rangeStartId.clear();
    }
    return changed;
}

void TrackListModel::repaintSelection(const Selection &before)
{
    int first = -1;
    int last = -1;
    for (size_t i = 0; i < m_tracks.size(); ++i) {
        if (before.contains(m_tracks[i].sourceId) != m_selected.contains(m_tracks[i].sourceId)) {
            first = first < 0 ? static_cast<int>(i) : first;
            last = static_cast<int>(i);
        }
    }
    if (first >= 0) {
        emit dataChanged(index(first), index(last), {SelectedRole});
    }
}

void TrackListModel::setFallbackArtwork(std::shared_ptr<const FallbackArtwork> fallbackArtwork)
{
    m_fallbackArtwork = std::move(fallbackArtwork);
}

QString TrackListModel::artworkFor(const domain::Track &track) const
{
    return track.artworkPath.empty() ? fallbackArtworkFor(track) : toLocalFileUrl(track.artworkPath);
}

QString TrackListModel::fallbackArtworkFor(const domain::Track &track) const
{
    if (!m_fallbackArtwork) {
        return {};
    }
    const auto it = m_fallbackArtwork->find(track.sourceId);
    return it == m_fallbackArtwork->end() ? QString() : toLocalFileUrl(it->second);
}

int TrackListModel::indexOfSourceId(const QString &sourceId) const
{
    const std::string wanted = sourceId.toStdString();
    for (size_t i = 0; i < m_tracks.size(); ++i) {
        if (m_tracks[i].sourceId == wanted) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

QVariantMap TrackListModel::trackAt(int index) const
{
    QVariantMap m;
    if (index < 0 || static_cast<size_t>(index) >= m_tracks.size()) {
        return m;
    }
    const QModelIndex idx = createIndex(index, 0);
    const auto roles = roleNames();
    for (auto it = roles.constBegin(); it != roles.constEnd(); ++it) {
        m[QString::fromUtf8(it.value())] = data(idx, it.key());
    }
    return m;
}

namespace
{

LibraryCatalogCache *s_catalogCacheForTesting = nullptr;

std::function<void()> &rowReadGate()
{
    static std::function<void()> gate;
    return gate;
}

QVariantMap s_playlistOwnNamesForTesting;
QVariantList s_playlistNodesForTesting;

// Engine rows' fallback art: the same song's rekordbox art, matched on
// title and artist. Borrowed for every Engine row the rekordbox side has
// art for, not only the ones without art of their own: the readers no
// longer look for the art file, so an Engine row naming art that is not
// on the stick reads the same as one whose art is there, and only the
// image itself finds out, at display time.
// A track whose cover is on another stick gets the one inside its own file
// instead: a title and artist alone do not say which picture is right (#644).
std::shared_ptr<const FallbackArtwork> borrowRekordboxArt(const std::vector<domain::Track> &engineTracks,
                                                          const std::vector<domain::Track> &rekordboxTracks)
{
    std::unordered_map<std::string, std::string> artworkByTitleArtist;
    // Keyed as the rest of matching keys a song (#329): packed with "|",
    // title "A|B" by "C" borrowed the art of title "A" by "B|C".
    for (const auto &rbTrack : rekordboxTracks) {
        const auto key = domain::titleArtistKey(rbTrack);
        if (rbTrack.artworkPath.empty() || !key) {
            continue;
        }
        artworkByTitleArtist[*key] = rbTrack.artworkPath;
    }
    auto fallback = std::make_shared<FallbackArtwork>();
    for (const auto &track : engineTracks) {
        if (track.artworkElsewhere) {
            if (track.streamingSource.empty() && !track.filePath.empty()) {
                (*fallback)[track.sourceId] = track.filePath;
            }
            continue;
        }
        const auto key = domain::titleArtistKey(track);
        if (!key) {
            continue;
        }
        auto it = artworkByTitleArtist.find(*key);
        if (it != artworkByTitleArtist.end() && it->second != track.artworkPath) {
            (*fallback)[track.sourceId] = it->second;
        }
    }
    return fallback;
}

// Whether the system refuses to open this catalog's file. Every reader
// words a failed open its own way ("could not open", "unable to open
// database file"), so it is asked of the file itself. Never throws: it
// runs in the handler that turns a failure into a result.
bool catalogRefused(const std::string &catalog, const std::string &path) noexcept
{
    try {
        return infrastructure::probeReadAccess(LibraryCatalogCache::catalogFile(catalog, path))
            == infrastructure::ReadAccess::Denied;
    } catch (...) {
        return false;
    }
}

// Runs entirely on a background thread (see ScanController::scan()) - no
// access to the controller itself, so everything it needs travels in by
// value and its results travel back out: the Tracks result through the
// relay, then as the task's own result the Cues result for rekordbox and
// OneLibrary, or
// a cancelled or failed result in place of whichever did not happen.
ScanTaskResult runScanTask(LibraryCatalogCache *catalogCache, QString format, QString path,
                           QString siblingRekordboxPath, std::shared_ptr<QtProgressReporter> reporter,
                           std::shared_ptr<ScanPhaseRelay> relay, application::CancellationToken cancel,
                           std::uint64_t generation)
{
    const auto report = [generation](ScanTaskResult result) {
        result.generation = generation;
        return result;
    };
    // "onelibrary": path is the same PIONEER root rekordbox uses
    // (exportLibrary.db lives alongside export.pdb under it), not a
    // separate stored path. OneLibrary is a third view onto that same
    // side of the stick, not an independent catalog with its own
    // DetectedStick field.
    const std::string catalog =
        format == "rekordbox" ? "rekordbox" : (format == "engine" ? "engine" : "onelibrary");
    // Engine carries its cues in the catalog itself, so its Tracks stage
    // already has them. Both rekordbox catalogs read theirs from an
    // analysis file per track (OneLibrary too, since #59), so they have a
    // second phase.
    const bool cuesOutsideCatalog = catalog != "engine";
    bool tracksPublished = false;
    try {
        // One bar for what the page waits on (#58): this catalog's own
        // read and, for Engine, the rekordbox read its covers are
        // borrowed from. The cue and Full passes below run behind the
        // list and announce nothing.
        std::optional<size_t> planned =
            catalogCache->plannedUnits(catalog, path.toStdString(), LibraryCatalogCache::Detail::Tracks, cancel);
        if (planned && catalog == "engine" && !siblingRekordboxPath.isEmpty()) {
            const auto sibling = catalogCache->plannedUnits("rekordbox", siblingRekordboxPath.toStdString(),
                                                            LibraryCatalogCache::Detail::Tracks, cancel);
            planned = sibling ? std::optional<size_t>(*planned + *sibling) : std::nullopt;
        }
        application::PhasedProgress progress(*reporter, "Reading the library", planned.value_or(0));
        ScanTaskResult tracksResult;
        tracksResult.phase = ScanTaskResult::Phase::Tracks;
        // A damaged export.pdb entry (#508): the tracks that read are
        // listed, and the page says what was left out.
        LibraryCatalogCache::StagedTracks read = catalogCache->stagedTracksAllowingDamage(
            catalog, path.toStdString(), LibraryCatalogCache::Detail::Tracks, progress, cancel);
        tracksResult.tracks = std::move(read.tracks);
        tracksResult.damage = std::move(read.damage);

        if (catalog == "engine") {
            tracksResult.fallbackArtwork = borrowRekordboxArt(tracksResult.tracks, {});
        }
        if (catalog == "engine" && !siblingRekordboxPath.isEmpty()) {
            try {
                // A second catalog read, for the art only, through the
                // same cache and with the same reporter, so the bar does
                // not sit at 100% while it runs. The catalog alone: the
                // art is named there, and the cues are no use here.
                const auto rbTracks = catalogCache->tracksFor("rekordbox", siblingRekordboxPath.toStdString(),
                                                              LibraryCatalogCache::Detail::Tracks, progress, cancel);
                tracksResult.fallbackArtwork = borrowRekordboxArt(tracksResult.tracks, rbTracks);
            } catch (const application::OperationCancelled &) {
                throw;  // a cancel is a cancel, even during the nice-to-have part
            } catch (const std::exception &) {
                // Borrowing cover art from the sibling library is a
                // nice-to-have, never let it break browsing Engine
                // tracks on their own.
            }
        }
        cancel.throwIfCancelled();
        PlaylistPathsRead playlists = playlistPathsIn(catalog, path.toStdString());
        tracksResult.playlistPaths = std::move(playlists.paths);
        for (auto &node : playlists.nodes) {
            if (!node.titles.empty()) {
                tracksResult.playlistNodes.push_back({std::move(node.path), node.titles.back(), static_cast<int>(node.titles.size()) - 1,
                                                      node.folder, std::move(node.titles)});
            }
        }
        tracksResult.playlistReadError = QString::fromStdString(playlists.error);
        if (!tracksResult.damage.playlistsUnread.empty()) {
            // The tree may have read and its entries not, or the other way
            // round: either way the page says the one thing to do.
            tracksResult.playlistNodes.clear();
            tracksResult.playlistPaths.clear();
            tracksResult.playlistReadError =
                QStringLiteral("export.pdb has a damaged playlist entry. Export your library from rekordbox again");
        }
        tracksResult.views = makeTrackViews(tracksResult.tracks);
        tracksResult.cuesPending = cuesOutsideCatalog;
        tracksResult.generation = generation;
        emit relay->tracksRead(std::make_shared<ScanTaskResult>(std::move(tracksResult)));
        tracksPublished = true;
        if (cuesOutsideCatalog) {
            // The cues: waits for the prefetch's cue pass when it is
            // reading this catalog already, runs the pass here otherwise.
            // No progress reported: the list is up, and the page says the
            // cues are on their way without a bar over it.
            ScanTaskResult cuesResult;
            cuesResult.phase = ScanTaskResult::Phase::Cues;
            cuesResult.tracks = catalogCache
                                    ->stagedTracksAllowingDamage(catalog, path.toStdString(),
                                                                 LibraryCatalogCache::Detail::Cues,
                                                                 application::NullProgressReporter::instance(), cancel)
                                    .tracks;
            // Checked again: a wait on another thread's pass does not see
            // the cancel, and a page that has let go of this scan must not
            // get its cues after all.
            cancel.throwIfCancelled();
            cuesResult.generation = generation;
            emit relay->tracksRead(std::make_shared<ScanTaskResult>(std::move(cuesResult)));
        }

        // And the rest: a catalog that records no length for a track (an
        // Engine 3.x library leaves most of them out) gets it from the
        // Full stage, which probes the file, so a list that showed those
        // rows without a length fills them in. Waits for the prefetch's
        // Full pass or runs it here, like the cues.
        ScanTaskResult fullResult;
        fullResult.phase = ScanTaskResult::Phase::Full;
        fullResult.tracks = catalogCache
                                ->stagedTracksAllowingDamage(catalog, path.toStdString(),
                                                             LibraryCatalogCache::Detail::Full,
                                                             application::NullProgressReporter::instance(), cancel)
                                .tracks;
        cancel.throwIfCancelled();
        return report(std::move(fullResult));
    } catch (const application::OperationCancelled &) {
        ScanTaskResult cancelled;
        cancelled.phase = tracksPublished ? ScanTaskResult::Phase::Cues : ScanTaskResult::Phase::Tracks;
        cancelled.cancelled = true;
        return report(std::move(cancelled));
    } catch (const std::exception &e) {
        ScanTaskResult failed;
        failed.phase = tracksPublished ? ScanTaskResult::Phase::Cues : ScanTaskResult::Phase::Tracks;
        failed.errorMessage = QString::fromStdString(e.what());
        if (looksLikeDeviceError(failed.errorMessage)) {
            std::error_code ec;
            failed.errorMessage = readFailureMessage(failed.errorMessage,
                                                     !std::filesystem::exists(pathFromUtf8(path.toStdString()), ec));
        }
        failed.accessDenied = catalogRefused(catalog, path.toStdString());
        if (const auto version = unsupportedSchemaVersion(failed.errorMessage); version && !failed.accessDenied) {
            failed.unsupportedSchema = *version;
            failed.errorMessage = unsupportedSchemaMessage(*version, ReadSite::Stick, true);  // the dialog has a Check for updates button
        }
        return report(std::move(failed));
    } catch (...) {
        ScanTaskResult failed;
        failed.phase = tracksPublished ? ScanTaskResult::Phase::Cues : ScanTaskResult::Phase::Tracks;
        failed.errorMessage = QStringLiteral("Unknown error");
        return report(std::move(failed));
    }
}

}  // namespace

void ScanController::setCatalogCacheForTesting(LibraryCatalogCache *cache)
{
    s_catalogCacheForTesting = cache;
}

void ScanController::setRowReadGateForTesting(std::function<void()> gate)
{
    rowReadGate() = std::move(gate);
}

void ScanController::setPlaylistOwnNamesForTesting(const QVariantMap &names)
{
    s_playlistOwnNamesForTesting = names;
}

void ScanController::setPlaylistNodesForTesting(const QVariantList &nodes)
{
    s_playlistNodesForTesting = nodes;
}

ScanController::ScanController(QObject *parent) : QObject(parent), m_mixFit(new MixFitController(this))
{
    connect(&m_watcher, &QFutureWatcher<ScanTaskResult>::finished, this, &ScanController::onScanFinished);
    connect(&m_recordingsWatcher, &QFutureWatcher<RecordingsListing>::finished, this,
            &ScanController::onRecordingsListed);
    connect(&RecordingsChanges::instance(), &RecordingsChanges::changed, this, [this](const QString &stickRoot) {
        if (RecordingsChanges::sameStick(stickRoot, m_recordingsRoot)) {
            refreshRecordings();
        }
    });
}

ScanController::~ScanController()
{
    m_scanCancel.cancel();
}

void ScanController::scan(const QString &format, const QString &path, const QString &siblingRekordboxPath)
{
    if (m_busy) {
        return;  // a scan is already running, never overlap two
    }
    // This scan reads them.
    m_rowsRequest.cancel();
    m_rowsToRead.clear();
    // A cue phase still running belongs to the list this scan replaces.
    m_scanCancel.cancel();
    setCuesPending(false);
    setErrorMessage({}, false);
    setPlaylistsRead({});
    m_tracksLeftOut = 0;
    m_tracksUncounted = false;
    setScanProgress(0, 0);
    setBusy(true);

    // The reporter is owned by the background task (via shared_ptr, kept
    // alive for exactly as long as the task runs), not by this controller.
    // If the user navigates away and this ScanController is destroyed
    // mid-scan, the task keeps running harmlessly in the background instead
    // of touching a dangling object. Signals are connected with `this` as
    // the context object, so Qt stops delivering them once we're gone.
    // The task's reference is usually the last one; makeMainThreadShared()
    // sees that the reporter and the relay are destroyed here all the same.
    auto reporter = makeMainThreadShared<QtProgressReporter>();
    connect(reporter.get(), &QtProgressReporter::started, this,
            [this](const QString &, int total) { setScanProgress(0, total); });
    connect(reporter.get(), &QtProgressReporter::progressed, this,
            [this](int current) { setScanProgress(current, m_scanTotal); });

    auto relay = makeMainThreadShared<ScanPhaseRelay>();
    connect(relay.get(), &ScanPhaseRelay::tracksRead, this, &ScanController::onTracksRead);

    // Another stick: what was listed of the last one is not this one's.
    if (const QString root = stickRootOf(path); !RecordingsChanges::sameStick(root, m_recordingsRoot)) {
        m_recordingsRoot = root;
        setRecordingsListed(false);
        emit recordingsListingChanged();
        if (!m_recordings.empty()) {
            m_recordings.clear();
            m_recordingStates.clear();
            m_recordingCopies.clear();
            emit recordingsChanged();
            if (m_showRecordings) {
                applyFilters(true);
            }
        }
    }
    LibraryCatalogCache *cache =
        s_catalogCacheForTesting != nullptr ? s_catalogCacheForTesting : &LibraryCatalogCache::instance();
    m_scanFormat = format;
    m_scanPath = path;
    m_scanCancel = application::CancellationToken();
    ++m_scanGeneration;
    m_scanReading = true;
    m_scanCorrectsMp3 = domain::MatchingPolicy::correctMp3CueTiming();
    // A read: its own thread, not the writes' pool (see runRead()).
    m_watcher.setFuture(runRead([cache, format, path, siblingRekordboxPath, reporter, relay, cancel = m_scanCancel,
                                 generation = m_scanGeneration]() {
        return runScanTask(cache, format, path, siblingRekordboxPath, reporter, relay, cancel, generation);
    }));
}

void ScanController::cancelScan()
{
    if (!m_busy && !m_cuesPending) {
        return;
    }
    // Let go at once, in either phase, and say so once. The read notices
    // the cancel at its next track, or once the pass it is waiting on is
    // done, and whatever it reports then belongs to a generation nobody
    // is listening for. That matters in the Tracks phase too: the task
    // may have relayed its list a moment before this, still queued for
    // this thread. Under the old generation that list was published after
    // the cancel and the page popped from under it, and every handler of
    // tracksPublished ran for a scan the user had just cancelled.
    m_scanCancel.cancel();
    ++m_scanGeneration;
    setCuesPending(false);
    setBusy(false);
    emit scanCancelled();
}

void ScanController::onTracksRead(std::shared_ptr<ScanTaskResult> result)
{
    if (result) {
        handleResult(*result);
    }
}

void ScanController::onScanFinished()
{
    QString thrown;
    ScanTaskResult result = takeResult(m_watcher, &thrown);
    if (!thrown.isEmpty()) {
        // The task catches everything it throws, so this is one that got
        // out anyway; it belongs to the scan the watcher is watching.
        result.generation = m_scanGeneration;
        result.errorMessage = thrown;
    }
    m_scanReading = false;
    // A result of Phase::Tracks was published through the relay already.
    if (result.cancelled || !result.errorMessage.isEmpty() || result.phase != ScanTaskResult::Phase::Tracks) {
        handleResult(result);
    }
    if (!m_scanReading && !m_rowsToRead.isEmpty()) {
        readRowsAgain({});
    }
}

void ScanController::readRowsAgain(const QStringList &files)
{
    m_rowsToRead += files;
    if (m_scanReading || m_rowsToRead.isEmpty()) {
        return;
    }
    const auto notRead = [this](const QString &) {
        m_rowsToRead.clear();
        emit rowsNotRead();
    };
    if (m_listedGeneration != m_scanGeneration
        || m_scanCorrectsMp3 != domain::MatchingPolicy::correctMp3CueTiming()) {
        notRead({});
        return;
    }
    // Restarted: a read under way may have seen the stick before this save.
    m_rowsRequest.restart(
        QStringLiteral("rows"), stickRootOf(m_scanPath),
        [tracks = m_allTracks, files = m_rowsToRead, format = m_scanFormat.toStdString(),
         path = m_scanPath.toStdString(), gate = rowReadGate()](application::CancellationToken cancel) {
            if (gate) {
                gate();
            }
            std::set<std::string> wanted;
            for (const QString &file : files) {
                wanted.insert(application::normalizedPathKey(file.toStdString()));
            }
            std::vector<bool> takes(tracks.size(), false);
            std::set<std::string> found;
            std::set<std::string> analyses;
            for (std::size_t i = 0; i < tracks.size(); ++i) {
                if (tracks[i].filePath.empty()) {
                    continue;
                }
                const std::string key = application::normalizedPathKey(tracks[i].filePath);
                if (wanted.contains(key)) {
                    takes[i] = true;
                    found.insert(key);
                    if (!tracks[i].analysisFile.empty()) {
                        analyses.insert(tracks[i].analysisFile);
                    }
                }
            }
            if (found.size() != wanted.size()) {
                throw std::runtime_error("a saved file is not in the list");
            }
            // Another file's row can name the same analysis file, whose cues
            // are its own then.
            std::vector<domain::Track> rows;
            for (std::size_t i = 0; i < tracks.size(); ++i) {
                if (takes[i] || analyses.contains(tracks[i].analysisFile)) {
                    rows.push_back(tracks[i]);
                }
            }
            LibraryCatalogCache::readCuesAgain(format, path, rows, cancel);
            return rows;
        },
        {[this](std::vector<domain::Track> &&rows) { takeRows(std::move(rows)); },
         [notRead](const QString &why) {
             qWarning().noquote() << "browse: the saved tracks could not be read by themselves:" << why;
             notRead(why);
         },
         [] {}});
}

void ScanController::takeRows(std::vector<domain::Track> &&rows)
{
    m_rowsToRead.clear();
    // The whole row: m_allTracks only ever changes as a scan lands, and none
    // has since the read took its copy: scan() cancels the read, and the read
    // waits for a scan (m_scanReading).
    for (domain::Track &row : rows) {
        if (const domain::Track *listed = trackWithSourceId(row.sourceId)) {
            m_allTracks[static_cast<std::size_t>(listed - m_allTracks.data())] = std::move(row);
        }
    }
    dropFileIndex();
    applyFilters(true);
    emit tracksPublished(true);
}

void ScanController::handleResult(ScanTaskResult &result)
{
    if (result.generation != m_scanGeneration) {
        return;
    }

    if (result.cancelled) {
        setCuesPending(false);
        setBusy(false);
        emit scanCancelled();
        return;
    }
    if (!result.errorMessage.isEmpty()) {
        // A failed cue phase leaves the list it already published up. The
        // rows the last save wrote go all the same: the read that was to
        // give them their identity on the stick has not.
        if (!m_importRows.empty()) {
            supersedeLandedRows();
            applyFilters(true);
        }
        m_listedGeneration = 0;
        setErrorMessage(result.errorMessage, result.accessDenied, result.unsupportedSchema);
        setCuesPending(false);
        setBusy(false);
        return;
    }
    switch (result.phase) {
    case ScanTaskResult::Phase::Tracks:
        publishTracks(result);
        break;
    case ScanTaskResult::Phase::Cues:
        publishCues(result);
        break;
    case ScanTaskResult::Phase::Full:
        publishDetails(result);
        break;
    }
}

void ScanController::publishDetails(ScanTaskResult &result)
{
    // The same tracks with the lengths and sizes the Full stage added.
    // Nothing about the page's state changes: the rows update where
    // they stand, and only a listener that cares hears about it.
    nameMemberships(result.tracks);
    m_allTracks = std::move(result.tracks);
    dropImportPathKeys();
    applyFilters(true);
    emit detailsPublished();
}

void ScanController::nameMemberships(std::vector<domain::Track> &tracks) const
{
    for (domain::Track &track : tracks) {
        for (domain::PlaylistMembership &membership : track.playlists) {
            membership.name = m_playlistsNamed.of(membership);
        }
    }
}

void ScanController::publishTracks(ScanTaskResult &result)
{
    m_listedGeneration = result.generation;
    m_listedFormat = m_scanFormat;
    m_listedPath = m_scanPath;
    // First of all what each playlist is called: by the tree, which has the
    // empty ones, and by the tracks, for one the tree does not list.
    m_playlistsNamed = {};
    m_playlistsNamed.count(result.tracks);
    for (const auto &node : result.playlistNodes) {
        m_playlistsNamed.count({node.path, -1, 0, node.titles});
    }
    nameMemberships(result.tracks);
    std::erase_if(result.playlistPaths, [this](const std::string &path) { return m_playlistsNamed.shared(path); });
    for (auto &node : result.playlistNodes) {
        node.path = m_playlistsNamed.of({node.path, -1, 0, node.titles});
    }

    std::set<std::string> uniquePlaylistNames;
    std::unordered_map<std::string, int> countByPlaylist;
    for (const auto &track : result.tracks) {
        for (const auto &playlist : track.playlists) {
            uniquePlaylistNames.insert(playlist.name);
            countByPlaylist[playlist.name]++;
        }
    }
    // A playlist without tracks is still one: listed, at 0, so a new one
    // shows up once it is made, and an emptied one does not vanish.
    for (const auto &path : result.playlistPaths) {
        uniquePlaylistNames.insert(path);
    }
    m_scannedPlaylistOwnNames.clear();
    for (const auto &node : result.playlistNodes) {
        m_scannedPlaylistOwnNames[QString::fromStdString(node.path)] = QString::fromStdString(node.ownName);
    }
    for (auto it = s_playlistOwnNamesForTesting.constBegin(); it != s_playlistOwnNamesForTesting.constEnd(); ++it) {
        m_scannedPlaylistOwnNames[it.key()] = it.value();
    }
    m_scannedPlaylistNames.clear();
    m_scannedPlaylistTrackCounts.clear();
    m_scannedTreeRows.clear();
    // The players' order first: each node as its library lists it, folders
    // before what they hold. A folder that holds tracks of its own (Engine's
    // can) is a playlist as well; one that holds none is a row, not a
    // playlist. Two of one title in one folder are one row: nothing a
    // row can say tells them apart.
    std::set<std::string> placed;
    QStringList above;  // the rows the next one can be in, by depth
    const auto place = [&](const std::string &path, const std::string &own, int depth, bool folder, bool playlist) {
        above.resize(std::min<qsizetype>(above.size(), depth));
        const QString parent = above.isEmpty() ? QString() : above.back();
        above << QString::fromStdString(path);
        if (!placed.insert(path).second) {
            return;
        }
        m_scannedTreeRows.push_back(
            {QString::fromStdString(path), QString::fromStdString(own), depth, folder, playlist, parent});
        if (playlist) {
            m_scannedPlaylistNames << QString::fromStdString(path);
            m_scannedPlaylistTrackCounts[QString::fromStdString(path)] = countByPlaylist[path];
        }
    };
    for (qsizetype i = 0; i < s_playlistNodesForTesting.size(); ++i) {
        const QVariantMap node = s_playlistNodesForTesting.at(i).toMap();
        result.playlistNodes.insert(result.playlistNodes.begin() + i,
                                    {node.value(QStringLiteral("path")).toString().toStdString(),
                                     node.value(QStringLiteral("ownName")).toString().toStdString(),
                                     node.value(QStringLiteral("depth")).toInt(),
                                     node.value(QStringLiteral("folder")).toBool()});
    }
    for (const auto &node : result.playlistNodes) {
        const bool playlist = !node.folder || countByPlaylist[node.path] > 0;
        place(node.path, node.ownName, node.depth, node.folder, playlist);
    }
    // What only the tracks name (the library's tree does not list it), by
    // name, at the end.
    for (const auto &name : uniquePlaylistNames) {
        place(name, name, 0, false, true);
    }
    loadCollapsedPlaylistFolders();
    // The fallback art first: the thumbnails take the covers as the rows
    // serve them, borrowed ones included.
    m_model.setFallbackArtwork(std::move(result.fallbackArtwork));
    collectPlaylistThumbnails(result.tracks);
    m_previousPlaylistAliases = m_playlistAliases;
    m_playlistAliases = treeAliases(m_playlistRenames);
    m_model.setPlaylistAliases(m_playlistAliases);
    rebuildPlaylistNames();

    // m_allTracks (which totalTrackCount() reads) must be updated before
    // playlistNamesChanged fires. QML bindings that read totalTrackCount
    // in response to that signal would otherwise see the previous scan's
    // track count for one notification cycle.
    m_allTracks = std::move(result.tracks);
    dropImportPathKeys();
    offerTracksForListening();
    // The stick read again: what the last save wrote is in it (or is not
    // there to show), and its landed rows go.
    supersedeLandedRows();
    // Before the list and before busy clears, so whatever reacts to
    // either already knows whether the cue counts it sees are final.
    setCuesPending(result.cuesPending);

    // Playlist selection is catalog-specific (a name picked in one
    // format's playlist list may not exist, or mean the same thing, in
    // another), so that's cleared on every fresh scan. The search query
    // is not: it's just free text, and the search field's own displayed
    // text doesn't get cleared alongside it (there's no reverse binding
    // from m_currentSearchQuery back to the QML field), so clearing it
    // here used to leave the field showing a query no longer actually
    // applied. Keeping it applied here instead means the field's text
    // and the actually-filtered results never drift apart.
    //
    // Cleared BEFORE the names are announced: the page picks its playlist
    // again in that signal (the one it showed last), and a clear after
    // it threw that pick away, so the list showed every track under a
    // sidebar that said otherwise.
    m_currentPlaylistFilter.clear();
    m_folderMode = false;
    m_folderPlaylists.clear();
    m_shownView.clear();
    setShowRecordings(false);
    // Before the names too: the page picks its view again in that signal.
    if (!(m_views == result.views)) {
        m_views = std::move(result.views);
        ++m_viewsRevision;
        emit viewsChanged();
    }
    setPlaylistsRead(result.playlistReadError);
    m_tracksLeftOut = result.damage.tracksLeftOut;
    m_tracksUncounted = result.damage.tracksUncounted;
    emit playlistNamesChanged();
    applyFilters();

    setBusy(false);
    emit tracksPublished(false);
    // The recordings are no library's: listed beside it, once it is up.
    refreshRecordings();
}

void ScanController::publishCues(ScanTaskResult &result)
{
    // The same tracks with their cues: the playlists are what they were,
    // and so is whatever the page has selected among them, so none of
    // that is announced again. The rows update where they stand.
    nameMemberships(result.tracks);
    m_allTracks = std::move(result.tracks);
    dropImportPathKeys();
    applyFilters(true);
    setCuesPending(false);
    emit tracksPublished(true);
}

namespace
{

// The title of a playlist a staged rename lists as `shown`, in the folder
// listed as `parent` (empty: at the top level).
QString titleUnder(const QString &parent, const QString &shown)
{
    if (parent.isEmpty()) {
        return shown;
    }
    const QString prefix = parent + QLatin1Char('/');
    return shown.startsWith(prefix) ? shown.mid(prefix.size())
                                    : shown.mid(shown.lastIndexOf(QLatin1Char('/')) + 1);  // path-ok: display only, strips a parent from a shown name
}

}  // namespace

void ScanController::rebuildPlaylistNames()
{
    m_playlistNames.clear();
    m_playlistTrackCounts.clear();
    m_playlistThumbnails.clear();
    m_playlistThumbnails[QString()] = m_scannedPlaylistThumbnails.value(QString());
    for (const QString &name : m_scannedPlaylistNames) {
        const QString shown = aliasedPlaylistName(m_playlistAliases, name);
        m_playlistNames << shown;
        m_playlistTrackCounts[shown] = m_scannedPlaylistTrackCounts.value(name);
        m_playlistThumbnails[shown] = m_scannedPlaylistThumbnails.value(name, QString());
    }
    m_playlistTreeRows.clear();
    m_playlistTreeRows.reserve(static_cast<qsizetype>(m_scannedTreeRows.size()));
    for (const ScannedTreeRow &row : m_scannedTreeRows) {
        const QString shown = aliasedPlaylistName(m_playlistAliases, row.path);
        // The own title as playlistOwnName() works it out, here once per row
        // rather than a walk of every node per call.
        const QString shownParent = aliasedPlaylistName(m_playlistAliases, row.parent);
        const QString shownOwn = shown == row.path ? row.ownName : titleUnder(shownParent, shown);
        m_playlistTreeRows.append(QVariantMap{{QStringLiteral("path"), shown},
                                              {QStringLiteral("key"), row.path},
                                              {QStringLiteral("name"), shownOwn},
                                              {QStringLiteral("depth"), row.depth},
                                              {QStringLiteral("folder"), row.folder},
                                              {QStringLiteral("playlist"), row.playlist},
                                              {QStringLiteral("parent"), shownParent}});
    }
}

QString ScanController::collapsedFoldersSettingsKey() const
{
    // The stick by its identity (a strong one when the stick list has it),
    // then the catalog: a stick's rekordbox and Engine trees are not one.
    const QString root = stickRootOf(m_scanPath);
    auto *registry = EditSessionRegistry::instance();
    const QString identity = registry != nullptr ? registry->probeStickIdentity(root).id : QString();
    const QString stick = identity.isEmpty() ? root : identity;
    const QString name = stick + QLatin1Char('|') + m_scanFormat;
    return QStringLiteral("playlistFolders/closed/") + QString::fromLatin1(QUrl::toPercentEncoding(name));
}

void ScanController::loadCollapsedPlaylistFolders()
{
    QStringList closed;
    if (!m_scanPath.isEmpty()) {
        const QSettings settings = openSeabassSettings();
        closed = settings.value(collapsedFoldersSettingsKey()).toStringList();
    }
    if (closed != m_collapsedPlaylistFolders) {
        m_collapsedPlaylistFolders = closed;
        emit collapsedPlaylistFoldersChanged();
    }
}

void ScanController::setPlaylistFolderCollapsed(const QString &path, bool collapsed)
{
    if (path.isEmpty() || m_collapsedPlaylistFolders.contains(path) == collapsed) {
        return;
    }
    if (collapsed) {
        m_collapsedPlaylistFolders << path;
    } else {
        m_collapsedPlaylistFolders.removeAll(path);
    }
    if (!m_scanPath.isEmpty()) {
        QSettings settings = openSeabassSettings();
        const QString key = collapsedFoldersSettingsKey();
        if (m_collapsedPlaylistFolders.isEmpty()) {
            settings.remove(key);
        } else {
            settings.setValue(key, m_collapsedPlaylistFolders);
        }
    }
    emit collapsedPlaylistFoldersChanged();
}

QString ScanController::playlistOwnName(const QString &shown) const
{
    for (auto it = m_scannedPlaylistOwnNames.constBegin(); it != m_scannedPlaylistOwnNames.constEnd(); ++it) {
        const QString &scanned = it.key();
        if (aliasedPlaylistName(m_playlistAliases, scanned) != shown) {
            continue;
        }
        if (scanned == shown) {
            return it.value().toString();
        }
        // Renamed, itself or a folder above it: what is left of `shown`
        // after the folder it is in, as that is listed now.
        const auto row = std::find_if(m_scannedTreeRows.begin(), m_scannedTreeRows.end(),
                                      [&scanned](const ScannedTreeRow &r) { return r.path == scanned; });
        return titleUnder(row == m_scannedTreeRows.end() ? QString() : aliasedPlaylistName(m_playlistAliases, row->parent),
                          shown);
    }
    return shown.mid(shown.lastIndexOf(QLatin1Char('/')) + 1);  // path-ok: display only, strips a parent from a shown name
}

void ScanController::collectPlaylistThumbnails(const std::vector<domain::Track> &tracks)
{
    constexpr int kThumbnailCovers = 4;
    // A playlist's tracks in its own order, as its summary's mosaic takes
    // them; the library's in scan order, as Browse lists them.
    std::unordered_map<std::string, std::vector<std::pair<int, const domain::Track *>>> byPlaylist;
    QStringList library;
    for (const auto &track : tracks) {
        for (const auto &membership : track.playlists) {
            byPlaylist[membership.name].emplace_back(membership.position, &track);
        }
        if (library.size() < kThumbnailCovers) {
            const QString source = m_model.artworkFor(track);
            if (!source.isEmpty() && !library.contains(source)) {
                library << source;
            }
        }
    }
    const auto sourceFor = [](const QStringList &covers) {
        const QString id = PlaylistThumbnailProvider::idForCovers(covers);
        return id.isEmpty() ? QString() : QStringLiteral("image://playlist-thumb/") + id;
    };
    m_scannedPlaylistThumbnails.clear();
    m_scannedPlaylistThumbnails[QString()] = sourceFor(library);
    for (auto &[name, entries] : byPlaylist) {
        std::stable_sort(entries.begin(), entries.end(),
                         [](const auto &a, const auto &b) { return a.first < b.first; });
        QStringList covers;
        for (const auto &[position, track] : entries) {
            const QString source = m_model.artworkFor(*track);
            if (!source.isEmpty() && !covers.contains(source)) {
                covers << source;
                if (covers.size() == kThumbnailCovers) {
                    break;
                }
            }
        }
        m_scannedPlaylistThumbnails[QString::fromStdString(name)] = sourceFor(covers);
    }
}

QString ScanController::scannedPlaylistName(const QVariantMap &aliases, const QString &shown)
{
    for (auto it = aliases.constBegin(); it != aliases.constEnd(); ++it) {
        if (it.value().toString() == shown) {
            return it.key();
        }
    }
    return shown;
}

QVariantMap ScanController::treeAliases(const QVariantMap &renames) const
{
    QVariantMap aliases;
    if (renames.isEmpty()) {
        return aliases;
    }
    // By the tree: a row is inside a renamed folder only where the tree
    // says so, never because its path starts with the folder's and a "/"
    // (#324). Folders come before what they hold, so each row's folder has
    // its name by the time the row is reached. Inside a renamed folder a
    // rename of its own is not looked at: its new path is under the old one.
    for (const ScannedTreeRow &row : m_scannedTreeRows) {
        if (const auto folder = aliases.constFind(row.parent); !row.parent.isEmpty() && folder != aliases.constEnd()) {
            aliases.insert(row.path, QString(folder.value().toString() + QLatin1Char('/') + row.ownName));
        } else if (renames.contains(row.path)) {
            aliases.insert(row.path, renames.value(row.path));
        }
    }
    // A rename of a path the tree does not list stands as it is.
    for (auto it = renames.constBegin(); it != renames.constEnd(); ++it) {
        if (!aliases.contains(it.key())) {
            aliases.insert(it.key(), it.value());
        }
    }
    return aliases;
}

void ScanController::setPlaylistAliases(const QVariantMap &renames)
{
    if (m_playlistRenames == renames) {
        return;
    }
    m_playlistRenames = renames;
    const QVariantMap aliases = treeAliases(renames);
    // The playlist shown keeps being shown across a rename or its
    // take-back, under the name it has now.
    const QString filterAfter = m_currentPlaylistFilter.isEmpty()
        ? QString() : aliasedPlaylistName(aliases, scannedPlaylistName(m_currentPlaylistFilter));
    QStringList foldersAfter;
    for (const QString &playlist : m_folderPlaylists) {
        foldersAfter << aliasedPlaylistName(aliases, scannedPlaylistName(playlist));
    }
    m_previousPlaylistAliases = m_playlistAliases;
    m_playlistAliases = aliases;
    m_model.setPlaylistAliases(aliases);
    m_currentPlaylistFilter = filterAfter;
    m_folderPlaylists = foldersAfter;
    rebuildPlaylistNames();
    emit playlistNamesChanged();
    applyFilters();
}

QString ScanController::currentPlaylistName(const QString &name) const
{
    // Spelled under the aliases before their last change, or as scanned:
    // either way back to the scanned path, then under the aliases now.
    return aliasedPlaylistName(m_playlistAliases, scannedPlaylistName(m_previousPlaylistAliases, name));
}

void ScanController::setShowRecordings(bool show)
{
    if (m_showRecordings != show) {
        m_showRecordings = show;
        emit showingRecordingsChanged();
    }
}

void ScanController::showRecordings()
{
    m_folderMode = false;
    m_folderPlaylists.clear();
    m_shownView.clear();
    m_currentPlaylistFilter = m_recordingsPlaylist;
    setShowRecordings(true);
    applyFilters();
}

void ScanController::setRecordingsPlaylist(const QString &playlist)
{
    if (m_recordingsPlaylist == playlist) {
        return;
    }
    const QString before = m_recordingsPlaylist;
    m_recordingsPlaylist = playlist;
    emit recordingsPlaylistChanged();
    if (m_showRecordings) {
        if (playlist.isEmpty()) {
            // No playlist to show them with (Experimental off): the view
            // of the recordings is left in the same step, for the
            // playlist it showed, rather than showing the recordings alone.
            m_currentPlaylistFilter = before;
            setShowRecordings(false);
        } else {
            // Shown already: with the playlist it is shown with now.
            m_currentPlaylistFilter = playlist;
        }
        applyFilters();
    }
    refreshRecordings();
}

void ScanController::setRecordingsEnabled(bool enabled)
{
    if (m_recordingsEnabled == enabled) {
        return;
    }
    m_recordingsEnabled = enabled;
    emit recordingsEnabledChanged();
    if (enabled) {
        refreshRecordings();
        return;
    }
    // A listing under way lands nowhere (onRecordingsListed()).
    setRecordingsListing(false);
    setRecordingsListed(false);
    if (!m_recordings.empty()) {
        m_recordings.clear();
        m_recordingStates.clear();
        m_recordingCopies.clear();
        emit recordingsChanged();
        if (m_showRecordings) {
            applyFilters(true);
        }
    }
}

void ScanController::refreshRecordings()
{
    if (!m_recordingsEnabled || m_recordingsRoot.isEmpty()) {
        return;
    }
    // A listing asked for while one runs replaces it: the watcher hears
    // only the newest, and the older one, which holds nothing of this
    // controller, ends on its own. The header states give an unfinished
    // WAV's length and say that it is one.
    // Listed only with Experimental on, which reads the header states as
    // the Recordings page does with it (listRecordingsOnStick()).
    // The FLACs of the recordings' playlist, which a recording saved as
    // FLAC and added to the library is one of.
    std::vector<std::string> flacs;
    if (!m_recordingsPlaylist.isEmpty()) {
        const std::string playlist = scannedPlaylistName(m_recordingsPlaylist).toStdString();
        for (const domain::Track &track : m_allTracks) {
            const bool inIt = std::any_of(track.playlists.begin(), track.playlists.end(),
                                          [&playlist](const auto &membership) { return listedAs(membership, playlist); });
            const QString file = QString::fromStdString(track.filePath);
            if (inIt && file.endsWith(QStringLiteral(".flac"), Qt::CaseInsensitive)) {
                flacs.push_back(track.filePath);
            }
        }
    }
    m_recordingsWatcher.setFuture(
        runRead([root = m_recordingsRoot, experimental = m_recordingsEnabled, flacs = std::move(flacs)]() {
            RecordingsListing listing;
            listing.listed = listRecordingsOnStick(root, experimental);
            listing.copies = libraryCopiesOf(listing.listed, flacs);
            return listing;
        }));
    setRecordingsListing(true);
}

QVariantMap ScanController::recordingAt(const QString &filePath) const
{
    for (std::size_t i = 0; i < m_recordings.size(); ++i) {
        const application::Recording &recording = m_recordings[i];
        if (qtPathFromUtf8(recording.path) != filePath) {
            continue;
        }
        // As the Recordings page's row of it, by one mapping.
        return RecordingListModel::rowOf(recording, m_recordingStates[i]);
    }
    return {};
}

void ScanController::setRecordingsListing(bool listing)
{
    if (m_recordingsListing != listing) {
        m_recordingsListing = listing;
        emit recordingsListingChanged();
    }
}

void ScanController::setRecordingsListed(bool listed)
{
    if (m_recordingsListed != listed) {
        m_recordingsListed = listed;
        emit recordingsListingChanged();
    }
}

void ScanController::onRecordingsListed()
{
    if (!m_recordingsEnabled) {
        return;
    }
    QString thrown;
    RecordingsListing taken = takeResult(m_recordingsWatcher, &thrown);
    RecordingsListResult &result = taken.listed;
    setRecordingsListing(false);
    // Of the stick read before this one: the scan of this one lists it.
    if (thrown.isEmpty() && !RecordingsChanges::sameStick(result.stickRoot, m_recordingsRoot)) {
        return;
    }
    // A listing that failed changes nothing: the rows listed before stay.
    if (!thrown.isEmpty() || !result.error.isEmpty()) {
        return;
    }
    std::vector<application::Recording> recordings = std::move(result.listing.recordings);
    std::vector<RecordingListModel::HeaderState> states = std::move(result.states);
    states.resize(recordings.size());
    std::vector<std::string> copies = std::move(taken.copies);
    copies.resize(recordings.size());
    // Newest first, then by name, as a list of what was recorded reads.
    std::vector<std::size_t> order(recordings.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::stable_sort(order.begin(), order.end(), [&recordings](std::size_t a, std::size_t b) {
        if (recordings[a].modifiedUnix != recordings[b].modifiedUnix) {
            return recordings[a].modifiedUnix > recordings[b].modifiedUnix;
        }
        return recordings[a].fileName < recordings[b].fileName;
    });
    m_recordings.clear();
    m_recordingStates.clear();
    m_recordingCopies.clear();
    for (const std::size_t i : order) {
        m_recordings.push_back(std::move(recordings[i]));
        m_recordingStates.push_back(states[i]);
        m_recordingCopies.push_back(std::move(copies[i]));
    }
    setRecordingsListed(true);
    emit recordingsChanged();
    if (m_showRecordings) {
        applyFilters(true);
    }
}

void ScanController::filterByPlaylist(const QString &playlistName)
{
    setShowRecordings(false);
    m_folderMode = false;
    m_folderPlaylists.clear();
    m_shownView.clear();
    m_currentPlaylistFilter = playlistName;
    applyFilters();
}

void ScanController::showFolderTracks(const QStringList &playlists)
{
    setShowRecordings(false);
    m_folderMode = true;
    m_folderPlaylists = playlists;
    m_shownView.clear();
    m_currentPlaylistFilter.clear();
    applyFilters();
}

QVariantMap ScanController::viewRow(const QString &key) const
{
    const TrackView *view = m_views.find(key);
    const QStringList parts = TrackViews::partsOf(key);
    // Several tags together are no row of their own.
    std::optional<TrackView> together;
    if (view == nullptr && parts.size() > 1) {
        together = m_views.shown(key);
        view = together ? &*together : nullptr;
    }
    if (view == nullptr) {
        return {};
    }
    QVariantList myTags;
    if (view->combines) {
        for (const QString &part : parts) {
            const TrackView *category = m_views.find(part.left(part.lastIndexOf(TrackViews::Below)));
            myTags << QVariantMap{{QStringLiteral("key"), part},
                                  {QStringLiteral("name"), m_views.find(part)->name},
                                  {QStringLiteral("category"), category == nullptr ? QString() : category->name}};
        }
    }
    // The covers of its first tracks, as a playlist's thumbnail has them; not
    // of every track of "Various Artists", for each row that scrolls by.
    constexpr std::size_t MostAsked = 24;
    QStringList covers;
    for (std::size_t i = 0; i < std::min(view->tracks.size(), MostAsked); ++i) {
        if (const domain::Track *track = trackWithSourceId(view->tracks[i])) {
            covers << m_model.artworkFor(*track);
        }
    }
    const QString cover = PlaylistThumbnailProvider::idForCovers(covers);
    return {{QStringLiteral("name"), view->name},
            {QStringLiteral("depth"), view->depth},
            {QStringLiteral("folder"), view->folder},
            {QStringLiteral("count"), view->count},
            {QStringLiteral("readOnlyText"), view->readOnlyText},
            {QStringLiteral("orderName"), view->orderName},
            {QStringLiteral("myTags"), myTags},
            {QStringLiteral("thumbnail"),
             cover.isEmpty() ? QString() : QStringLiteral("image://playlist-thumb/") + cover}};
}

QVariantMap ScanController::trackMyTags(const QString &sourceId) const
{
    const domain::Track *track = trackWithSourceId(sourceId.toStdString());
    if (track == nullptr || track->myTags.state == domain::MyTags::State::NotCarried) {
        return {{QStringLiteral("state"), QString()}, {QStringLiteral("categories"), QVariantList()}};
    }
    // By category also where two rows of one file differ, which puts a tag
    // after those of another category.
    struct Category
    {
        std::uint32_t id = 0;
        QString name;
        QVariantList tags;
    };
    std::vector<Category> categories;
    for (const domain::MyTag &tag : track->myTags.tags) {
        auto it = std::find_if(categories.begin(), categories.end(),
                               [&tag](const Category &have) { return have.id == tag.categoryId; });
        if (it == categories.end()) {
            categories.push_back({tag.categoryId, QString::fromStdString(tag.category), {}});
            it = std::prev(categories.end());
        }
        it->tags << QVariantMap{{QStringLiteral("name"), QString::fromStdString(tag.name)},
                                {QStringLiteral("key"), myTagKey(tag)}};
    }
    QVariantList rows;
    for (const Category &category : categories) {
        rows << QVariantMap{{QStringLiteral("name"), category.name}, {QStringLiteral("tags"), category.tags}};
    }
    const QString state = track->myTags.unread() ? QStringLiteral("unread")
        : track->myTags.none()                   ? QStringLiteral("none")
                                                 : QStringLiteral("read");
    return {{QStringLiteral("state"), state}, {QStringLiteral("categories"), rows}};
}

void ScanController::showView(const QString &key)
{
    setShowRecordings(false);
    m_folderMode = false;
    m_folderPlaylists.clear();
    m_shownView = key;
    m_currentPlaylistFilter.clear();
    applyFilters();
}

void ScanController::setPendingEdits(const QVariantMap &additions, const QVariantMap &moves,
                                     const QVariantMap &addedAgain)
{
    if (m_pendingAdditions == additions && m_pendingMoves == moves && m_pendingAddedAgain == addedAgain) {
        return;
    }
    m_pendingAdditions = additions;
    m_pendingMoves = moves;
    m_pendingAddedAgain = addedAgain;
    // In place: a staged move or add slides the rows to their new places
    // rather than rebuilding the list under the pointer.
    applyFilters(true);
}

void ScanController::setStagedImport(const QVariantMap &import)
{
    // Told again on every change of what is staged: the revision says
    // whether this is another batch at all, with no look at its rows.
    const QVariant revision = import.value(QStringLiteral("revision"));
    if (revision.isValid() && revision == m_stagedImportRevision) {
        return;
    }
    m_stagedImportRevision = revision;
    m_importPlaylist = import.value(QStringLiteral("playlist")).toString();
    m_importAtIndex = import.value(QStringLiteral("atIndex"), -1).toInt();
    const QVariantList landed = import.value(QStringLiteral("landed")).toList();
    if (landed.isEmpty()) {
        m_supersededLanded.clear();
    }
    std::vector<ImportRow> rows;
    const auto take = [&](const QVariantList &list, bool isLanded) {
        for (const QVariant &value : list) {
            const QVariantMap row = value.toMap();
            ImportRow parsed;
            parsed.changeId = row.value(QStringLiteral("changeId")).toString();
            if (isLanded && m_supersededLanded.count(parsed.changeId) > 0) {
                continue;
            }
            parsed.landed = isLanded;
            parsed.existing = row.value(QStringLiteral("existing")).toBool();
            parsed.playlists = row.value(QStringLiteral("playlists")).toStringList();
            const std::string file = row.value(QStringLiteral("filePath")).toString().toStdString();
            parsed.pathKey = application::normalizedPathKey(file);
            ++m_importPathKeysComputed;
            domain::Track &track = parsed.track;
            track.filePath = file;
            if (!parsed.existing) {
                track.sourceId = "import:" + parsed.changeId.toStdString();
                track.filename = pathToUtf8(pathFromUtf8(file).filename());
                track.title = row.value(QStringLiteral("title")).toString().toStdString();
                track.artist = row.value(QStringLiteral("artist")).toString().toStdString();
                track.album = row.value(QStringLiteral("album")).toString().toStdString();
                track.genre = row.value(QStringLiteral("genre")).toString().toStdString();
                track.durationSeconds = row.value(QStringLiteral("durationSeconds")).toDouble();
                track.bpm = row.value(QStringLiteral("bpm")).toDouble();
                track.key = row.value(QStringLiteral("key")).toString().toStdString();
                track.artworkPath = row.value(QStringLiteral("artworkPath")).toString().toStdString();
                track.bitrate = row.value(QStringLiteral("bitrate")).toInt();
            }
            rows.push_back(std::move(parsed));
        }
    };
    take(landed, true);
    take(import.value(QStringLiteral("rows")).toList(), false);
    m_importRows = std::move(rows);
    if (m_importRows.empty()) {
        // Nothing of the import left to list: the keys of the scan are of
        // no use until the next batch.
        dropImportPathKeys();
    }
    applyFilters(true);
}

void ScanController::makeImportPathKeys()
{
    if (m_importPathKeysMade) {
        return;
    }
    m_trackByPathKey.clear();
    m_pathKeyBySourceId.clear();
    m_trackByPathKey.reserve(m_allTracks.size());
    m_pathKeyBySourceId.reserve(m_allTracks.size());
    for (std::size_t i = 0; i < m_allTracks.size(); ++i) {
        const domain::Track &track = m_allTracks[i];
        std::string key = application::normalizedPathKey(track.filePath);
        ++m_importPathKeysComputed;
        // A track without a file (a streaming one) has no place to match.
        if (!track.filePath.empty()) {
            m_trackByPathKey.emplace(key, i);
        }
        m_pathKeyBySourceId.emplace(track.sourceId, std::move(key));
    }
    m_importPathKeysMade = true;
}

void ScanController::dropImportPathKeys()
{
    // Every replacement of m_allTracks comes through here.
    m_indexBySourceId = {};
    m_indexBySourceIdMade = false;
    dropFileIndex();
    if (!m_importPathKeysMade) {
        return;
    }
    m_trackByPathKey = {};
    m_pathKeyBySourceId = {};
    m_importPathKeysMade = false;
}

void ScanController::supersedeLandedRows()
{
    std::erase_if(m_importRows, [this](const ImportRow &row) {
        if (row.landed) {
            m_supersededLanded.insert(row.changeId);
        }
        return row.landed;
    });
}

void ScanController::search(const QString &query)
{
    m_currentSearchQuery = query;
    applyFilters();
}

bool ScanController::hasOneLibrary(const QString &pioneerRoot) const
{
    return infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneerRoot.toStdString());
}

void ScanController::setSort(const QString &field, bool ascending)
{
    m_sortField = field;
    m_sortAscending = ascending;
    applyFilters();
}

void ScanController::setHideStreamingTracks(bool hide)
{
    if (m_hideStreamingTracks == hide) {
        return;
    }
    m_hideStreamingTracks = hide;
    applyFilters();
}

QVariantMap ScanController::tracksByArtist(const QString &artist, const QString &excludeSourceId) const
{
    // The rows given: the panel makes an item for each.
    constexpr std::size_t MostListed = 20;
    const QString wanted = artist.trimmed();
    const std::string exclude = excludeSourceId.toStdString();
    std::vector<std::pair<QString, const domain::Track *>> titles;
    if (!wanted.isEmpty()) {
        for (const domain::Track &track : m_allTracks) {
            if (QString::fromStdString(track.artist).trimmed().compare(wanted, Qt::CaseInsensitive) == 0
                && track.sourceId != exclude) {
                titles.emplace_back(QString::fromStdString(track.title), &track);
            }
        }
    }
    // By title, so the same artist reads the same way every time. The
    // scan's own sort order is whatever the user chose for the main
    // list, which would make this list reshuffle under them. Only the
    // rows given are put in order.
    const std::size_t listed = std::min(titles.size(), MostListed);
    std::partial_sort(titles.begin(), titles.begin() + static_cast<std::ptrdiff_t>(listed), titles.end(),
                      [](const auto &a, const auto &b) {
                          const int order = a.first.compare(b.first, Qt::CaseInsensitive);
                          return order != 0 ? order < 0 : a.second < b.second;
                      });
    QVariantList rows;
    for (std::size_t n = 0; n < listed; ++n) {
        const domain::Track &track = *titles[n].second;
        QVariantMap m;
        m["sourceId"] = QString::fromStdString(track.sourceId);
        m["title"] = titles[n].first;
        m["durationSeconds"] = track.durationSeconds;
        m["key"] = QString::fromStdString(track.key);
        m["artworkPath"] = m_model.artworkFor(track);
        m["fallbackArtworkPath"] = m_model.fallbackArtworkFor(track);
        // Where the track can be found, for the row's tooltip.
        QStringList playlists;
        for (const auto &membership : track.playlists) {
            playlists << aliasedPlaylistName(m_playlistAliases, QString::fromStdString(membership.name));
        }
        m["playlistNames"] = playlists;
        rows.append(m);
    }
    return {{QStringLiteral("count"), static_cast<int>(titles.size())}, {QStringLiteral("tracks"), rows}};
}

QVariantList ScanController::findMergeCandidates(const QString &query, const QString &excludeSourceId) const
{
    QVariantList result;
    if (query.isEmpty()) {
        return result;
    }
    QString lowerQuery = query.toLower();
    std::string exclude = excludeSourceId.toStdString();
    for (const auto &track : m_allTracks) {
        if (track.sourceId == exclude) {
            continue;
        }
        // Streaming tracks (Engine/TIDAL) have no real local file.
        // Never suggest merging with one. See
        // domain::Track::streamingSource's own doc comment.
        if (!track.streamingSource.empty()) {
            continue;
        }
        QString title = QString::fromStdString(track.title);
        QString artist = QString::fromStdString(track.artist);
        if (!title.toLower().contains(lowerQuery) && !artist.toLower().contains(lowerQuery)) {
            continue;
        }
        QVariantMap m;
        m["sourceId"] = QString::fromStdString(track.sourceId);
        m["title"] = title;
        m["artist"] = artist;
        m["durationSeconds"] = track.durationSeconds;
        m["filePath"] = QString::fromStdString(track.filePath);
        result << m;
        if (result.size() >= 50) {
            break;
        }
    }
    return result;
}

namespace
{

std::optional<int> playlistPosition(const domain::Track &track, const std::string &playlistName)
{
    for (const auto &p : track.playlists) {
        if (listedAs(p, playlistName)) {
            return p.position;
        }
    }
    return std::nullopt;
}

}  // namespace

QVariantList ScanController::stagedMovesIn(const QString &scannedFilter, const QString &shownName) const
{
    QVariantList moves = m_pendingMoves.value(scannedFilter).toList();
    if (scannedFilter != shownName) {
        moves << m_pendingMoves.value(shownName).toList();
    }
    return moves;
}

QVariantList ScanController::movesToGap(const QStringList &sourceIds, int gap) const
{
    if (gap < 0) {
        return {};
    }
    std::set<std::string> rows;
    for (const PlacedRow &row : m_stagedOrder.rows) {
        rows.insert(row.sourceId);
    }
    const std::set<QString> inRun(sourceIds.begin(), sourceIds.end());
    // Before the first row behind the gap that stays where it is.
    std::optional<std::string> next;
    for (int row = gap; row < m_model.rowCount() && !next; ++row) {
        const QString id = m_model.sourceIdAt(row);
        if (inRun.count(id) == 0 && rows.count(id.toStdString()) > 0) {
            next = id.toStdString();
        }
    }
    return movesBefore(m_stagedOrder, sourceIds, next);
}

QVariantList ScanController::movesToEnd(const QString &playlist, const QString &filePath) const
{
    if (playlist.isEmpty()) {
        return {};
    }
    // path-ok: #324, the sidebar and Browse know a playlist by its joined name only.
    const QString scanned = scannedPlaylistName(playlist);
    std::vector<domain::Track> rows =
        domain::filterByScope(m_allTracks, domain::TrackScope::playlist(scanned.toStdString()));
    std::set<std::string> added;
    std::set<std::string> moved;
    StagedOrder order;
    applyStagedPlaylistEdits(rows, scanned, playlist, added, moved, &order);
    for (const PlacedRow &row : order.rows) {
        if (row.filePath == filePath.toStdString()) {
            return movesBefore(order, {QString::fromStdString(row.sourceId)}, std::nullopt);
        }
    }
    return {};
}

QVariantList ScanController::movesBefore(const StagedOrder &staged, const QStringList &sourceIds,
                                         const std::optional<std::string> &next) const
{
    std::map<std::string, const PlacedRow *> rows;
    std::vector<std::string> order;
    for (const PlacedRow &row : staged.rows) {
        rows.emplace(row.sourceId, &row);
        if (!row.comes) {
            order.push_back(row.sourceId);
        }
    }
    std::vector<StagedPlace<std::string>> places;
    for (const PlacedAt &place : staged.places) {
        places.push_back({place.sourceId, place.toIndex, place.added});
    }
    std::vector<std::string> run;
    std::set<std::string> inRun;
    for (const QString &id : sourceIds) {
        if (rows.count(id.toStdString()) > 0 && inRun.insert(id.toStdString()).second) {
            run.push_back(id.toStdString());
        }
    }
    QVariantList moves;
    for (const StagedPlace<std::string> &move : movesPutting(order, places, run, next)) {
        const PlacedRow &row = *rows.at(move.id);
        QVariantMap entry{{QStringLiteral("filePath"), QString::fromStdString(row.filePath)},
                          {QStringLiteral("title"), QString::fromStdString(row.title)},
                          {QStringLiteral("toIndex"), move.toIndex}};
        if (inRun.count(move.id) == 0) {
            entry.insert(QStringLiteral("carried"), true);
        }
        moves << entry;
    }
    return moves;
}

void ScanController::applyStagedPlaylistEdits(std::vector<domain::Track> &result, const QString &scannedFilter,
                                              const QString &shownName, std::set<std::string> &pendingAdditions,
                                              std::set<std::string> &pendingMoves,
                                              StagedOrder *stagedOrder) const
{
    // The name the row has, its own also beside another of its path (m_playlistsNamed).
    const std::string playlistFilter = scannedFilter.toStdString();
    // The tracks staged into it, after the ones it has, in the order
    // they were added, as Save will write them.
    // Staged under either name: before a rename the old, after it the new.
    QStringList staged = m_pendingAdditions.value(scannedFilter).toStringList();
    if (scannedFilter != shownName) {
        staged << m_pendingAdditions.value(shownName).toStringList();
    }
    const QVariantList moves = stagedMovesIn(scannedFilter, shownName);
    // The adds that have a turn among the moves, and of those the ones that
    // change nothing: Save finds them in the playlist.
    std::set<std::string> addsPlaced;
    std::set<std::string> held;
    std::set<size_t> newRows;
    for (const QVariant &m : moves) {
        const QVariantMap move = m.toMap();
        if (move.value(QStringLiteral("addedAt")).toBool()) {
            addsPlaced.insert(move.value(QStringLiteral("filePath")).toString().toStdString());
        }
    }
    if (!staged.isEmpty()) {
        int last = -1;
        std::map<std::string, size_t> listed;
        for (size_t i = 0; i < result.size(); ++i) {
            last = std::max(last, playlistPosition(result[i], playlistFilter).value_or(-1));
            listed.emplace(result[i].filePath, i);
        }
        std::set<std::string> again;
        for (const QString &name : {scannedFilter, shownName}) {
            for (const QString &file : m_pendingAddedAgain.value(name).toStringList()) {
                again.insert(file.toStdString());
            }
        }
        for (const QString &file : staged) {
            const std::string path = file.toStdString();
            if (const auto row = listed.find(path); row != listed.end()) {
                // Taken out and added again, Save puts it last, or where
                // it is placed below when its turn comes; one it holds all
                // along stays where it is.
                if (again.count(path) == 0) {
                    if (newRows.count(row->second) == 0) {
                        held.insert(path);
                    }
                } else if (addsPlaced.count(path) > 0) {
                    pendingAdditions.insert(result[row->second].sourceId);
                } else {
                    domain::Track &track = result[row->second];
                    ++last;
                    for (auto &membership : track.playlists) {
                        if (listedAs(membership, playlistFilter)) {
                            membership.position = last;
                        }
                    }
                    pendingAdditions.insert(track.sourceId);
                }
                continue;
            }
            const domain::Track *found = trackWithFile(path);
            if (found == nullptr) {
                continue;
            }
            domain::Track track = *found;
            domain::PlaylistMembership membership;
            membership.name = playlistFilter;
            membership.position = ++last;
            track.playlists.push_back(membership);
            listed.emplace(path, result.size());
            newRows.insert(result.size());
            pendingAdditions.insert(track.sourceId);
            result.push_back(std::move(track));
        }
    }
    // Then the moves, each in the order the ones before it left (the
    // additions included), as Save writes them: the playlist renumbered
    // from 0 in its new order, which is what the playlist sort shows. The
    // tracks to be taken out count too, here as at Save (CountedRow).
    if (!moves.isEmpty() || stagedOrder != nullptr) {
        std::vector<size_t> order(result.size());
        std::iota(order.begin(), order.end(), size_t{0});
        std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            return playlistPosition(result[a], playlistFilter).value_or(std::numeric_limits<int>::max())
                   < playlistPosition(result[b], playlistFilter).value_or(std::numeric_limits<int>::max());
        });
        // One not in it yet when places are staged comes in at its turn.
        const auto comes = [&](size_t row) {
            return newRows.count(row) > 0 && addsPlaced.count(result[row].filePath) > 0;
        };
        if (stagedOrder != nullptr) {
            for (const size_t row : order) {
                stagedOrder->rows.push_back({result[row].sourceId, result[row].filePath, result[row].title, comes(row)});
            }
        }
        std::erase_if(order, comes);
        if (moves.isEmpty()) {
            return;
        }
        std::map<std::string, size_t> rowOf;
        for (const size_t row : order) {
            rowOf.emplace(result[row].filePath, row);
        }
        for (const size_t row : newRows) {
            rowOf.emplace(result[row].filePath, row);
        }
        std::vector<StagedPlace<size_t>> places;
        for (const QVariant &m : moves) {
            const QVariantMap move = m.toMap();
            const std::string path = move.value(QStringLiteral("filePath")).toString().toStdString();
            const bool added = move.value(QStringLiteral("addedAt")).toBool();
            const auto row = rowOf.find(path);
            if (row == rowOf.end() || (added && held.count(path) > 0)) {
                continue;
            }
            places.push_back({row->second, move.value(QStringLiteral("toIndex"), -1).toInt(), added});
            if (stagedOrder != nullptr) {
                stagedOrder->places.push_back({result[row->second].sourceId, places.back().toIndex, added});
            }
            // A track added at a place is shown as added, not moved.
            if (!added) {
                pendingMoves.insert(result[row->second].sourceId);
            }
        }
        order = orderAfter(std::move(order), places);
        for (size_t k = 0; k < order.size(); ++k) {
            for (auto &membership : result[order[k]].playlists) {
                if (listedAs(membership, playlistFilter)) {
                    membership.position = static_cast<int>(k);
                }
            }
        }
    }
}

void ScanController::applyFilters(bool inPlace)
{
    // Own Recordings: the tracks of the recordings' playlist, as any
    // playlist shows them, and the recordings after them as rows of their
    // own; nothing staged in a library is theirs.
    std::unordered_map<std::string, TrackListModel::RecordingInfo> recordingRows;
    std::vector<domain::Track> recordingTracks;
    const bool viewShown = !m_shownView.isEmpty() && !m_showRecordings;
    // A view takes its own few below, not a copy of the library first.
    std::vector<domain::Track> result;
    if (!viewShown) {
        result = m_allTracks;
    }
    if (m_showRecordings) {
        // Without a playlist to show them with, the recordings alone.
        if (m_currentPlaylistFilter.isEmpty()) {
            result.clear();
        }
        std::unordered_map<std::string, const domain::Track *> byFile;
        for (const std::string &copy : m_recordingCopies) {
            if (!copy.empty()) {
                byFile.emplace(copy, nullptr);
            }
        }
        if (!byFile.empty()) {
            for (const domain::Track &track : m_allTracks) {
                if (const auto it = byFile.find(track.filePath); it != byFile.end() && it->second == nullptr) {
                    it->second = &track;
                }
            }
        }
        for (std::size_t i = 0; i < m_recordings.size(); ++i) {
            const application::Recording &recording = m_recordings[i];
            const RecordingListModel::HeaderState &state = m_recordingStates[i];
            domain::Track track;
            // The path as the player is handed it, so the row is the one
            // playing (PlaybackController::loadFile()).
            track.filePath = qtPathFromUtf8(recording.path).toStdString();
            track.sourceId = "recording:" + track.filePath;
            track.title = recording.fileName;
            track.fileSizeBytes = recording.sizeBytes;
            // An unfinished WAV's header says no length, or a wrong one:
            // the audio the file holds is its length.
            track.durationSeconds = state.unfinished ? std::max(state.heldSeconds, 0.0)
                                                     : recording.durationSeconds.value_or(0.0);
            TrackListModel::RecordingInfo info{recording.modifiedUnix, recording.sizeBytes, state.unfinished,
                                               state.holdsNoAudio, {}};
            // Its FLAC, while the library still lists that file.
            if (i < m_recordingCopies.size() && !m_recordingCopies[i].empty()) {
                const auto copy = byFile.find(m_recordingCopies[i]);
                if (copy != byFile.end() && copy->second != nullptr) {
                    info.inLibraryAs = copy->second->title.empty() ? copy->second->filename : copy->second->title;
                }
            }
            recordingRows[track.sourceId] = std::move(info);
            recordingTracks.push_back(std::move(track));
        }
    }
    // The playlist shown by its scanned path: a staged rename lists it
    // under the new one.
    const QString scannedFilter = scannedPlaylistName(m_currentPlaylistFilter);
    std::string playlistFilter = scannedFilter.toStdString();

    std::set<std::string> pendingAdditions;
    std::set<std::string> pendingMoves;
    m_stagedOrder = {};

    // The track import's rows: the new tracks of the batch and the rows the
    // last save wrote as rows of their own, the stick's tracks the batch
    // puts into its playlist by their own rows, in the save's order; never
    // one the scan already lists. Nothing of this with no import: no work
    // for a track at all.
    std::map<std::string, QString> importChangeIds;
    std::set<std::string> importNewTracks;
    std::set<std::string> importAwaiting;
    struct Listed
    {
        const domain::Track *track;
        const ImportRow *row;
    };
    std::vector<Listed> importListed;
    int newShown = 0;
    int awaitingShown = 0;
    bool namesPlaylists = false;
    if (!m_importRows.empty()) {
        makeImportPathKeys();
        for (const ImportRow &row : m_importRows) {
            const auto scanned = m_trackByPathKey.find(row.pathKey);
            if (row.existing) {
                // Only the batch's own entries; what landed of them is in
                // the scan's playlists once it is read.
                if (!row.landed && scanned != m_trackByPathKey.end()) {
                    importListed.push_back({&m_allTracks[scanned->second], &row});
                    // Put into a folder's playlists (#461): named in the
                    // Playlist column of "All tracks", where it is listed.
                    namesPlaylists = namesPlaylists || (m_importPlaylist.isEmpty() && !row.playlists.isEmpty());
                }
                continue;
            }
            if (scanned != m_trackByPathKey.end()) {
                continue;
            }
            importListed.push_back({&row.track, &row});
            if (row.landed) {
                ++awaitingShown;
            } else {
                ++newShown;
                namesPlaylists = namesPlaylists || !row.playlists.isEmpty();
            }
        }
    }
    if (newShown != m_importNewShown || awaitingShown != m_importAwaitingShown
        || namesPlaylists != m_importNamesPlaylists) {
        m_importNewShown = newShown;
        m_importAwaitingShown = awaitingShown;
        m_importNamesPlaylists = namesPlaylists;
        emit importRowsChanged();
    }

    const bool folderShown = m_folderMode && !m_showRecordings;
    std::unordered_map<std::string, QString> folderNames;
    if (viewShown) {
        // Read only, as a folder's list: nothing staged shows in it.
        if (const std::optional<TrackView> view = m_views.shown(m_shownView)) {
            result.reserve(view->tracks.size());
            for (const std::string &sourceId : view->tracks) {
                if (const domain::Track *track = trackWithSourceId(sourceId)) {
                    result.push_back(*track);
                }
            }
        }
    } else if (folderShown) {
        // A folder's tracks, read only: nothing staged shows in it, and
        // nothing is listed until a folder is asked for its tracks.
        result.clear();
        const FolderCollection folder = collectFolder(m_folderPlaylists);
        QStringList titles;
        for (const QString &playlist : m_folderPlaylists) {
            titles << playlistOwnName(playlist);
        }
        result.reserve(folder.rows.size());
        for (const FolderRow &row : folder.rows) {
            result.push_back(*row.track);
            QString text = titles.value(row.playlists.front());
            if (row.playlists.size() > 1) {
                text += QStringLiteral(" +") + QString::number(row.playlists.size() - 1);
            }
            folderNames[row.track->sourceId] = text;
        }
    } else if (m_currentPlaylistFilter.isEmpty() && !m_showRecordings) {
        // "All tracks": the new tracks at the end, as the library will
        // list them, and those the save wrote until the stick is read.
        for (const Listed &listed : importListed) {
            if (listed.row->existing) {
                // A track of the stick's put into a folder's playlists
                // (#461): no playlist view lists it as staged, so its row
                // here is the one that waits, named by them and taken out
                // of them by its menu.
                if (m_importPlaylist.isEmpty() && !listed.row->playlists.isEmpty()) {
                    importChangeIds[listed.track->sourceId] = listed.row->changeId;
                    pendingAdditions.insert(listed.track->sourceId);
                    const QStringList &lists = listed.row->playlists;
                    folderNames[listed.track->sourceId] =
                        lists.front() + (lists.size() > 1 ? QStringLiteral(" +") + QString::number(lists.size() - 1) : QString());
                }
                continue;
            }
            if (listed.row->landed) {
                importAwaiting.insert(listed.track->sourceId);
            } else {
                importChangeIds[listed.track->sourceId] = listed.row->changeId;
                importNewTracks.insert(listed.track->sourceId);
                // One row a track, naming the folder's playlists it goes
                // into as a folder's list does: the first, and how many more.
                const QStringList &lists = listed.row->playlists;
                if (!lists.isEmpty()) {
                    folderNames[listed.track->sourceId] =
                        lists.front() + (lists.size() > 1 ? QStringLiteral(" +") + QString::number(lists.size() - 1) : QString());
                }
            }
            result.push_back(*listed.track);
        }
    }
    if (!m_currentPlaylistFilter.isEmpty()) {
        result = domain::filterByScope(result, domain::TrackScope::playlist(playlistFilter));
        // The batch's entries first, at the end of the playlist, then
        // moved together to their place when the save moves them. A track
        // is the playlist's once: by its path's key, as the save tells
        // them apart.
        // A folder's import (#461, #547) has no single playlist: each entry
        // belongs to the playlists it names, so one of those opens with
        // its own entries only.
        const bool folderImport = m_importPlaylist.isEmpty();
        if (!importListed.empty()
            && (folderImport || m_importPlaylist == scannedFilter || m_importPlaylist == m_currentPlaylistFilter)) {
            int last = -1;
            std::unordered_set<std::string> listed;
            for (const auto &track : result) {
                last = std::max(last, playlistPosition(track, playlistFilter).value_or(-1));
                const auto key = m_pathKeyBySourceId.find(track.sourceId);
                if (key != m_pathKeyBySourceId.end()) {
                    listed.insert(key->second);
                }
            }
            std::vector<std::string> run;
            for (const Listed &entry : importListed) {
                if (entry.row->landed || (folderImport && !entry.row->playlists.contains(m_currentPlaylistFilter))
                    || !listed.insert(entry.row->pathKey).second) {
                    continue;
                }
                domain::Track track = *entry.track;
                domain::PlaylistMembership membership;
                membership.name = playlistFilter;
                membership.position = ++last;
                track.playlists.push_back(membership);
                importChangeIds[track.sourceId] = entry.row->changeId;
                if (entry.row->existing) {
                    pendingAdditions.insert(track.sourceId);
                } else {
                    importNewTracks.insert(track.sourceId);
                }
                run.push_back(track.sourceId);
                result.push_back(std::move(track));
            }
            const int atIndex = folderImport ? -1 : m_importAtIndex;
            if (atIndex >= 0 && !run.empty()) {
                std::vector<std::string> order;
                std::vector<size_t> rows(result.size());
                std::iota(rows.begin(), rows.end(), size_t{0});
                std::stable_sort(rows.begin(), rows.end(), [&](size_t a, size_t b) {
                    return playlistPosition(result[a], playlistFilter).value_or(std::numeric_limits<int>::max())
                           < playlistPosition(result[b], playlistFilter).value_or(std::numeric_limits<int>::max());
                });
                for (const size_t row : rows) {
                    order.push_back(result[row].sourceId);
                }
                if (const auto placed = orderWithRunAt(order, run, atIndex)) {
                    std::unordered_map<std::string, int> at;
                    for (size_t k = 0; k < placed->size(); ++k) {
                        at[(*placed)[k]] = static_cast<int>(k);
                    }
                    for (auto &track : result) {
                        for (auto &membership : track.playlists) {
                            if (listedAs(membership, playlistFilter)) {
                                membership.position = at[track.sourceId];
                            }
                        }
                    }
                }
            }
        }
        applyStagedPlaylistEdits(result, scannedFilter, m_currentPlaylistFilter, pendingAdditions, pendingMoves,
                                 &m_stagedOrder);
    }

    // After the playlist's rows, so a row's place among those is its place
    // in the playlist (drops, moves); the playlist order keeps them last.
    for (domain::Track &track : recordingTracks) {
        result.push_back(std::move(track));
    }

    if (m_hideStreamingTracks) {
        std::vector<domain::Track> filtered;
        for (const auto &track : result) {
            if (track.streamingSource.empty()) {
                filtered.push_back(track);
            }
        }
        result = std::move(filtered);
    }

    if (!m_currentSearchQuery.isEmpty()) {
        // Deliberately QString::toLower(), not domain::TrackScope::search()
        // -- TrackScope's search is ASCII-only case folding (see its own
        // doc comment), while this box has to handle real music metadata
        // correctly (accented artist/title names are common), which needs
        // QString's Unicode-aware case folding. Swapping this to
        // TrackScope would silently regress search for exactly the
        // tracks this codebase already goes out of its way to handle
        // correctly elsewhere (see KeyBadge.qml's own Unicode handling).
        QString query = m_currentSearchQuery.toLower();
        // Each My Tag looked at once, however many tracks have it.
        std::unordered_map<std::uint32_t, bool> tagHolds;
        const auto hasTagFound = [&](const domain::Track &track) {
            return std::any_of(track.myTags.tags.begin(), track.myTags.tags.end(), [&](const domain::MyTag &tag) {
                const auto [it, isNew] = tagHolds.try_emplace(tag.id, false);
                if (isNew) {
                    it->second = QString::fromStdString(tag.name).toLower().contains(query);
                }
                return it->second;
            });
        };
        std::vector<domain::Track> filtered;
        for (const auto &track : result) {
            const QString title = QString::fromStdString(track.title).toLower();
            const QString artist = QString::fromStdString(track.artist).toLower();
            const QString album = QString::fromStdString(track.album).toLower();
            const QString genre = QString::fromStdString(track.genre).toLower();
            if (title.contains(query) || artist.contains(query) || album.contains(query) || genre.contains(query)
                || hasTagFound(track)) {
                filtered.push_back(track);
            }
        }
        result = std::move(filtered);
    }

    // A strict weak ordering must return false for both (a, b) and (b, a)
    // when the two compare equal. Negating "a < b" to get descending order
    // breaks that (both (a, b) and (b, a) would return true for ties), so
    // descending order is done by swapping the arguments instead.
    auto lessAscending = [&](const domain::Track &a, const domain::Track &b) {
        if (m_sortField == "title") {
            return a.title < b.title;
        }
        if (m_sortField == "artist") {
            return a.artist < b.artist;
        }
        if (m_sortField == "genre") {
            // Tracks without a genre sort first when ascending, as the
            // empty string does for title and artist. "House" and
            // "house" (and " house ") are one genre, so within it the
            // rows go by artist, then title, ignoring case too.
            const auto fold = [](const std::string &text) {
                return QString::fromStdString(text).trimmed().toLower();
            };
            const QString genreA = fold(a.genre);
            const QString genreB = fold(b.genre);
            if (genreA != genreB) {
                return genreA < genreB;
            }
            const QString artistA = fold(a.artist);
            const QString artistB = fold(b.artist);
            if (artistA != artistB) {
                return artistA < artistB;
            }
            return fold(a.title) < fold(b.title);
        }
        if (m_sortField == "key") {
            // Unparseable/missing keys sort as the lowest wheel position
            // (mirrors "plays"'s value_or(-1) sentinel below), so they
            // consistently land at one end rather than being scattered
            // alphabetically as plain strings would.
            auto parsedA = domain::CamelotKey::parse(a.key).value_or(domain::CamelotKey{});
            auto parsedB = domain::CamelotKey::parse(b.key).value_or(domain::CamelotKey{});
            return std::make_pair(parsedA.number, parsedA.isMinor) < std::make_pair(parsedB.number, parsedB.isMinor);
        }
        if (m_sortField == "bpm") {
            return a.bpm < b.bpm;
        }
        if (m_sortField == "duration") {
            return a.durationSeconds < b.durationSeconds;
        }
        if (m_sortField == "cues") {
            return a.cues.size() < b.cues.size();
        }
        if (m_sortField == "plays") {
            return a.playCount.value_or(-1) < b.playCount.value_or(-1);
        }
        // "playlist", the selected playlist's own track order; when no
        // playlist is selected this leaves every position unknown, so
        // stable_sort just preserves scan order.
        auto posA = playlistPosition(a, playlistFilter);
        auto posB = playlistPosition(b, playlistFilter);
        return posA.value_or(std::numeric_limits<int>::max()) < posB.value_or(std::numeric_limits<int>::max());
    };
    std::stable_sort(result.begin(), result.end(), [&](const domain::Track &a, const domain::Track &b) {
        return m_sortAscending ? lessAscending(a, b) : lessAscending(b, a);
    });

    m_model.setPendingAdditions(std::move(pendingAdditions));
    m_model.setPendingMoves(std::move(pendingMoves));
    m_model.setImportRows(std::move(importChangeIds), std::move(importNewTracks), std::move(importAwaiting));
    const int recordingsShown = static_cast<int>(std::count_if(
        result.begin(), result.end(), [&recordingRows](const domain::Track &t) { return recordingRows.count(t.sourceId) > 0; }));
    m_model.setRecordingRows(std::move(recordingRows));
    m_model.setFolderPlaylists(std::move(folderNames));
    // The count before the rows: a binding the model's signals wake (the
    // drop gap's rowCount, the list's count less the recordings) reads it
    // with the rows it counts. Told after, when both are in place.
    const bool recordingsShownChanged = recordingsShown != m_recordingRowsShown;
    m_recordingRowsShown = recordingsShown;
    if (inPlace) {
        m_model.updateTracks(std::move(result));
    } else {
        m_model.setTracks(std::move(result));
    }
    if (recordingsShownChanged) {
        emit recordingRowsShownChanged();
    }
}

void ScanController::offerTracksForListening()
{
    // Every track Matching could offer and the pass could read: a file of
    // the stick a library lists. Each file once.
    std::vector<MixFitController::Candidate> candidates;
    std::unordered_set<std::string> seen;
    for (const domain::Track &track : m_allTracks) {
        if (!track.streamingSource.empty() || track.isUnreferenced || track.filePath.empty()
            || !seen.insert(track.filePath).second) {
            continue;
        }
        candidates.push_back({track.filePath, track.sourceId, track.analysisFile, track.durationSeconds});
    }
    MixFitController::Library library;
    library.format = m_scanFormat.toStdString();
    library.libraryPath = m_scanPath.toStdString();
    library.stickRoot = stickRootOf(m_scanPath).toStdString();
    library.browsedBackup =
        !library.stickRoot.empty() && infrastructure::local::isBrowsedBackupRoot(pathFromUtf8(library.stickRoot));

    m_mixFit->setLibrary(std::move(library), std::move(candidates));
}

QVariantList ScanController::findCompatibleTracks(const QString &anchorSourceId, const QStringList &keyTiers,
                                                    int minRating, double bpmTolerancePct, const QString &textQuery,
                                                    const QString &targetPlaylistName, const QVariantMap &mixFit,
                                                    const QString &excludePlaylistName,
                                                    const QVariantMap &stagedRemovals) const
{
    QVariantList result;
    std::string anchorId = anchorSourceId.toStdString();
    const domain::Track *anchor = nullptr;
    for (const auto &track : m_allTracks) {
        if (track.sourceId == anchorId) {
            anchor = &track;
            break;
        }
    }
    if (!anchor) {
        return result;
    }

    std::vector<std::string> tiers;
    tiers.reserve(static_cast<size_t>(keyTiers.size()));
    for (const auto &tier : keyTiers) {
        tiers.push_back(tier.toStdString());
    }
    bool keyFilterActive = !tiers.empty();
    std::string targetPlaylist = scannedPlaylistName(targetPlaylistName).toStdString();
    // The excluded playlist: its saved members are in track.playlists, the
    // staged ones are file paths in m_pendingAdditions, under the name it
    // has now or the name it was scanned with.
    const QString excludeScanned = scannedPlaylistName(excludePlaylistName);
    const std::string excludePlaylist = excludeScanned.toStdString();
    std::set<std::string> excludeStaged;
    // Saved members staged out of it: not members any more, so they show.
    std::set<std::string> excludeUnstaged;
    if (!excludePlaylistName.isEmpty()) {
        for (const QString &name : {excludeScanned, excludePlaylistName}) {
            for (const QString &path : m_pendingAdditions.value(name).toStringList()) {
                excludeStaged.insert(path.toStdString());
            }
            for (const QString &path : stagedRemovals.value(name).toStringList()) {
                excludeUnstaged.insert(path.toStdString());
            }
        }
    }
    QString lowerQuery = textQuery.toLower();
    double bpmLow = anchor->bpm * (1.0 - bpmTolerancePct / 100.0);
    double bpmHigh = anchor->bpm * (1.0 + bpmTolerancePct / 100.0);

    // Sorted by key relation (closer first, per KeyRelation's own
    // declaration order -- see camelot_key.hpp) then BPM distance from
    // the anchor; Ignore Key sorts by BPM distance alone, since key
    // relation isn't a filter in that mode and isn't a meaningful order
    // either.
    std::vector<std::pair<domain::KeyRelation, const domain::Track *>> ranked;
    for (const auto &track : m_allTracks) {
        if (track.sourceId == anchorId) {
            continue;
        }
        // Streaming tracks (Engine/TIDAL) are valid playlist members in
        // principle, but never worth surfacing as a "compatible track to
        // add" suggestion here -- see findMergeCandidates()'s own
        // identical exclusion just above.
        if (!track.streamingSource.empty()) {
            continue;
        }
        // anchor first, candidate second -- classifyKeyRelation()'s
        // Adjacent split is directional (see its own doc comment), and
        // "anchor -> candidate" is the natural reading here: the anchor
        // is what's already selected/playing, the candidate is what you'd
        // mix into next.
        domain::KeyRelation relation = domain::classifyKeyRelation(anchor->key, track.key);
        if (!domain::keyRelationMatchesAnyMode(relation, tiers)) {
            continue;
        }
        if (track.bpm < bpmLow || track.bpm > bpmHigh) {
            continue;
        }
        if (minRating > 0 && (!track.rating || *track.rating < minRating)) {
            continue;
        }
        if (!lowerQuery.isEmpty()) {
            QString title = QString::fromStdString(track.title).toLower();
            QString artist = QString::fromStdString(track.artist).toLower();
            if (!title.contains(lowerQuery) && !artist.contains(lowerQuery)) {
                continue;
            }
        }
        // This Playlist is a filter like any other here, not just the
        // write target: with a real playlist selected (not "All
        // tracks"), Matching Tracks is scoped to that playlist's own
        // members -- finding a track to reorder within it, never one to
        // pull in from elsewhere. Only with "All tracks" selected
        // (targetPlaylist empty) does the search range over the whole
        // library.
        if (!targetPlaylist.empty() && !playlistPosition(track, targetPlaylist).has_value()) {
            continue;
        }
        if (!excludePlaylistName.isEmpty()
            && ((playlistPosition(track, excludePlaylist).has_value() && excludeUnstaged.count(track.filePath) == 0)
                || excludeStaged.count(track.filePath) > 0)) {
            continue;
        }
        ranked.emplace_back(relation, &track);
    }
    std::stable_sort(ranked.begin(), ranked.end(), [anchor, keyFilterActive](const auto &a, const auto &b) {
        if (keyFilterActive && a.first != b.first) {
            return static_cast<int>(a.first) < static_cast<int>(b.first);
        }
        double bpmDistanceA = a.second->bpm > anchor->bpm ? a.second->bpm - anchor->bpm : anchor->bpm - a.second->bpm;
        double bpmDistanceB = b.second->bpm > anchor->bpm ? b.second->bpm - anchor->bpm : anchor->bpm - b.second->bpm;
        return bpmDistanceA < bpmDistanceB;
    });

    // Matching's Experimental part: the same candidates filtered and
    // ordered again, all of them before the cap.
    std::vector<domain::MixFitRow> fitRows;
    if (!mixFit.isEmpty()) {
        std::vector<const musicanalyze::experimental::MixMeasures *> measures;
        measures.reserve(ranked.size());
        for (const auto &entry : ranked) {
            measures.push_back(m_mixFit->measuresFor(entry.second->filePath));
        }
        const domain::MixOrder order = mixFit.value(QStringLiteral("order")).toString() == QLatin1String("groove")
                                           ? domain::MixOrder::Groove
                                           : domain::MixOrder::KeyAndTempo;
        domain::MixFit fit = domain::fitForMixing(m_mixFit->measuresFor(anchor->filePath), measures,
                                                  mixFit.value(QStringLiteral("kicksAlike")).toBool(), order);
        fitRows = std::move(fit.rows);
    } else {
        fitRows.reserve(ranked.size());
        for (std::size_t i = 0; i < ranked.size(); ++i) {
            domain::MixFitRow row;
            row.index = i;
            fitRows.push_back(std::move(row));
        }
    }

    for (const domain::MixFitRow &fitRow : fitRows) {
        const auto &[relation, trackPtr] = ranked[fitRow.index];
        const domain::Track &track = *trackPtr;
        QVariantMap m;
        if (!mixFit.isEmpty()) {
            m["kickLagMs"] = fitRow.kickLagMs ? QVariant(*fitRow.kickLagMs) : QVariant();
            m["kickDiffMs"] = fitRow.kickDiffMs ? QVariant(*fitRow.kickDiffMs) : QVariant();
            m["grooveScore"] = fitRow.groove ? QVariant(fitRow.groove->score) : QVariant();
            m["grooveStep"] = static_cast<int>(fitRow.step);
            m["grooveWords"] = QString::fromStdString(fitRow.grooveWords);
        }
        m["sourceId"] = QString::fromStdString(track.sourceId);
        m["title"] = QString::fromStdString(track.title);
        m["artist"] = QString::fromStdString(track.artist);
        m["key"] = QString::fromStdString(track.key);
        m["keyRelation"] = QString::fromStdString(domain::keyRelationLabel(relation));
        auto parsedKey = domain::CamelotKey::parse(track.key);
        m["camelotLabel"] =
            parsedKey ? QString::number(parsedKey->number) + (parsedKey->isMinor ? "A" : "B") : QString();
        m["bpm"] = track.bpm;
        m["rating"] = track.rating ? *track.rating : -1;
        m["artworkPath"] = m_model.artworkFor(track);
        m["fallbackArtworkPath"] = m_model.fallbackArtworkFor(track);
        m["durationSeconds"] = track.durationSeconds;
        // What playing a candidate from its cover needs, as a list row has.
        m["filePath"] = QString::fromStdString(track.filePath);
        m["streamingSource"] = QString::fromStdString(track.streamingSource);
        m["cues"] = cuesToVariant(track.cues);
        QStringList playlistNames;
        for (const auto &p : track.playlists) {
            playlistNames << aliasedPlaylistName(m_playlistAliases, QString::fromStdString(p.name));
        }
        m["playlistNames"] = playlistNames;
        result << m;
        if (result.size() >= 100) {
            break;
        }
    }
    return result;
}

QVariantMap ScanController::keyRelation(const QString &keyA, const QString &keyB) const
{
    domain::KeyRelation relation = domain::classifyKeyRelation(keyA.toStdString(), keyB.toStdString());
    QVariantMap m;
    m["label"] = QString::fromStdString(domain::keyRelationLabel(relation));
    switch (relation) {
    case domain::KeyRelation::Same:
        m["relation"] = QStringLiteral("same");
        break;
    case domain::KeyRelation::Relative:
        m["relation"] = QStringLiteral("relative");
        break;
    case domain::KeyRelation::AdjacentUp:
        m["relation"] = QStringLiteral("adjacentup");
        break;
    case domain::KeyRelation::AdjacentDown:
        m["relation"] = QStringLiteral("adjacentdown");
        break;
    case domain::KeyRelation::EnergyMix:
        m["relation"] = QStringLiteral("energymix");
        break;
    case domain::KeyRelation::Unrelated:
        m["relation"] = QStringLiteral("unrelated");
        break;
    case domain::KeyRelation::Unknown:
    default:
        m["relation"] = QStringLiteral("unknown");
        break;
    }
    return m;
}

const domain::Track *ScanController::trackWithSourceId(const std::string &sourceId) const
{
    if (!m_indexBySourceIdMade) {
        m_indexBySourceId.reserve(m_allTracks.size());
        for (std::size_t i = 0; i < m_allTracks.size(); ++i) {
            m_indexBySourceId.emplace(m_allTracks[i].sourceId, i);
        }
        m_indexBySourceIdMade = true;
    }
    const auto it = m_indexBySourceId.find(sourceId);
    return it == m_indexBySourceId.end() ? nullptr : &m_allTracks[it->second];
}

void ScanController::dropFileIndex()
{
    m_indexByFile = {};
    m_indexByFileMade = false;
}

const domain::Track *ScanController::trackWithFile(const std::string &filePath) const
{
    if (!m_indexByFileMade) {
        m_indexByFile.reserve(m_allTracks.size());
        for (std::size_t i = 0; i < m_allTracks.size(); ++i) {
            m_indexByFile.emplace(m_allTracks[i].filePath, i);
        }
        m_indexByFileMade = true;
        ++m_filePathIndexesMade;
    }
    const auto it = m_indexByFile.find(filePath);
    return it == m_indexByFile.end() ? nullptr : &m_allTracks[it->second];
}

QVariantMap ScanController::trackBySourceId(const QString &sourceId) const
{
    QVariantMap m;
    const domain::Track *found = trackWithSourceId(sourceId.toStdString());
    if (found == nullptr) {
        return m;
    }
    const domain::Track &track = *found;
    m["sourceId"] = sourceId;
    m["title"] = QString::fromStdString(track.title);
    m["artist"] = QString::fromStdString(track.artist);
    m["filePath"] = QString::fromStdString(track.filePath);
    m["streamingSource"] = QString::fromStdString(track.streamingSource);
    m["artworkPath"] = m_model.artworkFor(track);
    m["fallbackArtworkPath"] = m_model.fallbackArtworkFor(track);
    m["cues"] = cuesToVariant(track.cues);
    m["unreadable"] = m_model.isUnreadable(track);
    // The rest of what the details pane shows, as the list's roles have it.
    m["durationSeconds"] = track.durationSeconds;
    m["playCount"] = track.playCount ? *track.playCount : -1;
    m["bpm"] = track.bpm;
    m["key"] = QString::fromStdString(track.key);
    m["rating"] = track.rating ? *track.rating : -1;
    m["bitrate"] = track.bitrate;
    m["comment"] = QString::fromStdString(track.comment);
    m["album"] = QString::fromStdString(track.album);
    m["genre"] = QString::fromStdString(track.genre);
    QStringList playlistNames;
    for (const auto &p : track.playlists) {
        playlistNames << aliasedPlaylistName(m_playlistAliases, QString::fromStdString(p.name));
    }
    m["playlistNames"] = playlistNames;
    return m;
}

QVariantList ScanController::queueRowsBySourceIds(const QStringList &sourceIds) const
{
    QVariantList rows;
    rows.reserve(sourceIds.size());
    for (const QString &sourceId : sourceIds) {
        const domain::Track *track = trackWithSourceId(sourceId.toStdString());
        if (track == nullptr || m_model.isUnreadable(*track)) {
            continue;
        }
        QVariantMap m;
        m["sourceId"] = sourceId;
        m["title"] = QString::fromStdString(track->title);
        m["artist"] = QString::fromStdString(track->artist);
        m["filePath"] = QString::fromStdString(track->filePath);
        m["streamingSource"] = QString::fromStdString(track->streamingSource);
        m["artworkPath"] = m_model.artworkFor(*track);
        m["fallbackArtworkPath"] = m_model.fallbackArtworkFor(*track);
        // What the player bar names of the loaded track (#391).
        m["bpm"] = track->bpm;
        m["key"] = QString::fromStdString(track->key);
        rows.append(m);
    }
    return rows;
}

QVariantList ScanController::libraryTracks() const
{
    QVariantList result;
    for (const auto &track : m_allTracks) {
        if (track.filePath.empty()) {
            continue;
        }
        result.append(QVariantMap{{QStringLiteral("filePath"), QString::fromStdString(track.filePath)},
                                  {QStringLiteral("title"), QString::fromStdString(track.title)}});
    }
    return result;
}

QVariantList ScanController::playlistTracks(const QString &playlist) const
{
    QVariantList result;
    if (playlist.isEmpty()) {
        return result;
    }
    // The playlist as Browse shows it with nothing sorted or searched: its
    // rows, then what is staged into it and moved in it (Browse's own
    // applyStagedPlaylistEdits). Staged removals stay, marked by the page.
    // A track listed twice in a playlist shows once, as Browse does, and the
    // rows of a pending track import are not listed.
    // path-ok: #324, the sidebar and Browse know a playlist by its joined name only.
    const QString scanned = scannedPlaylistName(playlist);
    const std::string name = scanned.toStdString();
    std::vector<domain::Track> rows = domain::filterByScope(m_allTracks, domain::TrackScope::playlist(name));
    std::set<std::string> added;
    std::set<std::string> moved;
    applyStagedPlaylistEdits(rows, scanned, playlist, added, moved);
    std::vector<std::pair<int, const domain::Track *>> entries;
    for (const auto &track : rows) {
        entries.emplace_back(playlistPosition(track, name).value_or(std::numeric_limits<int>::max()), &track);
    }
    std::stable_sort(entries.begin(), entries.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    for (const auto &entry : entries) {
        const domain::Track &track = *entry.second;
        QVariantMap m;
        m["sourceId"] = QString::fromStdString(track.sourceId);
        m["filePath"] = QString::fromStdString(track.filePath);
        m["title"] = QString::fromStdString(track.title);
        m["artist"] = QString::fromStdString(track.artist);
        m["durationSeconds"] = track.durationSeconds;
        m["bpm"] = track.bpm;
        m["key"] = QString::fromStdString(track.key);
        m["artworkPath"] = m_model.artworkFor(track);
        m["fallbackArtworkPath"] = m_model.fallbackArtworkFor(track);
        m["streamingSource"] = QString::fromStdString(track.streamingSource);
        QStringList playlists;
        for (const auto &membership : track.playlists) {
            playlists << aliasedPlaylistName(m_playlistAliases, QString::fromStdString(membership.name));
        }
        m["playlistNames"] = playlists;
        m["pendingAddition"] = added.count(track.sourceId) > 0;
        m["pendingMove"] = moved.count(track.sourceId) > 0;
        result.append(m);
    }
    return result;
}

QVariantList ScanController::folderTracks(const QStringList &playlists) const
{
    QVariantList result;
    const FolderCollection folder = collectFolder(playlists);
    QStringList titles;
    for (const QString &playlist : playlists) {
        titles << playlistOwnName(playlist);
    }
    for (const FolderRow &row : folder.rows) {
        const domain::Track &track = *row.track;
        QVariantMap m;
        m["sourceId"] = QString::fromStdString(track.sourceId);
        m["filePath"] = QString::fromStdString(track.filePath);
        m["title"] = QString::fromStdString(track.title);
        m["artist"] = QString::fromStdString(track.artist);
        m["durationSeconds"] = track.durationSeconds;
        m["bpm"] = track.bpm;
        m["key"] = QString::fromStdString(track.key);
        m["artworkPath"] = m_model.artworkFor(track);
        m["fallbackArtworkPath"] = m_model.fallbackArtworkFor(track);
        m["streamingSource"] = QString::fromStdString(track.streamingSource);
        QStringList memberOf;
        for (const auto &membership : track.playlists) {
            memberOf << aliasedPlaylistName(m_playlistAliases, QString::fromStdString(membership.name));
        }
        m["playlistNames"] = memberOf;
        m["pendingAddition"] = false;
        m["pendingMove"] = false;
        QString text = titles.value(row.playlists.front());
        if (row.playlists.size() > 1) {
            text += QStringLiteral(" +") + QString::number(row.playlists.size() - 1);
        }
        m["folderPlaylist"] = text;
        result.append(m);
    }
    return result;
}

ScanController::FolderCollection ScanController::collectFolder(const QStringList &playlists) const
{
    FolderCollection folder;
    folder.perPlaylist.resize(static_cast<std::size_t>(playlists.size()));
    // By scanned path: a staged rename lists a playlist under the new one.
    std::unordered_map<std::string, std::vector<int>> wanted;
    for (int k = 0; k < playlists.size(); ++k) {
        wanted[scannedPlaylistName(playlists.at(k)).toStdString()].push_back(k);
    }
    // One pass over the library: each wanted playlist's members.
    std::vector<std::vector<std::pair<int, const domain::Track *>>> members(static_cast<std::size_t>(playlists.size()));
    for (const auto &track : m_allTracks) {
        for (const auto &membership : track.playlists) {
            const auto it = wanted.find(membership.name);
            if (it == wanted.end()) {
                continue;
            }
            for (const int k : it->second) {
                members[static_cast<std::size_t>(k)].emplace_back(membership.position, &track);
            }
        }
    }
    // The players' order of the playlists, each in its own order, a track
    // at its first place.
    std::unordered_map<std::string, std::size_t> rowOf;
    for (int k = 0; k < playlists.size(); ++k) {
        auto &list = members[static_cast<std::size_t>(k)];
        std::stable_sort(list.begin(), list.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        std::unordered_set<std::string> here;
        for (const auto &[position, track] : list) {
            if (!here.insert(track->sourceId).second) {
                continue;
            }
            folder.perPlaylist[static_cast<std::size_t>(k)].push_back(track);
            const auto [at, added] = rowOf.emplace(track->sourceId, folder.rows.size());
            if (added) {
                folder.rows.push_back({track, {}});
            }
            folder.rows[at->second].playlists.push_back(k);
        }
    }
    return folder;
}

QVariantMap ScanController::folderSummary(const QStringList &playlists) const
{
    const FolderCollection folder = collectFolder(playlists);
    std::vector<std::pair<int, const domain::Track *>> entries;
    entries.reserve(folder.rows.size());
    for (const FolderRow &row : folder.rows) {
        entries.emplace_back(0, row.track);
    }
    QVariantMap summary = summarize(entries);
    QVariantList covers;
    for (int k = 0; k < playlists.size(); ++k) {
        covers << QVariantMap{{"name", playlistOwnName(playlists.at(k))},
                              {"artwork", coversOf(folder.perPlaylist[static_cast<std::size_t>(k)])}};
    }
    summary["playlistCount"] = static_cast<int>(playlists.size());
    summary["playlistCovers"] = covers;
    return summary;
}

QVariantList ScanController::coversOf(const std::vector<const domain::Track *> &tracks) const
{
    // Covers a summary shows: the popup's mosaic has room for four.
    constexpr int kSummaryCovers = 4;
    QVariantList artwork;
    std::set<QString> coversSeen;
    for (const domain::Track *track : tracks) {
        if (artwork.size() >= kSummaryCovers) {
            break;
        }
        const QString source = m_model.artworkFor(*track);
        if (!source.isEmpty() && coversSeen.insert(source).second) {
            artwork << QVariantMap{{"source", source}, {"fallbackSource", m_model.fallbackArtworkFor(*track)}};
        }
    }
    return artwork;
}

QVariantMap ScanController::playlistSummary(const QString &playlist) const
{
    // By its scanned path: a staged rename lists it under the new one.
    const std::string name = scannedPlaylistName(playlist).toStdString();
    // In the playlist's own order, so the covers are the ones its first
    // tracks have; the library's in scan order, as Browse lists it.
    std::vector<std::pair<int, const domain::Track *>> entries;
    for (const auto &track : m_allTracks) {
        if (name.empty()) {
            entries.emplace_back(0, &track);
            continue;
        }
        for (const auto &membership : track.playlists) {
            if (listedAs(membership, name)) {
                entries.emplace_back(membership.position, &track);
            }
        }
    }
    std::stable_sort(entries.begin(), entries.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    return summarize(entries);
}

QVariantMap ScanController::summarize(const std::vector<std::pair<int, const domain::Track *>> &entries) const
{
    // Covers a summary shows: the popup's mosaic has room for four.
    constexpr int kSummaryCovers = 4;

    // Keyed by wheel position, minor (A) before major (B), so the pie's
    // slices go round the wheel and neighbouring keys sit side by side.
    struct KeyCount
    {
        std::string key;
        int count = 0;
    };
    std::map<std::pair<int, int>, KeyCount> byWheel;
    int unknownKeys = 0;
    double bpmMin = 0.0;
    double bpmMax = 0.0;
    double totalSeconds = 0.0;
    int withCues = 0;
    QVariantList artwork;
    std::set<QString> coversSeen;
    for (const auto &[position, track] : entries) {
        if (const auto wheel = domain::CamelotKey::parse(track->key)) {
            KeyCount &slot = byWheel[{wheel->number, wheel->isMinor ? 0 : 1}];
            if (slot.count == 0) {
                slot.key = track->key;
            }
            ++slot.count;
        } else {
            ++unknownKeys;
        }
        if (track->bpm > 0.0) {
            bpmMin = bpmMin > 0.0 ? std::min(bpmMin, track->bpm) : track->bpm;
            bpmMax = std::max(bpmMax, track->bpm);
        }
        totalSeconds += track->durationSeconds;
        if (!track->cues.empty()) {
            ++withCues;
        }
        if (artwork.size() < kSummaryCovers) {
            const QString source = m_model.artworkFor(*track);
            if (!source.isEmpty() && coversSeen.insert(source).second) {
                artwork << QVariantMap{{"source", source}, {"fallbackSource", m_model.fallbackArtworkFor(*track)}};
            }
        }
    }

    // The BPM heatmap's bins. Whole BPMs, so a 128.5 sits with the
    // 128s; two to a bin over a wide range, so a 60 to 180 playlist is
    // not a hundred and twenty slivers.
    QVariantList bpmBins;
    int bpmBinWidth = 1;
    double bpmPeak = 0.0;
    if (bpmMax > 0.0) {
        bpmBinWidth = bpmMax - bpmMin > 40.0 ? 2 : 1;
        const auto binOf = [bpmBinWidth](double bpm) { return static_cast<int>(std::floor(bpm / bpmBinWidth)); };
        const int first = binOf(bpmMin);
        std::vector<int> counts(static_cast<std::size_t>(binOf(bpmMax) - first + 1), 0);
        for (const auto &[position, track] : entries) {
            if (track->bpm > 0.0) {
                ++counts[static_cast<std::size_t>(binOf(track->bpm) - first)];
            }
        }
        std::size_t peak = 0;
        for (std::size_t i = 0; i < counts.size(); ++i) {
            const int edge = (first + static_cast<int>(i)) * bpmBinWidth;
            bpmBins << QVariantMap{{"bpm", edge}, {"count", counts[i]}};
            if (counts[i] > counts[peak]) {
                peak = i;
            }
        }
        bpmPeak = (first + static_cast<int>(peak)) * bpmBinWidth;
    }

    // The ends of the playlist by length, for the popup's details.
    const domain::Track *longest = nullptr;
    const domain::Track *shortest = nullptr;
    for (const auto &[position, track] : entries) {
        if (track->durationSeconds <= 0.0) {
            continue;
        }
        if (longest == nullptr || track->durationSeconds > longest->durationSeconds) {
            longest = track;
        }
        if (shortest == nullptr || track->durationSeconds < shortest->durationSeconds) {
            shortest = track;
        }
    }
    const auto trackEnd = [](const domain::Track *track) {
        if (track == nullptr) {
            return QVariantMap();
        }
        return QVariantMap{{"title", QString::fromStdString(track->title)},
                           {"artist", QString::fromStdString(track->artist)},
                           {"durationSeconds", track->durationSeconds}};
    };

    QVariantList keys;
    for (const auto &[wheel, slot] : byWheel) {
        keys << QVariantMap{{"camelot", QString::number(wheel.first) + (wheel.second == 0 ? "A" : "B")},
                            {"key", QString::fromStdString(slot.key)},
                            {"count", slot.count}};
    }
    if (unknownKeys > 0) {
        keys << QVariantMap{{"camelot", QString()}, {"key", QString()}, {"count", unknownKeys}};
    }

    const int count = static_cast<int>(entries.size());
    QVariantMap summary;
    summary["count"] = count;
    summary["keys"] = keys;
    summary["bpmMin"] = bpmMin;
    summary["bpmMax"] = bpmMax;
    summary["bpmBins"] = bpmBins;
    summary["bpmBinWidth"] = bpmBinWidth;
    summary["bpmPeak"] = bpmPeak;
    summary["longest"] = trackEnd(longest);
    summary["shortest"] = trackEnd(shortest);
    summary["totalDurationSeconds"] = totalSeconds;
    summary["withCues"] = withCues;
    summary["withoutCues"] = count - withCues;
    summary["artwork"] = artwork;
    return summary;
}

void ScanController::setBusy(bool busy)
{
    if (m_busy == busy) {
        return;
    }
    m_busy = busy;
    emit busyChanged();
}

void ScanController::setCuesPending(bool pending)
{
    if (m_cuesPending == pending) {
        return;
    }
    m_cuesPending = pending;
    emit cuesPendingChanged();
}

void ScanController::setScanProgress(int current, int total)
{
    if (m_scanCurrent == current && m_scanTotal == total) {
        return;
    }
    m_scanCurrent = current;
    m_scanTotal = total;
    emit scanProgressChanged();
}

QString ScanController::unsupportedSchemaTitle() const
{
    return m_unsupportedSchema.isEmpty() ? QString() : seabass::gui::unsupportedSchemaTitle(m_unsupportedSchema);
}

bool ScanController::unsupportedSchemaNewer() const
{
    return !m_unsupportedSchema.isEmpty() && isNewerSchemaError(QStringLiteral("Unsupported schema: ") + m_unsupportedSchema);
}

QString ScanController::unsupportedSchemaAdvice() const
{
    return unsupportedSchemaNewer() ? checkForUpdatesSentence() : QString();
}

void ScanController::stickWentAway()
{
    if (m_errorMessage == failingDriveMessage()) {
        setErrorMessage(stickGoneMessage(), false, QString());
    }
}

QString ScanController::stickGoneText() const
{
    return stickGoneMessage();
}

void ScanController::setErrorMessage(const QString &message, bool accessDenied, const QString &unsupportedSchema)
{
    if (m_errorMessage == message && m_accessDenied == accessDenied && m_unsupportedSchema == unsupportedSchema) {
        return;
    }
    m_errorMessage = message;
    m_accessDenied = accessDenied;
    m_unsupportedSchema = unsupportedSchema;
    emit errorMessageChanged();
}

QString ScanController::namesUnreadNote() const
{
    const auto unread = std::count_if(m_allTracks.begin(), m_allTracks.end(),
                                      [](const domain::Track &track) { return track.namesUnread; });
    if (unread == 0) {
        return {};
    }
    return unread == 1 ? QStringLiteral("The title, artist, album or key of 1 track could not be read from "
                                        "export.pdb, so it shows empty here. Export your library from rekordbox again.")
                       : QStringLiteral("The title, artist, album or key of %1 tracks could not be read from "
                                        "export.pdb, so they show empty here. Export your library from rekordbox "
                                        "again.")
                             .arg(unread);
}

QString ScanController::myTagsUnreadNote() const
{
    const domain::MyTagVocabulary *vocabulary = nullptr;
    qsizetype unread = 0;
    for (const domain::Track &track : m_allTracks) {
        unread += track.myTags.unread() ? 1 : 0;
        if (vocabulary == nullptr) {
            vocabulary = track.myTags.vocabulary.get();
        }
    }
    const QString again = QStringLiteral(" Export your library from rekordbox again to have them here.");
    if (unread > 0 && vocabulary == nullptr) {
        return QStringLiteral("The My Tags on this stick could not be read. The tracks and playlists are not affected.")
            + again;
    }
    if (unread > 0) {
        return (unread == 1 ? QStringLiteral("Not all My Tags of 1 track could be read.")
                            : QStringLiteral("Not all My Tags of %1 tracks could be read.").arg(unread))
            + again;
    }
    if (vocabulary != nullptr && !vocabulary->complete) {
        return QStringLiteral("Some My Tags could not be read, so they are not in this list.") + again;
    }
    return {};
}

QString ScanController::tracksLeftOutNote() const
{
    if (m_tracksUncounted) {
        return QStringLiteral("Some tracks could not be read from export.pdb, because part of its track list is "
                              "damaged, so they are not in this list. Export your library from rekordbox again.");
    }
    if (m_tracksLeftOut == 0) {
        return {};
    }
    return m_tracksLeftOut == 1
        ? QStringLiteral("1 track could not be read from export.pdb, because its entry is damaged, so it is not in "
                         "this list. Export your library from rekordbox again.")
        : QStringLiteral("%1 tracks could not be read from export.pdb, because their entries are damaged, so they "
                         "are not in this list. Export your library from rekordbox again.")
              .arg(m_tracksLeftOut);
}

void ScanController::setPlaylistsRead(const QString &error)
{
    const bool unreadable = !error.isEmpty();
    if (m_playlistsUnreadable == unreadable && m_playlistReadError == error) {
        return;
    }
    m_playlistsUnreadable = unreadable;
    m_playlistReadError = error;
    if (unreadable) {
        // The tree is the players' order and its folders: without it the
        // list is the names the tracks carry, by name. Said, so a list in
        // the wrong order is not a mystery (#350).
        qWarning("Playlist tree not read, listing the playlists by name: %s", qUtf8Printable(error));
    }
    emit playlistNamesChanged();
}

}  // namespace seabass::gui
