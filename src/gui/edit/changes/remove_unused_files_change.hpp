// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "gui/edit/pending_change.hpp"

namespace seabass::gui
{

// Clean Up's removal of the analysis, artwork and leftover files no library
// on the stick uses (#385). The list the user saw (stick-relative paths, from
// infrastructure::cleanup::scanUnusedFiles) is what is asked for; what is
// removed is only what is still unused when the save reaches it: the stick
// is looked at again with the save's own hold on it, and a file a library
// names now (an undo, a rekordbox export, a track added since) stays, said
// in the log. Every file is backed up first, so Undo puts each back.
//
// It is meant to be a save of its own: the controller stages it only with
// nothing else pending. Undo Last Save restores the last save's backups
// only, so it cannot reach across this one to rows that name what it took.
//
// `failedCatalogs` is asked on the save's thread and names the libraries on
// the stick that cannot be read, as gui::readAllStickCatalogTracks().failed
// does: any of them leaves everything as it is.
class RemoveUnusedFilesChange : public PendingChange
{
public:
    using FailedCatalogs = std::function<std::vector<std::string>()>;

    RemoveUnusedFilesChange(QString stickRoot, std::vector<std::string> relativePaths, FailedCatalogs failedCatalogs);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    // The files asked for are the units, so the summary counts files and not "1 of 1"; of them, those this
    // save did not remove (a library names them now, or they were gone) are counted skipped.
    int unitsWritten() const override { return static_cast<int>(m_planned.size()); }
    int unitsSkipped() const override { return static_cast<int>(m_planned.size()) - m_removed; }
    QStringList formatsTouched() const override { return {}; }
    bool writesRows() const override { return false; }
    QStringList targetPaths() const override;
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;

    static QString changeId() { return QStringLiteral("unused-files"); }

private:
    // The listed files that the stick still has no use for, looked up anew
    // at every call: a save that did not apply this change (cancelled while
    // waiting, the backup refused, rolled back) leaves it staged, and the
    // next save must not delete by an answer from before whatever changed on
    // the stick since. Empty with a `refusal` when the stick cannot say.
    struct Verified
    {
        std::vector<std::string> relativePaths;
        std::string refusal;
    };
    Verified verified(SaveContext &ctx) const;

    QString m_stickRoot;
    std::vector<std::string> m_planned;
    FailedCatalogs m_failedCatalogs;
    int m_removed = 0;  // by the last apply()
};

}  // namespace seabass::gui
