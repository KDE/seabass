// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "gui/edit/pending_change.hpp"

namespace seabass::gui
{

// The editor Sync after Rekordbox Export stages under. Every change the
// page stages owns this, its own and the ones it borrows through
// OwnedChange. Also the backup label its own changes use, so one save
// is one record in Manage Backups for them.
QString rekordboxExportSyncOwner();

// Another page's change, staged by this one. LibraryEditSession refuses a
// change whose owner() is not the editor of what is already staged (one
// library, one page at a time; see PendingChange::owner), and the changes
// a page reuses keep their own: SyncPlanChange is "sync",
// DeletePlaylistChange "addcue", RestoreMetadataChange "restore-metadata".
// Wrapped, a change answers owner() with the wrapping page and id() with
// that page's prefix ("rekordbox-export-sync:sync:engine:1234"), so two
// pages staging the same change never replace each other's by id, and
// owner() is the id's prefix as the default rule has it.
//
// Everything else is the wrapped change's: the description, the subject,
// the unit and the counts, the verb, the formats, the backup targets, the
// rekordbox writes, the step before the save and the write itself. A
// virtual added to PendingChange has to be forwarded here too, or a
// wrapped change silently answers with the default (owned_change_test
// checks each one against its inner change).
//
// Nothing dynamic_casts a staged change today; a caller that needs the
// wrapped change's own type asks inner().
class OwnedChange : public PendingChange
{
public:
    // Throws std::invalid_argument for an empty owner or no change: a
    // change with no owner would join any page's batch.
    OwnedChange(QString owner, std::unique_ptr<PendingChange> inner);

    const PendingChange &inner() const { return *m_inner; }

    QString id() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    int unitsWritten() const override;
    int unitsSkipped() const override;
    QString verb() const override;
    QString playlistEdited() const override;
    bool writesRows() const override { return m_inner->writesRows(); }
    QStringList unitKeys() const override;
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return m_inner->targetPaths(); }
    QStringList stickPlacesNeeded() const override { return m_inner->stickPlacesNeeded(); }
    QString owner() const override;
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    void imagesForEngineDatabase(std::map<std::string, std::uint64_t> &images) const override
    {
        m_inner->imagesForEngineDatabase(images);
    }
    bool opensExportPdb() const override { return m_inner->opensExportPdb(); }
    bool savesWithoutUndoCopy() const override { return m_inner->savesWithoutUndoCopy(); }
    std::vector<std::string> otherFilesReplaced() const override { return m_inner->otherFilesReplaced(); }
    std::vector<RekordboxWrite> rekordboxWrites() const override;
    std::vector<std::string> genresWritten() const override { return m_inner->genresWritten(); }
    void beforeSave(SaveContext &ctx) override;
    QString refusalBeforeSave(SaveContext &ctx) override { return m_inner->refusalBeforeSave(ctx); }
    SourceStick sourceStick() const override { return m_inner->sourceStick(); }
    std::vector<NumberedRow> rowsByNumber() const override { return m_inner->rowsByNumber(); }
    bool sharesHeldWrites() const override;
    bool doneByAnEarlierOne() const override { return m_inner->doneByAnEarlierOne(); }
    // The summary's count of tracks left alone with a note saying why
    // (#424) is asked of the change the page staged.
    bool notesWhyLeftAlone() const override { return m_inner->notesWhyLeftAlone(); }
    std::vector<std::string> itemKeysLeftAlone() const override { return m_inner->itemKeysLeftAlone(); }
    ChangeOutcome apply(SaveContext &ctx) override;

private:
    QString m_owner;
    std::unique_ptr<PendingChange> m_inner;
};

// `change`, owned by Sync after Rekordbox Export.
std::unique_ptr<PendingChange> ownedByRekordboxExportSync(std::unique_ptr<PendingChange> change);

}  // namespace seabass::gui
