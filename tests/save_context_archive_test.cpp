// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// SaveContext's backup records, on a scratch stick: one archive per label
// per save, reused by every later file under that label whichever path
// adds it (backupOnce or backupAllNow); the records a failed backupAllNow
// had made taken away again while an earlier one is kept; the clean-up
// after a save that changed nothing, including when a record will not
// go; the space release that spares this save's own records; and the
// finish hooks' three ways to fail.
//
// Every one of these is a path a real save takes; none of them needs a
// catalog, so the stick here is a folder with a few files in it.

#include <QString>

#include <cassert>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/stick_full.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"
#include "one_time_step.hpp"

using seabass::application::CancellationToken;
using seabass::application::NullProgressReporter;
using seabass::gui::BackupTarget;
using seabass::gui::SaveContext;
using seabass::infrastructure::backup::FilesystemBackupStore;
namespace fs = std::filesystem;

namespace
{

void writeFile(const fs::path &path, const std::string &bytes)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << bytes;
    assert(out.good());
}

std::string readFile(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

// A stick with a PIONEER folder holding what a save backs up: two
// catalog-like files and a database with a write-ahead log beside it.
fs::path freshStick(const fs::path &scratch, const std::string &name)
{
    const fs::path stick = scratch / seabass::pathFromUtf8(name);
    fs::remove_all(stick);
    writeFile(stick / "PIONEER" / "rekordbox" / "export.pdb", "export.pdb bytes");
    writeFile(stick / "PIONEER" / "rekordbox" / "exportExt.pdb", "exportExt.pdb bytes");
    writeFile(stick / "PIONEER" / "rekordbox" / "exportLibrary.db", "database main file");
    writeFile(stick / "PIONEER" / "rekordbox" / "exportLibrary.db-wal", "committed pages not yet folded");
    return stick;
}

fs::path backupsOf(const fs::path &stick)
{
    return stick / "Seabass" / "backups";
}

std::vector<std::string> recordIds(const fs::path &stick)
{
    std::vector<std::string> ids;
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(backupsOf(stick), ec)) {
        if (entry.is_directory(ec)) {
            ids.push_back(seabass::pathToUtf8(entry.path().filename()));
        }
    }
    return ids;
}

std::string stickLog(const fs::path &stick)
{
    return readFile(stick / "Seabass" / "seabass.log");
}

std::set<std::string> filenamesIn(const seabass::application::BackupRecord &record)
{
    std::set<std::string> names;
    for (const std::string &path : record.filePaths) {
        names.insert(seabass::pathToUtf8(seabass::pathFromUtf8(path).filename()));
    }
    return names;
}

seabass::application::BackupRecord onlyRecord(const fs::path &stick)
{
    FilesystemBackupStore store(seabass::pathToUtf8(backupsOf(stick)));
    const auto records = store.list();
    assert(records.size() == 1);
    return records.front();
}

// What `run` throws; empty when it does not.
std::string thrownBy(const std::function<void()> &run)
{
    try {
        run();
    } catch (const std::exception &e) {
        return e.what();
    }
    return {};
}

// The stick takes everything but the note of the save, until {} is set.
void refuseTheNote(int why)
{
    seabass::infrastructure::setDurableStepFailureForTests(
        [why](const std::string &path, seabass::infrastructure::DurableStep) {
            return path.find(".save-in-progress") != std::string::npos ? why : 0;
        });
}

bool runningAsRoot()
{
#if defined(_WIN32)
    return false;
#else
    return ::geteuid() == 0;
#endif
}

}  // namespace

int main()
{
    const fs::path scratch = seabass::testing::scratchRoot() / "seabass_save_context_archive_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    auto &noProgress = NullProgressReporter::instance();

    // Case 1: one label, one archive, however the files arrive. A file
    // backed up by backupOnce() and more files under the same label from
    // backupAllNow() all land in the one record, the file already in it
    // is not added twice, and a database brings its -wal along.
    {
        const fs::path stick = freshStick(scratch, "one-archive");
        const fs::path rb = stick / "PIONEER" / "rekordbox";
        std::vector<QString> statuses;
        SaveContext ctx(CancellationToken(), noProgress, [&statuses](const QString &text) { statuses.push_back(text); },
                        seabass::gui::pathToQString(stick / "PIONEER"), QString());
        ctx.status(QStringLiteral("Backing up"));
        assert(statuses.size() == 1 && statuses.front() == "Backing up");
        assert(&ctx.backupStore() == static_cast<seabass::application::BackupStore *>(&ctx.archiveStore()));

        assert(ctx.backupOnce(seabass::pathToUtf8(rb / "export.pdb"), "Cue edit"));
        assert(!ctx.backupOnce(seabass::pathToUtf8(rb / "export.pdb"), "Cue edit"));  // already in the record
        const std::string firstId = ctx.backupIdOf(seabass::pathToUtf8(rb / "export.pdb"));
        assert(!firstId.empty());

        ctx.backupAllNow({{seabass::pathToUtf8(rb / "export.pdb"), "Cue edit"},
                          {seabass::pathToUtf8(rb / "exportExt.pdb"), "Cue edit"},
                          {seabass::pathToUtf8(rb / "exportLibrary.db"), "Cue edit"},
                          {std::string(), "Cue edit"}});
        assert(ctx.backupIdOf(seabass::pathToUtf8(rb / "exportExt.pdb")) == firstId);
        assert(ctx.backupIdOf(seabass::pathToUtf8(rb / "exportLibrary.db")) == firstId);
        assert(ctx.backupIdOf(seabass::pathToUtf8(rb / "exportLibrary.db-wal")) == firstId);

        // backupOnce() after that, for a database it has not seen: its
        // log goes in first, under the same label, into the same archive.
        writeFile(rb / "second.db", "another database");
        writeFile(rb / "second.db-wal", "its log");
        assert(ctx.backupOnce(seabass::pathToUtf8(rb / "second.db"), "Cue edit"));
        assert(ctx.backupIdOf(seabass::pathToUtf8(rb / "second.db-wal")) == firstId);

        assert(recordIds(stick) == std::vector<std::string>{firstId});
        const auto record = onlyRecord(stick);
        assert(record.label == "Cue-edit");  // as list() reads it back from the id
        assert(filenamesIn(record)
               == (std::set<std::string>{"export.pdb", "exportExt.pdb", "exportLibrary.db", "exportLibrary.db-wal",
                                         "second.db", "second.db-wal"}));
        assert(record.filePaths.size() == 6);  // each once

        // The stick's note of this save names the one record, so an
        // interrupted save can still be undone.
        const auto noted = seabass::infrastructure::backup::interruptedSaveRecords(seabass::pathToUtf8(backupsOf(stick)));
        assert(noted == std::vector<std::string>{firstId});
        const auto backups = ctx.takeBackups();
        assert(backups.size() == 1 && backups.front().id.toStdString() == firstId);
        std::cout << "case 1 (one archive per label, reused by backupOnce and backupAllNow alike) OK\n";
    }

    // Case 2: a backupAllNow() that fails part-way takes back the record
    // it made for a new label, and keeps the one an earlier call made --
    // here the earlier record's directory has gone missing, so adding to
    // it is what fails.
    {
        const fs::path stick = freshStick(scratch, "failed-backup");
        const fs::path rb = stick / "PIONEER" / "rekordbox";
        SaveContext ctx(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"), QString());
        assert(ctx.backupOnce(seabass::pathToUtf8(rb / "export.pdb"), "B earlier"));
        const std::string earlier = ctx.backupIdOf(seabass::pathToUtf8(rb / "export.pdb"));
        fs::remove_all(backupsOf(stick) / seabass::pathFromUtf8(earlier));

        std::string message;
        try {
            // "A new" comes first, so its record exists by the time "B
            // earlier" fails.
            ctx.backupAllNow({{seabass::pathToUtf8(rb / "exportExt.pdb"), "A new"},
                              {seabass::pathToUtf8(rb / "exportLibrary.db"), "B earlier"}});
        } catch (const std::runtime_error &e) {
            message = e.what();
        }
        assert(message == "no backup with id " + earlier + " to add to");
        assert(recordIds(stick).empty());  // A's record went again; B's was already gone
        const std::string log = stickLog(stick);
        assert(log.find("backup failed: removed 1 of 1 record(s) this save had already made") != std::string::npos);
        // The file A would have covered is not claimed as backed up.
        assert(ctx.backupIdOf(seabass::pathToUtf8(rb / "exportExt.pdb")).empty());
        // The earlier record keeps its place in the save's own list: the
        // save still knows about it, and says nothing it did not do.
        const auto backups = ctx.takeBackups();
        assert(backups.size() == 1 && backups.front().id.toStdString() == earlier);
        std::cout << "case 2 (a failed backupAllNow removes only the records it made) OK\n";
    }

    // Case 3: a save that changed nothing throws its records away, and
    // the note with them.
    {
        const fs::path stick = freshStick(scratch, "discard");
        const fs::path rb = stick / "PIONEER" / "rekordbox";
        SaveContext ctx(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"), QString());
        ctx.backupAllNow({{seabass::pathToUtf8(rb / "export.pdb"), "Cues"},
                          {seabass::pathToUtf8(rb / "exportExt.pdb"), "Settings"}});
        assert(recordIds(stick).size() == 2);
        ctx.discardBackupsTakenThisSave();
        assert(recordIds(stick).empty());
        assert(!fs::exists(seabass::infrastructure::backup::interruptedSaveNote(seabass::pathToUtf8(backupsOf(stick)))));
        assert(stickLog(stick).find("so 2 backup record(s) this save had taken were removed") != std::string::npos);
        assert(ctx.takeBackups().empty());
        ctx.discardBackupsTakenThisSave();  // nothing left: nothing happens
        std::cout << "case 3 (a save that changed nothing leaves no record) OK\n";
    }

    // Case 3b: only its own. Records of earlier saves stay as they are, byte
    // for byte: one of the same file under the same label, made in the same
    // second; the first half's of the same click; one a put back restores.
    {
        const fs::path stick = freshStick(scratch, "discard-own");
        const fs::path rb = stick / "PIONEER" / "rekordbox";
        const std::string pdb = seabass::pathToUtf8(rb / "export.pdb");
        std::vector<std::string> older;
        for (int i = 0; i < 3; ++i) {
            SaveContext earlier(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"),
                                QString());
            assert(earlier.backupOnce(pdb, "Cues"));
            older.push_back(earlier.backupIdOf(pdb));
            earlier.noteAsBeforeSave();
        }
        assert((std::set<std::string>(older.begin(), older.end()).size() == 3));
        const auto bytesOf = [&] {
            std::map<std::string, std::string> bytes;
            for (const std::string &id : older) {
                for (const auto &file : fs::recursive_directory_iterator(backupsOf(stick) / seabass::pathFromUtf8(id))) {
                    if (file.is_regular_file()) {
                        bytes[seabass::pathToUtf8(file.path())] = readFile(file.path());
                    }
                }
            }
            return bytes;
        };
        const auto before = bytesOf();
        assert(before.size() >= 6);  // an archive and a manifest each

        SaveContext ctx(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"), QString());
        ctx.spareBackupsOfThisClick({older[1]});
        assert(ctx.noteUndoInProgress({older[2]}));
        ctx.backupAllNow({{pdb, "Cues"}});
        assert(ctx.backupOnce(seabass::pathToUtf8(rb / "exportExt.pdb"), "Cues"));
        assert(ctx.backupOnce(seabass::pathToUtf8(rb / "exportLibrary.db"), "Import level"));
        assert(recordIds(stick).size() == 5);
        ctx.discardBackupsTakenThisSave();
        ctx.noteAsBeforeSave();
        const auto left = recordIds(stick);
        assert((std::set<std::string>(left.begin(), left.end()) == std::set<std::string>(older.begin(), older.end())));
        assert(bytesOf() == before);
        const FilesystemBackupStore store(seabass::pathToUtf8(backupsOf(stick)));
        for (const std::string &id : older) {
            assert(store.isRestorable(id));
        }
        std::cout << "case 3b (records of earlier saves stay when a save throws its own away) OK\n";
    }

    // Case 4: ...and when a record will not go, that is said, by id,
    // rather than counted as removed.
#if !defined(_WIN32)
    if (runningAsRoot()) {
        std::cout << "case 4 skipped: running as root, so a read-only folder does not refuse anything\n";
    } else {
        const fs::path stick = freshStick(scratch, "discard-refused");
        const fs::path rb = stick / "PIONEER" / "rekordbox";
        SaveContext ctx(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"), QString());
        assert(ctx.backupOnce(seabass::pathToUtf8(rb / "export.pdb"), "Cues"));
        const std::string id = ctx.backupIdOf(seabass::pathToUtf8(rb / "export.pdb"));
        // The record's own folder read-only: nothing inside it can be
        // deleted, so the record stays whole rather than half-emptied.
        const fs::path recordDir = backupsOf(stick) / seabass::pathFromUtf8(id);
        fs::permissions(recordDir, fs::perms::owner_read | fs::perms::owner_exec, fs::perm_options::replace);
        ctx.discardBackupsTakenThisSave();
        fs::permissions(recordDir, fs::perms::owner_all, fs::perm_options::replace);
        assert(recordIds(stick) == std::vector<std::string>{id});
        assert(onlyRecord(stick).filePaths.size() == 1);  // still a whole record
        const std::string log = stickLog(stick);
        assert(log.find("1 backup record(s) this save had taken could NOT be removed and are still on the stick: "
                        + id)
               != std::string::npos);
        assert(log.find("were removed") == std::string::npos);
        std::cout << "case 4 (a record that will not go is named, not counted as removed) OK\n";
    }
#endif

    // Case 5: a note the stick will not take stops the save before it
    // writes what the record is of: cut off without it, Undo would not be
    // offered. The log says it too.
    {
        const fs::path stick = freshStick(scratch, "no-note");
        const fs::path rb = stick / "PIONEER" / "rekordbox";
        const fs::path note = seabass::infrastructure::backup::interruptedSaveNote(seabass::pathToUtf8(backupsOf(stick)));
        fs::create_directories(note / "in the way");  // a folder where the note has to go
        SaveContext ctx(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"), QString());
        const std::string said = thrownBy([&] { ctx.backupOnce(seabass::pathToUtf8(rb / "export.pdb"), "Cues"); });
        assert(said.find("Undo Last Save") != std::string::npos
               && said.find("could not be written to the stick") != std::string::npos);
        // What to do, the save loop says: it knows whether the save stopped.
        assert(said.find("save again") == std::string::npos && said.find("did not go on") == std::string::npos);
        assert(stickLog(stick).find("could not note the save in progress in") != std::string::npos);
        // Nor does the next file go into the same record without a note (#589).
        const std::string next = seabass::pathToUtf8(rb / "exportExt.pdb");
        assert(thrownBy([&] { ctx.backupOnce(next, "Cues"); }) == said);
        assert(thrownBy([&] { ctx.backupAllNow({{next, "Cues"}}); }) == said);
        assert(ctx.backupIdOf(next).empty());
        // The stick takes it again: noted, and backed up.
        fs::remove_all(note);
        assert(ctx.backupOnce(next, "Cues"));
        assert(seabass::infrastructure::backup::interruptedSaveRecords(seabass::pathToUtf8(backupsOf(stick)))
               == std::vector<std::string>{ctx.backupIdOf(next)});
        std::cout << "case 5 (a note that cannot be written stops the save, and is logged) OK\n";
    }

    // Case 5b: the same for the undo copy made before the first change. Its
    // record goes again, and the note of an earlier unfinished save stays.
    // A full stick is told by the type.
    for (const int why : {EIO, ENOSPC}) {
        const fs::path stick = freshStick(scratch, why == EIO ? "no-note-upfront" : "no-note-full");
        const fs::path rb = stick / "PIONEER" / "rekordbox";
        const std::string backups = seabass::pathToUtf8(backupsOf(stick));
        std::string unfinished;
        {
            SaveContext earlier(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"),
                                QString());
            assert(earlier.backupOnce(seabass::pathToUtf8(rb / "export.pdb"), "Unfinished"));
            unfinished = earlier.backupIdOf(seabass::pathToUtf8(rb / "export.pdb"));
        }
        SaveContext ctx(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"), QString());
        refuseTheNote(why);
        bool stopped = false;
        bool full = false;
        try {
            ctx.backupAllNow({{seabass::pathToUtf8(rb / "export.pdb"), "Cues"}});
        } catch (const std::exception &e) {
            stopped = true;
            full = seabass::gui::isStickFull(e);
        }
        seabass::infrastructure::setDurableStepFailureForTests(nullptr);
        assert(stopped && full == (why == ENOSPC));
        assert(recordIds(stick) == std::vector<std::string>{unfinished} && !ctx.hasBackups());
        assert(seabass::infrastructure::backup::interruptedSaveRecords(backups) == std::vector<std::string>{unfinished});
        std::cout << "case 5b (no note, no save, " << (full ? "stick full" : "write error") << ") OK\n";
    }

    // Case 5c: the same for a file that is not there yet and for one about
    // to be moved, the first time and again under the same label.
    for (const bool moving : {false, true}) {
        const fs::path stick = freshStick(scratch, moving ? "no-note-moved" : "no-note-absent");
        const fs::path rb = stick / "PIONEER" / "rekordbox";
        const std::string from = seabass::pathToUtf8(rb / "exportExt.pdb");
        const std::string to = seabass::pathToUtf8(rb / "not-there-yet.dat");
        SaveContext ctx(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"), QString());
        const auto ask = [&] {
            if (moving) {
                ctx.noteMoved(from, to, "Files");
            } else {
                ctx.backupOnceRemovable(to, "Files");
            }
        };
        refuseTheNote(EIO);
        const std::string first = thrownBy(ask);
        const std::string second = thrownBy(ask);
        seabass::infrastructure::setDurableStepFailureForTests(nullptr);
        assert(first.find("could not be written to the stick") != std::string::npos && second == first);
        assert(fs::exists(seabass::pathFromUtf8(from)) && !fs::exists(seabass::pathFromUtf8(to)));
        std::cout << "case 5c (no note, " << (moving ? "nothing moved" : "no new file") << ") OK\n";
    }

    // Case 5d: the same at the join of an undo copy that ran alongside the
    // changes: its record goes, and every later join says it too. A full
    // stick is called full (#589).
    for (const int why : {EIO, ENOSPC}) {
        const fs::path stick = freshStick(scratch, why == EIO ? "no-note-alongside" : "no-note-alongside-full");
        const fs::path rb = stick / "PIONEER" / "rekordbox";
        SaveContext ctx(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"), QString());
        refuseTheNote(why);
        const bool started = ctx.startUndoCopyInBackground({{seabass::pathToUtf8(rb / "export.pdb"), "Playlists"}});
        const std::string first = thrownBy([&] { ctx.joinUndoCopy(); });
        const std::string second = thrownBy([&] { ctx.joinUndoCopy(); });
        seabass::infrastructure::setDurableStepFailureForTests(nullptr);
        assert(started);
        assert(first.find(why == EIO ? "could not be written to the stick" : "Not saved: the stick is full")
               != std::string::npos);
        assert(second == first);
        assert(recordIds(stick).empty() && !ctx.hasBackups());
        std::cout << "case 5d (no note for a copy alongside, " << (why == EIO ? "write error" : "stick full") << ") OK\n";
    }

    // Case 6: releasing space when the stick is tight takes an earlier
    // save's automatic record and spares this save's; a stick that could
    // not be measured, or has room, releases nothing.
    {
        const fs::path stick = freshStick(scratch, "tight");
        const fs::path rb = stick / "PIONEER" / "rekordbox";
        std::string older;
        {
            SaveContext earlier(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"),
                                QString());
            assert(earlier.backupOnce(seabass::pathToUtf8(rb / "export.pdb"), "Earlier save"));
            older = earlier.backupIdOf(seabass::pathToUtf8(rb / "export.pdb"));
        }
        SaveContext ctx(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"), QString());
        assert(ctx.backupOnce(seabass::pathToUtf8(rb / "exportExt.pdb"), "This save"));
        const std::string mine = ctx.backupIdOf(seabass::pathToUtf8(rb / "exportExt.pdb"));
        assert(recordIds(stick).size() == 2);

        seabass::infrastructure::backup::StickSpace unmeasured;
        assert(ctx.releaseAutomaticBackupsIfTight(unmeasured) == 0);
        seabass::infrastructure::backup::StickSpace roomy;
        roomy.capacityBytes = 64ull << 30;
        roomy.freeBytes = 32ull << 30;
        assert(ctx.releaseAutomaticBackupsIfTight(roomy) == 0);
        assert(recordIds(stick).size() == 2);

        seabass::infrastructure::backup::StickSpace tight;
        tight.capacityBytes = 64ull << 30;
        tight.freeBytes = 0;
        assert(ctx.releaseAutomaticBackupsIfTight(tight) > 0);
        assert(recordIds(stick) == std::vector<std::string>{mine});
        assert(mine != older);
        // An undo that is gone is said on the stick, one line per record.
        std::ifstream stickLog(stick / "Seabass" / "seabass.log", std::ios::binary);
        const std::string logged((std::istreambuf_iterator<char>(stickLog)), std::istreambuf_iterator<char>());
        assert(logged.find("deleted automatic backup from an earlier save -> " + older) != std::string::npos);
        assert(logged.find("deleted automatic backup from an earlier save -> " + mine) == std::string::npos);
        std::cout << "case 6 (a tight stick releases an earlier save's record, never this save's) OK\n";
    }

    // Case 6b: the note of an earlier unfinished save is torn, and this
    // save replaces it. No record goes, short of room or not: any may be
    // the only way back from that save (#428).
    {
        const fs::path stick = freshStick(scratch, "tight-torn-note");
        const fs::path rb = stick / "PIONEER" / "rekordbox";
        std::string unfinished;
        {
            SaveContext earlier(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"),
                                QString());
            assert(earlier.backupOnce(seabass::pathToUtf8(rb / "export.pdb"), "An unfinished save"));
            unfinished = earlier.backupIdOf(seabass::pathToUtf8(rb / "export.pdb"));
        }
        const std::string backups = seabass::pathToUtf8(backupsOf(stick));
        writeFile(seabass::infrastructure::backup::interruptedSaveNote(backups), unfinished.substr(0, 8));
        SaveContext ctx(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"), QString());
        assert(ctx.backupOnce(seabass::pathToUtf8(rb / "exportExt.pdb"), "This save"));
        assert(ctx.replacedUnreadableNote());
        seabass::infrastructure::backup::StickSpace tight;
        tight.capacityBytes = 64ull << 30;
        tight.freeBytes = 0;
        assert(ctx.releaseAutomaticBackupsIfTight(tight) == 0);
        assert(FilesystemBackupStore(backups).isRestorable(unfinished) && recordIds(stick).size() == 2);
        assert(stickLog(stick).find("the note of an earlier unfinished save could not be read") != std::string::npos);
        std::cout << "case 6b (a torn note of an earlier unfinished save: no record goes) OK\n";
    }

    // Case 6c: Carry On's put-back, short of room. The records it put back
    // go only once the note no longer names them: with the note not
    // written, or not known to be on the stick, none goes (#428).
    {
        const fs::path stick = freshStick(scratch, "tight-put-back");
        const fs::path rb = stick / "PIONEER" / "rekordbox";
        const std::string backups = seabass::pathToUtf8(backupsOf(stick));
        std::vector<std::string> ids;
        for (const char *label : {"First half", "Put back", "Put back too"}) {
            SaveContext earlier(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"),
                                QString());
            assert(earlier.backupOnce(seabass::pathToUtf8(rb / "export.pdb"), label));
            ids.push_back(earlier.backupIdOf(seabass::pathToUtf8(rb / "export.pdb")));
        }
        const auto noted = [&] { return seabass::infrastructure::backup::interruptedSaveRecords(backups); };
        SaveContext ctx(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"), QString());
        ctx.spareBackupsOfThisClick({ids[0]});
        assert(ctx.noteUndoInProgress({ids[1], ids[2]}));
        assert(noted() == ids);
        seabass::infrastructure::backup::StickSpace tight;
        tight.capacityBytes = 64ull << 30;
        tight.freeBytes = 0;

        seabass::infrastructure::setDurableStepFailureForTests(
            [](const std::string &path, seabass::infrastructure::DurableStep) {
                return path.find(".save-in-progress") != std::string::npos ? EIO : 0;
            });
        const auto notWritten = ctx.releaseAutomaticBackupsIfTight(tight);
        seabass::infrastructure::setDurableStepFailureForTests(nullptr);
        assert(notWritten == 0 && recordIds(stick).size() == 3 && noted() == ids);

        seabass::infrastructure::setDirectorySyncFailureForTests([&](const std::string &folder) -> std::error_code {
            return seabass::pathFromUtf8(folder) == backupsOf(stick) ? std::make_error_code(std::errc::io_error)
                                                                    : std::error_code();
        });
        const auto notFlushed = ctx.releaseAutomaticBackupsIfTight(tight);
        seabass::infrastructure::setDirectorySyncFailureForTests({});
        assert(notFlushed == 0 && recordIds(stick).size() == 3);

        // The note on the stick: it names the first half's alone, and the
        // older of the two goes (the newest record always stays).
        assert(ctx.releaseAutomaticBackupsIfTight(tight) > 0);
        assert(noted() == std::vector<std::string>{ids[0]});
        const FilesystemBackupStore store(backups);
        assert(store.isRestorable(ids[0]) && !store.isRestorable(ids[1]) && store.isRestorable(ids[2]));
        std::cout << "case 6c (a put-back's records go only once the note stops naming them) OK\n";
    }

    // Case 6d: an undo of an unfinished save goes back whole, and the note
    // before was an older one of it, with another program's record. The note
    // then names all of the save, keeps that record, and still says that
    // something was written since; what is no record's name goes (#603).
    {
        const fs::path stick = freshStick(scratch, "older-note");
        const fs::path rb = stick / "PIONEER" / "rekordbox";
        const std::string backups = seabass::pathToUtf8(backupsOf(stick));
        std::vector<std::string> ids;
        for (const char *label : {"One", "Two", "Another program"}) {
            SaveContext earlier(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"),
                                QString());
            assert(earlier.backupOnce(seabass::pathToUtf8(rb / "export.pdb"), label));
            ids.push_back(earlier.backupIdOf(seabass::pathToUtf8(rb / "export.pdb")));
        }
        const bool written =
            seabass::infrastructure::backup::noteSaveInProgress(backups, {ids[0], "no-such-record", ids[2]}, true);
        assert(written);
        SaveContext ctx(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"), QString());
        const bool noted = ctx.noteUndoInProgress({ids[0], ids[1]}, true);
        assert(noted);
        ctx.noteAsBeforeSave();
        const auto note = seabass::infrastructure::backup::readInterruptedSaveNote(backups);
        assert(note.ids == ids && note.writtenSince);
        std::cout << "case 6d (an older note is made whole, and keeps what else it named) OK\n";
    }

    // Case 7: finish hooks. Every hook runs even after one throws; a
    // tidy-up that failed (either kind) is a warning, anything else an
    // error; the first of each is the one reported; and running them a
    // second time runs nothing.
    {
        const fs::path stick = freshStick(scratch, "hooks");
        SaveContext ctx(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"), QString());
        std::vector<std::string> ran;
        ctx.onFinish([&ran](bool ok) {
            ran.push_back(ok ? "first ok" : "first failed");
            throw seabass::gui::SaveTidyUpFailed("the log beside the database did not fold");
        });
        ctx.onFinish([&ran](bool) {
            ran.push_back("second");
            throw seabass::infrastructure::onelibrary::OneLibraryLogNotFolded("OneLibrary kept its log");
        });
        ctx.onFinish([&ran](bool) {
            ran.push_back("third");
            throw std::runtime_error("the commit did not land");
        });
        ctx.onFinish([&ran](bool) {
            ran.push_back("fourth");
            throw std::runtime_error("nor did this one");
        });
        const auto outcome = ctx.runFinishHooks(true);
        assert((ran == std::vector<std::string>{"first ok", "second", "third", "fourth"}));
        assert(outcome.warning && *outcome.warning == "the log beside the database did not fold");
        assert(outcome.error && *outcome.error == "the commit did not land");
        const std::string log = stickLog(stick);
        assert(log.find("save: the log beside the database did not fold") != std::string::npos);
        assert(log.find("save: OneLibrary kept its log") != std::string::npos);

        const auto again = ctx.runFinishHooks(false);
        assert(ran.size() == 4);
        assert(!again.error && !again.warning);
        std::cout << "case 7 (finish hooks: all run, warnings apart from errors, once only) OK\n";
    }

    // Case 8: the save's record ends in a torn append (an earlier step's
    // append cut short) and the next step's append fails after the torn
    // bytes are cut off. The cut is in the stick's log all the same.
    {
        const fs::path stick = freshStick(scratch, "torn-record");
        const fs::path rb = stick / "PIONEER" / "rekordbox";
        SaveContext ctx(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"), QString());
        assert(ctx.backupOnce(seabass::pathToUtf8(rb / "export.pdb"), "sync"));
        const std::string id = ctx.backupIdOf(seabass::pathToUtf8(rb / "export.pdb"));
        const fs::path archive = backupsOf(stick) / seabass::pathFromUtf8(id) / "backup.zip";
        const std::string recorded = readFile(archive);
        writeFile(archive, recorded + "the start of an append that never finished");
        ctx.archiveStore().setFileProgress([](std::size_t) { throw std::runtime_error("the stick went away"); });
        bool threw = false;
        try {
            ctx.backupOnce(seabass::pathToUtf8(rb / "exportExt.pdb"), "sync");
        } catch (const std::exception &) {
            threw = true;
        }
        ctx.archiveStore().setFileProgress({});
        assert(threw);
        assert(readFile(archive) == recorded);
        assert(stickLog(stick).find("save: the last addition to backup " + id + " was incomplete") != std::string::npos
               && "the cut is in the stick's log though the append failed");
        std::cout << "case 8 (a torn record's cut is logged even when the append after it fails) OK\n";
    }

    // Case 9: files past the 260 characters of Windows' MAX_PATH, where a
    // path asked without its prefix reads as "not there". A file a change
    // protects there comes back on a rollback instead of being removed as
    // one the change made, and a database brings its -wal into the record.
    // Elsewhere the names are only long, and the case passes either way.
    {
        using seabass::infrastructure::longPathSafe;
        const fs::path stick = freshStick(scratch, "long-paths");
        fs::path deep = fs::absolute(stick / "Contents");
        for (char c = 'a'; c < 'g'; ++c) {
            deep /= std::string(40, c);
            fs::create_directories(longPathSafe(deep));
        }
        const auto put = [](const fs::path &path, const std::string &bytes) {
            std::ofstream out(longPathSafe(path), std::ios::binary | std::ios::trunc);
            out << bytes;
            assert(out.good());
        };
        const fs::path song = deep / "song.mp3";
        const fs::path database = deep / "library.db";
        put(song, "as it was");
        put(database, "database main file");
        put(deep / "library.db-wal", "committed pages not yet folded");
        assert(seabass::pathToUtf8(song).size() > 260);

        SaveContext ctx(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"), QString());
        ctx.beginChange({});
        ctx.protectForThisChange(seabass::pathToUtf8(song));
        put(song, "half written by a change that failed");
        const auto failure = ctx.rollBackChange();
        assert(!failure && "the rollback put the file back");
        assert(fs::exists(longPathSafe(song)) && "the rollback did not remove a file that was there before");
        assert(readFile(longPathSafe(song)) == "as it was");

        assert(ctx.backupOnce(seabass::pathToUtf8(database), "long"));
        const auto names = filenamesIn(onlyRecord(stick));
        assert(names.contains("library.db") && names.contains("library.db-wal"));

        // The wait watcher stamps a file past MAX_PATH as it is, not as "not
        // there", so another program's change to it during a wait is seen.
        {
            SaveContext watched(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"),
                                QString());
            watched.beginChange({});
            watched.protectForThisChange(seabass::pathToUtf8(song));
            SaveContext::WaitWatch watch(watched);
            watch.begins({seabass::pathToUtf8(song)});
            assert(!watch.changed(false) && "nothing changed yet");
            put(song, "changed by another program");
            assert(watch.changed(false) && "a change to a name past 240 characters is seen");
        }
        // A write in the same step of the stick's time that leaves the size
        // and the first bytes is seen too (#492), and an unwritten file is
        // still the same at every look.
        {
            const std::string was(5000, 'a');
            put(song, was);
            const seabass::testing::OneTimeStep step(std::chrono::seconds(1));
            SaveContext watched(CancellationToken(), noProgress, {}, seabass::gui::pathToQString(stick / "PIONEER"),
                                QString());
            watched.beginChange({});
            watched.protectForThisChange(seabass::pathToUtf8(song));
            SaveContext::WaitWatch watch(watched);
            watch.begins({seabass::pathToUtf8(song)});
            assert(!watch.changed(false) && !watch.changed(false) && watch.mayTry() && "nothing changed yet");
            put(song, was.substr(0, 4999) + "b");
            assert(watch.changed(false) && "a change past the first bytes in the same step is seen");
        }
        std::cout << "case 9 (past MAX_PATH: a rollback restores, a database brings its -wal) OK\n";
    }

    std::cout << "save_context_archive_test: all cases passed\n";
    return 0;
}
