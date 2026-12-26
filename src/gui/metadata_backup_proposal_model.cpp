// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "metadata_backup_proposal_model.hpp"

#include <QStringList>

#include <algorithm>

#include "domain/playlist_choice.hpp"
#include "domain/junk_cue.hpp"
#include "gui/local_file_url.hpp"
#include "gui/metadata_row_text.hpp"

namespace seabass::gui
{

using domain::MetadataBackupProposal;

namespace
{

// What this row would change, in the fewest words that stay true.
//
// A count, not a verb: the row already carries a tick box that says what
// pressing it does, and repeating "back up" on every line of a list of
// things to back up is noise. What varies between rows -- and what
// decides whether you tick this one -- is what is actually at stake on
// it.
QString changeSummaryOf(const MetadataBackupProposal &proposal)
{
    if (proposal.isNew) {
        return QStringLiteral("new");
    }
    QStringList parts;
    if (proposal.cuesOffered) {
        const int added = proposal.cuesAdded();
        if (added > 0) {
            parts << QLatin1Char('+') + metadataCounted(added, "cue");
        } else if (proposal.replaced.cues + proposal.replaced.cueNames == 0) {
            // "+0 cues" reads as "nothing happens". Cues in other places
            // are named at the end, as what they replace.
            parts << QStringLiteral("cues");
        }
    }
    if (proposal.engineCuesOffered && proposal.replaced.engineCues == 0) {
        parts << QStringLiteral("Engine's own cues");
    }
    if (proposal.ratingOffered && !proposal.replaced.rating) {
        parts << QStringLiteral("rating");
    }
    if (proposal.commentOffered && proposal.replaced.comment.empty()) {
        parts << QStringLiteral("comment");
    }
    if (proposal.genreOffered && proposal.replaced.genre.empty()) {
        parts << QStringLiteral("genre");
    }
    if (proposal.playlistsOffered && !proposal.replaced.playlists) {
        parts << QStringLiteral("playlists");
    }
    if (proposal.playCountOffered && !proposal.replaced.playCount) {
        parts << QStringLiteral("play count");
    }
    if (proposal.artworkOffered) {
        parts << QStringLiteral("cover");
    }
    if (proposal.cueTimingCorrected) {
        parts << QStringLiteral("cue timing");
    }
    if (proposal.identityRefresh) {
        // One word: it is the least interesting reason a row is here,
        // and the commonest one to be here alongside.
        parts << QStringLiteral("details");
    }
    // Last, as it is a list of its own.
    if (const QString replaces = metadataReplacesText(proposal.replaced); !replaces.isEmpty()) {
        parts << replaces;
    }
    return parts.join(QStringLiteral(", "));
}

}  // namespace

BackupProposalListModel::BackupProposalListModel(QObject *parent) : QAbstractListModel(parent) {}

int BackupProposalListModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_visible.size());
}

QHash<int, QByteArray> BackupProposalListModel::roleNames() const
{
    return {
        {TitleRole, "title"},
        {ArtistRole, "artist"},
        {FilenameRole, "filename"},
        {RelativePathRole, "relativePath"},
        {DurationTextRole, "durationText"},
        {ArtworkUrlRole, "artworkUrl"},
        {RatingRole, "rating"},
        {CommentRole, "comment"},
        {CueCountRole, "cueCount"},
        {CuesAddedRole, "cuesAdded"},
        {CueSummaryRole, "cueSummary"},
        {IsNewRole, "isNew"},
        {CuesConflictRole, "cuesConflict"},
        {CuesOfferedRole, "cuesOffered"},
        {StoredCueCountRole, "storedCueCount"},
        {RatingOfferedRole, "ratingOffered"},
        {CommentOfferedRole, "commentOffered"},
        {StoredFromRole, "storedFrom"},
        {ChangeSummaryRole, "changeSummary"},
        {StoresSummaryRole, "storesSummary"},
        {ReplacesNoteRole, "replacesNote"},
        {ReplacesAnotherSticksRole, "replacesAnotherSticks"},
        {StagedRole, "staged"},
        {CuesRole, "cues"},
        {DurationMsRole, "durationMs"},
    };
}

// What this row would put in the store, spelled out. The badge's
// summary is deliberately short, and for a track the store has never
// seen it is one word -- "new" -- which says that something would be
// stored without saying what. Opened up, a row can afford the whole
// list, and on a stick whose tracks carry no cues at all that list is
// the entire answer to "what am I backing up here".
QString storesSummaryOf(const MetadataBackupProposal &proposal)
{
    QStringList parts;
    const int cues = static_cast<int>(domain::withoutJunkCues(proposal.stickTrack.cues).size()) - (proposal.isNew ? 0 : proposal.engineCueCount);
    if (proposal.cuesOffered && cues > 0) {
        parts << (cues == 1 ? QStringLiteral("1 cue") : QStringLiteral("%1 cues").arg(cues));
    }
    if (proposal.engineCuesOffered) {
        parts << QStringLiteral("the cues only Engine has");
    }
    if (proposal.ratingOffered) {
        parts << QStringLiteral("rating");
    }
    if (proposal.commentOffered) {
        parts << QStringLiteral("comment");
    }
    if (proposal.genreOffered) {
        parts << QStringLiteral("genre");
    }
    if (proposal.playlistsOffered) {
        parts << QStringLiteral("playlist membership");
    }
    if (proposal.playCountOffered) {
        parts << QStringLiteral("play count");
    }
    if (proposal.artworkOffered) {
        parts << QStringLiteral("cover art");
    }
    if (proposal.cueTimingCorrected) {
        parts << QStringLiteral("the stored cues' timing, corrected");
    }
    if (parts.isEmpty()) {
        // A row can be here for its identity alone: the store knows the
        // track by a weaker key, or by details that have since changed.
        return QStringLiteral("the track itself, so the backup can find it again");
    }
    return parts.join(QStringLiteral(", "));
}

QVariant BackupProposalListModel::data(const QModelIndex &index, int role) const
{
    const int source = sourceIndexOfRow(index.row());
    if (source < 0) {
        return {};
    }
    const auto &proposal = m_proposals[static_cast<std::size_t>(source)];
    const auto &track = proposal.stickTrack;
    switch (role) {
    case TitleRole:
        return QString::fromStdString(track.title);
    case ArtistRole:
        return QString::fromStdString(track.artist);
    case FilenameRole:
        return QString::fromStdString(track.filename);
    case RelativePathRole:
        // The stick's own path, which is absolute. The row this fills is
        // labelled "File" rather than anything promising otherwise.
        return QString::fromStdString(track.filePath);
    case DurationTextRole:
        return metadataDurationText(track.durationSeconds);
    case ArtworkUrlRole:
        // The stick's cover, because the stick is the side being read
        // here -- the mirror of the restore list, which shows the
        // store's.
        return toLocalFileUrl(track.artworkPath);
    case RatingRole:
        // -1 for unrated, which is a different fact from zero stars.
        return track.rating ? *track.rating : -1;
    case CommentRole:
        return QString::fromStdString(track.comment);
    case CueCountRole:
        // What a backup would take off this track, which is what this row
        // is about: the store does not take stray cues, so counting them
        // here offered "1 cue" for a track whose only cue was a stray and
        // whose backup would carry none.
        return static_cast<int>(domain::withoutJunkCues(track.cues).size());
    case CuesAddedRole:
        return proposal.cuesAdded();
    case CueSummaryRole:
        return metadataCueSummary(domain::withoutJunkCues(track.cues));
    case IsNewRole:
        return proposal.isNew;
    case CuesConflictRole:
        return proposal.cuesConflict;
    case CuesOfferedRole:
        return proposal.cuesOffered;
    case StoredCueCountRole:
        return proposal.storedCueCount;
    case RatingOfferedRole:
        return proposal.ratingOffered;
    case CommentOfferedRole:
        return proposal.commentOffered;
    case StoredFromRole:
        return QString::fromStdString(proposal.storedFrom);
    case StoresSummaryRole:
        return storesSummaryOf(proposal);
    case ReplacesNoteRole:
        return metadataReplacesNote(proposal.replaced, proposal.storedCueCount,
                                    QStringLiteral("Backing up replaces what the backup has"),
                                    QStringLiteral(" Some of that may come from another stick."));
    case ReplacesAnotherSticksRole:
        return proposal.replaced.conflict;
    case ChangeSummaryRole:
        return changeSummaryOf(proposal);
    case StagedRole:
        return bool(m_staged[static_cast<std::size_t>(source)]);
    case CuesRole:
        return metadataCueList(proposal.stickTrack.cues);
    case DurationMsRole:
        return proposal.stickTrack.durationSeconds * 1000.0;
    default:
        return {};
    }
}

void BackupProposalListModel::setProposals(std::vector<MetadataBackupProposal> proposals)
{
    beginResetModel();
    m_proposals = std::move(proposals);
    // Staging goes with the old plan. These proposals were computed
    // against one stick at one moment; carrying a tick across a rescan
    // would stage a decision made about numbers that have since changed.
    m_staged.assign(m_proposals.size(), false);
    rebuildVisible();
    endResetModel();
}

void BackupProposalListModel::clear()
{
    setProposals({});
}

// ---- staging --------------------------------------------------------

bool BackupProposalListModel::isStaged(int index) const
{
    if (index < 0 || index >= static_cast<int>(m_staged.size())) {
        return false;
    }
    return m_staged[static_cast<std::size_t>(index)];
}

void BackupProposalListModel::setStaged(int index, bool staged)
{
    if (index < 0 || index >= static_cast<int>(m_staged.size())) {
        return;
    }
    if (m_staged[static_cast<std::size_t>(index)] == staged) {
        return;
    }
    m_staged[static_cast<std::size_t>(index)] = staged;
    // Only the row actually showing this proposal, and only if one is:
    // a staged row can be filtered out from under the tick that staged
    // it, which is allowed -- what is not allowed is emitting
    // dataChanged for a row number that is now somebody else's.
    const auto found = std::find(m_visible.begin(), m_visible.end(), index);
    if (found != m_visible.end()) {
        const int row = static_cast<int>(std::distance(m_visible.begin(), found));
        emit dataChanged(this->index(row), this->index(row), {StagedRole});
    }
}

int BackupProposalListModel::stageAll()
{
    if (m_proposals.empty()) {
        return 0;
    }
    // Every proposal in the picked playlist, or every one when none is
    // picked -- the picker says what this backup is for, as the Restore
    // page's does, and Select All must not reach past it: it staged the
    // whole stick while the list showed one playlist. A search is
    // different: it narrows what you are looking at, not what the backup
    // is of, and must not silently narrow what Select All acts on, because
    // the difference is invisible the moment the search is cleared. The
    // tooltip says both. What is already staged outside the playlist stays.
    //
    // A track whose tick would replace a value that may be another
    // stick's is decided by itself (#460); one ticked by hand stays ticked.
    // A value this stick brought itself is only brought up to date.
    int left = 0;
    for (std::size_t i = 0; i < m_proposals.size(); ++i) {
        if (!inPlaylist(m_proposals[i]) || m_staged[i]) {
            continue;
        }
        if (m_proposals[i].replaced.conflict) {
            ++left;
        } else {
            m_staged[i] = true;
        }
    }
    if (!m_visible.empty()) {
        emit dataChanged(index(0), index(static_cast<int>(m_visible.size()) - 1), {StagedRole});
    }
    return left;
}

void BackupProposalListModel::unstageAll()
{
    if (m_proposals.empty()) {
        return;
    }
    for (std::size_t i = 0; i < m_proposals.size(); ++i) {
        if (inPlaylist(m_proposals[i])) {
            m_staged[i] = false;
        }
    }
    if (!m_visible.empty()) {
        emit dataChanged(index(0), index(static_cast<int>(m_visible.size()) - 1), {StagedRole});
    }
}

void BackupProposalListModel::unstageEverything()
{
    if (m_proposals.empty()) {
        return;
    }
    m_staged.assign(m_proposals.size(), false);
    if (!m_visible.empty()) {
        emit dataChanged(index(0), index(static_cast<int>(m_visible.size()) - 1), {StagedRole});
    }
}

int BackupProposalListModel::stagedAmong(const std::set<std::string> &keys) const
{
    int count = 0;
    for (std::size_t i = 0; i < m_proposals.size(); ++i) {
        if (m_staged[i] && inPlaylist(m_proposals[i]) && keys.count(backupTrackKey(m_proposals[i].stickTrack)) > 0) {
            ++count;
        }
    }
    return count;
}

int BackupProposalListModel::stagedCountAll() const
{
    return static_cast<int>(std::count(m_staged.begin(), m_staged.end(), true));
}

std::map<std::string, domain::ReplacedValues> BackupProposalListModel::stagedAsShown() const
{
    std::map<std::string, domain::ReplacedValues> shown;
    for (std::size_t i = 0; i < m_proposals.size(); ++i) {
        if (m_staged[i]) {
            shown.emplace(backupTrackKey(m_proposals[i].stickTrack), m_proposals[i].replaced);
        }
    }
    return shown;
}

int BackupProposalListModel::restage(const std::map<std::string, domain::ReplacedValues> &shown)
{
    int left = 0;
    for (std::size_t i = 0; i < m_proposals.size(); ++i) {
        const auto ticked = shown.find(backupTrackKey(m_proposals[i].stickTrack));
        if (ticked == shown.end()) {
            continue;
        }
        const domain::ReplacedValues &now = m_proposals[i].replaced;
        if (now.conflict && now.goesBeyond(ticked->second)) {
            ++left;
        } else {
            m_staged[i] = true;
        }
    }
    if (!m_visible.empty()) {
        emit dataChanged(index(0), index(static_cast<int>(m_visible.size()) - 1), {StagedRole});
    }
    return left;
}

int BackupProposalListModel::stagedCount() const
{
    int count = 0;
    for (std::size_t i = 0; i < m_proposals.size(); ++i) {
        count += m_staged[i] && inPlaylist(m_proposals[i]) ? 1 : 0;
    }
    return count;
}

int BackupProposalListModel::scopedCount() const
{
    return static_cast<int>(std::count_if(m_proposals.begin(), m_proposals.end(),
                                          [this](const domain::MetadataBackupProposal &p) { return inPlaylist(p); }));
}

std::vector<domain::Track> BackupProposalListModel::stagedTracks() const
{
    std::vector<domain::Track> tracks;
    for (std::size_t i = 0; i < m_proposals.size(); ++i) {
        if (m_staged[i] && inPlaylist(m_proposals[i])) {
            tracks.push_back(m_proposals[i].stickTrack);
        }
    }
    return tracks;
}

std::vector<domain::ReplacedValues> BackupProposalListModel::stagedReplacements() const
{
    std::vector<domain::ReplacedValues> shown;
    for (std::size_t i = 0; i < m_proposals.size(); ++i) {
        if (m_staged[i] && inPlaylist(m_proposals[i])) {
            shown.push_back(m_proposals[i].replaced);
        }
    }
    return shown;
}

QStringList BackupProposalListModel::stagedDescriptions() const
{
    QStringList lines;
    for (std::size_t i = 0; i < m_proposals.size(); ++i) {
        if (!m_staged[i] || !inPlaylist(m_proposals[i])) {
            continue;
        }
        lines << QStringLiteral("Back up %1 (%2)").arg(metadataTrackName(m_proposals[i].stickTrack), changeSummaryOf(m_proposals[i]));
    }
    return lines;
}

// ---- the filter -----------------------------------------------------

void BackupProposalListModel::setFilter(const QString &search, const QString &playlist)
{
    if (m_search == search && m_playlist == playlist) {
        return;
    }
    m_search = search;
    m_playlist = playlist;
    beginResetModel();
    rebuildVisible();
    endResetModel();
}

bool BackupProposalListModel::inPlaylist(const MetadataBackupProposal &proposal) const
{
    if (m_playlist.isEmpty()) {
        return true;
    }
    const domain::PlaylistChoice wanted(m_playlist.toStdString(), {});
    const auto &playlists = proposal.stickTrack.playlists;
    return std::any_of(playlists.begin(), playlists.end(),
                       [&wanted](const domain::PlaylistMembership &member) { return wanted.holds(member); });
}

bool BackupProposalListModel::matchesFilter(const MetadataBackupProposal &proposal) const
{
    const auto &track = proposal.stickTrack;
    if (!inPlaylist(proposal)) {
        return false;
    }
    if (m_search.isEmpty()) {
        return true;
    }
    const auto contains = [this](const std::string &haystack) {
        return QString::fromStdString(haystack).contains(m_search, Qt::CaseInsensitive);
    };
    return contains(track.title) || contains(track.artist) || contains(track.filename);
}

void BackupProposalListModel::rebuildVisible()
{
    m_visible.clear();
    m_visible.reserve(m_proposals.size());
    for (std::size_t i = 0; i < m_proposals.size(); ++i) {
        if (matchesFilter(m_proposals[i])) {
            m_visible.push_back(static_cast<int>(i));
        }
    }
}

int BackupProposalListModel::sourceIndexOfRow(int row) const
{
    if (row < 0 || row >= static_cast<int>(m_visible.size())) {
        return -1;
    }
    return m_visible[static_cast<std::size_t>(row)];
}

}  // namespace seabass::gui
