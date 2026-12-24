// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QAbstractListModel>
#include <QQmlEngine>
#include <QString>

#include <map>
#include <set>
#include <string>
#include <vector>

#include "application/path_key.hpp"
#include "domain/metadata_backup_plan.hpp"

namespace seabass::gui
{

// What names a track across two reads of the same stick: its file, by the
// key the catalogs are collapsed on, so a reshuffled catalog or other row
// ids do not change it. A track with no file is named by its row.
inline std::string backupTrackKey(const domain::Track &track)
{
    return track.filePath.empty() ? "row:" + track.format + '\n' + track.sourceId
                                  : application::normalizedPathKey(track.filePath);
}

// What one planned backup run would change on the stick in front of you,
// one row per track, ticked to stage it.
//
// The counterpart to RestoreProposalListModel and deliberately the same
// shape: proposals in one vector, staging parallel to it, and a filter
// that narrows which rows are visible without renumbering anything the
// staging holds on to. The restore page learned that the hard way -- a
// search that renumbers rows moves a tick from the track it was made on
// to whichever track slid into that row number.
class BackupProposalListModel : public QAbstractListModel
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Populated by MetadataBackupController; not constructible from QML")

public:
    enum Roles {
        TitleRole = Qt::UserRole + 1,
        ArtistRole,
        FilenameRole,
        RelativePathRole,
        DurationTextRole,
        ArtworkUrlRole,
        RatingRole,       // -1 when unrated, so QML can tell it from 0 stars
        CommentRole,
        CueCountRole,     // cues the stick has, which is what a store would write
        CuesAddedRole,    // how many of them the store does not already hold
        CueSummaryRole,   // every cue on a line, for the badge's tooltip
        IsNewRole,        // the store has never seen this track
        CuesConflictRole, // both sides have cues and they differ
        CuesOfferedRole,  // ...and whether the merge rule then chose the stick's
        StoredCueCountRole,
        RatingOfferedRole,
        CommentOfferedRole,
        StoredFromRole,   // the stick this track's stored copy last came from
        ChangeSummaryRole,
        // Everything this row would put in the store, in words, for the
        // opened-up detail. See storesSummaryOf().
        StoresSummaryRole,  // "new", "4 cues", "rating" -- what this row would change
        // What of the backup it would replace, as a sentence; empty where
        // nothing goes.
        ReplacesNoteRole,
        // Something of that may be another stick's: in the warning colour,
        // and left by Select All.
        ReplacesAnotherSticksRole,
        StagedRole,
        CuesRole,        // the stick's cues, as WaveformView draws them
        DurationMsRole,
    };

    explicit BackupProposalListModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    void setProposals(std::vector<domain::MetadataBackupProposal> proposals);
    const std::vector<domain::MetadataBackupProposal> &proposals() const { return m_proposals; }
    void clear();

    // ---- staging ------------------------------------------------------
    // Indices below are indices into the full proposal list, never row
    // numbers: the filter must not renumber what staging holds on to.
    // sourceIndexOfRow() is the one place the two schemes meet.
    void setStaged(int index, bool staged);
    bool isStaged(int index) const;
    // Leaves the rows that would replace what another stick may have
    // brought, and returns how many it left.
    int stageAll();
    // Unstages the proposals in the picked playlist (all where none is),
    // the scope Select All stages: the rows hidden by the picker are not
    // the picker's to clear.
    void unstageAll();
    // Staged proposals whatever playlist is picked: what the guards that
    // would throw staging away ask, since a row outside the playlist is
    // still a choice the person made.
    int stagedCountAll() const;
    // Unstages every proposal, the playlist's or not: what Clear and a
    // discard mean.
    void unstageEverything();
    // How many of the staged proposals in the picked playlist are named in
    // `keys` (backupTrackKey()).
    int stagedAmong(const std::set<std::string> &keys) const;
    // The identity of every staged proposal with what its row said it
    // replaces, and staging them again by it in a new plan (the same track,
    // whatever its place in the list). One that would now also replace what
    // another stick may have brought is left unstaged: nobody ticked that.
    // Returns how many were left.
    std::map<std::string, domain::ReplacedValues> stagedAsShown() const;
    int restage(const std::map<std::string, domain::ReplacedValues> &shown);
    // The staged proposals in the picked playlist, or all of them where
    // none is picked: a backup of a playlist is of that playlist's tracks,
    // so what is staged outside it is neither counted nor saved (it stays
    // staged, and counts again with the whole stick).
    int stagedCount() const;
    // The proposals in the picked playlist, or all where none is picked.
    int scopedCount() const;
    // The stick tracks of every staged proposal in that scope, which is
    // exactly what MetadataStore::store() takes.
    std::vector<domain::Track> stagedTracks() const;
    // What the row of each of them says it replaces, in the same order.
    std::vector<domain::ReplacedValues> stagedReplacements() const;
    // One line per staged row, for the save button's tooltip.
    QStringList stagedDescriptions() const;

    // ---- the filter ---------------------------------------------------
    // Search text and a playlist, applied together. Filtered here rather
    // than in the delegate: a ListView still lays out, spaces and counts
    // a delegate that has hidden itself, so a search matching three of
    // six hundred rows leaves hundreds of blank gaps to scroll past and
    // a count that disagrees with the list.
    void setFilter(const QString &search, const QString &playlist);
    int sourceIndexOfRow(int row) const;
    // Every proposal, whatever playlist is picked.
    int totalCount() const { return static_cast<int>(m_proposals.size()); }

private:
    void rebuildVisible();
    // In the picked playlist, or true when none is picked.
    bool inPlaylist(const domain::MetadataBackupProposal &proposal) const;
    bool matchesFilter(const domain::MetadataBackupProposal &proposal) const;

    std::vector<domain::MetadataBackupProposal> m_proposals;
    std::vector<bool> m_staged;  // parallel to m_proposals
    // Indices into m_proposals, in order, for the rows this model shows.
    std::vector<int> m_visible;
    QString m_search;
    QString m_playlist;
};

}  // namespace seabass::gui
