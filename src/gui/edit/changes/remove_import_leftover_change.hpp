// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <string>
#include <vector>

#include "gui/edit/pending_change.hpp"

namespace seabass::gui
{

QString removeImportLeftoverChangeId(const std::string &path);

// Library Health's Remove of one file an interrupted import left on the
// stick (infrastructure::track_import::findImportLeftovers()). The file
// is backed up first, so Undo puts it back. Whether it is provably a file
// Seabass made is asked again when the save reaches it
// (importLeftoverRefusal()): one that is not any more is left as it is,
// out of the save's record, and the log says why. One already gone is
// skipped. No catalog is written.
class RemoveImportLeftoverChange : public PendingChange
{
public:
    RemoveImportLeftoverChange(QString stickRoot, QString path);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QStringList formatsTouched() const override { return {}; }
    bool writesRows() const override { return false; }
    QStringList targetPaths() const override { return {m_path}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;

private:
    QString m_stickRoot;
    QString m_path;
};

}  // namespace seabass::gui
