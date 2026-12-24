// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include "domain/duplicate_cleanup.hpp"
#include "gui/edit/changes/staged_track_check.hpp"
#include "gui/edit/pending_change.hpp"

namespace seabass::gui
{

// What the files say of carrying a plan out (#434): not while the copy it keeps
// has no file and a copy it removes may still be the one that plays. With
// every file gone there is nothing to lose, and the plan is Fine.
enum class KeptCopyFile { Fine, Missing, CannotTell };
KeptCopyFile keptCopyFile(const domain::DuplicateCleanupPlan &plan);

// A plan the scan could not fold into files (a library unreadable then) on a
// rekordbox or OneLibrary page of a stick with OneLibrary: nothing tells what
// OneLibrary held when it was chosen, so its save leaves it alone (#424). The
// one rule for the save and for the page that offers the plan. `path` is the
// page's catalog path.
bool unfoldedWithOneLibraryUnsure(const domain::DuplicateCleanupPlan &plan, const QString &format,
                                  const QString &path);

// One duplicate group cleaned up: the doomed copies' cues merged onto the
// survivor, its missing bpm/key/artwork filled in from whichever copy has
// each, the doomed rows removed with their playlists repointed at the
// survivor, and each doomed file recorded for later deletion rather than
// deleted here.
class CleanupGroupChange : public PendingChange
{
public:
    CleanupGroupChange(QString format, QString path, domain::DuplicateCleanupPlan plan, int itemCountHint);

    QString id() const override;
    QString description() const override;
    QString unit() const override;
    QString verb() const override;
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_path}; }
    // The catalogs whose rows this group's doomed copies actually live
    // in. Empty of anything but m_format until rows are collapsed into
    // files -- see application::collapseCatalogRows().
    QStringList doomedRowFormats() const;
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    // Reads the kept copy and every copy to be removed again, before the
    // save writes anything (#424): if any of them changed on the stick
    // since the group was chosen, the whole group is left alone.
    void beforeSave(SaveContext &ctx) override;
    bool looksAtStickBeforeSave() const override { return true; }
    ChangeOutcome apply(SaveContext &ctx) override;
    // Either reason holds the whole group: the kept copy's file (#434), or a
    // copy that changed on the stick since it was chosen (#424).
    bool notesWhyLeftAlone() const override { return m_keptFileHeld || !m_changedSinceStaged.empty(); }
    // The libraries the scan could not read, by format: an unfolded group
    // left alone names them, not OneLibrary by default.
    void setLibrariesUnread(std::vector<std::string> formats) { m_librariesUnread = std::move(formats); }

private:
    QString m_format;
    QString m_path;
    domain::DuplicateCleanupPlan m_plan;
    int m_itemCountHint;
    bool m_keptFileHeld = false;
    // The copies beforeSave() found changed on the stick since staging, or
    // could not read again (#424), with what it found.
    std::vector<RowSinceStaged> m_changedSinceStaged;
    std::vector<std::string> m_librariesUnread;
};

}  // namespace seabass::gui
