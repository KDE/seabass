// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <string>
#include <vector>

#include "domain/moved_files.hpp"
#include "domain/track.hpp"
#include "gui/edit/pending_change.hpp"

namespace seabass::gui
{

// The two repairs of a file that moved on the stick (#103, Library
// Health's "Moved files"). Both carry the finding and the one file chosen
// for it, and both have the same id for one expected path, so staging
// one replaces the other: a track gets one of the two, never both.
QString movedFileChangeId(const std::string &expectedPath);

// Repair A, the default: the file moved back to the path every catalog
// expects. No database is written, so rekordbox, OneLibrary and Engine
// stay level by construction, and Undo is a move back (SaveContext::
// noteMoved). A file that is no longer where the scan found it, or a
// path that has something at it again, is a skip, not a failure: the
// stick changed since the scan, and the next scan says how.
class RelocateMovedFileChange : public PendingChange
{
public:
    // `libraryPath`: the stick's PIONEER or Engine Library folder, where the
    // track's kept analyses are found (stickPlacesNeeded()). Required: a
    // repair made without it would leave Free Up Space free to remove them
    // (#471).
    RelocateMovedFileChange(domain::MovedFileFinding finding, domain::Track file, QString libraryPath);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QStringList formatsTouched() const override;
    // The file it moves, found on the stick. Not the path the rows expect:
    // that is spelled as the catalog wrote it, maybe on another computer.
    QStringList targetPaths() const override { return {QString::fromStdString(m_file.filePath)}; }
    // Free Up Space lists an unused file a moved file may well be (#471),
    // and the kept analyses of the track under the name it goes back to (and
    // the rows' spellings of it) as kept for a track no longer on the stick.
    QStringList stickPlacesNeeded() const override;
    ChangeOutcome apply(SaveContext &ctx) override;

private:
    domain::MovedFileFinding m_finding;
    domain::Track m_file;
    QString m_libraryPath;
};

// Repair B: every catalog row pointed at the file where it is now.
// Engine's Track.path and filename and OneLibrary's content.path and
// fileName are plain updates; export.pdb's file_path and filename are
// overwritten in the span their old values take
// (PdbRowWriter::setTrackFilePath), which writes them exactly or refuses.
// Offered only when relinkRefusalFor() is empty, which the page checks
// before it offers it; checked again here, since the catalog may have
// changed since the scan. Each catalog's rows are found by the spelling
// of that catalog's own row (the finding groups spellings that differ in
// case or normalization), and a row the finding lists that is not found
// fails the change, so the save puts back whatever it had written: the
// catalogs never end up pointing at two places. Refused, too, when the
// file is not the size the scan saw, or a file is at the old path again.
//
// What Seabass keeps about a track by its path goes with it in the same
// save, declared for backup and taken back with it: rekordbox's and the
// player's kept original analyses (Restore original analysis, Restore
// Engine's Analysis), where the DJ first put its cue points (#192), the
// analysis ledger's entry and the beat grid ledger's line. Left behind, the kept originals would read as those of a
// track no longer on the stick, and Analyse again at the new name would
// take Seabass's own analysis for the original. Carrying is best effort
// and never fails nor refuses the relink: a kept original of a kind kept
// under the new name already stays there, and the one under the old name
// stays where it is, not deleted; one that cannot be read or written
// stays where it is; each with a plain line in the save's log. Only the
// kinds whose library is pointed are carried. A relink on a stick with
// nothing of Seabass's writes nothing but the rows. Repair A needs none of
// this: the file goes back to the name everything is kept under.
class RelinkMovedFileChange : public PendingChange
{
public:
    RelinkMovedFileChange(QString pioneerRoot, QString enginePath, domain::MovedFileFinding finding,
                          domain::Track file);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_pioneerRoot, m_enginePath}; }
    // The file the rows are pointed at, unused until then, and the kept
    // analyses it carries to the new name, which Free Up Space lists as kept
    // for a track no longer on the stick until it has (#471).
    QStringList stickPlacesNeeded() const override;
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;

private:
    bool has(const std::string &format) const;
    // "/Contents/..." of the file the rows are pointed at; empty when it is
    // not on the stick.
    std::string newStickPath() const;
    std::string analysisToCarry(const std::string &newStickPath) const;
    // The stick root the ledgers and kept analyses are keyed under, and
    // the keys the rows' old paths have there (not the new one).
    std::string stickRoot() const;
    std::vector<std::string> oldKeys() const;
    // The kept analyses and ledger lines of the old name moved to the new
    // one, in this save: rekordbox's kept entry and its record where a
    // rekordbox library was pointed, the player's kept entry and the beat
    // grid ledger's line where Engine was, the analysis ledger's entry
    // always; the ledgers' after the commit, as earlier changes of the save
    // left them. `said` gets a phrase for the log for each. Never throws.
    void carryTrackRecords(SaveContext &ctx, bool rekordboxPointed, bool enginePointed,
                           const std::string &engineWriteRoot, std::vector<std::string> &said);

    QString m_pioneerRoot;
    QString m_enginePath;
    domain::MovedFileFinding m_finding;
    domain::Track m_file;
};

// Points OneLibrary's and Engine's rows at a file whose name only stores an
// accent another way (#501), several tracks in one change. Each is looked at
// again at the save, by application::findAccentRespellings() on the rows as
// they are then: one that no longer qualifies is left out and named, and the
// others go on. An error while writing fails the save, as anywhere.
class RespellAccentsChange : public PendingChange
{
public:
    struct Item
    {
        domain::MovedFileFinding finding;  // AccentRespelling::finding, as offered
        // A person said it is this file although size and tags do not show it.
        bool confirmed = false;
    };
    RespellAccentsChange(QString pioneerRoot, QString enginePath, std::vector<Item> items);

    static QString changeId() { return QStringLiteral("library-health:accents"); }
    QString id() const override { return changeId(); }
    QString description() const override;
    QString unit() const override { return QStringLiteral("tracks"); }
    QString verb() const override { return QStringLiteral("put right"); }
    int unitsWritten() const override { return static_cast<int>(m_items.size()); }
    int unitsSkipped() const override { return m_skipped; }
    bool notesWhyLeftAlone() const override { return true; }
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_pioneerRoot, m_enginePath}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;

    const std::vector<Item> &items() const { return m_items; }

private:
    QString m_pioneerRoot;
    QString m_enginePath;
    std::vector<Item> m_items;
    int m_skipped = 0;
};

// Why pointing the catalogs at `newPath` cannot be offered for this
// finding, or empty when it can: export.pdb and OneLibrary take only a
// file on the stick, export.pdb only plain ASCII, and
// only a path and filename of exactly the lengths the row holds. Reads
// export.pdb's row for each rekordbox row of the finding (a whole-file
// read, once per call), so it is for a scan, not a binding.
std::string relinkRefusalFor(const QString &pioneerRoot, const domain::MovedFileFinding &finding,
                             const std::string &newPath);

// "/Contents/..." as export.pdb stores a file on the stick whose PIONEER
// folder is `pioneerRoot`: infrastructure::paths::spellingBelowStickRoot()
// of the stick root, from the strings alone, as OneLibrary stores the same
// file (#187). Empty when it is not below the stick.
std::string rekordboxPathOnStick(const std::string &pioneerRoot, const std::string &filePath);

// The spellings export.pdb's rows for `filePath`, a path a reader made by
// joining the stick and a row's path, are looked up by, in order: the
// row's own, undoing that join lexically, and then the filesystem's,
// once, if it is another. A disk that does not tell case apart (macOS's
// own, FAT and exFAT on macOS and Windows) answers with its own spelling
// of every folder there, not the row's (#103), and a row another catalog
// spells in other letters is found by it. The first
// spelling that finds rows wins: two rows that differ only in case are
// two rows, and the path passed is this one's.
std::vector<std::string> rekordboxLookupSpellings(const std::string &pioneerRoot, const std::string &filePath);

}  // namespace seabass::gui
