// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QAbstractListModel>
#include <QQmlEngine>
#include <QString>
#include <QStringList>

#include <map>
#include <set>
#include <string>
#include <vector>

#include "domain/metadata_restore.hpp"
#include "gui/edit/changed_since_chosen.hpp"

namespace seabass::gui
{

// "OneLibrary and Engine DJ": the libraries of these formats, as a person reads
// them.
QString unreadLibraryNames(const std::set<std::string> &formats);

// One sentence for a person: what restoring this proposal writes to the
// track on the stick, in which catalogs, and -- when the same stored track
// matches more than one track there (copiesOnStick > 1) -- that the others
// get it too, each on its own row. `analysesCompared`: see
// RestoreProposalListModel::setAnalysesCompared().
QString restoreSummaryFor(const domain::MetadataRestoreProposal &proposal, int copiesOnStick,
                          bool analysesCompared = false);

// Read-only model over the proposals the controller last planned.
class RestoreProposalListModel : public QAbstractListModel
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Populated by MetadataRestoreController; not constructible from QML")

public:
    enum Roles {
        TitleRole = Qt::UserRole + 1,
        ArtistRole,
        FilenameRole,
        RelativePathRole,  // where the file sits on THIS stick, absolute
        DurationTextRole,
        CueCountRole,      // how many cues the write would leave on the track
        CuesAddedRole,     // how many of those are new
        CuesReplacedRole,  // how many cues the track has now they replace
        CueSummaryRole,    // every offered cue on a line, for the badge's tooltip
        FillsAGapRole,     // the track has no cues at all today
        ConflictRole,      // the track has cues and they differ
        CuesOfferedRole,   // and whether the merge rule then chose the stored set
        StoredIdRole,      // the store row this came from; shared by every stick track that matched it
        RatingRole,        // the rating this restore would write, -1 for none
        CommentRole,       // the comment it would write, empty for none
        StoredFromRole,    // the stick this copy was last backed up from
        ArtworkUrlRole,    // the cover the store copied, as a file:// URL
        RestoreSummaryRole,  // what a restore writes to this track, and to how many tracks
        StagedRole,
        // The cues the track would carry after the restore, as WaveformView
        // draws them: the offered set, or the stick's own when the cues
        // are not on offer.
        CuesRole,
        DurationMsRole,
        // A save left the track alone, changed on the stick since it was
        // chosen (#425): Select All leaves it, until it is ticked by hand.
        ChangedSinceChosenRole,
        // The playlists the row counts as in for the playlist picker,
        // joined for the opened-up detail.
        PlaylistNamesRole,
        // The backed-up beat grid and waveforms: "", "gap", "replaces" or
        // "refused"; whether they are staged; whether the grid is one
        // Seabass made; and a sentence saying what becomes of them.
        AnalysisOfferRole,
        AnalysisStagedRole,
        SeabassGridRole,
        AnalysisNoteRole,
        // Cues, a rating or a comment are on offer: the row's tick is
        // theirs. Without them it is the analysis's.
        OffersMetadataRole,
        // Its tick can be ticked: not where its cues have no analysis file to
        // go into, or only one that a replace brings and the DJ has not
        // ticked, and there is nothing else.
        // Pads rekordbox and Engine have in different places, one sentence
        // each; whose the backup's places are; and the DJ's answer ("",
        // "backup" or "engine").
        PadsNoteRole,
        PadsFromRole,
        PadsAnswerRole,
        // What of the stick a restore replaces (#463): "replaces 2 cues and 4
        // stars", and as a sentence; empty where nothing goes.
        ReplacesTextRole,
        ReplacesNoteRole,
        LeftBySelectAllRole,  // Select All leaves the row to be ticked by hand (its values, or the mark)
        TickableRole,
        // #453: why the analysis is left as it is, empty where it goes; the
        // row's "Restore the grid anyway" text, and whether it is answered.
        GridOverCuesNoteRole,
        RestoreAnywayTextRole,
        GridOverCuesAnsweredRole,
    };

    explicit RestoreProposalListModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    void setProposals(std::vector<domain::MetadataRestoreProposal> proposals);
    const std::vector<domain::MetadataRestoreProposal> &proposals() const { return m_proposals; }
    // Staging is kept per proposal -- as the change ids it staged, one per
    // catalog that lists the track -- and not per stored track. One stored
    // track can match several tracks on the stick, each its own proposal,
    // and keyed by the stored id Select All staged only the first of them
    // while Select None cleared the second's entry and then found nothing
    // left to clear for the first: about every second row stayed ticked on
    // a stick with its files duplicated.
    void setStagedChanges(int index, QStringList changeIds);
    void setPadAnswer(int index, domain::MetadataRestoreProposal::PadAnswer answer);
    void setGridOverCuesAnswered(int index, bool answered);
    // The grid measured again under the cue points the save leaves (#453).
    void setGridOverCuesWithCues(int index, domain::RestoreAnalysisOffer::OverCues over, int cuesOffBeat);
    QStringList stagedChanges(int index) const;
    bool isStaged(int index) const;
    // The two halves of it, each with a tick of its own: the cues, rating
    // and comment, and the beat grid and waveforms.
    bool isMetadataStaged(int index) const;
    // The track's cues are staged with its grid: the grid is measured
    // against the cue points they leave (#453).
    bool cuesGoWithGrid(int index) const;
    bool isAnalysisStaged(int index) const;
    // --- tracks whose choice no longer stands (#425) -------------------
    // Known by the file on the stick, over every read of it. Not of a row
    // that is staged, which was chosen again.
    bool changedSinceChosen(int index) const;
    // How many Select All leaves out for it.
    int changedSinceChosenInScope() const;
    void markChangedSinceChosen(int index);
    void forgetChangedSinceChosen(int index);
    void clearChangedSinceChosen();
    // Whether a staged change id is the analysis's
    // (RestoreBackedUpAnalysisChange::idFor()).
    static bool isAnalysisChange(const QString &changeId);
    // Gives each proposal its analysis offer, matched by stored row and
    // file, and adds the ones with nothing else to offer at the end. The
    // ticks stay. An empty list takes every offer, and those rows, away
    // again: nothing of an analysis may be staged then.
    void setAnalysisOffers(std::vector<domain::MetadataRestoreProposal> offers);
    // Whether the beat grids are chosen, and the offers say what the backup
    // has: until then a row with a lost file says they may bring it back.
    // Set ahead of the list it goes with, whose reset repaints the rows.
    void setAnalysesCompared(bool compared) { m_analysesCompared = compared; }
    // A save landed what was staged of one half: it is off the proposal.
    void landed(int index, bool metadata, bool analysis);
    // Kept as staging changes rather than counted on each read: the page
    // reads these on every analysisChanged, and a count over thousands of
    // proposals per read made every bulk operation quadratic.
    int stagedCount() const { return m_stagedCount; }             // rows with anything staged
    int stagedChangeCount() const { return m_stagedChangeCount; }  // changes staged across all rows
    // Takes proposals off the list, in one reset: what a save that landed
    // a thousand proposals takes off the list, without a thousand resets.
    // A reset rather than beginRemoveRows, because removing a proposal
    // renumbers every visible index after it, and that mapping is what
    // this model is for.
    void removeAll(std::vector<int> indices);

    // ---- the search --------------------------------------------------
    // Filtered here rather than in the delegate. A ListView still lays
    // out, spaces and counts a delegate that has hidden itself, so a
    // search matching three of six hundred rows left hundreds of blank
    // gaps to scroll through and a count that disagreed with the list.
    //
    // Every index above is an index into the full proposal list, not a
    // row number: the filter must not renumber the things staging and
    // undo hold on to. sourceIndexOfRow() is the one place the two
    // numbering schemes meet.
    void setFilter(const QString &text);
    int sourceIndexOfRow(int row) const;
    int rowOfSourceIndex(int sourceIndex) const;
    int totalCount() const { return static_cast<int>(m_proposals.size()); }

    // ---- the scope ---------------------------------------------------
    // Which stick's backup and which playlist the restore is narrowed to.
    // Unlike the search it bounds what a restore writes, not only what the
    // list shows: the controller stages only in-scope proposals, and on
    // a scope change unstages the ones that fell outside it. The search
    // narrows the view within the scope.
    void setScope(domain::MetadataRestoreScope scope);
    const domain::MetadataRestoreScope &scope() const { return m_scope; }
    bool inScope(int index) const;
    // Counted when the scope or the proposals change, not on each read.
    int scopedCount() const { return m_scopedCount; }
    // In scope and not yet staged, in list order: what Select All stages.
    std::vector<int> unstagedInScope() const;
    // How many rows of the scope have something to tick.
    int tickableInScope() const;
    // Staged and out of scope: what a scope change has to unstage.
    std::vector<int> stagedOutsideScope() const;

private:
    void rebuildVisible();
    void recountCopies();
    QStringList markKeysAt(int index) const;
    void repaintChangedSinceChosen();

    ChangedSinceChosen m_changed;
    std::vector<domain::MetadataRestoreProposal> m_proposals;
    std::vector<QStringList> m_stagedChanges;  // parallel to m_proposals; empty = not staged
    // How many proposals each stored track has, for the row that says a
    // restore also goes to other tracks on the stick.
    std::map<std::string, int> m_copiesByStoredId;
    bool m_analysesCompared = false;
    // Indices into m_proposals, in order, for the rows this model shows.
    std::vector<int> m_visible;
    QString m_filter;
    domain::MetadataRestoreScope m_scope;
    int m_scopedCount = 0;
    int m_stagedCount = 0;
    int m_stagedChangeCount = 0;
};

}  // namespace seabass::gui
