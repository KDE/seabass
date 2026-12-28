// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include "gui/edit/changes/analysis_folder_move.hpp"
#include "gui/edit/pending_change.hpp"

#include <QString>

#include <string>
#include <vector>

namespace seabass::gui
{

// One track whose analysis files are to go to the folder its path gives.
struct AnalysisFolderFix
{
    std::string trackPath;  // "/Contents/...", as the rows name it
    std::string oldDat;  // the .DAT the rows name now
    bool rekordbox = false;  // export.pdb has a row naming it
    bool oneLibrary = false;  // exportLibrary.db has one
    AnalysisMoveChoice choice = AnalysisMoveChoice::LeaveConflict;
    QString name;  // for the page and the log: title, artist
};

// Library Health's "Analysis in the wrong folder" (#551): the ticked
// tracks' analysis files moved where their paths say a player looks, in
// one change. All the new files are written and flushed first, then the
// rows of both libraries are pointed at them, and the old files go after
// the save's commit where no row names them any more
// (analysis_folder_move.hpp). An export.pdb that would not be written
// moves nothing.
class FixAnalysisFolderChange : public PendingChange
{
public:
    FixAnalysisFolderChange(QString pioneerRoot, std::vector<AnalysisFolderFix> fixes);

    QString id() const override;
    QString owner() const override { return QStringLiteral("library-health"); }
    QString description() const override;
    QString unit() const override { return QStringLiteral("tracks"); }
    QString verb() const override { return QStringLiteral("moved"); }
    int unitsWritten() const override { return m_moved; }
    int unitsSkipped() const override { return m_left; }
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_pioneerRoot}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;

    const std::vector<AnalysisFolderFix> &fixes() const { return m_fixes; }

private:
    std::string stickRoot() const;

    QString m_pioneerRoot;
    std::vector<AnalysisFolderFix> m_fixes;
    int m_moved = 0;
    int m_left = 0;
};

}  // namespace seabass::gui
