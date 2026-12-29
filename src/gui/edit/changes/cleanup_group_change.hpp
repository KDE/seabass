// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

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
// MissingCameBack: a removed copy whose file was missing when the group was
// planned around it (DuplicateCleanupPlan::missingFiles, #438) is there now,
// or cannot be looked at: the plan was made for a stick that is not this one.
enum class KeptCopyFile { Fine, Missing, CannotTell, NameInDoubt, MissingCameBack };
KeptCopyFile keptCopyFile(const domain::DuplicateCleanupPlan &plan, std::string *inDoubt = nullptr,
                          infrastructure::NameListings *listings = nullptr);
// Its two halves, for a save: the first copy whose name is in doubt with why,
// or nothing, asked before the save's first write; and the files as they are.
std::string nameInDoubtOf(const domain::DuplicateCleanupPlan &plan, infrastructure::NameListings &listings);
KeptCopyFile keptCopyOnStick(const domain::DuplicateCleanupPlan &plan);

// Whether a missing file looks like one of many, which is more likely a stick
// that is not all there, or a folder name read in another spelling, than
// songs that were deleted (#438). Looked at on the stick when asked, each
// folder once, the library once.
class MissingFilesWide
{
public:
    // Every file the libraries name, of the whole library, not of a playlist
    // or a search: a stray file no library lists and a streaming track are
    // left out.
    explicit MissingFilesWide(const std::vector<domain::Track> &library);
    // True when the folder `missingFile` is in is not there, or when it holds
    // at least two files the libraries name and none of them is there, or
    // when half or more of a spread of the library's files is not there.
    bool looksWide(const std::string &missingFile);

private:
    std::vector<std::string> m_files;
    std::unordered_map<std::string, std::vector<std::string>> m_byFolder;
    std::unordered_map<std::string, bool> m_folderLooksWide;
    std::optional<bool> m_mostGone;
};

// A group whose kept copy's file is missing, planned again around it
// (#438). Planned: `plan` keeps the best copy whose file is there and
// removes every copy whose file is not. Each other answer leaves the group
// alone: NoCopyToKeep (no file there, or only stray files beside a listed
// copy; the hold of #434), CannotTell (a copy's file cannot be looked at),
// OtherSpelling (its folder holds a file whose name is the missing one's
// but for letter case or how an accent is stored, which may be that file),
// CuesOnMissingCopy (DuplicateCleanupPlan::cuesOnMissingCopy), LooksWide
// (MissingFilesWide), LibraryUnread (a library could not be read, so the
// missing copy's entry there could not be taken out). `namedFile` is the
// other file the answer is about, for what the page says: the copy that
// cannot be looked at (or the folder that cannot be listed), the missing
// file spelled another way, the one that looks wide, or the missing copy
// whose entry has the cues; `library` the library of that entry, where one
// alone tells it (DuplicateCleanupPlan::cuesOnMissingCopyLibrary).
enum class AroundMissing {
    Planned,
    NoCopyToKeep,
    CannotTell,
    OtherSpelling,
    CuesOnMissingCopy,
    LooksWide,
    LibraryUnread,
};
struct PlannedAroundMissing
{
    AroundMissing answer = AroundMissing::NoCopyToKeep;
    domain::DuplicateCleanupPlan plan;
    std::string namedFile;
    std::string library;
};
PlannedAroundMissing planAroundMissingFiles(const domain::DuplicateGroup &group, MissingFilesWide &wide,
                                            bool everyLibraryRead);
// What the page says of a group left alone for one of those answers, after
// the group is named: ": the file of the copy that would be kept,
// `preferredFile`, ...", `namedFile` where it is another, and for
// CuesOnMissingCopy `library` (a format, "rekordbox", "engine",
// "onelibrary"), where its entry is. Empty for Planned.
QString aroundMissingHeldText(AroundMissing answer, const QString &preferredFile, const QString &namedFile,
                              const std::string &library = {});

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
    std::vector<NumberedRow> rowsByNumber() const override;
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
