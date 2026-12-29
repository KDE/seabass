// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include "domain/library_consistency.hpp"
#include "gui/edit/changes/staged_track_check.hpp"
#include "gui/edit/pending_change.hpp"

namespace seabass::gui
{

// One Repairable issue: merge whatever cues the broken row(s) have onto the
// survivor, then remove the broken row(s), repointing playlists at the
// survivor rather than dropping them.
class RepairIssueChange : public PendingChange
{
public:
    RepairIssueChange(QString path, domain::LibraryConsistencyIssue issue, int itemCountHint);

    QString id() const override;
    // Repairs and orphan deletions are staged by the same page, so they
    // share one owner (see PendingChange::owner()).
    QString owner() const override;
    QString description() const override;
    QString unit() const override;
    QString verb() const override;
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_path}; }
    std::vector<NumberedRow> rowsByNumber() const override;
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    // The survivor's cues as the stick has them now, against the ones the
    // merge was worked out from (#424). Read before anything of the save
    // is written, so a write of this save never counts as a change.
    void beforeSave(SaveContext &ctx) override;
    bool looksAtStickBeforeSave() const override { return true; }
    ChangeOutcome apply(SaveContext &ctx) override;
    bool notesWhyLeftAlone() const override
    {
        return m_sinceStaged != SinceStaged::Same || m_keptRowHeld || m_fileHeld;
    }

private:
    QString m_path;
    domain::LibraryConsistencyIssue m_issue;
    int m_itemCountHint;
    SinceStaged m_sinceStaged = SinceStaged::Same;
    // The last apply() left the repair alone for OneLibrary's row of the
    // kept copy, and said why (#444).
    bool m_keptRowHeld = false;
    // The same for a file: the kept copy's gone, unreadable or in doubt since
    // the scan, or a missing one back (#477).
    bool m_fileHeld = false;
};

}  // namespace seabass::gui
