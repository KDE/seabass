// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <functional>
#include <string>

#include "domain/duplicate_cleanup.hpp"
#include "gui/edit/changes/staged_track_check.hpp"
#include "gui/edit/pending_change.hpp"
#include "infrastructure/onelibrary/kept_row_in_plus.hpp"

namespace seabass::infrastructure
{
struct NameListings;
}

namespace seabass::infrastructure::onelibrary
{
class OneLibraryCueWriter;
}

namespace seabass::gui
{

// What the files say of carrying a plan out (#434): not while the copy it keeps
// has no file and a copy it removes may still be the one that plays. With
// every file gone there is nothing to lose, and the plan is Fine.
// NameInDoubt: a Mac cannot tell a copy's file from another by its name, or
// cannot open it (#477); `inDoubt` then says which and why.
enum class KeptCopyFile { Fine, Missing, CannotTell, NameInDoubt };
KeptCopyFile keptCopyFile(const domain::DuplicateCleanupPlan &plan, std::string *inDoubt = nullptr,
                          infrastructure::NameListings *listings = nullptr);
// Its two halves, for a save: the first copy whose name is in doubt with why,
// or nothing, asked before the save's first write; and the files as they are.
std::string nameInDoubtOf(const domain::DuplicateCleanupPlan &plan, infrastructure::NameListings &listings);
KeptCopyFile keptCopyOnStick(const domain::DuplicateCleanupPlan &plan);

// A plan the scan could not fold into files (a library unreadable then) on a
// rekordbox or OneLibrary page of a stick with OneLibrary: nothing tells what
// OneLibrary held when it was chosen, so its save leaves it alone (#424). The
// one rule for the save and for the page that offers the plan. `path` is the
// page's catalog path.
bool unfoldedWithOneLibraryUnsure(const domain::DuplicateCleanupPlan &plan, const QString &format,
                                  const QString &path);

// What OneLibrary says of carrying a plan out on the page `format` at
// `pagePath` (#444). Where the change takes the removed copies' rows out of
// OneLibrary by path (a rekordbox Clean Up on a stick with OneLibrary that
// does not write it as a catalog of its own): the first answer of
// OneLibraryCueWriter::keptRowFor() for a removed copy that holds the plan
// back (keptRowInPlusHolds()), else Fine. Where it writes OneLibrary as a
// catalog, by row id: NotListed when the kept copy's row is not there (an
// earlier change of the same save took it out), else Fine. NoWork when the
// plan takes nothing out of OneLibrary. `plus` is opened, on OneLibrary's
// PIONEER folder, only when it is asked.
infrastructure::onelibrary::KeptRowInPlus
keptRowInPlusFor(const domain::DuplicateCleanupPlan &plan, const std::string &format, const std::string &pagePath,
                 const std::function<infrastructure::onelibrary::OneLibraryCueWriter &(const std::string &)> &plus);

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
    // The copy kept, which may be a file no catalog names and so one Free Up
    // Space lists: it leaves it while this is staged (#471).
    QStringList stickPlacesNeeded() const override { return {QString::fromStdString(m_plan.survivor.filePath)}; }
    // Reads the kept copy and every copy to be removed again, before the
    // save writes anything (#424): if any of them changed on the stick
    // since the group was chosen, the whole group is left alone.
    void beforeSave(SaveContext &ctx) override;
    bool looksAtStickBeforeSave() const override { return true; }
    ChangeOutcome apply(SaveContext &ctx) override;
    // Any of these holds the whole group: the kept copy's file (#434), its
    // OneLibrary row (#444), its analysis file damaged at Save, or a copy
    // that changed on the stick since it was chosen (#424).
    bool notesWhyLeftAlone() const override
    {
        return m_keptFileHeld || m_keptRowHeld || m_keptFilesDamaged || !m_changedSinceStaged.empty();
    }
    // The libraries the scan could not read, by format: an unfolded group
    // left alone names them, not OneLibrary by default.
    void setLibrariesUnread(std::vector<std::string> formats) { m_librariesUnread = std::move(formats); }

private:
    QString m_format;
    QString m_path;
    domain::DuplicateCleanupPlan m_plan;
    int m_itemCountHint;
    std::string m_nameInDoubt;  // from beforeSave()
    bool m_keptFileHeld = false;
    // The last apply() left the group alone for OneLibrary's row of the
    // kept copy, and said why (#444).
    bool m_keptRowHeld = false;
    // The last apply() left the group alone for the kept copy's analysis
    // file, damaged at Save though its cues read as staged, and said why.
    bool m_keptFilesDamaged = false;
    // The copies beforeSave() found changed on the stick since staging, or
    // could not read again (#424), with what it found.
    std::vector<RowSinceStaged> m_changedSinceStaged;
    std::vector<std::string> m_librariesUnread;
};

}  // namespace seabass::gui
