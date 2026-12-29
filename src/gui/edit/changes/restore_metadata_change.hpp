// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include "domain/metadata_restore.hpp"
#include "gui/edit/changes/staged_track_check.hpp"
#include "gui/edit/pending_change.hpp"
#include "infrastructure/onelibrary/onelibrary_rating_as_read.hpp"

namespace seabass::gui
{

// Puts one track's stored cues back on the stick, in one catalog.
//
// One change per (track, catalog), the same shape MergeCuesChange uses,
// because each catalog is a different file with a different writer and a
// different thing to back up. The rekordbox branch additionally mirrors
// into OneLibrary, so a track that both formats list needs no separate
// OneLibrary change -- see MetadataRestoreController, which is where
// that decision is made.
//
// The proposal carries the complete cue list to end up with, never a
// diff: every cue writer in Seabass replaces a track's whole set.
class RestoreMetadataChange : public PendingChange
{
public:
    // itemCountHint: how many tracks this save is expected to restore.
    // It only drives the scratch-copy decision (see FormatWriteSession),
    // and the session takes it from whichever change applies first, so it
    // is a lower bound rather than a total. Getting it wrong costs speed,
    // never correctness.
    RestoreMetadataChange(QString format, QString path, QString sourceId,
                           domain::MetadataRestoreProposal proposal, int itemCountHint = 1);

    QString id() const override;
    // The track, whichever catalog: the changes MetadataRestoreController
    // stages for one track are one restore, and a cancel lets all of them
    // land or none.
    QStringList unitKeys() const override;
    QString description() const override;
    QString unit() const override;
    QString verb() const override;
    QStringList formatsTouched() const override;
    bool opensExportPdb() const override { return formatsTouched().contains(QLatin1String("rekordbox")); }
    QStringList targetPaths() const override { return {m_path}; }
    std::vector<NumberedRow> rowsByNumber() const override;
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    // The cues and the rating it puts back, for a rekordbox or OneLibrary
    // track. The comment is not recorded: the baseline has no origin for
    // it.
    std::vector<RekordboxWrite> rekordboxWrites() const override;
    // The Engine track's file, when this save wrote its genre (#368).
    std::vector<std::string> genresWritten() const override;
    // Reads the track's cues in this catalog again, before the save writes
    // anything, when it is to write them (#424): the list it writes was
    // made from what the page read. Its rating and comment likewise, by
    // the value each library it writes them into held when staged.
    void beforeSave(SaveContext &ctx) override;
    bool looksAtStickBeforeSave() const override { return true; }
    ChangeOutcome apply(SaveContext &ctx) override;
    bool notesWhyLeftAlone() const override
    {
        return m_sinceStaged != SinceStaged::Same || m_annotationSinceStaged != SinceStaged::Same
            || m_ratingLeftAlone;
    }

    // #440: for a rekordbox rating without cues, OneLibrary's rating of the
    // track as the page read it (nullopt: it could not be read). At Save
    // the mirror's rating is read again in the transaction that writes it:
    // as read, the rating goes into export.pdb and OneLibrary; changed or
    // unreadable, into neither, and the save's summary names the track.
    // Not set, or for a proposal with cues, the rating is written as it
    // always was. `never`: why the page could never read it (no rating
    // column, two other spellings), which the note left at Save names.
    void setOneLibraryRatingAsRead(std::optional<infrastructure::onelibrary::OneLibraryRatingsAsRead> asRead,
                                   infrastructure::onelibrary::OneLibraryRatingNever never =
                                       infrastructure::onelibrary::OneLibraryRatingNever::No);

private:
    QString m_format;
    QString m_path;
    QString m_sourceId;
    domain::MetadataRestoreProposal m_proposal;
    int m_itemCountHint = 1;
    // Once applied: the rekordbox cues written, with the ones of the first
    // second the track had by then.
    std::optional<std::vector<domain::CuePoint>> m_cuesWritten;
    // What beforeSave() found of the track's cues in this catalog against
    // what the page read (#424).
    SinceStaged m_sinceStaged = SinceStaged::Same;
    // The same for the rating and comment it writes.
    SinceStaged m_annotationSinceStaged = SinceStaged::Same;
    // Which of them changed (Changed).
    AnnotationFields m_annotationChanged;

    // #440: see setOneLibraryRatingAsRead().
    bool m_checkOneLibraryRating = false;
    std::optional<infrastructure::onelibrary::OneLibraryRatingsAsRead> m_oneLibraryRatingAsRead;
    infrastructure::onelibrary::OneLibraryRatingNever m_oneLibraryRatingNever =
        infrastructure::onelibrary::OneLibraryRatingNever::No;
    // The last apply() left the rating alone, with a note saying why.
    bool m_ratingLeftAlone = false;
    // Set by apply(): the genre went into Engine (#368).
    bool m_genreWritten = false;
};

}  // namespace seabass::gui
