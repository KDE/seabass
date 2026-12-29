// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A full restore flushes the drive in groups (about 2000 files or 64 MB)
// and once more at the end, not once per file or per folder (#386): a stick's analysis files are two or three small files
// in each of thousands of folders, its artwork thousands more, and on a
// FAT32 stick every flush rewrites the FAT and a directory entry. Counted,
// not timed: the count is the same on every machine. The restore is still
// byte for byte the backup's, mtimes included, and a file it replaces holds
// only the backup's bytes.

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#undef small
#endif

#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"
#include "infrastructure/stick_file_writer.hpp"
#include "infrastructure/work_counters.hpp"
#include "stick_fixture.hpp"

#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using namespace seabass::application;
using namespace seabass::infrastructure::stick_backup;
using seabass::infrastructure::WorkCounters;
using seabass::infrastructure::WorkCountersSnapshot;
namespace fs = std::filesystem;
using namespace seabass::test_fixture;

namespace
{

struct Fixture
{
    fs::path root;
    fs::path stick;
    fs::path archive;
    fs::path target;
    BackupStickOptions backup;
    RestoreOptions restore;

    // `analysisFolders` track folders of ANLZ0000.DAT/.EXT/.2EX under
    // PIONEER/USBANLZ/Pxxx/xxxxxxxx/, `artwork` files 100 to a folder under
    // PIONEER/Artwork/NNNNN/, two tracks over a megabyte and an Engine
    // database set: what a stick holds, in small.
    Fixture(const std::string &name, int analysisFolders, int artwork)
        : root(seabass::testing::scratchRoot() / ("seabass_restore_flush_count_test_" + name)), stick(root / "stick"),
          archive(root / "Seabass Backups" / "STICK.zip"), target(root / "target")
    {
        fs::remove_all(root);
        std::int64_t mtime = 1'700'000'000;
        std::uint64_t seed = 1;
        for (int i = 0; i < analysisFolders; ++i) {
            char folder[64];
            std::snprintf(folder, sizeof folder, "P%03X/%08X", i % 0x200, 0x1000u + static_cast<unsigned>(i) * 7919u);
            const fs::path dir = stick / "PIONEER" / "USBANLZ" / folder;
            writeFile(dir / "ANLZ0000.DAT", pseudoRandom(1'500 + (i % 7) * 300, ++seed), ++mtime);
            writeFile(dir / "ANLZ0000.EXT", pseudoRandom(4'000 + (i % 5) * 900, ++seed), ++mtime);
            if (i % 3 != 0) {
                writeFile(dir / "ANLZ0000.2EX", pseudoRandom(9'000 + (i % 11) * 700, ++seed), ++mtime);
            }
        }
        for (int i = 0; i < artwork; ++i) {
            char file[64];
            std::snprintf(file, sizeof file, "%05d/a%d.jpg", i / 100 + 1, i);
            writeFile(stick / "PIONEER" / "Artwork" / file, pseudoRandom(3'000 + (i % 13) * 800, ++seed), ++mtime);
        }
        writeFile(stick / "Contents" / "one.mp3", pseudoRandom(2'500'000, ++seed), ++mtime);
        writeFile(stick / "Contents" / "Sub" / "two.mp3", pseudoRandom(1'200'000, ++seed), ++mtime);
        createEngineDb(stick / "Engine Library" / "Database2" / "m.db");
        fs::create_directories(target);
        backup.stickRoot = stick;
        backup.archivePath = archive;
        backup.stickIdentifier = "uuid";
        backup.stickLabel = "STICK";
        restore.archivePath = archive;
        restore.targetRoot = target;
    }
    ~Fixture()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};

// Every file and folder of `a` in `b` with the same bytes and mtime, and
// nothing more.
void assertSameTree(const fs::path &a, const fs::path &b)
{
    const auto left = snapshot(a);
    const auto right = snapshot(b);
    if (left != right) {
        std::cerr << "trees differ: " << left.size() << " vs " << right.size() << " entries\n";
        for (const auto &[path, content] : left) {
            auto it = right.find(path);
            if (it == right.end() || it->second != content) {
                std::cerr << "  " << path << "\n";
            }
        }
    }
    assert(left == right);
    for (const auto &[path, content] : left) {
        if (content == "<dir>") {
            continue;
        }
        // To the second: what a zip entry holds.
        const auto when = [](const fs::path &p) {
            return std::chrono::floor<std::chrono::seconds>(fs::last_write_time(p).time_since_epoch()).count();
        };
        assert(when(a / seabass::pathFromUtf8(path)) == when(b / seabass::pathFromUtf8(path)));
    }
}

struct Counted
{
    WorkCountersSnapshot counts;
    double seconds = 0;
    RestoreSummary summary;
};

Counted restoreCounted(const RestoreOptions &options)
{
    WorkCounters::instance().reset();
    const auto start = std::chrono::steady_clock::now();
    Counted out;
    out.summary = RestoreStickBackup::execute(options);
    out.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    out.counts = WorkCounters::instance().snapshot();
    return out;
}

void report(const std::string &what, const Counted &c)
{
    std::cout << what << ": " << c.summary.filesWritten << " files written, " << c.counts.fileFlushes
              << " file flushes, " << c.counts.directorySyncs << " directory flushes, " << c.counts.filesystemFlushes
              << " filesystem flushes, " << c.seconds << " s" << std::endl;
}

}  // namespace

int main()
{
    seabass::testing::everyScratchFolderIsAStick();
    // ---- Timing, for the report: not asserted ----
    if (const char *where = std::getenv("SEABASS_RESTORE_TIMING_DIR"); where != nullptr && *where != '\0') {
        Fixture f("timing", 1500, 2000);
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        RestoreOptions options = f.restore;
        options.targetRoot = fs::path(where) / "seabass_restore_timing";
        std::error_code ec;
        fs::remove_all(options.targetRoot, ec);
        fs::create_directories(options.targetRoot);
        for (int run = 0; run < 3; ++run) {
            fs::remove_all(options.targetRoot, ec);
            fs::create_directories(options.targetRoot);
            report("timing run " + std::to_string(run + 1) + " on " + seabass::pathToUtf8(options.targetRoot),
                  restoreCounted(options));
        }
        fs::remove_all(options.targetRoot, ec);
    }

    // ---- A small stick and a big one: the same flushes ----
    {
        Fixture small("small", 20, 30);
        assert(BackupStick::execute(small.backup).status == BackupOutcomeStatus::Complete);
        const Counted few = restoreCounted(small.restore);
        report("small restore", few);
        assert(few.summary.status == RestoreSummary::Status::Restored);
        assertSameTree(small.stick, small.target);

        // 1500 analysis folders and 2000 covers: about 5500 files in about
        // 1520 folders.
        Fixture big("big", 1500, 2000);
        assert(BackupStick::execute(big.backup).status == BackupOutcomeStatus::Complete);
        const Counted many = restoreCounted(big.restore);
        report("big restore", many);
        assert(many.summary.status == RestoreSummary::Status::Restored);
        assert(many.summary.filesWritten > 5000);
        assertSameTree(big.stick, big.target);

        // Data goes out in groups of about 2000 files or 64 MB while the
        // restore runs and once more at the end: a handful of flushes for
        // 5000 more files in 1500 more folders, never one per file or
        // folder. (Windows has no flush of a whole drive: a file's own,
        // once, for each file, and still none for the folders.)
        assert(many.counts.directorySyncs == few.counts.directorySyncs);
        const std::uint64_t groups = many.summary.filesWritten / 2000 + many.summary.bytesWritten / (64u << 20) + 3;
#if defined(_WIN32)
        assert(many.counts.fileFlushes <= many.summary.filesWritten + 20);
#else
        assert(many.counts.fileFlushes + many.counts.filesystemFlushes <= 2 * groups + few.counts.fileFlushes);
        assert(many.counts.filesystemFlushes >= 1);
#endif
        std::cout << "case flush-count (a handful of flushes for 5500 files, none per folder) OK\n";
    }

    // ---- A flush that fails in the middle of the restore stops it: nothing is removed as an extra (#386) ----
    {
        Fixture f("flush-fails", 120, 40);
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        fs::create_directories(f.target);
        writeFile(f.target / "extra-not-in-the-backup.txt", "only on the drive", 1'600'000'000);
        RestoreOptions options = f.restore;
        options.exact = true;
        options.flushGroupFiles = 50;
        const std::string prefix = seabass::pathToUtf8(f.target);
        std::size_t flushes = 0;
        seabass::infrastructure::setDurableStepFailureForTests([&](const std::string &path, seabass::infrastructure::DurableStep step) {
            if (step != seabass::infrastructure::DurableStep::Flush || path.rfind(prefix, 0) != 0) {
                return 0;
            }
            return ++flushes > 1 ? EIO : 0;  // the first group goes out, the second one does not
        });
#if defined(__APPLE__)
        // macOS flushes a group's files with one flush of the volume (sync_volume_np) and no fsync of a file
        // after it, so the step hook above is never reached there: the volume flush itself is made to fail.
        // The first group's goes out, the second one's does not.
        std::size_t volumeFlushes = 0;
        seabass::infrastructure::setFilesystemFlushForTests(
            [&](const std::string &path, std::error_code &error) {
                if (path.rfind(prefix, 0) != 0) {
                    return seabass::infrastructure::FilesystemFlush::Done;
                }
                if (++volumeFlushes > 1) {
                    error = std::error_code(EIO, std::generic_category());
                    return seabass::infrastructure::FilesystemFlush::Failed;
                }
                return seabass::infrastructure::FilesystemFlush::Done;
            });
#endif
        const RestoreSummary summary = RestoreStickBackup::execute(options);
        seabass::infrastructure::setDurableStepFailureForTests({});
#if defined(__APPLE__)
        seabass::infrastructure::setFilesystemFlushForTests({});
        assert(volumeFlushes > 1 && "the restore flushed the stick's volume more than once, as it must for the test");
#endif
        assert(summary.status == RestoreSummary::Status::Failed && "a flush that failed in the middle fails the restore");
        assert(!summary.driveRemoved);
        assert(!summary.writeErrors.empty());
        assert(fs::exists(f.target / "extra-not-in-the-backup.txt") && "nothing is removed as an extra after a failed flush");
        std::cout << "case flush-fails (a failed mid-run flush stops the restore before extras are removed) OK\n";
    }

#if !defined(_WIN32)
    // ---- The same for the last group, the only one of a small restore ----
    {
        Fixture f("last-flush-fails", 20, 10);
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        const fs::path extra = f.target / "extra-not-in-the-backup.txt";
        writeFile(extra, "only on the drive", 1'600'000'000);
        RestoreOptions options = f.restore;
        options.exact = true;
        options.flushGroupFiles = 100'000;
        const std::string prefix = seabass::pathToUtf8(f.target);
        std::vector<bool> extraThere;  // at each flush of the target
        bool fails = true;
        std::function<void()> atFlush;
        seabass::infrastructure::setFilesystemFlushForTests([&](const std::string &path, std::error_code &error) {
            if (path.rfind(prefix, 0) != 0) {
                return seabass::infrastructure::FilesystemFlush::Done;
            }
            extraThere.push_back(fs::exists(extra));
            if (atFlush) {
                atFlush();
            }
            if (fails) {
                error = std::error_code(EIO, std::generic_category());
                return seabass::infrastructure::FilesystemFlush::Failed;
            }
            return seabass::infrastructure::FilesystemFlush::Done;
        });
        const RestoreSummary lost = RestoreStickBackup::execute(options);
        assert(!extraThere.empty() && lost.status != RestoreSummary::Status::Restored && !lost.driveRemoved);
        assert(fs::exists(extra) && lost.extrasRemoved == 0 && "nothing is removed when the last files did not arrive");
        assert(lost.writeErrors.size() == 1 && "said once");
        assert(lost.targetWriteFailed && "a pull heard of only after the run can still offer to carry on");
        assert(std::any_of(lost.warnings.begin(), lost.warnings.end(), [](const std::string &warning) {
            return warning.find("were left in place, because not everything") != std::string::npos;
        }));

        // Everything is there already, from a run that was stopped before it
        // flushed: the same (#531).
        extraThere.clear();
        const RestoreSummary nothingToWrite = RestoreStickBackup::execute(options);
        assert(nothingToWrite.filesWritten == 0 && nothingToWrite.status == RestoreSummary::Status::RestoredWithProblems);
        assert(fs::exists(extra) && nothingToWrite.extrasRemoved == 0 && "nor when this run wrote nothing itself");

        // Failed once only: a lost write is reported to one flush, and the
        // next one knows nothing of it.
        fs::remove_all(f.target / "PIONEER");
        extraThere.clear();
        atFlush = [&] { fails = extraThere.size() == 1; };
        const RestoreSummary once = RestoreStickBackup::execute(options);
        assert(extraThere.size() == 2 && once.status == RestoreSummary::Status::RestoredWithProblems);
        assert(once.writeErrors.size() == 1 && fs::exists(extra) && once.extrasRemoved == 0);

        // Cancelled while that flush runs: they stay too.
        fails = false;
        fs::remove_all(f.target / "PIONEER");
        CancellationToken cancel;
        options.cancel = cancel;
        atFlush = [&cancel] { cancel.cancel(); };
        const RestoreSummary cancelled = RestoreStickBackup::execute(options);
        assert(cancelled.status == RestoreSummary::Status::Cancelled && cancelled.writeErrors.empty());
        assert(fs::exists(extra) && cancelled.extrasRemoved == 0);
        assert(cancelled.message.find("Files that are not in the backup were left in place.") != std::string::npos);
        options.cancel = CancellationToken::none();
        atFlush = {};

        extraThere.clear();
        fs::remove_all(f.target / "PIONEER");
        std::string fileShown;
        bool fileShownAtFlush = false;
        bool fullAtRemoving = false;
        atFlush = [&] { fileShownAtFlush = fileShownAtFlush || !fileShown.empty(); };
        options.onProgress = [&](const RestoreProgress &p) {
            fileShown = p.currentFile;
            fullAtRemoving = fullAtRemoving || (p.phase == RestoreProgress::Phase::Removing && p.bytesDone >= p.bytesTotal);
        };
        const RestoreSummary whole = RestoreStickBackup::execute(options);
        options.onProgress = {};
        assert(!fileShownAtFlush && "no file is named while the drive takes the last of them");
        assert(fullAtRemoving && "and the bar is full once it has");
        assert(whole.status == RestoreSummary::Status::Restored && whole.extrasRemoved == 1);
        assert(extraThere.size() == 2 && extraThere[0] && !extraThere[1] && "the files first, then the removals");
        assertSameTree(f.stick, f.target);

        // The drive goes during that flush.
        fs::remove_all(f.target / "PIONEER");
        writeFile(extra, "only on the drive", 1'600'000'000);
        fails = true;
        extraThere.clear();
        atFlush = [&f] { fs::remove_all(f.target); };
        const RestoreSummary gone = RestoreStickBackup::execute(options);
        seabass::infrastructure::setFilesystemFlushForTests({});
        assert(gone.status == RestoreSummary::Status::Failed && gone.driveRemoved && gone.extrasRemoved == 0);
        assert(extraThere.size() == 1 && gone.message.find("not confirmed") != std::string::npos);
        assert(gone.warnings.empty() && "it ends there");
        std::cout << "case last-flush-fails (the last files are on the drive before extras are removed) OK\n";
    }

    // ---- An exact restore whose files are all on the drive, and whose last flush fails: that one counts,
    // though no file of the restore waits for it (#604) ----
    {
        Fixture f("last-flush-alone", 20, 10);
        fs::remove_all(f.stick / "Engine Library");  // a stand-in, whose covers cannot be looked at: a problem of its own
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        writeFile(f.target / "extra-not-in-the-backup.txt", "only on the drive", 1'600'000'000);
        RestoreOptions options = f.restore;
        options.targetIsStick = true;
        options.exact = true;
        bool last = false;
        options.onProgress = [&last](const RestoreProgress &p) { last = last || p.phase == RestoreProgress::Phase::Flushing; };
        int good = 0;
        seabass::infrastructure::setFilesystemFlushForTests(
            [&, prefix = seabass::pathToUtf8(f.target)](const std::string &path, std::error_code &error) {
                if (path.rfind(prefix, 0) != 0 || !last) {
                    good += path.rfind(prefix, 0) == 0 ? 1 : 0;
                    return seabass::infrastructure::FilesystemFlush::Done;
                }
                error = std::error_code(EIO, std::generic_category());
                return seabass::infrastructure::FilesystemFlush::Failed;
            });
        const RestoreSummary lost = RestoreStickBackup::execute(options);
        assert(good > 0 && lost.extrasRemoved == 1 && lost.flushFailed);
        assert(lost.writesUnconfirmed && !everyFileIsThere(lost) && !lost.onlyTheBackupThere);
        last = false;
        options.onProgress = {};
        options.earlierFailedFlush = EarlierFailedFlush{true, false};
        const RestoreSummary whole = RestoreStickBackup::execute(options);
        assert(whole.onlyTheBackupThere && !whole.writesUnconfirmed);
        options.exact = false;
        assert(!RestoreStickBackup::execute(options).onlyTheBackupThere);
        seabass::infrastructure::setFilesystemFlushForTests({});

        // The first of the two fails instead, and the last goes well: the
        // system reports a lost write once.
        fs::remove_all(f.target / "PIONEER");
        writeFile(f.target / "extra-not-in-the-backup.txt", "only on the drive", 1'600'000'000);
        options.exact = true;
        options.earlierFailedFlush.reset();
        int flushes = 0;
        seabass::infrastructure::setFilesystemFlushForTests(
            [&, prefix = seabass::pathToUtf8(f.target)](const std::string &path, std::error_code &error) {
                if (path.rfind(prefix, 0) != 0 || flushes++ > 0) {
                    return seabass::infrastructure::FilesystemFlush::Done;
                }
                error = std::error_code(EIO, std::generic_category());
                return seabass::infrastructure::FilesystemFlush::Failed;
            });
        const RestoreSummary first = RestoreStickBackup::execute(options);
        assert(flushes > 1 && first.flushFailed && first.writesUnconfirmed);
        assert(!everyFileIsThere(first) && !first.onlyTheBackupThere);
        seabass::infrastructure::setFilesystemFlushForTests({});
        std::cout << "case last-flush-alone (a failed flush with no file waiting counts) OK\n";
    }

    // ---- A flush that failed is told at once, and what a later restore makes of it (#532) ----
    for (const bool inTheMiddle : {true, false}) {
        Fixture f(inTheMiddle ? "told-group" : "told-last", 20, 10);
        fs::remove_all(f.stick / "Engine Library");  // a stand-in, whose covers cannot be looked at: a problem of its own
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        const fs::path extra = f.target / "extra-not-in-the-backup.txt";
        writeFile(extra, "only on the drive", 1'600'000'000);
        const fs::path leftover = f.target / "Contents" / seabass::pathFromUtf8("half.mp3" + std::string(RestoreTempSuffix));
        RestoreOptions options = f.restore;
        options.targetIsStick = true;
        options.exact = true;
        options.flushGroupFiles = inTheMiddle ? 5 : 100'000;
        int told = 0;
        options.onFlushFailed = [&told] { ++told; };
        int toldPulled = 0;
        options.onPulledWhileWriting = [&toldPulled] { ++toldPulled; };
        const std::string prefix = seabass::pathToUtf8(f.target);
        bool fails = true;
        bool pulled = false;
        seabass::infrastructure::setFilesystemFlushForTests([&](const std::string &path, std::error_code &error) {
            if (!fails || path.rfind(prefix, 0) != 0) {
                return seabass::infrastructure::FilesystemFlush::Done;
            }
            if (pulled) {
                fs::remove_all(f.target);
            }
            error = std::error_code(EIO, std::generic_category());
            return seabass::infrastructure::FilesystemFlush::Failed;
        });
        const auto has = [](const RestoreSummary &summary, const char *text) {
            return failedFlushSentence(summary).find(text) != std::string::npos;
        };
        int writing = 0;
        options.onFirstWrite = [&] {
            ++writing;
        };
        const RestoreSummary lost = RestoreStickBackup::execute(options);
        assert(writing == 1 && lost.writesUnconfirmed && "told before anything is written (#604)");
        assert(told > 0 && lost.flushFailed && !lost.flushFailedAgain && has(lost, "Unplug it"));
        assert((lost.status == RestoreSummary::Status::Failed) == inTheMiddle);
        assert(!inTheMiddle || lost.message.find("Unplug it") != std::string::npos);

        // Again at once: nothing goes, whatever reads well, and the restore
        // is not told as done, exact or not.
        fails = false;
        told = 0;
        options.flushGroupFiles = 100'000;
        options.earlierFailedFlush = EarlierFailedFlush{};
        writeFile(leftover, "half", 1'600'000'000);
        for (const bool exact : {true, false}) {
            options.exact = exact;
            const RestoreSummary again = RestoreStickBackup::execute(options);
            assert(again.status == RestoreSummary::Status::RestoredWithProblems && again.writeErrors.empty() && told == 0);
            assert(again.flushFailedEarlier && !again.flushFailed && has(again, "Unplug it"));
            assert(fs::exists(extra) && again.extrasRemoved == 0 && fs::exists(leftover) && "nothing at all is removed");
        }

        // Unplugged since. A file can have arrived with its size and time
        // but not its content: it is found and written again.
        const fs::path track = [&f] {
            for (const auto &entry : fs::recursive_directory_iterator(f.target / "PIONEER")) {
                if (entry.is_regular_file() && entry.file_size() > 0) {
                    return entry.path();
                }
            }
            return fs::path();
        }();
        assert(!track.empty());
        const auto time = fs::last_write_time(track);
        writeFile(track, std::string(fs::file_size(track), '#'), 1'700'000'000);
        fs::last_write_time(track, time);
        options.exact = true;
        options.earlierFailedFlush = EarlierFailedFlush{true, false};
        const RestoreSummary done = RestoreStickBackup::execute(options);
        assert(done.status == RestoreSummary::Status::Restored && done.filesRepaired == 1 && done.extrasRemoved == 1);
        assert(failedFlushSentence(done).empty() && !fs::exists(leftover) && !done.writesUnconfirmed);
        writing = 0;
        assert(!RestoreStickBackup::execute(options).writesUnconfirmed && writing == 0 && "nothing to write: not told");
        assertSameTree(f.stick, f.target);

        // It fails again after that: another stick, not unplugging for ever.
        fails = true;
        fs::remove_all(f.target / "PIONEER");
        for (const auto &earlier : {EarlierFailedFlush{true, false}, EarlierFailedFlush{false, true}}) {
            options.earlierFailedFlush = earlier;
            const RestoreSummary failing = RestoreStickBackup::execute(options);
            assert(failing.flushFailed && failing.flushFailedAgain && has(failing, "It may be failing: use another one")
                   && !has(failing, "Unplug it"));
        }
        // Only pulled before that: the first time (#604).
        options.earlierFailedFlush = EarlierFailedFlush{true, false, true};
        const RestoreSummary afterAPull = RestoreStickBackup::execute(options);
        assert(afterAPull.flushFailed && !afterAPull.flushFailedAgain && has(afterAPull, "Unplug it"));

        // A folder is not unplugged.
        options.earlierFailedFlush.reset();
        options.targetIsStick = false;
        fs::remove_all(f.target / "PIONEER");
        const RestoreSummary folder = RestoreStickBackup::execute(options);
        assert(folder.flushFailed && !has(folder, "Unplug") && has(folder, "another drive"));

        // The drive goes: that is no lost write, and told as what it is (#604).
        assert(toldPulled == 0);
        options.targetIsStick = true;
        fs::remove_all(f.target / "PIONEER");
        told = 0;
        pulled = true;
        const RestoreSummary gone = RestoreStickBackup::execute(options);
        seabass::infrastructure::setFilesystemFlushForTests({});
        assert(gone.driveRemoved && told == 0 && !gone.flushFailed && toldPulled == 1);
        std::cout << "case " << (inTheMiddle ? "told-group" : "told-last") << " (told, and nothing removed until it was unplugged) OK\n";
    }

    // ---- Files are closed later, by other threads (#524): each flush waits for all of them, a database set's
    // never go that way, and what lands has the backup's bytes, name and time, over an older file too ----
    {
        Fixture f("late-closes", 60, 40);
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        writeFile(f.target / "Contents" / "one.mp3", pseudoRandom(3'000'000, 77), 1'600'000'000);  // longer than the backup's
        writeFile(f.target / "PIONEER" / "Artwork" / "00001" / "a1.jpg", "older", 1'600'000'000);
        RestoreOptions options = f.restore;
        options.flushGroupFiles = 30;
        std::mutex lock;
        std::vector<std::string> closedLater;
        seabass::infrastructure::setDeferredCloseFailureForTesting([&](const std::string &name) {
            const std::lock_guard<std::mutex> guard(lock);
            closedLater.push_back(name);
            return 0;
        });
        std::size_t flushes = 0;
        std::size_t openAtFlush = 0;
        seabass::infrastructure::setFilesystemFlushForTests([&](const std::string &, std::error_code &) {
            ++flushes;
            openAtFlush += seabass::infrastructure::deferredClosesPending();
            return seabass::infrastructure::FilesystemFlush::Done;
        });
        seabass::infrastructure::setDeferredCloseDelayForTesting(5);
        const RestoreSummary summary = RestoreStickBackup::execute(options);
        seabass::infrastructure::drainDeferredCloses();
        seabass::infrastructure::setDeferredCloseDelayForTesting(0);
        seabass::infrastructure::setFilesystemFlushForTests({});
        seabass::infrastructure::setDeferredCloseFailureForTesting({});
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(flushes >= 5 && openAtFlush == 0 && "every file is closed before its group is flushed");
        assert(closedLater.size() > 200 && "the files were closed by the other threads");
        for (const std::string &name : closedLater) {
            assert(name.find("m.db") == std::string::npos && "a database set is written and closed as before");
            assert(name.find(".seabass-restore-tmp") == std::string::npos && "a replaced file is told by its own name");
        }
        assertSameTree(f.stick, f.target);  // no temporary file left either
        std::cout << "case late-closes (" << flushes << " flushes, none with a file still open) OK\n";
    }

    // ---- A write error only the late close reports stops the restore and is said; another stick's does not ----
    {
        Fixture f("late-close-fails", 60, 40);
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        writeFile(f.target / "extra-not-in-the-backup.txt", "only on the drive", 1'600'000'000);
        RestoreOptions options = f.restore;
        options.exact = true;
        const std::string inside = seabass::pathToUtf8(f.target) + "/";
        const auto failTheTenth = [&] {
            auto closed = std::make_shared<std::atomic<int>>(0);
            seabass::infrastructure::setDeferredCloseFailureForTesting([closed, inside](const std::string &name) {
                return name.rfind(inside, 0) == 0 && ++*closed == 10 ? EIO : 0;
            });
        };
        const auto failed = [&](const RestoreSummary &summary) {
            assert(summary.status != RestoreSummary::Status::Restored);
            assert(!summary.driveRemoved);
            assert(summary.writeErrors.size() == 1
                   && summary.writeErrors.front().find(std::generic_category().message(EIO)) != std::string::npos);
            assert(fs::exists(f.target / "extra-not-in-the-backup.txt") && "nothing is removed after a write that was lost");
        };
        failTheTenth();
        options.flushGroupFiles = 50;
        const RestoreSummary midway = RestoreStickBackup::execute(options);
        failed(midway);
        assert(midway.status == RestoreSummary::Status::Failed);
        assert(midway.filesWritten == 50 && "stopped with the group the file was in");
        // In the last group, the only one here, the flush at the end says it.
        fs::remove_all(f.target / "PIONEER");
        failTheTenth();
        options.flushGroupFiles = 100'000;
        failed(RestoreStickBackup::execute(options));

        fs::remove_all(f.target / "PIONEER");
        const fs::path other = f.root / "another stick";
        fs::create_directories(other);
        seabass::infrastructure::setDeferredCloseFailureForTesting(
            [inside](const std::string &name) { return name.rfind(inside, 0) == 0 ? 0 : EIO; });
        options.flushGroupFiles = 50;
        bool wrote = false;
        options.onProgress = [&](const RestoreProgress &p) {
            if (!wrote && p.phase == RestoreProgress::Phase::Writing) {
                wrote = true;
                assert(seabass::infrastructure::writeFileDurablyAtomic(seabass::pathToUtf8(other / "a.jpg"), "jpeg"));
            }
        };
        const RestoreSummary whole = RestoreStickBackup::execute(options);
        seabass::infrastructure::drainDeferredCloses();
        seabass::infrastructure::setDeferredCloseFailureForTesting({});
        assert(wrote && whole.status == RestoreSummary::Status::Restored && whole.writeErrors.empty());
        assertSameTree(f.stick, f.target);
        std::cout << "case late-close-fails (the restore stops and says it, another stick's changes nothing) OK\n";
    }
#endif

    // ---- The bar counts what reached the drive: it moves, never goes back, and is not full before the end ----
    {
        Fixture f("progress", 400, 600);
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        RestoreOptions options = f.restore;
        options.flushGroupFiles = 100;  // a group of a hundred files, so that a small stick has several
        std::uint64_t last = 0;
        std::size_t moves = 0;
        std::size_t fullWhileWriting = 0;
        std::size_t wentBack = 0;
        std::size_t reports = 0;
        std::size_t firstFull = 0;  // 1-based number of the first report that shows the bar full
        std::size_t flushingReports = 0;
        RestoreProgress::Phase lastPhase = RestoreProgress::Phase::Writing;
        options.onProgress = [&](const RestoreProgress &p) {
            lastPhase = p.phase;
            if (p.phase != RestoreProgress::Phase::Writing && p.phase != RestoreProgress::Phase::Flushing) {
                return;
            }
            flushingReports += p.phase == RestoreProgress::Phase::Flushing ? 1 : 0;
            wentBack += p.bytesDone < last ? 1 : 0;
            moves += p.bytesDone > last ? 1 : 0;
            last = std::max(last, p.bytesDone);
            ++reports;
            if (p.bytesTotal != 0 && p.bytesDone >= p.bytesTotal) {
                ++fullWhileWriting;
                firstFull = firstFull == 0 ? reports : firstFull;
            }
        };
        const Counted run = restoreCounted(options);
        assert(run.summary.status == RestoreSummary::Status::Restored);
        std::cout << "progress: " << moves << " moves, " << wentBack << " steps back, " << fullWhileWriting << " full while writing\n";
        assert(wentBack == 0);
        assert(moves >= 3);
        // Full only in the very last report, after the last flush returned.
        assert((fullWhileWriting == 1 && firstFull == reports) && "the bar is not full while the last group is still on its way to the drive");
        assert(flushingReports >= 2 && "the last files going out to the drive are shown as their own phase");
        assert(lastPhase == RestoreProgress::Phase::Flushing && "and nothing but the end follows it");
        std::cout << "case progress (monotonic, not full before the last flush, Flushing shown) OK\n";
    }

    // ---- The drive goes before the last flush returns: that is the drive gone, not a restore with problems ----
#if !defined(_WIN32)
    // Linux and macOS only, on purpose: the stick leaves by its folder being removed while the flush runs, and
    // Windows cannot remove a folder that has a file open in it, which the flush has. The mid-run drive-gone
    // path is covered on Windows by backup_restore_test's drive-removed case.
    {
        Fixture f("final-flush-drive-gone", 20, 10);
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        RestoreOptions options = f.restore;
        const std::string prefix = seabass::pathToUtf8(f.target);
        bool pulled = false;
        int flushCalls = 0;
        const auto flushed = [&](const std::string &path) {
            if (path.rfind(prefix, 0) != 0) {
                return 0;
            }
            ++flushCalls;
            if (!pulled) {
                pulled = true;
                std::error_code ec;
                fs::remove_all(f.target, ec);  // the stick leaves
            }
            return EIO;
        };
        seabass::infrastructure::setDurableStepFailureForTests([&](const std::string &path, seabass::infrastructure::DurableStep step) {
            return step == seabass::infrastructure::DurableStep::Flush ? flushed(path) : 0;
        });
#if defined(__APPLE__)
        // See flush-fails: the flush there is the volume's, with no file's after it.
        seabass::infrastructure::setFilesystemFlushForTests([&](const std::string &path, std::error_code &error) {
            if (const int why = flushed(path); why != 0) {
                error = std::error_code(why, std::generic_category());
                return seabass::infrastructure::FilesystemFlush::Failed;
            }
            return seabass::infrastructure::FilesystemFlush::Done;
        });
#endif
        const RestoreSummary summary = RestoreStickBackup::execute(options);
        seabass::infrastructure::setDurableStepFailureForTests({});
#if defined(__APPLE__)
        seabass::infrastructure::setFilesystemFlushForTests({});
#endif
        std::error_code ec;
        assert(!fs::exists(f.target, ec) && "the stick is gone");
        assert(summary.status == RestoreSummary::Status::Failed && "a last flush that fails with the drive gone is the drive gone");
        assert(summary.driveRemoved);
        assert(summary.message.find("not confirmed") != std::string::npos && "and the files whose flush failed are not told as complete");
        // That it was the FINAL flush's branch: no group was big enough to flush mid-run, so the only flush that
        // ran is the last one, and the report names how many files were left unconfirmed by it.
        assert(flushCalls >= 1 && "the final flush ran, and failed");
        assert(summary.writeErrors.size() == 1 && "the one failed flush is the only error: no file write failed mid-run");
        assert(summary.message.find(" more were written but not confirmed on the drive") != std::string::npos
               && "the final flush's drive-gone report counts the files it could not confirm");
        std::cout << "case final-flush-drive-gone OK\n";
    }

    // ---- An exact restore with every file up to date: extras removed, then the drive goes at the last flush.
    // Nothing was counted as written, but the stick was changed: it is never "as it was" (#342). On Linux the
    // last flush has no file to flush and does not notice; where it flushes the volume (macOS) it is the drive
    // gone. Either way the flag stays off ----
    {
        Fixture f("exact-extras-flush-gone", 6, 4);
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        const RestoreSummary first = RestoreStickBackup::execute(f.restore);
        assert(first.status == RestoreSummary::Status::Restored || first.status == RestoreSummary::Status::RestoredWithProblems);
        writeFile(f.target / "extra.bin", pseudoRandom(1'000, 4242), 1'700'000'900);
        RestoreOptions options = f.restore;
        options.exact = true;
        bool pulled = false;
        options.onProgress = [&](const RestoreProgress &p) {
            if (!pulled && p.phase == RestoreProgress::Phase::Flushing) {
                pulled = true;
                std::error_code ec;
                fs::remove_all(f.target, ec);  // the stick leaves
            }
        };
        const RestoreSummary summary = RestoreStickBackup::execute(options);
        assert(pulled && "the drive left at the last flush");
        assert(summary.extrasRemoved >= 1 && "the extra was removed first");
        assert(summary.filesWritten == 0 && "nothing needed writing");
        assert(!summary.stickUntouched && "files were removed: not as it was");
        std::cout << "case exact-extras-flush-gone (not untouched" << (summary.driveRemoved ? ", drive gone" : "")
                  << ") OK\n";
    }

    // ---- Cancelled, and the flush of what was written fails: not "complete" ----
    {
        Fixture f("cancel-flush-fails", 20, 10);
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        RestoreOptions options = f.restore;
        CancellationToken cancel;
        options.cancel = cancel;
        options.onProgress = [&](const RestoreProgress &p) {
            if (p.phase == RestoreProgress::Phase::Writing && p.filesDone == 2) {
                cancel.cancel();
            }
        };
        const std::string prefix = seabass::pathToUtf8(f.target);
        const auto flushed = [&](const std::string &path) { return path.rfind(prefix, 0) == 0 ? EIO : 0; };
        seabass::infrastructure::setDurableStepFailureForTests([&](const std::string &path, seabass::infrastructure::DurableStep step) {
            return step == seabass::infrastructure::DurableStep::Flush ? flushed(path) : 0;
        });
#if defined(__APPLE__)
        seabass::infrastructure::setFilesystemFlushForTests([&](const std::string &path, std::error_code &error) {
            if (const int why = flushed(path); why != 0) {
                error = std::error_code(why, std::generic_category());
                return seabass::infrastructure::FilesystemFlush::Failed;
            }
            return seabass::infrastructure::FilesystemFlush::Done;
        });
#endif
        const RestoreSummary summary = RestoreStickBackup::execute(options);
        seabass::infrastructure::setDurableStepFailureForTests({});
#if defined(__APPLE__)
        seabass::infrastructure::setFilesystemFlushForTests({});
#endif
        assert(summary.status == RestoreSummary::Status::Cancelled);
        assert(!summary.writeErrors.empty() && "the failed flush is said, so the files are not called complete");
        assert(!summary.stickUntouched);
        std::cout << "case cancel-flush-fails (not complete) OK\n";
    }
#endif

    // ---- Both renames fail: the restored copy that is kept survives this run's own leftover sweep ----
#if defined(_WIN32)
    // Windows only, on purpose: it is the file held open without sharing that makes both the rename and the
    // removal of the old file fail. On Linux and macOS a rename over a file always works while it is open.
    {
        Fixture f("kept-temp", 3, 3);
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        assert(RestoreStickBackup::execute(f.restore).status == RestoreSummary::Status::Restored);
        const fs::path held = f.target / "PIONEER" / "Artwork" / "00001" / "a1.jpg";
        const fs::path keptTemp = held.parent_path() / (seabass::pathToUtf8(held.filename()) + std::string(seabass::infrastructure::stick_backup::RestoreTempSuffix));
        const std::string backupBytes = readFile(f.stick / "PIONEER" / "Artwork" / "00001" / "a1.jpg");
        // Another size and time than the backup's: a file that looks unchanged is not read, let alone replaced (#407).
        writeFile(held, pseudoRandom(backupBytes.size() + 100, 4243), 1'700'000'950);
        HANDLE handle = CreateFileW(held.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        assert(handle != INVALID_HANDLE_VALUE);
        const RestoreSummary summary = RestoreStickBackup::execute(f.restore);  // overlay: not exact
        CloseHandle(handle);
        bool told = false;
        for (const std::string &error : summary.writeErrors) {
            told = told || (error.find("could not replace") != std::string::npos && error.find("was left as") != std::string::npos);
        }
        assert(told && "the restore says the copy was left under its temporary name");
        std::error_code ec;
        assert(fs::exists(keptTemp, ec) && "the copy the report names is still there: this run's sweep did not take it");
        assert(readFile(keptTemp) == backupBytes && "and it holds the backup's bytes");
        std::cout << "case kept-temp (the copy kept when both renames fail survives the leftover sweep) OK\n";
    }
#endif

    // ---- Files replaced: only the backup's bytes, whatever was there ----
    {
        Fixture f("replace", 10, 10);
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        // A longer file where the backup has a shorter one: no tail of the
        // old bytes may survive the write. And a shorter one.
        const fs::path longer = f.target / "PIONEER" / "Artwork" / "00001" / "a3.jpg";
        writeFile(longer, pseudoRandom(200'000, 99), 1'600'000'000);
        const fs::path shorter = f.target / "Contents" / "one.mp3";
        writeFile(shorter, pseudoRandom(10, 98), 1'600'000'000);
#if !defined(_WIN32)
        // A link at a file's name is replaced, never written through: the
        // file it points to is outside the restore.
        const fs::path outside = f.root / "outside.bin";
        writeFile(outside, "not the restore's", 1'600'000'000);
        const fs::path linked = f.target / "PIONEER" / "Artwork" / "00001" / "a5.jpg";
        fs::remove(linked);
        fs::create_symlink(outside, linked);
#endif
        RestoreOptions options = f.restore;
        options.exact = true;
        const RestoreSummary summary = RestoreStickBackup::execute(options);
        assert(summary.status == RestoreSummary::Status::Restored);
        assertSameTree(f.stick, f.target);
#if !defined(_WIN32)
        assert(readFile(outside) == "not the restore's");
        assert(!fs::is_symlink(linked));
#endif
        // Nothing beside the files: no temp of any kind.
        for (const auto &entry : fs::recursive_directory_iterator(f.target)) {
            assert(seabass::pathToUtf8(entry.path().filename()).find(".seabass-restore") == std::string::npos);
        }
        std::cout << "case replace (a longer, a shorter and a linked file hold only the backup's bytes) OK\n";
    }

    // ---- A folder comes to stand at the temporary name: the file on the stick stays ----
    {
        Fixture f("folderattemp", 3, 3);
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        const fs::path song = f.target / "Contents" / "one.mp3";
        const std::string old = pseudoRandom(5'000, 97);
        writeFile(song, old, 1'600'000'000);
        int swapped = 0;
        seabass::infrastructure::beforePlacingWrittenFileForTesting = [&swapped](const fs::path &temp) {
            if (seabass::pathToUtf8(temp.filename()).starts_with("one.mp3") && fs::is_regular_file(temp)) {
                fs::remove(temp);
                fs::create_directory(temp);
                ++swapped;
            }
        };
        const RestoreSummary summary = RestoreStickBackup::execute(f.restore);
        seabass::infrastructure::beforePlacingWrittenFileForTesting = nullptr;
        assert(swapped == 1);
        assert(fs::is_regular_file(song) && readFile(song) == old && "no folder took the song's place");
        assert(summary.status == RestoreSummary::Status::RestoredWithProblems);
        assert(summary.writeErrors.size() == 1);
        std::cout << "folder at the temporary name: " << summary.writeErrors[0] << "\n";
        assert(summary.writeErrors[0].find("the file on the drive was left as it was") != std::string::npos);
        // Restored again, it is the backup's.
        assert(RestoreStickBackup::execute(f.restore).status == RestoreSummary::Status::Restored);
        assertSameTree(f.stick, f.target);

        // The same once the first rename has failed, which it does over a
        // folder: what is at the song's name is not taken away for a second
        // try when the new file is not there to follow it.
        writeFile(song, old, 1'600'000'000);
        int looks = 0;
        seabass::infrastructure::beforePlacingWrittenFileForTesting = [&looks, &song](const fs::path &temp) {
            if (!seabass::pathToUtf8(temp.filename()).starts_with("one.mp3")) {
                return;
            }
            const fs::path &change = ++looks == 1 ? song : temp;
            if (looks <= 2) {
                fs::remove(change);
                fs::create_directory(change);
            }
        };
        const RestoreSummary second = RestoreStickBackup::execute(f.restore);
        seabass::infrastructure::beforePlacingWrittenFileForTesting = nullptr;
        assert(looks == 2);
        assert(fs::is_directory(song) && "what was at the name is still there");
        assert(second.writeErrors.size() == 1);
        std::cout << "and after a failed rename: " << second.writeErrors[0] << "\n";
        assert(second.writeErrors[0].find("another program changed") != std::string::npos);
        std::cout << "case folder at the temporary name (the file stays, and it is said) OK\n";
    }

    // ---- The stick is pulled right before a replaced file gets its name: no other program is blamed ----
    {
        Fixture f("goneattherename", 3, 3);
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        const fs::path song = f.target / "Contents" / "one.mp3";
        const std::string old = pseudoRandom(5'000, 97);
        writeFile(song, old, 1'600'000'000);
        fs::path away = f.target;
        away += ".gone";
        bool pulled = false;
        seabass::infrastructure::beforePlacingWrittenFileForTesting = [&](const fs::path &temp) {
            if (!pulled && seabass::pathToUtf8(temp.filename()).starts_with("one.mp3")) {
                fs::rename(f.target, away);
                pulled = true;
            }
        };
        const RestoreSummary summary = RestoreStickBackup::execute(f.restore);
        seabass::infrastructure::beforePlacingWrittenFileForTesting = nullptr;
        assert(pulled && summary.status == RestoreSummary::Status::Failed && summary.driveRemoved);
        for (const std::string &error : summary.writeErrors) {
            std::cout << "pulled before the rename: " << error << "\n";
            assert(error.find("another program") == std::string::npos);
            assert(error.find("the restored copy was left") == std::string::npos);
        }
        std::error_code ec;
        fs::remove_all(f.target, ec);
        fs::rename(away, f.target);
        assert(readFile(song) == old && "the older file is still there");
        assert(RestoreStickBackup::execute(f.restore).status == RestoreSummary::Status::Restored);
        assertSameTree(f.stick, f.target);

        // Only the temporary file goes, the first time it is looked at and
        // after a rename that failed: the older file stays either way.
        for (const int goneAtLook : {1, 2}) {
            fs::remove_all(song);
            writeFile(song, old, 1'600'000'000);
            int looks = 0;
            seabass::infrastructure::beforePlacingWrittenFileForTesting = [&](const fs::path &temp) {
                if (!seabass::pathToUtf8(temp.filename()).starts_with("one.mp3")) {
                    return;
                }
                if (++looks == goneAtLook) {
                    fs::remove(temp);
                } else if (looks == 1) {
                    fs::remove(song);
                    fs::create_directory(song);  // refuses the first rename
                }
            };
            const RestoreSummary gone = RestoreStickBackup::execute(f.restore);
            seabass::infrastructure::beforePlacingWrittenFileForTesting = nullptr;
            assert(looks >= goneAtLook && fs::exists(song));
            assert(gone.status == RestoreSummary::Status::RestoredWithProblems && gone.writeErrors.size() == 1);
            std::cout << "gone at look " << goneAtLook << ": " << gone.writeErrors[0] << "\n";
            assert(gone.writeErrors[0].find("another program") == std::string::npos);
            assert(gone.writeErrors[0].find("the restored copy was left") == std::string::npos);
            assert(gone.writeErrors[0]
                   == "could not replace Contents/one.mp3: Seabass's new copy of it was gone before it could take its place, "
                      "as when a stick is pulled; the file on the drive was left as it was. Restore again to replace it.");
        }

        // What is at the song's name was taken away for a second try, and
        // that fails too: the text says that it is missing now, and names the
        // new copy only where it was seen. Looks: 1 the first try, 2 after
        // it, 3 the second try, 4 after that.
        for (const bool copyGoes : {true, false}) {
            fs::remove_all(song);
            writeFile(song, old, 1'600'000'000);
            int looks = 0;
            seabass::infrastructure::beforePlacingWrittenFileForTesting = [&](const fs::path &temp) {
                if (!seabass::pathToUtf8(temp.filename()).starts_with("one.mp3")) {
                    return;
                }
                if (++looks == 1) {
                    fs::remove(song);
                    fs::create_directory(song);  // refuses the first rename
                } else if (looks == 3 && copyGoes) {
                    fs::remove(temp);
                } else if (looks == 3) {
                    assert(!fs::exists(song) && "taken away for the second try");
                    fs::create_directories(song / "not empty");
                }
            };
            const RestoreSummary missing = RestoreStickBackup::execute(f.restore);
            seabass::infrastructure::beforePlacingWrittenFileForTesting = nullptr;
            assert(looks == (copyGoes ? 3 : 4) && missing.writeErrors.size() == 1);
            const std::string &said = missing.writeErrors[0];
            std::cout << "the old file taken away, " << (copyGoes ? "the new one gone: " : "the new one refused: ") << said << "\n";
            assert(said.find("; the file is missing from the drive now") != std::string::npos);
            assert((said.find("Restore again to put it back.") != std::string::npos) == copyGoes);
            assert((said.find("the restored copy was left as one.mp3.seabass-restore-tmp") != std::string::npos) == !copyGoes);
            fs::path temp = song;
            temp += ".seabass-restore-tmp";
            assert(fs::exists(temp) == !copyGoes && "what it says was left is there");
            fs::remove(temp);
        }

#if !defined(_WIN32)
        // The new copy can't be looked at (a folder that is a link to itself
        // answers every look with an error): nothing is said of where it is.
        {
            fs::remove_all(song);
            writeFile(song, old, 1'600'000'000);
            const fs::path contents = song.parent_path();
            fs::path aside = f.target;
            aside += ".contents";
            bool looped = false;
            seabass::infrastructure::beforePlacingWrittenFileForTesting = [&](const fs::path &temp) {
                if (!looped && seabass::pathToUtf8(temp.filename()).starts_with("one.mp3")) {
                    fs::rename(contents, aside);
                    fs::create_symlink(contents.filename(), contents);
                    looped = true;
                }
            };
            const RestoreSummary unseen = RestoreStickBackup::execute(f.restore);
            seabass::infrastructure::beforePlacingWrittenFileForTesting = nullptr;
            fs::remove(contents);
            fs::rename(aside, contents);
            assert(looped && !unseen.writeErrors.empty());
            std::string said;
            for (const std::string &error : unseen.writeErrors) {
                if (error.starts_with("could not replace Contents/one.mp3")) {
                    said = error;
                }
            }
            std::cout << "the new copy can't be looked at: " << said << "\n";
            assert(said.find("; the file on the drive was left as it was; Seabass could not look at its new copy") != std::string::npos);
            assert(said.find("the restored copy was left") == std::string::npos);
            assert(readFile(song) == old);
        }
#endif
        assert(RestoreStickBackup::execute(f.restore).status == RestoreSummary::Status::Restored);
        assertSameTree(f.stick, f.target);
        std::cout << "case gone at the rename (nobody is blamed, and only what is known is said) OK\n";
    }

    return 0;
}
