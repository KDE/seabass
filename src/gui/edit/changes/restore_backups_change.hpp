// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "application/ports/backup_store.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/undo_tracking.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/database_read_copy.hpp"

namespace seabass::gui
{

// Every file this save's records name (SaveContext::recordFiles()),
// fingerprinted as it is now (#413), by application::normalizedPathKey:
// from what the save wrote where it can, read back where it must. Called
// at the end of a finished save, under its lock. A file that cannot be
// fingerprinted gets undoFingerprintUnknown().
UndoFingerprints afterFingerprintsOf(const std::vector<std::string> &files, SaveContext &ctx);
// What `files` of the stick at `stickRoot` are to a person, for a sentence:
// "the rekordbox library and Seabass's own notes". `plural`: more than one.
QString namedOnStick(const std::vector<std::string> &files, const std::string &stickRoot, bool *plural = nullptr);
// The database of the library a Track's `format` names, on the stick at
// `stickRoot`; empty for no library.
std::filesystem::path libraryDatabaseOf(const std::string &format, const std::string &stickRoot);
// The size and time of a library's database, for the note of a move (#645);
// nullopt when either can't be read.
std::optional<application::LibraryNamingPlace::Database> databaseAsItIs(const std::filesystem::path &database);
// Every file the records of `backups` name, read from the records.
std::vector<std::string> recordFilesOf(const std::vector<UndoableBackup> &backups);

// The undo of one save ("Undo Last Save"): puts every file that save backed
// up back the way it was, newest backup first.
//
// All or nothing. A save makes one backup record per kind of change, and
// each is only half the undo on its own. If any record is gone -- deleted
// by `seabass-cli --clean`, or released for space -- nothing is restored
// and the error names the missing ones. This used to skip a missing record,
// restore the rest and report the undo as done, leaving the stick half in
// one state and half in the other while the page said all was well. And if
// a restore fails part-way, what was already restored is put back by the
// save's rollback, since every file about to be overwritten is protected
// first.
class RestoreBackupsChange : public PendingChange
{
public:
    // Carry On's put-back: the end of the save asks the times of what it
    // wrote, for the first half's fingerprints (SaveContext::keepWrittenTimes()).
    void keepWrittenTimes() { m_keepWrittenTimes = true; }
    bool isCarryOnsPutBack() const { return m_keepWrittenTimes; }
    // Said by one that stopped halfway; the save loop takes it out again when
    // its own rollback fails.
    static constexpr QLatin1String KeptNothing{" Nothing it had restored was kept."};
    // What to do then. Taken out as well: after a failed rollback there is
    // more to say, and it is said at the end.
    static constexpr QLatin1String CloseThatProgram{" Close that program, then press Undo Last Save again."};
    // The same for the program Windows named (#520); CloseThatProgram for
    // "another program".
    static QString closeProgram(const std::string &name);
    // Takes either out of `error`.
    static void removeCloseProgram(QString &error);
    static constexpr QLatin1String TryAgainSoon{
        " Wait a few seconds, then press Undo Last Save again. If this comes back, check the stick for errors."};
    // `after`: what the files looked like when the save ended
    // (afterFingerprintsOf()). Before writing anything, under the undo's
    // lock, every file the records would restore, remove or move back is
    // compared with what is on the stick now: one that differs refuses the
    // undo, as a player or another program wrote it since (#413); one
    // without a fingerprint refuses as "cannot tell". The undo after a
    // cut-off run compares otherwise: compareAfterCutOff().
    // `stickName`, for the refusal: "USB Stick X", or empty.
    explicit RestoreBackupsChange(std::vector<UndoableBackup> backups, std::optional<UndoFingerprints> after = std::nullopt,
                                  QString stickName = {});
    // The undo after a run cut off by a pull (#413): a save that did not
    // finish, or this undo itself, stopped halfway, or a save found
    // interrupted on the stick. Undo then never refuses for a file's
    // content: a file proven Seabass's own passes (a whole hash of what a
    // run wrote, a full fingerprint the last finished save left, or the
    // content the undo ends on), anything else goes into one question.
    // allowOver() gives the files the person said yes to, as they were
    // when asked. `undoCutOff`: the run cut off was this undo.
    void compareAfterCutOff(CutOffWrites writes, bool undoCutOff)
    {
        m_cutOffMode = true;
        m_writes = std::move(writes);
        m_undoCutOff = undoCutOff;
    }
    void allowOver(UndoAsked asked) { m_allowedOver = std::move(asked); }
    // For the undo of a save that did not finish: looks at the stick's note
    // of it again, under the undo's lock (#600). One that names another save
    // alone refuses: the stick was saved to since. Gone or damaged, by the
    // pull or by an undo in another Seabass, it proves neither: the files are
    // compared as ever, and the question about them says so first.
    void lookAtNote() { m_lookAtNote = true; }
    // Test seam, process-wide: runs as apply() starts, before the records
    // are looked at (a pull just then).
    static void setBeforeRecordsCheckForTesting(std::function<void()> hook);

    QString id() const override { return QStringLiteral("undo:last-save"); }
    QString description() const override;
    QString unit() const override { return QStringLiteral("undo steps"); }
    QStringList formatsTouched() const override { return {"rekordbox", "engine", "onelibrary"}; }
    // Each backup sits in its stick's Seabass/backups folder, under the root.
    QStringList targetPaths() const override
    {
        QStringList paths;
        for (const UndoableBackup &backup : m_backups) {
            paths << backup.backupDir;
        }
        return paths;
    }

    std::vector<std::string> otherFilesReplaced() const override;
    // An Undo puts the stick's rekordbox baseline back with export.pdb,
    // from the same backup: the save loop's ledger step must not move the
    // record on after it (#404).
    void beforeSave(SaveContext &ctx) override;
    ChangeOutcome apply(SaveContext &ctx) override;

private:
    // The lists Free Up Space backs up (freeUpSpaceBackupSet()) name what
    // its save removed for good. Put back as they were, they would name
    // files and kept analyses that are gone: an entry of the list of
    // files waiting to be deleted whose file is gone, and a kept
    // analysis's record whose analysis is gone, are left out on the way
    // back in, and the summary says how many. Every other file restores
    // exactly as backed up.
    static void leaveOutWhatIsGone(SaveContext &ctx, const std::set<std::string> &restoredFiles,
                                   const std::string &pendingPath, const std::string &stickRoot);

    // Refuses (and says why) when a file differs from `m_after`; nullopt
    // when the undo may go on. `librariesOnly`: asks the databases and the
    // logs beside them alone, for the second look after the copying.
    std::optional<ChangeOutcome> refusalOverNewerWork(SaveContext &ctx, bool librariesOnly = false) const;
    // The songs the restores take from their place, by path key, as they are
    // on the stick now: those the save made, and those it moved there (#645).
    struct SongTaken {
        std::string file;
        bool moved = false;
        // Moved: the libraries that named the place before, by format. They
        // go back to how they were, with nothing there.
        std::map<std::string, application::LibraryNamingPlace> namedBefore;
        // Whether the undo takes it from a library that is to keep it.
        bool takenFrom(const std::string &format) const { return !moved || !namedBefore.contains(format); }
    };
    // `unknown`: set to how many moved songs are left out, as their record
    // doesn't say which libraries named them (made by an earlier Seabass).
    // `noteUnread`: set when a record's note of that can't be read. Its songs
    // then count as named by none, so that a library listing one refuses.
    std::map<std::string, SongTaken> songsTakenAway(std::size_t *unknown = nullptr, bool *noteUnread = nullptr) const;
    // Refuses while a library on the stick that is not in the records lists a
    // song this undo would remove (#640) or move away (#645): one made since,
    // or changed by another program. One that cannot be read is asked about: after a yes
    // the songs stay on the stick (leaveSongs()) and everything else goes
    // back; Carry On's put-back refuses. The offer stays. `read`: the stamps
    // of the libraries looked at so far; one still as it was is not read again.
    // m_unread is set to the ones that did not read.
    using LibrariesRead = std::map<std::string, infrastructure::StickDatabaseStamp>;
    std::optional<ChangeOutcome> refusalOverOtherLibraries(SaveContext &ctx, LibrariesRead &read);
    // From here on the undo leaves its songs where they are, and with them
    // what that save made for them beside one of `databases`: the analysis
    // files and covers there, which that library may name. A song it moved
    // stays only for a library that didn't name its place before. Called again, it
    // starts anew; without databases nothing is left.
    void leaveSongs(const std::vector<std::string> &databases);
    // Whether the undo leaves `file` just as it is.
    bool untouched(const std::string &file) const;
    // The same after a cut-off run (compareAfterCutOff()), and after a finished
    // save when files do not read (#519) or could not be copied aside before
    // the undo writes (#527). A file that is
    // damaged, not held open, and that the undo replaces or removes is asked
    // about too, as long as the rest of the stick reads (#428). Of a library that does not
    // read only its time can tell a write after the yes, so while it can't
    // yet, this waits before it asks (#517): `mayWait` for each call, however
    // many files.
    std::optional<ChangeOutcome> refusalOrQuestion(SaveContext &ctx, bool librariesOnly,
                                                    std::chrono::milliseconds mayWait = std::chrono::seconds(15)) const;
    // Waits until the time of each of `files`, which don't read, tells every
    // write from then on.
    struct TimeWaited {
        std::optional<ChangeOutcome> stop;  // cancelled, or the stick went
        bool tells = false;
        bool changed = false;  // one was written meanwhile
        std::string held;      // one that another program has open: no use waiting
        std::string heldBy = "another program";  // that program, by name where Windows gave it
        std::chrono::milliseconds took{0};
        std::map<std::string, std::filesystem::file_time_type> ahead;  // TimeTells::timesAhead()
    };
    TimeWaited waitUntilTimeTells(SaveContext &ctx, const std::string &stickRoot, const std::vector<std::string> &files,
                                  std::chrono::milliseconds mayWait) const;
    // The stick, or its backups folder, gone: a pull, whatever the files read as.
    std::optional<ChangeOutcome> refusalForAPull(SaveContext &ctx, const std::string &stickRoot) const;
    // The undo's own note is not on the stick (#591): nothing is put back.
    ChangeOutcome refusalWithoutNote(SaveContext &ctx) const;
    // lookAtNote(): refuses over another save's note, or one that does not
    // read; nullopt when the undo may go on, with m_note as it was found.
    std::optional<ChangeOutcome> refusalOverNote(SaveContext &ctx);
    std::string stickRootOfBackups() const;
    bool m_keepWrittenTimes = false;
    bool m_cutOffMode = false;
    CutOffWrites m_writes;
    bool m_undoCutOff = false;
    bool m_lookAtNote = false;
    infrastructure::backup::NoteNames m_note = infrastructure::backup::NoteNames::Ours;
    UndoAsked m_allowedOver;
    // Path keys of what could not be copied before the restores, damaged:
    // never passed as proven.
    std::set<std::string> m_uncopied;
    std::vector<std::string> m_unread;  // databases, by the last look at the other libraries
    // Path keys of the files leaveSongs() leaves, and the songs among them.
    std::set<std::string> m_left;
    std::set<std::string> m_untouched;  // those of them that no record puts back either
    std::vector<std::string> m_songsLeft;
    std::vector<std::string> m_movedLeft;  // stay where that save moved them
    // By database: a library that named the place of moved songs before the
    // save, was written since, and names it still. Those songs move all the
    // same, and the summary says so.
    struct NamedAgain {
        QString library;
        std::set<std::string> songs;
    };
    std::map<std::string, NamedAgain> m_namedAgain;
    bool m_saidUnknown = false;

    std::vector<UndoableBackup> m_backups;
    std::optional<UndoFingerprints> m_after;
    QString m_stickName;
};

}  // namespace seabass::gui
