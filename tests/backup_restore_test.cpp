// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <sqlite3.h>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/compact_stick_backup.hpp"
#include "application/prefetch_registry.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/stick_backup/archive_journal.hpp"
#include "infrastructure/stick_backup/archive_updater.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/restore_path_sanitizer.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip64_writer.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"
#include "hang_limit.hpp"
#include "stick_fixture.hpp"

#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using namespace seabass::application;
using namespace seabass::infrastructure::stick_backup;
using seabass::pathFromUtf8;
using seabass::infrastructure::hashing::Sha256;
using seabass::infrastructure::removeTreeBestEffort;
namespace fs = std::filesystem;
using namespace seabass::test_fixture;

namespace
{

// Reads and writes through PosixArchiveFile so the >MAX_PATH cases work on
// Windows: std::fstream takes the path as given and has no way to reach a
// path that needs the \\?\ prefix.
void writeLongPathFile(const fs::path &p, const std::string &content)
{
    PosixArchiveFile f(longPathSafe(p), PosixArchiveFile::OpenMode::ReadWrite);
    f.truncate(0);
    f.append(std::span<const std::byte>(reinterpret_cast<const std::byte *>(content.data()), content.size()));
}

std::string readLongPathFile(const fs::path &p)
{
    PosixArchiveFile f(longPathSafe(p), PosixArchiveFile::OpenMode::ReadOnly);
    std::string out(f.size(), '\0');
    if (f.size() > 0) {
        f.readAt(0, std::span<std::byte>(reinterpret_cast<std::byte *>(out.data()), out.size()));
    }
    return out;
}

std::size_t tempFilesUnder(const fs::path &root)
{
    std::size_t n = 0;
    for (const auto &entry : fs::recursive_directory_iterator(root)) {
        if (seabass::pathToUtf8(entry.path().filename()).find(".seabass-restore-tmp") != std::string::npos) {
            ++n;
        }
    }
    return n;
}

struct Fixture
{
    fs::path root;
    fs::path stick;
    fs::path archive;
    fs::path target;
    BackupStickOptions backup;
    RestoreOptions restore;

    explicit Fixture(const std::string &name)
        : root(seabass::testing::scratchRoot() / ("seabass_backup_restore_test_" + name)), stick(root / "stick"),
          archive(root / "Seabass Backups" / "STICK.zip"), target(root / "target")
    {
        fs::remove_all(root);
        writeFile(stick / "Contents" / "a.mp3", pseudoRandom(90'000, 1), 1'700'000'000);
        writeFile(stick / "Contents" / "Sub" / "b.mp3", pseudoRandom(40'000, 2), 1'700'000'001);
        writeFile(stick / "Contents" / "Caf\xC3\xA9.mp3", pseudoRandom(3'000, 3), 1'700'000'002);
        writeFile(stick / "PIONEER" / "rekordbox" / "export.pdb", pseudoRandom(4096, 4), 1'700'000'003);
        writeFile(stick / "empty.txt", "", 1'700'000'004);
        createEngineDb(stick / "Engine Library" / "Database2" / "m.db");
        fs::create_directories(stick / "Engine Library" / "Music");
        const char *loopback = std::getenv("SEABASS_LOOPBACK_MOUNT");
        if (loopback != nullptr && *loopback != '\0') {
            target = fs::path(loopback) / ("seabass_restore_" + name);
            fs::remove_all(target);
        }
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
        fs::remove_all(target, ec);
    }
};

// Whether the summary says to fill in no covers with Cover Art on this drive
// yet, ending in `next`.
bool warnsOfCoverArt(const RestoreSummary &summary, const std::string &next)
{
    return std::any_of(summary.warnings.begin(), summary.warnings.end(), [&](const std::string &warning) {
        return warning.starts_with("Do not fill in missing covers with Cover Art on this drive yet: rekordbox's list here belongs to "
                                   "other pictures, so a song could get the cover of another.")
            && warning.ends_with(next);
    });
}

}  // namespace

int main()
{
    seabass::testing::everyScratchFolderIsAStick();  // the fake sticks are bare scratch folders
    // ---- Sanitizer ----
    {
        std::string reason;
        bool isDir = false;
        assert(sanitizeEntryName("Contents/Sub/b.mp3", TargetOs::Posix, &reason) == fs::path("Contents") / "Sub" / "b.mp3");
        assert(sanitizeEntryName("dir/", TargetOs::Posix, &reason, &isDir) == fs::path("dir") && isDir);
        for (const char *bad : {"", "/", "../x", "a/../b", "/abs", "C:/x", "c:x", "a//b", "a/./b", "back\\slash", "."}) {
            assert(!sanitizeEntryName(bad, TargetOs::Posix, &reason).has_value());
            assert(!sanitizeEntryName(bad, TargetOs::Windows, &reason).has_value());
        }
        std::string nul("nu\0l", 4);
        assert(!sanitizeEntryName(nul, TargetOs::Posix, &reason).has_value());
        for (const char *windowsOnly : {"aux.mp3", "COM1", "Music/nul", "trailing.", "trailing ", "bad:name", "q?", "a<b", "pipe|x"}) {
            assert(sanitizeEntryName(windowsOnly, TargetOs::Posix, &reason).has_value());
            assert(!sanitizeEntryName(windowsOnly, TargetOs::Windows, &reason).has_value());
        }
        assert(sanitizeEntryName("auxiliary.mp3", TargetOs::Windows, &reason).has_value());
        assert(sanitizeEntryName("Contents/Caf\xC3\xA9.mp3", TargetOs::Windows, &reason).has_value());
        std::cout << "case 1 (entry-name sanitizer: traversal, absolute, drive letters, backslash, NUL, Windows reserved names) OK\n";
    }

    // ---- #229: the target pulled while the restore waits for a
    // prefetch on it, the same stick back, its m.db written elsewhere in
    // between: nothing restored, and the restore says why ----
    {
        Fixture f("changed-elsewhere");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        appendEngineDbRow(f.stick / "Engine Library" / "Database2" / "m.db", "Contents/later.mp3");
        assert(RestoreStickBackup::execute(f.restore).status == RestoreSummary::Status::Restored);
        auto &registry = PrefetchRegistry::instance();
        const std::string target = seabass::pathToUtf8(f.target);
        int owner = 0;
        CancellationToken stopped;
        std::promise<void> told;
        const auto subscription = stopped.onCancel([&told] { told.set_value(); });
        auto stuck = registry.begin(target + "/PIONEER", stopped, &owner, "k", [] {});
        assert(stuck.admitted());
        RestoreOptions options = f.restore;
        options.targetIdentity = "uuid-target";
        auto restored = std::async(std::launch::async, [options] { return RestoreStickBackup::execute(options); });
        // Pulled only once the restore waits: beginWrite tells the
        // prefetches on the target to stop as it registers, and this one
        // does not, so the restore is in its wait from then on. However
        // long the archive lock, its open and the target check take.
        assert(told.get_future().wait_for(seabass::tests::HangLimit) == std::future_status::ready
               && "the restore reached its wait");
        assert(restored.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout && "and waits");
        registry.stickGone(target);
        appendEngineDbRow(f.target / "Engine Library" / "Database2" / "m.db", "Contents/elsewhere.mp3");
        const auto changed = snapshot(f.target);
        registry.stickBack(target, "uuid-target", true);
        const bool ended = restored.wait_for(seabass::tests::HangLimit) == std::future_status::ready;
        if (!ended) {
            registry.beginShutdown();  // let the thread go before failing
        }
        assert(ended);
        const RestoreSummary summary = restored.get();
        if (summary.message.find("changed elsewhere") == std::string::npos) {
            std::cerr << "#229: the restore said \"" << summary.message << "\"\n";
        }
        assert(summary.message.find("the stick was changed elsewhere while Seabass waited") != std::string::npos);
        assert(snapshot(f.target) == changed && "the target as it was left");
        stuck.release();
        std::cout << "case 229 (the target written elsewhere while the restore waited for it: nothing restored) OK\n";
    }

    // ---- Round trip: backup, restore, zero changes ----
    {
        Fixture f("roundtrip");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        std::map<std::string, std::string> expected = snapshot(f.stick);

        RestorePreview preview = RestoreStickBackup::preview(f.restore);
        assert(preview.error.empty());
        assert(preview.stickLabel == "STICK" && preview.status == BackupStatus::Complete);
        assert(preview.filesToWrite == 6 && preview.filesUnchanged == 0 && preview.rejected.empty());
        assert(preview.extras == 0 && !preview.targetHasEngineLibrary);

        // What is kept by an export.pdb's or an Engine m.db's time and size is
        // told of the restore's rename placing them.
        seabass::infrastructure::AnalysisFileWriteReader writeReader;
        writeReader.take();
        RestoreSummary summary = RestoreStickBackup::execute(f.restore);
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(summary.filesWritten == 6 && summary.writeErrors.empty() && summary.rejected.empty());
        {
            const auto noted = writeReader.take();
            const auto sawPath = [&noted](const char *suffix) {
                return std::any_of(noted.paths.begin(), noted.paths.end(), [suffix](std::string path) {
                    // A noted path is native, backslashes on Windows: fold
                    // them before the suffix compare.
                    std::replace(path.begin(), path.end(), '\\', '/');
                    return path.size() >= std::strlen(suffix)
                        && path.compare(path.size() - std::strlen(suffix), std::string::npos, suffix) == 0;
                });
            };
            assert(!noted.everything && sawPath("rekordbox/export.pdb") && "the restored export.pdb was noted");
            assert(!noted.everything && sawPath("Database2/m.db") && "the restored m.db was noted");
        }
        assert(snapshot(f.target) == expected);
        for (const TreeEntry &e : walkStickTree(f.stick, CancellationToken::none()).entries) {
            if (!e.isDirectory) {
                std::int64_t restored = toUnixSeconds(fs::last_write_time(f.target / pathFromUtf8(e.relativePath)));
                assert(std::llabs(restored - e.mtimeUnix) <= 2);
            }
        }
        assert(tempFilesUnder(f.target) == 0);

        // The property everything hinges on: a backup taken from the
        // restored tree finds nothing to do.
        BackupStickOptions again = f.backup;
        again.stickRoot = f.target;
        BackupPreview zero = BackupStick::preview(again);
        assert(zero.added == 0 && zero.changed == 0 && zero.removed == 0 && !zero.databaseChanged);
        std::cout << "case 2 (restore is byte-, name- and mtime-exact; re-backup of the restored tree sees zero changes) OK\n";

        RestoreSummary repeat = RestoreStickBackup::execute(f.restore);
        assert(repeat.status == RestoreSummary::Status::Restored);
        assert(repeat.filesWritten == 0 && repeat.filesUnchanged == 6);
        std::cout << "case 3 (restoring again writes nothing) OK\n";
    }

    // ---- A folder name no Windows ANSI code page can hold ----
    // Japanese, Latin-1 and Cyrillic together: whatever the system code
    // page, one of the three is outside it, so any path::string() on the
    // restore's way throws there. Round 8 on Windows lost two tracks to
    // exactly that, written to the stick and then reported as failed.
    {
        Fixture f("non-ansi-folder");
        const fs::path odd = pathFromUtf8("Contents/\xE6\x97\xA5\xE6\x9C\xAC \xC3\xA9 \xD0\x96/c.mp3");
        writeFile(f.stick / odd, pseudoRandom(5'000, 5), 1'700'000'005);
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        RestoreSummary summary = RestoreStickBackup::execute(f.restore);
        for (const std::string &e : summary.writeErrors) {
            std::cerr << "non-ansi-folder: " << e << "\n";
        }
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(summary.writeErrors.empty() && summary.filesWritten == 7);
        assert(fs::exists(f.target / odd));
        std::cout << "case non-ansi-folder (a folder name outside every ANSI code page restores cleanly) OK\n";
    }

    // ---- A restore run again onto a half-restored drive: progress against the whole backup ----
    // The bar is about the backup, not about this run. A run that finds
    // four of six files already in place starts at four of six, and the
    // part already there is reported apart so a rate can leave it out.
    {
        Fixture f("resume-progress");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        assert(RestoreStickBackup::execute(f.restore).status == RestoreSummary::Status::Restored);
        // What an interrupted first run leaves: two tracks never arrived.
        fs::remove(f.target / "Contents" / "a.mp3");
        fs::remove(f.target / "Contents" / "Sub" / "b.mp3");
        const std::uint64_t missingBytes = 90'000 + 40'000;

        const RestorePreview preview = RestoreStickBackup::preview(f.restore);
        assert(preview.filesToWrite == 2 && preview.filesUnchanged == 4);
        assert(preview.bytesToWrite == missingBytes);

        std::vector<RestoreProgress> writing;
        f.restore.onProgress = [&](const RestoreProgress &p) {
            if (p.phase == RestoreProgress::Phase::Writing || p.phase == RestoreProgress::Phase::Flushing) {
                writing.push_back(p);
            }
        };
        const RestoreSummary summary = RestoreStickBackup::execute(f.restore);
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(summary.filesWritten == 2 && summary.filesUnchanged == 4);
        assert(!writing.empty());

        const RestoreProgress &first = writing.front();
        assert(first.filesTotal == 6);
        assert(first.bytesTotal == preview.bytes);
        assert(first.filesDone == 4);
        assert(first.bytesDone == preview.bytes - missingBytes);
        assert(first.filesAlreadyPresent == 4);
        assert(first.bytesAlreadyPresent == preview.bytes - missingBytes);

        const RestoreProgress &last = writing.back();
        assert(last.filesDone == last.filesTotal && last.bytesDone == last.bytesTotal);
        for (std::size_t i = 1; i < writing.size(); ++i) {
            assert(writing[i].filesDone >= writing[i - 1].filesDone);
            assert(writing[i].bytesDone >= writing[i - 1].bytesDone);
            assert(writing[i].bytesDone <= writing[i].bytesTotal);
        }
        std::cout << "resume-progress: a re-run restore starts its progress at what is already on the drive, "
                     "against the whole backup OK\n";
    }

    // ---- #373: damage that keeps a file's size and mtime is found and written over ----
    // What a bad sector or a stick pulled mid-write leaves. Looked at by
    // size and mtime alone, a restore called it up to date.
    {
        Fixture f("damaged-same-stat");
        const fs::path anlz = fs::path("PIONEER") / "USBANLZ" / "P001" / "0001" / "ANLZ0000.DAT";
        writeFile(f.stick / anlz, pseudoRandom(5'000, 7), 1'700'000'006);
        writeFile(f.stick / "Contents" / "long.mp3", pseudoRandom(3'000'000, 8), 1'700'000'007);
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        assert(RestoreStickBackup::execute(f.restore).status == RestoreSummary::Status::Restored);
        const auto whole = snapshot(f.target);
        const auto damage = [&f](const fs::path &relative, std::streamoff at) {
            const fs::path path = f.target / relative;
            const auto mtime = fs::last_write_time(path);
            const auto size = fs::file_size(path);
            {
                std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
                file.seekg(at);
                const char was = static_cast<char>(file.get());
                file.seekp(at);
                file.put(static_cast<char>(was ^ 0x40));
                assert(file.good());
            }
            fs::last_write_time(path, mtime);
            assert(fs::file_size(path) == size && fs::last_write_time(path) == mtime);
        };

        // One bar from the first file read to the last one written: never
        // back, never standing still while files are written, full at the end.
        const auto barOnlyMovesForward = [](const std::vector<RestoreProgress> &comparing,
                                            const std::vector<RestoreProgress> &writing) {
            std::vector<RestoreProgress> all = comparing;
            all.insert(all.end(), writing.begin(), writing.end());
            for (std::size_t i = 1; i < all.size(); ++i) {
                assert(all[i].bytesTotal == all[0].bytesTotal && all[i].filesTotal == all[0].filesTotal);
                assert(all[i].bytesDone >= all[i - 1].bytesDone && "the bar never goes back");
                assert(all[i].filesDone >= all[i - 1].filesDone && "nor does the file count");
                assert(all[i].bytesDone <= all[i].bytesTotal && all[i].filesDone <= all[i].filesTotal);
            }
            assert(writing.front().bytesDone < writing.front().bytesTotal && "room is left for what is written");
            assert(writing.back().bytesDone == writing.back().bytesTotal);
            assert(writing.back().filesDone == writing.back().filesTotal);
        };

        // #407: with no reason to doubt the drive, a file that looks
        // unchanged is taken as the backup's and not read: the damage
        // stays. That is the price of a quick restore onto the same stick.
        damage(anlz, 4'999);
        const auto damagedOnce = snapshot(f.target);
        {
            std::size_t reads = 0;
            bool compared = false;
            RestoreOptions quick = f.restore;
            quick.targetReadFailsForTesting = [&reads](const fs::path &) {
                ++reads;
                return false;
            };
            quick.onProgress = [&compared](const RestoreProgress &p) {
                compared = compared || p.phase == RestoreProgress::Phase::Comparing;
            };
            RestoreSummary quickly = RestoreStickBackup::execute(quick);
            assert(quickly.status == RestoreSummary::Status::Restored);
            assert(reads == 0 && "no file that looks unchanged is read");
            assert(!compared && "and no comparing is shown");
            assert(quickly.filesRepaired == 0 && quickly.filesWritten == 0 && quickly.filesUnchanged == 8);
            assert(snapshot(f.target) == damagedOnce);

            // Asked for: every such file is read, and the damage found.
            quick.checkEveryFile = true;
            quickly = RestoreStickBackup::execute(quick);
            assert(quickly.status == RestoreSummary::Status::Restored);
            assert(reads == 8 && "every file that looked unchanged was read");
            assert(compared);
            assert(quickly.filesRepaired == 1 && quickly.filesWritten == 1 && quickly.filesUnchanged == 7);
            assert(snapshot(f.target) == whole);

            // The drive was seen failing to read: the same, without asking.
            damage(anlz, 4'999);
            reads = 0;
            compared = false;
            quick.checkEveryFile = false;
            quick.readErrorsSeen = true;
            quickly = RestoreStickBackup::execute(quick);
            assert(reads == 8 && compared);
            assert(quickly.filesRepaired == 1 && quickly.filesWritten == 1 && snapshot(f.target) == whole);

            // A file gone from the stick is simply written again; it is no
            // reason to doubt the drive, so nothing else is read.
            fs::remove(f.target / "Contents" / "long.mp3");
            reads = 0;
            compared = false;
            quick.readErrorsSeen = false;
            quickly = RestoreStickBackup::execute(quick);
            assert(quickly.status == RestoreSummary::Status::Restored);
            assert(reads == 0 && "a missing file is no stat error");
            assert(!compared);
            assert(quickly.filesRepaired == 0 && quickly.filesWritten == 1 && quickly.filesUnchanged == 7);
            assert(snapshot(f.target) == whole);
        }
        std::cout << "case damaged-same-stat: a quick restore reads no unchanged file; asked or after read errors, all (#407) OK\n";

        // The rest of this case checks every file, as #373 did always.
        f.restore.checkEveryFile = true;
        damage(anlz, 4'999);
        assert(snapshot(f.target) != whole);
        RestoreSummary summary = RestoreStickBackup::execute(f.restore);
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(snapshot(f.target) == whole && "the damaged analysis file is the backup's again");
        assert(summary.filesRepaired == 1 && summary.filesWritten == 1 && summary.filesUnchanged == 7);
        assert(repairedSentence(summary) == "1 file already on the drive did not match the backup and was replaced.");

        // The catalog and a file hashed in pieces; the bar is one bar.
        damage(fs::path("PIONEER") / "rekordbox" / "export.pdb", 0);
        damage(fs::path("Contents") / "long.mp3", 2'500'000);
        std::vector<RestoreProgress> comparing;
        std::vector<RestoreProgress> writing;
        RestoreOptions options = f.restore;
        options.onProgress = [&](const RestoreProgress &p) {
            if (p.phase == RestoreProgress::Phase::Comparing) {
                assert(writing.empty());
                comparing.push_back(p);
            } else if (p.phase == RestoreProgress::Phase::Writing || p.phase == RestoreProgress::Phase::Flushing) {
                writing.push_back(p);
            }
        };
        summary = RestoreStickBackup::execute(options);
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(snapshot(f.target) == whole);
        assert(summary.filesRepaired == 2 && summary.filesWritten == 2 && summary.filesUnchanged == 6);
        assert(repairedSentence(summary) == "2 files already on the drive did not match the backup and were replaced.");
        RestoreSummary copy = summary;
        copy.isCopy = true;
        assert(repairedSentence(copy) == "2 files already on the drive did not match the source stick and were replaced.");
        copy.filesRepaired = 1;
        assert(repairedSentence(copy) == "1 file already on the drive did not match the source stick and was replaced.");
        assert(!comparing.empty() && !writing.empty());
        assert(comparing.front().bytesDone == 0);
        assert(writing.front().filesAlreadyPresent == 6);
        barOnlyMovesForward(comparing, writing);
        // By bytes within the one long file, not file by file.
        const auto within = std::count_if(comparing.begin(), comparing.end(), [](const RestoreProgress &p) {
            return p.currentFile == "Contents/long.mp3" && p.bytesMoved > 0;
        });
        assert(within >= 3 && "a long file moves the bar while it is read");
        // Nothing was planned to be written, so the time left is known.
        assert(comparing.front().bytesLeft == comparing.front().bytesTotal);
        assert(writing.front().bytesMoved == 0 && writing.front().bytesLeft == 3'000'000 + 4096);
        assert(writing.back().bytesLeft == 0);

        // A page in the middle of a database: its header, and so its
        // fingerprint, are as they were.
        const fs::path db = fs::path("Engine Library") / "Database2" / "m.db";
        // A file missing beside it: the bar goes on over both.
        damage(db, static_cast<std::streamoff>(fs::file_size(f.target / db)) - 1);
        comparing.clear();
        writing.clear();
        summary = RestoreStickBackup::execute(options);
        barOnlyMovesForward(comparing, writing);
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(snapshot(f.target) == whole);
        assert(summary.filesRepaired == 1 && summary.filesWritten == 1);
        // And with a file to write beside it, which is known beforehand.
        damage(db, static_cast<std::streamoff>(fs::file_size(f.target / db)) - 1);
        fs::remove(f.target / "Contents" / "a.mp3");
        comparing.clear();
        writing.clear();
        summary = RestoreStickBackup::execute(options);
        assert(summary.filesRepaired == 1 && summary.filesWritten == 2 && snapshot(f.target) == whole);
        barOnlyMovesForward(comparing, writing);
        assert(!comparing.front().bytesLeft && "how long the writing takes is not known from reading");

        // Bytes the drive does not give back: written again, and said for
        // what it is, not as a file that differed.
        comparing.clear();
        writing.clear();
        options.targetReadFailsForTesting = [&](const fs::path &path) { return path == f.target / anlz; };
        damage(fs::path("Contents") / "a.mp3", 5);
        summary = RestoreStickBackup::execute(options);
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(summary.filesUnreadable == 1 && summary.filesRepaired == 1 && summary.filesWritten == 2);
        assert(repairedSentence(summary) == "1 file already on the drive did not match the backup and was replaced. "
                                            "1 file on the drive could not be read and was written again. The drive may "
                                            "be failing.");
        assert(snapshot(f.target) == whole);
        barOnlyMovesForward(comparing, writing);

        // Cancelled while comparing: nothing is written, and it says so.
        damage(anlz, 0);
        const auto damaged = snapshot(f.target);
        CancellationToken cancel;
        options = f.restore;
        options.cancel = cancel;
        options.onProgress = [&](const RestoreProgress &p) {
            if (p.phase == RestoreProgress::Phase::Comparing) {
                cancel.cancel();
            }
        };
        summary = RestoreStickBackup::execute(options);
        assert(summary.status == RestoreSummary::Status::Cancelled);
        assert(summary.message == "cancelled; nothing was changed");
        assert(summary.stickUntouched && "stopped while comparing: the stick is as it was");
        assert(snapshot(f.target) == damaged);

        // Pulled while comparing: the drive is named, not its files.
        const fs::path away = f.root / "away";
        options = f.restore;
        options.onProgress = [&](const RestoreProgress &p) {
            if (p.phase == RestoreProgress::Phase::Comparing && p.filesDone == 1 && fs::exists(f.target)) {
                fs::rename(f.target, away);
            }
        };
        if (std::getenv("SEABASS_LOOPBACK_MOUNT") == nullptr) {
            summary = RestoreStickBackup::execute(options);
            assert(summary.status == RestoreSummary::Status::Failed && summary.driveRemoved);
            assert(summary.filesWritten == 0 && summary.writeErrors.empty());
            assert(summary.message.find("before anything was written") != std::string::npos);
            assert(summary.stickUntouched && "pulled while comparing: the stick is as it was");
        }
        std::cout << "case damaged-same-stat (damage under an unchanged size and mtime is written over) OK\n";
    }

    // ---- A database that changed within the mtime window and kept its size is still restored ----
    // SQLite reuses pages, FAT keeps 2 s mtimes: size + mtime cannot tell
    // "one commit later" apart. The manifest's DbSetFingerprint can.
    {
        Fixture f("db-same-second");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        assert(RestoreStickBackup::execute(f.restore).status == RestoreSummary::Status::Restored);
        appendEngineDbRow(f.stick / "Engine Library" / "Database2" / "m.db", "Contents/b.mp3");
        const fs::path stickDb = f.stick / "Engine Library" / "Database2" / "m.db";
        const fs::path targetDb = f.target / "Engine Library" / "Database2" / "m.db";
        assert(fs::file_size(stickDb) == fs::file_size(targetDb));
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        RestorePreview preview = RestoreStickBackup::preview(f.restore);
        assert(preview.filesToWrite == 1);
        RestoreSummary summary = RestoreStickBackup::execute(f.restore);
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(summary.filesWritten == 1);
        assert(readFile(targetDb) == readFile(stickDb));
        // And once in sync, the fingerprint agrees: nothing to write.
        assert(RestoreStickBackup::preview(f.restore).filesToWrite == 0);
        std::cout << "db-same-second: database rewritten on fingerprint change OK\n";
    }

    // ---- Overlay vs exact ----
    {
        Fixture f("modes");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        assert(RestoreStickBackup::execute(f.restore).status == RestoreSummary::Status::Restored);
        writeFile(f.target / "Contents" / "a.mp3", "tampered", 1'700'500'000);
        fs::remove(f.target / "empty.txt");
        writeFile(f.target / "Contents" / "extra.mp3", pseudoRandom(1000, 9), 1'700'500'001);
        fs::create_directories(f.target / "Extra Dir");

        RestorePreview preview = RestoreStickBackup::preview(f.restore);
        assert(preview.filesToWrite == 2 && preview.extras == 2 && preview.targetHasEngineLibrary);

        RestoreSummary overlay = RestoreStickBackup::execute(f.restore);
        assert(overlay.status == RestoreSummary::Status::Restored);
        assert(overlay.filesWritten == 2 && overlay.extrasRemoved == 0);
        assert(readFile(f.target / "Contents" / "a.mp3") == readFile(f.stick / "Contents" / "a.mp3"));
        assert(fs::exists(f.target / "Contents" / "extra.mp3") && fs::exists(f.target / "Extra Dir"));

        RestoreOptions exact = f.restore;
        exact.exact = true;
        RestoreSummary mirrored = RestoreStickBackup::execute(exact);
        assert(mirrored.status == RestoreSummary::Status::Restored);
        assert(mirrored.filesWritten == 0 && mirrored.extrasRemoved == 2);
        assert(!fs::exists(f.target / "Contents" / "extra.mp3") && !fs::exists(f.target / "Extra Dir"));
        assert(snapshot(f.target) == snapshot(f.stick));
        std::cout << "case 4 (overlay keeps extras and repairs differences; exact removes extras) OK\n";
    }

    // ---- The rekordbox record's companion goes with the record (#368, #476) ----
    // An overlay restore keeps what the backup lacks, but not the record
    // or its companion: they speak of the libraries the restore just
    // replaced. A backup that holds a companion brings back its own.
    {
        Fixture f("record-companion");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        const fs::path companion = f.target / "Seabass" / "rekordbox-baseline-more.tsv.gz";
        const fs::path record = f.target / "Seabass" / "rekordbox-baseline.tsv.gz";
        writeFile(companion, "the companion of a later save", 1'700'600'000);
        writeFile(record, "a record of a later save", 1'700'600'000);
        const fs::path tagLists = f.target / "Seabass" / "engine-my-tags.tsv";
        writeFile(tagLists, "the My Tags' playlists of a later m.db", 1'700'600'000);
        writeFile(f.target / "Contents" / "extra.mp3", pseudoRandom(1000, 9), 1'700'600'001);
        RestoreSummary overlay = RestoreStickBackup::execute(f.restore);
        assert(overlay.status == RestoreSummary::Status::Restored && overlay.warnings.empty());
        assert(!fs::exists(companion) && "the backup has no companion: the restore takes the stick's away");
        assert(fs::exists(f.target / "Contents" / "extra.mp3") && "every other extra stays in an overlay");
        assert(!fs::exists(record) && "the record the backup lacks goes with it (#476)");
        assert(!fs::exists(tagLists) && "and the list of an Engine library that is replaced (#369)");

        // A backup that holds a companion: its copy is what the stick has after.
        writeFile(f.stick / "Seabass" / "rekordbox-baseline-more.tsv.gz", "the backup's companion", 1'700'000'010);
        Fixture g("record-companion-held");
        g.stick = f.stick;
        g.backup.stickRoot = f.stick;
        assert(BackupStick::execute(g.backup).status == BackupOutcomeStatus::Complete);
        const fs::path heldCompanion = g.target / "Seabass" / "rekordbox-baseline-more.tsv.gz";
        writeFile(heldCompanion, "a later companion", 1'700'600'000);
        assert(RestoreStickBackup::execute(g.restore).status == RestoreSummary::Status::Restored);
        assert(readFile(heldCompanion) == "the backup's companion");
        std::cout << "case 4b (an overlay restore takes away a record and companion the backup lacks, keeps a companion it holds) OK\n";
    }

    // ---- Exact keeps what it cannot tell from a backup file (#232) ----
    // An error when asking the drive whether an extra is the restored file
    // under another spelling is no "two files": the extra stays, and the
    // summary says so.
    {
        Fixture f("cannot-tell");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        assert(RestoreStickBackup::execute(f.restore).status == RestoreSummary::Status::Restored);
        writeFile(f.target / "case-probe", "", 1'600'000'000);
        const bool foldsCase = fs::exists(f.target / "CASE-PROBE");
        fs::remove(f.target / "case-probe");
        const fs::path extra = f.target / "Contents" / "extra.mp3";
        // A second spelling of the backup's a.mp3 exists only where the
        // filesystem keeps the two apart; elsewhere it would be a.mp3 itself.
        const fs::path variant = f.target / "Contents" / "A.mp3";
        const fs::path inFolder = f.target / "Contents" / "extra folder" / "kept.mp3";  // its folder stays too, quietly
        writeFile(extra, pseudoRandom(1000, 9), 1'700'500'001);
        writeFile(inFolder, pseudoRandom(1000, 11), 1'700'500'003);
        if (!foldsCase) {
            writeFile(variant, pseudoRandom(1000, 10), 1'700'500'002);
        }
        seabass::application::restoreLookFailsForTesting = [&](const fs::path &path) {
            return path == extra || path == variant || path == inFolder;
        };
        RestoreOptions exact = f.restore;
        exact.exact = true;
        const RestoreSummary summary = RestoreStickBackup::execute(exact);
        seabass::application::restoreLookFailsForTesting = nullptr;
        assert(summary.status == RestoreSummary::Status::RestoredWithProblems);
        assert(summary.extrasRemoved == 0);
        assert(fs::exists(extra) && fs::exists(inFolder));
        assert(foldsCase || fs::exists(variant));
        const auto warns = [&](const std::string &name) {
            return std::any_of(summary.warnings.begin(), summary.warnings.end(), [&](const std::string &w) {
                return w.find(name) != std::string::npos && w.find("could not tell") != std::string::npos;
            });
        };
        assert(warns("Contents/extra.mp3") && warns("Contents/extra folder/kept.mp3"));
        assert(foldsCase || warns("Contents/A.mp3"));
        assert(std::none_of(summary.warnings.begin(), summary.warnings.end(), [](const std::string &w) {
            return w.find("could not remove") != std::string::npos;
        }));
        std::cout << "exact keeps an extra it cannot tell from a backup file OK\n";
    }

    // ---- Library check plumbing and problem reporting ----
    {
        Fixture f("check");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        f.restore.libraryCheck = [](const fs::path &) { return std::optional<std::vector<std::string>>{{"Contents/missing.mp3"}}; };
        RestoreSummary summary = RestoreStickBackup::execute(f.restore);
        assert(summary.status == RestoreSummary::Status::RestoredWithProblems);
        assert(summary.missingTrackPaths && summary.missingTrackPaths->size() == 1);
        // A check that throws a whole message: the warning is exactly it.
        Fixture g("check-message");
        assert(BackupStick::execute(g.backup).status == BackupOutcomeStatus::Complete);
        g.restore.libraryCheck = [](const fs::path &) -> std::optional<std::vector<std::string>> {
            throw seabass::application::LibraryCheckMessage("Whole message for the user.");
        };
        RestoreSummary messaged = RestoreStickBackup::execute(g.restore);
        assert(messaged.warnings.size() == 1 && messaged.warnings.front() == "Whole message for the user.");
        std::cout << "case 5 (post-restore library check result surfaces as a problem) OK\n";
    }

    // ---- Adversarial archive: bad names rejected, nothing escapes the target ----
    {
        Fixture f("adversarial");
        std::string good = "harmless", evil = "should never land";
        fs::create_directories(f.archive.parent_path());
        {
            PosixArchiveFile file(f.archive, PosixArchiveFile::OpenMode::ReadWrite);
            Zip64Writer writer(file, {});
            BackupManifest manifest;
            manifest.stickLabel = "EVIL";
            manifest.createdAtUnix = 1'757'000'000;
            for (auto [name, content] : {std::pair{"ok/good.txt", good}, std::pair{"../evil.txt", evil}, std::pair{"/abs.txt", evil}}) {
                seabass::infrastructure::hashing::Sha256Digest sha;
                CentralEntry e = writer.addFileFromMemory(name, 1'700'000'000, zip::bytesOf(content), &sha);
                manifest.rows.push_back({ManifestRow::Kind::File, name, e.size, e.mtimeUnix, sha, "", e.crc32});
            }
            writer.finish(manifest.serialize(), std::string(ManifestEntryName), manifest.createdAtUnix);
            file.barrier();
        }
        RestorePreview preview = RestoreStickBackup::preview(f.restore);
        assert(preview.rejected.size() == 2 && preview.filesToWrite == 1);
        RestoreSummary summary = RestoreStickBackup::execute(f.restore);
        assert(summary.status == RestoreSummary::Status::RestoredWithProblems);
        assert(summary.rejected.size() == 2 && summary.filesWritten == 1);
        assert(readFile(f.target / "ok" / "good.txt") == good);
        assert(!fs::exists(f.target.parent_path() / "evil.txt") && !fs::exists(f.target / "evil.txt") && !fs::exists("/abs.txt"));
        std::cout << "case 6 (traversal and absolute names rejected and reported; the good entry restored) OK\n";
    }

    // ---- #407: a file found damaged whose rewrite fails still counts ----
    // The restore controller notes a read error from these counts; a file
    // found bad must not drop out of them because writing it failed too.
    {
        Fixture f("damaged-not-rewritten");
        const fs::path anlz = fs::path("PIONEER") / "USBANLZ" / "P001" / "0001" / "ANLZ0000.DAT";
        writeFile(f.stick / anlz, pseudoRandom(5'000, 9), 1'700'000'006);
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        assert(RestoreStickBackup::execute(f.restore).status == RestoreSummary::Status::Restored);
        // The stick's copy: damaged, same size and mtime.
        const fs::path onTarget = f.target / anlz;
        const auto mtime = fs::last_write_time(onTarget);
        {
            std::fstream file(onTarget, std::ios::binary | std::ios::in | std::ios::out);
            file.seekg(100);
            const char was = static_cast<char>(file.get());
            file.seekp(100);
            file.put(static_cast<char>(was ^ 0x40));
            assert(file.good());
        }
        fs::last_write_time(onTarget, mtime);
        // The backup's copy: damaged too, so writing it fails its checksum.
        {
            PosixArchiveFile file(f.archive, PosixArchiveFile::OpenMode::ReadWrite);
            Zip64Reader reader = Zip64Reader::open(file);
            const std::uint64_t at = reader.dataOffset(*reader.findEntry("PIONEER/USBANLZ/P001/0001/ANLZ0000.DAT")) + 2000;
            std::string bytes = readFile(f.archive);
            bytes[static_cast<std::size_t>(at)] ^= 0x01;
            std::ofstream(f.archive, std::ios::binary) << bytes;
        }
        RestoreOptions checking = f.restore;
        checking.checkEveryFile = true;
        const RestoreSummary summary = RestoreStickBackup::execute(checking);
        assert(summary.writeErrors.size() == 1 && summary.writeErrors[0].find("ANLZ0000.DAT") != std::string::npos);
        assert(summary.filesRepaired == 0 && summary.filesUnreadable == 0);
        assert(summary.filesFoundBadNotWritten == 1 && "found bad, not written: still counted");
        std::cout << "case damaged-not-rewritten: a damaged file whose rewrite fails is still counted (#407) OK\n";
    }

    // ---- Damaged data is never written ----
    {
        Fixture f("damaged");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        {
            PosixArchiveFile file(f.archive, PosixArchiveFile::OpenMode::ReadWrite);
            Zip64Reader reader = Zip64Reader::open(file);
            std::size_t victim = *reader.findEntry("Contents/a.mp3");
            std::uint64_t at = reader.dataOffset(victim) + 1000;
            std::vector<std::byte> one(1);
            file.readAt(at, one);
            // No writeAt on purpose -- rewrite the file with one flipped byte.
            std::string bytes = readFile(f.archive);
            bytes[static_cast<std::size_t>(at)] ^= 0x01;
            std::ofstream(f.archive, std::ios::binary) << bytes;
        }
        std::vector<RestoreProgress> writing;
        f.restore.onProgress = [&](const RestoreProgress &p) {
            if (p.phase == RestoreProgress::Phase::Writing || p.phase == RestoreProgress::Phase::Flushing) {
                writing.push_back(p);
            }
        };
        RestoreSummary summary = RestoreStickBackup::execute(f.restore);
        assert(summary.status == RestoreSummary::Status::RestoredWithProblems);
        assert(summary.writeErrors.size() == 1 && summary.writeErrors[0].find("Contents/a.mp3") != std::string::npos);
        // The failed file is one the restore is past: the bar still ends
        // full, rather than short by the size of the file that failed.
        assert(!writing.empty());
        assert(writing.back().filesDone == writing.back().filesTotal);
        assert(writing.back().bytesDone == writing.back().bytesTotal);
        assert(!fs::exists(f.target / "Contents" / "a.mp3"));
        assert(fs::exists(f.target / "Contents" / "Sub" / "b.mp3"));
        assert(tempFilesUnder(f.target) == 0);
        std::cout << "case 7 (a damaged entry is reported and not written; the rest is) OK\n";
    }

    // ---- A file already on the drive: a read-only one is replaced, a damaged entry leaves it alone (#386) ----
    {
        Fixture f("replace-existing");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        const std::string wanted = readFile(f.stick / "Contents" / "a.mp3");
        // A read-only file with other content, as an older restore or a person left it.
        fs::create_directories(f.target / "Contents");
        writeFile(f.target / "Contents" / "a.mp3", "an older, shorter version", 1'600'000'000);
        std::error_code ec;
        fs::permissions(f.target / "Contents" / "a.mp3", fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read,
                        fs::perm_options::replace, ec);
        RestoreSummary summary = RestoreStickBackup::execute(f.restore);
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(readFile(f.target / "Contents" / "a.mp3") == wanted && "a read-only file is replaced, not refused");
        assert(tempFilesUnder(f.target) == 0);

        // The same file, now with the backup's entry damaged: the old file stays, and the entry is reported.
        fs::remove_all(f.target);
        fs::create_directories(f.target / "Contents");
        const std::string older = "the version that was on the drive before";
        writeFile(f.target / "Contents" / "a.mp3", older, 1'600'000'000);
        {
            PosixArchiveFile file(f.archive, PosixArchiveFile::OpenMode::ReadWrite);
            Zip64Reader reader = Zip64Reader::open(file);
            const std::size_t victim = *reader.findEntry("Contents/a.mp3");
            const std::uint64_t at = reader.dataOffset(victim) + 1000;
            std::string bytes = readFile(f.archive);
            bytes[static_cast<std::size_t>(at)] ^= 0x01;
            std::ofstream(f.archive, std::ios::binary) << bytes;
        }
        summary = RestoreStickBackup::execute(f.restore);
        assert(summary.status == RestoreSummary::Status::RestoredWithProblems);
        assert(summary.writeErrors.size() == 1 && summary.writeErrors[0].find("Contents/a.mp3") != std::string::npos);
        assert(readFile(f.target / "Contents" / "a.mp3") == older && "a damaged entry leaves the file on the drive as it was");
        assert(tempFilesUnder(f.target) == 0);
        std::cout << "case replace-existing (read-only file replaced; damaged entry leaves the old file) OK\n";
    }

    // ---- An entry past the threaded-hash threshold (1 MiB) restores, and
    // its damaged twin is caught: the CRC and SHA-256 run on a second thread
    // for it, the other cases' entries all hash inline ----
    {
        Fixture f("big-entry");
        const std::string big = pseudoRandom(1'500'000, 7);
        writeFile(f.stick / "Contents" / "big.bin", big, 1'700'000'005);
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        RestoreSummary summary = RestoreStickBackup::execute(f.restore);
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(readFile(f.target / "Contents" / "big.bin") == big);
        assert(tempFilesUnder(f.target) == 0);

        // The same entry with one archive byte flipped, deep in its data.
        fs::remove_all(f.target);
        fs::create_directories(f.target);
        std::uint64_t at = 0;
        {
            PosixArchiveFile file(f.archive, PosixArchiveFile::OpenMode::ReadOnly);
            Zip64Reader reader = Zip64Reader::open(file);
            at = reader.dataOffset(*reader.findEntry("Contents/big.bin")) + 1'200'000;
        }
        std::string bytes = readFile(f.archive);
        bytes[static_cast<std::size_t>(at)] ^= 0x01;
        std::ofstream(f.archive, std::ios::binary) << bytes;
        summary = RestoreStickBackup::execute(f.restore);
        assert(summary.status == RestoreSummary::Status::RestoredWithProblems);
        assert(summary.writeErrors.size() == 1 && summary.writeErrors[0].find("Contents/big.bin") != std::string::npos);
        assert(summary.writeErrors[0].find("checksum mismatch") != std::string::npos);
        assert(!fs::exists(f.target / "Contents" / "big.bin"));
        assert(fs::exists(f.target / "Contents" / "Sub" / "b.mp3"));
        assert(tempFilesUnder(f.target) == 0);
        std::cout << "case big-entry (an entry of 1.5 MiB restores; flipped, it is reported damaged and not written) OK\n";
    }

    // ---- Cancel leaves no half-written file ----
    {
        Fixture f("cancel");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        f.restore.onProgress = [&](const RestoreProgress &p) {
            if (p.phase == RestoreProgress::Phase::Writing && p.filesDone == 2) {
                f.restore.cancel.cancel();
            }
        };
        RestoreSummary summary = RestoreStickBackup::execute(f.restore);
        assert(summary.status == RestoreSummary::Status::Cancelled);
        assert(summary.filesWritten == 2);
        assert(!summary.stickUntouched);
        assert(summary.writeErrors.empty() && "flushed: what was restored is complete");
        assert(tempFilesUnder(f.target) == 0);
        std::cout << "case 8 (cancelled restore: completed files intact, no temp files) OK\n";
    }

    // ---- The drive pulled part way ----
    // Stands in for a yanked stick: the target root stops being a
    // directory, so the next write fails with nowhere to go. The restore
    // stops there and says the drive went, and marks it so the GUI can
    // name the situation instead of a generic failure (#84).
    {
        Fixture f("drive-removed");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        bool pulled = false;
        f.restore.onProgress = [&](const RestoreProgress &p) {
            if (!pulled && p.phase == RestoreProgress::Phase::Writing && p.filesDone == 2) {
                pulled = true;
                fs::remove_all(f.target);
                std::ofstream(f.target) << "not a drive";
            }
        };
        RestoreSummary summary = RestoreStickBackup::execute(f.restore);
        assert(pulled);
        assert(summary.status == RestoreSummary::Status::Failed);
        assert(summary.driveRemoved);
        // Files whose flush did not come back (the drive is gone) are not told as complete, whatever the platform's flush says.
        assert(summary.message.find(" restored before the drive went; ") != std::string::npos);
        assert(summary.message.find("2 files were restored") == 0 || summary.message.find("not confirmed on the drive") != std::string::npos);
        assert(!summary.stickUntouched && "pulled while writing: the stick was touched");
        fs::remove(f.target);
        std::cout << "case drive-removed (a target gone mid-restore stops and is marked driveRemoved) OK\n";
    }

    // ---- Pulled while the first file is written: none counted as written, the stick touched all the same ----
    {
        Fixture f("drive-removed-first-file");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        bool pulled = false;
        f.restore.onProgress = [&](const RestoreProgress &p) {
            if (!pulled && p.phase == RestoreProgress::Phase::Writing && p.filesDone == 0) {
                pulled = true;
                fs::remove_all(f.target);
                std::ofstream(f.target) << "not a drive";
            }
        };
        RestoreSummary summary = RestoreStickBackup::execute(f.restore);
        assert(pulled);
        assert(summary.status == RestoreSummary::Status::Failed && summary.driveRemoved);
        assert(summary.filesWritten == 0);
        assert(!summary.stickUntouched && "the first file was on its way: not as it was");
        fs::remove(f.target);
        std::cout << "case drive-removed-first-file (not untouched) OK\n";
    }

    // ---- A compacted archive restores identically ----
    {
        Fixture f("compacted");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        writeFile(f.stick / "Contents" / "a.mp3", pseudoRandom(95'000, 5), 1'700'100'000);
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        CompactStickBackupOptions compact;
        compact.archivePath = f.archive;
        assert(CompactStickBackup::execute(compact).status == CompactionOutcome::Status::Compacted);
        assert(RestoreStickBackup::execute(f.restore).status == RestoreSummary::Status::Restored);
        assert(snapshot(f.target) == snapshot(f.stick));
        std::cout << "case 9 (restore from a compacted archive) OK\n";
    }

    // ---- A destination past Windows' MAX_PATH ----
    {
        // Five 40-character segments put the destination near 300
        // characters, past Windows' 260-character MAX_PATH, while every
        // individual component stays well under NAME_MAX so the same tree
        // is legal on Linux -- there this case simply exercises long names.
        //
        // Built as an archive rather than by backing up a real tree,
        // because walkStickTree cannot descend past MAX_PATH on Windows in
        // the first place, and this case is about the restore side.
        //
        // The stale temp file is what an interrupted restore leaves behind.
        // writeEntry used to remove it through the unprefixed path, which
        // on Windows fails past MAX_PATH *and reports success* in its
        // error_code, and then opened the survivor without truncating: the
        // entry was appended after the stale bytes, and because the CRC,
        // the SHA-256 and the byte count are all taken from the archive
        // stream rather than from the file on disk, every check passed and
        // the restore reported Restored. The assertion that catches it is
        // the byte comparison, not the status.
        //
        // Deliberately not a Fixture: Fixture's constructor and destructor
        // both call fs::remove_all, which never returns on a tree of this
        // shape, so a single interrupted run would leave a directory that
        // hangs every later run of this whole file. This case owns its
        // root and clears it deepest-first at both ends instead.
        const fs::path root = seabass::testing::scratchRoot() / "seabass_backup_restore_test_longpath";
        const fs::path archive = root / "Seabass Backups" / "STICK.zip";
        const fs::path target = fs::absolute(root / "target");
        removeTreeBestEffort(root);
        fs::create_directories(target);

        std::string deep = "Contents";
        for (char c = 'a'; c < 'f'; ++c) {
            deep += "/" + std::string(40, c);
        }
        const std::string entryName = deep + "/track.mp3";
        const std::string content = pseudoRandom(4096, 11);

        fs::create_directories(archive.parent_path());
        {
            PosixArchiveFile file(archive, PosixArchiveFile::OpenMode::ReadWrite);
            Zip64Writer writer(file, {});
            BackupManifest manifest;
            manifest.stickLabel = "LONG";
            manifest.createdAtUnix = 1'757'000'000;
            seabass::infrastructure::hashing::Sha256Digest sha;
            CentralEntry e = writer.addFileFromMemory(entryName, 1'700'000'000, zip::bytesOf(content), &sha);
            manifest.rows.push_back({ManifestRow::Kind::File, entryName, e.size, e.mtimeUnix, sha, "", e.crc32});
            writer.finish(manifest.serialize(), std::string(ManifestEntryName), manifest.createdAtUnix);
            file.barrier();
        }

        const fs::path destination = target / seabass::pathFromUtf8(entryName);
        assert(destination.native().size() > 260);
        std::error_code ec;
        fs::create_directories(longPathSafe(destination.parent_path()), ec);
        assert(!ec);

        fs::path temp = destination;
        temp += std::string(".seabass-restore-tmp");
        const std::string stale(777, 'X');
        writeLongPathFile(temp, stale);
        assert(readLongPathFile(temp) == stale);

        RestoreOptions restore;
        restore.archivePath = archive;
        restore.targetRoot = target;
        RestoreSummary summary = RestoreStickBackup::execute(restore);
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(summary.filesWritten == 1 && summary.writeErrors.empty());
        assert(readLongPathFile(destination) == content);
        assert(!fs::exists(longPathSafe(temp)));
        std::cout << "case 10 (destination past MAX_PATH: a leftover temp is replaced, not appended to) OK\n";

        // The same archive onto a stick that has none of its folders yet, with the target held as a stick
        // (#308): the restore makes the folder itself, level by level below the root. It gives the folder with
        // the long-path prefix on Windows and the root without; the rule spells both the same way.
        removeTreeBestEffort(target);  // std::filesystem::remove_all fails on this chain of folders past MAX_PATH on Windows
        fs::create_directories(target);
        RestoreOptions onStick;
        onStick.archivePath = archive;
        onStick.targetRoot = target;
        onStick.targetIsStick = true;
        summary = RestoreStickBackup::execute(onStick);
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(summary.filesWritten == 1 && summary.writeErrors.empty());
        assert(readLongPathFile(destination) == content);
        std::cout << "case 10b (a deep folder is made on a target held as a stick) OK\n";
        removeTreeBestEffort(root);
    }

    // ---- A bulk-corrupted archive is refused outright, not ground through ----
    //
    // Reproduces a real failure: a 28 GiB "Full Stick Backup" whose central
    // directory parsed perfectly (names, sizes, mtimes are metadata,
    // written once, up front) while all but the last few entries' local
    // headers were, on disk, zero -- something outside this archive's own
    // write path zeroed roughly the first 28 of its 30 GiB sometime after
    // it was written; nothing in Zip64Writer/Reader, PosixArchiveFile, or
    // ArchiveUpdater's own verification was ever able to reproduce that
    // corruption directly, so this test reproduces its *symptom* (a
    // majority of entries whose local header is zero) rather than its
    // still-unknown cause. Before this fix, RestoreStickBackup could not
    // tell that apart from ordinary bad luck on a couple of files: it
    // created a directory for every one of thousands of planned entries,
    // then attempted and failed every one of them individually, and only
    // said so at the very end, past the point of taking the target stick
    // back -- see countUnreadableEntries's own comment.
    {
        Fixture f("bulk-corrupt");
        std::string good = "still readable";
        fs::create_directories(f.archive.parent_path());
        std::vector<std::string> corruptNames;
        {
            PosixArchiveFile file(f.archive, PosixArchiveFile::OpenMode::ReadWrite);
            Zip64Writer writer(file, {});
            BackupManifest manifest;
            manifest.stickLabel = "BULK";
            manifest.createdAtUnix = 1'757'100'000;
            for (int i = 0; i < 6; ++i) {
                std::string name = "Contents/track" + std::to_string(i) + ".mp3";
                std::string content = i == 5 ? good : pseudoRandom(2'000, static_cast<std::uint64_t>(i));
                seabass::infrastructure::hashing::Sha256Digest sha;
                CentralEntry e = writer.addFileFromMemory(name, 1'700'000'000 + i, zip::bytesOf(content), &sha);
                manifest.rows.push_back({ManifestRow::Kind::File, name, e.size, e.mtimeUnix, sha, "", e.crc32});
                if (i != 5) {
                    corruptNames.push_back(name);
                }
            }
            writer.finish(manifest.serialize(), std::string(ManifestEntryName), manifest.createdAtUnix);
            file.barrier();
        }
        // Zero every local header but the last entry's, in place -- exactly
        // the shape the real archive was found in: a structurally valid
        // central directory, and no local header behind most of it.
        {
            PosixArchiveFile file(f.archive, PosixArchiveFile::OpenMode::ReadWrite);
            Zip64Reader reader = Zip64Reader::open(file);
            std::string bytes = readFile(f.archive);
            for (const std::string &name : corruptNames) {
                std::uint64_t at = reader.entries()[*reader.findEntry(name)].localHeaderOffset;
                for (std::uint64_t b = at; b < at + 16; ++b) {
                    bytes[static_cast<std::size_t>(b)] = '\0';
                }
            }
            std::ofstream(f.archive, std::ios::binary) << bytes;
        }

        RestorePreview preview = RestoreStickBackup::preview(f.restore);
        assert(preview.error.empty());
        assert(preview.unreadableEntries == corruptNames.size());  // 5 of 6: majority

        RestoreSummary summary = RestoreStickBackup::execute(f.restore);
        assert(summary.status == RestoreSummary::Status::Failed);
        assert(summary.message.find("damaged") != std::string::npos);
        // 5 corrupted files of 7 archive entries -- the 6 files plus the
        // manifest itself, which countUnreadableEntries also scans (it was
        // never corrupted, so it does not add to the count, but it does
        // count towards the total).
        assert(summary.message.find("5 of 7") != std::string::npos);
        // Refused before touching the target at all -- not "created
        // thousands of directories, then failed every file individually".
        assert(summary.directoriesCreated == 0 && summary.filesWritten == 0 && summary.writeErrors.empty());
        assert(!fs::exists(f.target / "Contents"));
        std::cout << "case 11 (bulk-corrupted archive: refused up front, target untouched) OK\n";
    }

    // ---- A single corrupted entry among many is still just one problem ----
    //
    // The other side of case 11's threshold: below a majority, this is the
    // ordinary "one bad file" case (already covered content-wise by case
    // 7's flipped byte), confirming unreadableEntries reports it without
    // execute() refusing the whole restore over it.
    {
        Fixture f("one-corrupt");
        fs::create_directories(f.archive.parent_path());
        std::vector<std::string> names;
        {
            PosixArchiveFile file(f.archive, PosixArchiveFile::OpenMode::ReadWrite);
            Zip64Writer writer(file, {});
            BackupManifest manifest;
            manifest.stickLabel = "ONE";
            manifest.createdAtUnix = 1'757'200'000;
            for (int i = 0; i < 6; ++i) {
                std::string name = "Contents/track" + std::to_string(i) + ".mp3";
                seabass::infrastructure::hashing::Sha256Digest sha;
                CentralEntry e = writer.addFileFromMemory(name, 1'700'000'000 + i, zip::bytesOf(pseudoRandom(2'000, static_cast<std::uint64_t>(i))), &sha);
                manifest.rows.push_back({ManifestRow::Kind::File, name, e.size, e.mtimeUnix, sha, "", e.crc32});
                names.push_back(name);
            }
            writer.finish(manifest.serialize(), std::string(ManifestEntryName), manifest.createdAtUnix);
            file.barrier();
        }
        {
            PosixArchiveFile file(f.archive, PosixArchiveFile::OpenMode::ReadWrite);
            Zip64Reader reader = Zip64Reader::open(file);
            std::string bytes = readFile(f.archive);
            std::uint64_t at = reader.entries()[*reader.findEntry(names[0])].localHeaderOffset;
            for (std::uint64_t b = at; b < at + 16; ++b) {
                bytes[static_cast<std::size_t>(b)] = '\0';
            }
            std::ofstream(f.archive, std::ios::binary) << bytes;
        }

        RestorePreview preview = RestoreStickBackup::preview(f.restore);
        assert(preview.unreadableEntries == 1);

        RestoreSummary summary = RestoreStickBackup::execute(f.restore);
        assert(summary.status == RestoreSummary::Status::RestoredWithProblems);
        assert(summary.filesWritten == 5);
        assert(summary.writeErrors.size() == 1 && summary.writeErrors[0].find(names[0]) != std::string::npos);
        for (std::size_t i = 1; i < names.size(); ++i) {
            assert(fs::exists(f.target / pathFromUtf8(names[i])));
        }
        std::cout << "case 12 (one corrupted entry among six: reported, the rest still restores) OK\n";
    }

    // ---- an emergency copy says so all the way to the restore ----
    {
        Fixture f("emergency-copy");
        f.backup.sourceReadOnly = true;
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        // Both the list and the preview carry it: the list badges it, the
        // preview's confirmation leads with it, and neither can read the
        // flag off anything but the archive.
        assert(RestoreStickBackup::describe(f.archive).sourceReadOnly);
        RestorePreview preview = RestoreStickBackup::preview(f.restore);
        assert(preview.error.empty());
        assert(preview.sourceReadOnly);
        std::cout << "case: an emergency copy is still marked when it is offered for restore OK\n";
    }

    // ---- Restoring a salvage backup ----------------------------------
    //
    // A backup taken off a stick that had already gone read-only holds
    // part of some files: what was readable before the device stopped.
    // Restoring one onto a FRESH stick should put that part back, since
    // part of a track beats none of it. Restoring it over a copy that is
    // whole must not.
    //
    // Four megabytes of a nine megabyte track written silently over the
    // nine is the outcome this whole feature exists to avoid, and a
    // restore reporting "Restored" afterwards is how it would happen.
    {
        Fixture f("salvage");
        BackupStickOptions salvage = f.backup;
        salvage.sourceReadOnly = true;
        salvage.readLimitForTesting = [](const std::string &path) -> std::optional<std::uint64_t> {
            if (path == "Contents/a.mp3") {
                return std::uint64_t{30'000};
            }
            return std::nullopt;
        };
        const BackupStickOutcome taken = BackupStick::execute(salvage);
        assert(taken.salvaged.size() == 1);
        const std::string wholeFile = readFile(f.stick / "Contents" / "a.mp3");

        // Onto an empty target: the readable part goes back, and the
        // restore says which file it is and how much of it there is.
        {
            RestoreSummary summary = RestoreStickBackup::execute(f.restore);
            assert(summary.status == RestoreSummary::Status::RestoredWithProblems
                   && "a restore that put back part of a file is not a clean Restored");
            assert(summary.partial.size() == 1);
            assert(summary.partial[0].path == "Contents/a.mp3");
            assert(summary.partial[0].bytesAvailable == 30'000);
            assert(summary.partial[0].originalSize == 90'000);
            assert(summary.partial[0].written && "on a fresh stick, part of the track beats none of it");
            assert(readFile(f.target / "Contents" / "a.mp3") == wholeFile.substr(0, 30'000));
            // The files beside it are whole and say nothing.
            assert(readFile(f.target / "Contents" / "Sub" / "b.mp3")
                   == readFile(f.stick / "Contents" / "Sub" / "b.mp3"));
        }

        // Now the dangerous one. The target already holds the whole
        // track -- the copy the DJ still has -- and the backup holds a
        // third of it.
        {
            writeFile(f.target / "Contents" / "a.mp3", wholeFile, 1'700'000'000);
            RestoreSummary summary = RestoreStickBackup::execute(f.restore);
            assert(summary.status == RestoreSummary::Status::RestoredWithProblems);
            assert(summary.partial.size() == 1);
            assert(!summary.partial[0].written && "the whole copy is left alone");
            assert(readFile(f.target / "Contents" / "a.mp3") == wholeFile
                   && "and it really is untouched, byte for byte");
        }
        std::cout << "case salvage-restore (part of a file goes back, but never over a whole copy) OK\n";
    }

    // The same for a database set, which is restored whole or not at
    // all. Over a whole copy of the main file, neither the part nor the
    // set's other members are written: a sidecar from the backup beside
    // the target's own main file is a database made of two moments.
    {
        Fixture f("salvage-db");
        const fs::path stickDb = f.stick / "Engine Library" / "Database2" / "m.db";
        writeFile(fs::path(stickDb).concat("-journal"), pseudoRandom(512, 9), 1'700'000'100);
        const std::string wholeDb = readFile(stickDb);
        BackupStickOptions salvage = f.backup;
        salvage.sourceReadOnly = true;
        salvage.readLimitForTesting = [](const std::string &path) -> std::optional<std::uint64_t> {
            if (path == "Engine Library/Database2/m.db") {
                return std::uint64_t{4096};
            }
            return std::nullopt;
        };
        const BackupStickOutcome taken = BackupStick::execute(salvage);
        assert(taken.salvaged.size() == 1 && taken.salvaged[0].path == "Engine Library/Database2/m.db");

        const fs::path targetDb = f.target / "Engine Library" / "Database2" / "m.db";
        const fs::path targetJournal = fs::path(targetDb).concat("-journal");
        {
            RestoreSummary summary = RestoreStickBackup::execute(f.restore);
            assert(summary.status == RestoreSummary::Status::RestoredWithProblems);
            assert(summary.partial.size() == 1 && summary.partial[0].written);
            assert(readFile(targetDb) == wholeDb.substr(0, 4096));
        }
        {
            writeFile(targetDb, wholeDb, 1'700'000'200);
            writeFile(targetJournal, "the target's own journal", 1'700'000'201);
            RestoreSummary summary = RestoreStickBackup::execute(f.restore);
            assert(summary.status == RestoreSummary::Status::RestoredWithProblems);
            assert(summary.partial.size() == 1 && !summary.partial[0].written);
            assert(readFile(targetDb) == wholeDb && "the whole database is left alone");
            assert(readFile(targetJournal) == "the target's own journal" && "and so is the rest of its set");
        }
        // Exact mode must not then remove the kept set's own sidecar as
        // an extra: the backup has no m.db-wal, the target's is part of
        // the database being kept.
        {
            const fs::path targetWal = fs::path(targetDb).concat("-wal");
            writeFile(targetWal, "the target's own wal", 1'700'000'202);
            RestoreOptions exact = f.restore;
            exact.exact = true;
            RestoreSummary summary = RestoreStickBackup::execute(exact);
            assert(summary.partial.size() == 1 && !summary.partial[0].written);
            assert(readFile(targetDb) == wholeDb);
            assert(fs::exists(targetWal) && readFile(targetWal) == "the target's own wal"
                   && "an exact restore leaves the kept database's -wal where it is");
        }
        std::cout << "case salvage-restore-db (a partial database never goes over a whole one, nor do its siblings) OK\n";
    }

    // The other way round: the backup holds the main database WHOLE and
    // only part of its journal. Holding the set back is still right, a
    // whole m.db from the backup beside the drive's own journal is two
    // moments of one database. Saying nothing about it was not: the held
    // main file is not partial, so it went in no list, and a restore
    // that never wrote the database reported filesUnchanged and
    // "Restored".
    {
        Fixture f("salvage-db-sidecar");
        const fs::path stickDb = f.stick / "Engine Library" / "Database2" / "m.db";
        const fs::path stickJournal = fs::path(stickDb).concat("-journal");
        const std::string wholeJournal = pseudoRandom(8192, 11);
        writeFile(stickJournal, wholeJournal, 1'700'000'100);
        const std::string wholeDb = readFile(stickDb);
        BackupStickOptions salvage = f.backup;
        salvage.sourceReadOnly = true;
        salvage.readLimitForTesting = [](const std::string &path) -> std::optional<std::uint64_t> {
            if (path == "Engine Library/Database2/m.db-journal") {
                return std::uint64_t{4096};
            }
            return std::nullopt;
        };
        const BackupStickOutcome taken = BackupStick::execute(salvage);
        assert(taken.salvaged.size() == 1 && taken.salvaged[0].path == "Engine Library/Database2/m.db-journal"
               && "the main database was read whole; only its journal is a part");

        const fs::path targetDb = f.target / "Engine Library" / "Database2" / "m.db";
        const fs::path targetJournal = fs::path(targetDb).concat("-journal");
        writeFile(targetDb, std::string(wholeDb.size(), 'x'), 1'700'000'200);
        writeFile(targetJournal, wholeJournal, 1'700'000'201);
        RestoreSummary summary = RestoreStickBackup::execute(f.restore);
        assert(summary.status == RestoreSummary::Status::RestoredWithProblems);
        assert(readFile(targetDb) == std::string(wholeDb.size(), 'x') && "the set is held: the drive's database stays");
        const bool named = std::any_of(summary.warnings.begin(), summary.warnings.end(), [](const std::string &w) {
            return w.find("Engine Library/Database2/m.db:") != std::string::npos && w.find("not written") != std::string::npos;
        });
        assert(named && "a whole file held back must be named, not left to filesUnchanged");
        std::cout << "case salvage-restore-db-sidecar (a whole database held back by a partial sidecar says so) OK\n";
    }

    std::cout << "all cases passed\n";

    // ---- A write-protected backup restores ----
    // A reference copy, a read-only share, a file marked read-only on
    // Windows: restoring only reads the archive, so none of that may stop
    // it. Preview and restore both opened it read-write before.
    {
        Fixture f("read-only-archive");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        const auto sizeBefore = fs::file_size(f.archive);
        const auto timeBefore = fs::last_write_time(f.archive);
        const auto protect = [](const fs::path &p, bool readOnly) {
            std::error_code ec;
            if (!fs::exists(p, ec)) return;
            fs::permissions(p, readOnly ? (fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read)
                                        : (fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read | fs::perms::others_read),
                            fs::perm_options::replace, ec);
        };
        protect(f.archive, true);
        protect(BackupStick::journalPathFor(f.archive), true);
        // The folder too, like a read-only share: the restore cannot create
        // its lock file there, and must still read the archive. The backup
        // left one behind, and an existing file stays openable in a
        // write-protected folder -- so it goes first, or the restore would
        // lock it and never take the path this case is about.
        const fs::path folder = f.archive.parent_path();
        std::error_code folderEc;
        fs::remove(seabass::infrastructure::stick_backup::journal::lockPathFor(f.archive), folderEc);
        assert(!fs::exists(seabass::infrastructure::stick_backup::journal::lockPathFor(f.archive)));
        fs::permissions(folder, fs::perms::owner_read | fs::perms::owner_exec | fs::perms::group_read | fs::perms::group_exec
                                    | fs::perms::others_read | fs::perms::others_exec,
                        fs::perm_options::replace, folderEc);
        // Windows maps this to the read-only attribute, which does not stop
        // files being created in a folder: say so rather than print a pass
        // for a path that did not run.
        bool folderEnforced = true;
        {
            const fs::path probe = folder / "probe.tmp";
            std::ofstream out(probe);
            if (out.is_open()) {
                folderEnforced = false;
                out.close();
                fs::remove(probe, folderEc);
            }
        }
        bool enforced = true;
        try {
            PosixArchiveFile probe(f.archive, PosixArchiveFile::OpenMode::ReadWrite);
            enforced = false;  // running as root: permissions do not bind
        } catch (const std::exception &) {
        }
        if (!enforced) {
            std::cout << "case read-only-archive SKIPPED (write protection not enforced for this user)\n";
        } else {
            RestorePreview preview = RestoreStickBackup::preview(f.restore);
            if (!preview.error.empty()) {
                std::cerr << "preview of a read-only archive: " << preview.error << "\n";
            }
            assert(preview.error.empty() && "a read-only backup previews");
            assert(preview.filesToWrite > 0);
            RestoreSummary summary = RestoreStickBackup::execute(f.restore);
            if (summary.status != RestoreSummary::Status::Restored) {
                std::cerr << "restore of a read-only archive: " << summary.message << "\n";
            }
            assert(summary.status == RestoreSummary::Status::Restored && "a read-only backup restores");
            assert(RestoreStickBackup::preview(f.restore).filesToWrite == 0);
            VerifyOutcome verified = BackupStick::verify(f.archive);
            assert(verified.error.empty() && verified.ok && "a read-only backup verifies");
            assert(fs::file_size(f.archive) == sizeBefore && fs::last_write_time(f.archive) == timeBefore);
            std::cout << (folderEnforced
                              ? "case read-only-archive (previews, restores and verifies with neither the file nor its folder writable) OK\n"
                              : "case read-only-archive (previews, restores and verifies a read-only file; folder protection not enforced here) OK\n");
        }
        fs::permissions(folder, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec
                                    | fs::perms::others_read | fs::perms::others_exec,
                        fs::perm_options::replace, folderEc);
        protect(f.archive, false);
        protect(BackupStick::journalPathFor(f.archive), false);
    }

    // ---- An unfinished update: preview reads past it, restore rolls it back ----
    // What a crash or a still-running backup leaves: a journal recording
    // the last good length, and bytes past it that do not form a valid
    // archive tail. Preview used to "recover" -- truncate -- without the
    // archive's lock, cutting a running backup short. It must not truncate,
    // and it must not refuse either: the restore is the one step that can
    // roll the update back, so a preview that refused left the backup
    // unrestorable from the app.
    {
        Fixture f("unfinished-update");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        const std::uint64_t goodLength = fs::file_size(f.archive);
        std::uint64_t eocd = 0;
        {
            PosixArchiveFile archive(f.archive, PosixArchiveFile::OpenMode::ReadOnly);
            eocd = Zip64Reader::open(archive).layout().endOfCentralDirectoryOffset;
        }
        {
            const fs::path journalPath = BackupStick::journalPathFor(f.archive);
            std::error_code ec;
            fs::remove(journalPath, ec);
            PosixArchiveFile journalFile(journalPath, PosixArchiveFile::OpenMode::ReadWrite);
            journal::write(journalFile, JournalRecord{goodLength, eocd});
        }
        {
            std::ofstream out(f.archive, std::ios::binary | std::ios::app);
            out << std::string(4096, 'x');
        }
        const std::uint64_t unfinishedLength = fs::file_size(f.archive);
        assert(unfinishedLength == goodLength + 4096);

        const StickBackupDescription listed = RestoreStickBackup::describe(f.archive);
        if (!listed.error.empty()) {
            std::cerr << "listing an unfinished update: " << listed.error << "\n";
        }
        assert(listed.error.empty() && "the backup list offers it rather than calling it unreadable");
        RestorePreview preview = RestoreStickBackup::preview(f.restore);
        if (!preview.error.empty()) {
            std::cerr << "preview of an unfinished update: " << preview.error << "\n";
        }
        assert(preview.error.empty() && "an unfinished update still previews, as its last complete generation");
        assert(preview.rollsBackUnfinishedUpdate && "and says the restore will roll it back");
        assert(preview.filesToWrite > 0);
        assert(fs::file_size(f.archive) == unfinishedLength && "preview must not truncate the archive");

        RestoreSummary summary = RestoreStickBackup::execute(f.restore);
        if (summary.status != RestoreSummary::Status::Restored) {
            std::cerr << "restore after an unfinished update: " << summary.message << "\n";
        }
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(fs::file_size(f.archive) == goodLength && "the restore rolled the unfinished update back");
        RestorePreview after = RestoreStickBackup::preview(f.restore);
        assert(after.error.empty() && !after.rollsBackUnfinishedUpdate && after.filesToWrite == 0);
        std::cout << "case unfinished-update (preview reads past it untouched, restore rolls back) OK\n";
    }


    // ---- A corrupt leftover journal is cleared by the restore ----
    // Nothing was appended, so there is nothing to roll back -- but left in
    // place, every preview after it re-checks the archive's tail.
    {
        Fixture f("stale-journal");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        const fs::path journalPath = BackupStick::journalPathFor(f.archive);
        const std::uint64_t length = fs::file_size(f.archive);
        {
            std::ofstream out(journalPath, std::ios::binary | std::ios::trunc);
            out << "not a journal record";
        }
        assert(RestoreStickBackup::preview(f.restore).error.empty());
        assert(fs::file_size(journalPath) > 0 && "preview leaves the journal alone");
        assert(RestoreStickBackup::execute(f.restore).status == RestoreSummary::Status::Restored);
        assert(fs::file_size(journalPath) == 0 && "the restore, holding the lock, cleared it");
        assert(fs::file_size(f.archive) == length && "and the archive itself was not touched");
        std::cout << "case stale-journal (a corrupt leftover journal is cleared, the archive untouched) OK\n";
    }


    // ---- A finished update's leftover journal is cleared too ----
    // A valid record whose update did in fact complete (the journal just
    // outlived it): checked thoroughly, not rolled back, then cleared.
    {
        Fixture f("finished-update-journal");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        const fs::path journalPath = BackupStick::journalPathFor(f.archive);
        const std::uint64_t length = fs::file_size(f.archive);
        {
            std::error_code ec;
            fs::remove(journalPath, ec);
            PosixArchiveFile journalFile(journalPath, PosixArchiveFile::OpenMode::ReadWrite);
            journal::write(journalFile, JournalRecord{0, 0});  // a first backup that finished
        }
        RestorePreview preview = RestoreStickBackup::preview(f.restore);
        assert(preview.error.empty() && !preview.rollsBackUnfinishedUpdate);
        assert(RestoreStickBackup::execute(f.restore).status == RestoreSummary::Status::Restored);
        assert(fs::file_size(journalPath) == 0 && "the finished update's journal was cleared");
        assert(fs::file_size(f.archive) == length && "and nothing was rolled back");
        std::cout << "case finished-update-journal (a finished update's journal is cleared, nothing rolled back) OK\n";
    }

    // ---- An update that opens but fails verification is still unfinished ----
    // The commit writes the new central directory, then verifies what it
    // appended; a failure there leaves an archive that opens from its end
    // beside a valid journal. Listing and preview must show the generation
    // the restore will actually roll back to, not the failed one.
    {
        Fixture f("failed-verification");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        const std::uint64_t firstLength = fs::file_size(f.archive);
        std::uint64_t firstEocd = 0;
        {
            PosixArchiveFile archive(f.archive, PosixArchiveFile::OpenMode::ReadOnly);
            firstEocd = Zip64Reader::open(archive).layout().endOfCentralDirectoryOffset;
        }
        writeFile(f.stick / "Contents" / "new.mp3", pseudoRandom(60'000, 9), 1'700'000'100);
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        assert(fs::file_size(f.archive) > firstLength);
        {
            const fs::path journalPath = BackupStick::journalPathFor(f.archive);
            std::error_code ec;
            fs::remove(journalPath, ec);
            PosixArchiveFile journalFile(journalPath, PosixArchiveFile::OpenMode::ReadWrite);
            journal::write(journalFile, JournalRecord{firstLength, firstEocd});
        }
        {
            // One flipped byte inside the appended data: the archive still
            // opens from its end, but the appended entries do not verify.
            std::fstream io(f.archive, std::ios::binary | std::ios::in | std::ios::out);
            io.seekg(static_cast<std::streamoff>(firstLength + 200));
            char byte = 0;
            io.read(&byte, 1);
            io.seekp(static_cast<std::streamoff>(firstLength + 200));
            byte = static_cast<char>(byte ^ 0x5a);
            io.write(&byte, 1);
        }
        {
            PosixArchiveFile archive(f.archive, PosixArchiveFile::OpenMode::ReadOnly);
            assert(Zip64Reader::tryOpen(archive).has_value() && "the test needs an archive that opens from its end");
            assert(!verifyArchiveTail(archive, firstLength) && "and whose appended data does not verify");
        }
        const std::uint64_t failedLength = fs::file_size(f.archive);
        assert(RestoreStickBackup::describe(f.archive).error.empty());
        RestorePreview preview = RestoreStickBackup::preview(f.restore);
        assert(preview.error.empty());
        assert(preview.rollsBackUnfinishedUpdate && "preview says the failed update will be rolled back");
        assert(fs::file_size(f.archive) == failedLength && "without touching the archive");
        RestoreSummary summary = RestoreStickBackup::execute(f.restore);
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(fs::file_size(f.archive) == firstLength && "the restore rolled back to the generation preview showed");
        std::cout << "case failed-verification (an update that opens but does not verify is shown and restored as rolled back) OK\n";
    }


    // ---- An unfinished update in a read-only archive file restores its settled generation ----
    // A zip with the read-only attribute in an ordinary folder: the lock is
    // taken, but the archive cannot be opened to roll back. The restore
    // reads the generation preview showed instead of failing.
    {
        Fixture f("read-only-file-unfinished");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        const std::uint64_t goodLength = fs::file_size(f.archive);
        std::uint64_t eocd = 0;
        {
            PosixArchiveFile archive(f.archive, PosixArchiveFile::OpenMode::ReadOnly);
            eocd = Zip64Reader::open(archive).layout().endOfCentralDirectoryOffset;
        }
        const fs::path journalPath = BackupStick::journalPathFor(f.archive);
        {
            std::error_code ec;
            fs::remove(journalPath, ec);
            PosixArchiveFile journalFile(journalPath, PosixArchiveFile::OpenMode::ReadWrite);
            journal::write(journalFile, JournalRecord{goodLength, eocd});
        }
        {
            std::ofstream out(f.archive, std::ios::binary | std::ios::app);
            out << std::string(4096, 'x');
        }
        const std::uint64_t tornLength = fs::file_size(f.archive);
        std::error_code ec;
        fs::permissions(f.archive, fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read,
                        fs::perm_options::replace, ec);
        bool enforced = true;
        try {
            PosixArchiveFile probe(f.archive, PosixArchiveFile::OpenMode::ReadWrite);
            enforced = false;
        } catch (const std::exception &) {
        }
        if (!enforced) {
            std::cout << "case read-only-file-unfinished SKIPPED (write protection not enforced for this user)\n";
        } else {
            const StickBackupDescription listed = RestoreStickBackup::describe(f.archive);
            assert(listed.error.empty() && listed.archiveBytes == goodLength && "listed at its settled size");
            RestorePreview preview = RestoreStickBackup::preview(f.restore);
            assert(preview.error.empty() && preview.rollsBackUnfinishedUpdate);
            RestoreSummary summary = RestoreStickBackup::execute(f.restore);
            if (summary.status != RestoreSummary::Status::Restored) {
                std::cerr << "restore of a read-only unfinished archive: " << summary.message << "\n";
            }
            assert(summary.status == RestoreSummary::Status::Restored && "restores the settled generation");
            assert(fs::file_size(f.archive) == tornLength && "rolled nothing back: it could not");
            assert(RestoreStickBackup::preview(f.restore).filesToWrite == 0);
            std::cout << "case read-only-file-unfinished (a write-protected archive restores its settled generation) OK\n";
        }
        fs::permissions(f.archive, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read | fs::perms::others_read,
                        fs::perm_options::replace, ec);
    }

    // ---- A lock that cannot be taken in a writable folder is reported ----
    // Only a folder nobody can write to may restore without the lock. A lock
    // file that cannot be opened (another account's, say) in a folder that is
    // writable must stop the restore, not let it run unlocked.
    {
        Fixture f("unopenable-lock");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        const fs::path lockPath = seabass::infrastructure::stick_backup::journal::lockPathFor(f.archive);
        {
            std::ofstream touch(lockPath, std::ios::app);
        }
        std::error_code ec;
        fs::permissions(lockPath, fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read,
                        fs::perm_options::replace, ec);
        bool enforced = true;
        {
            std::ofstream probe(lockPath, std::ios::app);
            enforced = !probe.is_open();
        }
        if (!enforced) {
            std::cout << "case unopenable-lock SKIPPED (write protection not enforced for this user)\n";
        } else {
            RestoreSummary summary = RestoreStickBackup::execute(f.restore);
            assert(summary.status == RestoreSummary::Status::Failed);
            assert(summary.message.find("could not lock the backup") != std::string::npos);
            std::cout << "case unopenable-lock (a lock that cannot be opened in a writable folder stops the restore) OK\n";
        }
        fs::permissions(lockPath, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read | fs::perms::others_read,
                        fs::perm_options::replace, ec);
    }


    // ---- Exact mode removes a letter-case variant only where it is a file of its own ----
    // On exFAT/FAT32 "Contents/ARTBAT/x.mp3" and "Contents/Artbat/x.mp3" are
    // one file: the restore writes the backup's copy into it, and a
    // case-sensitive extras list then deleted it as an extra. On a
    // case-sensitive filesystem (ext4, a local folder) they are two files,
    // and the variant is stale: keeping it made an exact restore not exact.
    // The filesystem decides, so the test expects whichever this one does.
    {
        Fixture f("case-variant-extra");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        writeFile(f.target / "case-probe", "", 1'600'000'000);
        const bool foldsCase = fs::exists(f.target / "CASE-PROBE");
        fs::remove(f.target / "case-probe");
        writeFile(f.target / "CONTENTS" / "SUB" / "B.MP3", "the old library's spelling", 1'600'000'000);
        writeFile(f.target / "Seabass" / "backups" / ".write.lock", "", 1'600'000'000);
        writeFile(f.target / "stray.txt", "really extra", 1'600'000'000);
        RestorePreview preview = RestoreStickBackup::preview(f.restore);
        assert(preview.error.empty());
        if (foldsCase) {
            assert(preview.extras == 1 && "only the real stray counts: not the case variant, not the lock's folders");
        } else {
            assert(preview.extras == 4 && "the stray, and the variant with its two folders: files of their own here");
        }
        RestoreOptions exact = f.restore;
        exact.exact = true;
        RestoreSummary summary = RestoreStickBackup::execute(exact);
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(fs::exists(f.target / "CONTENTS" / "SUB" / "B.MP3") == foldsCase
               && "kept where it is the restored file, removed where it is a stale file of its own");
        assert(!fs::exists(f.target / "stray.txt") && "a real extra is still removed");
        for (const std::string &warning : summary.warnings) {
            assert(warning.find("Seabass") == std::string::npos && "no failed removal of the lock's folders");
        }
        std::cout << "case case-variant-extra (a letter-case variant is removed only where the filesystem keeps it apart) OK\n";
    }


    // ---- Exact mode asks the filesystem before removing an extra ----
    // Folding names can only approximate what a filesystem treats as one name
    // (exFAT folds scripts path keys do not; macOS folds NFC and NFD). So an
    // extra is not removed when it is the very same file as one the backup
    // holds. A hard link is the same situation on any filesystem: two names,
    // one file.
    {
        Fixture f("same-file-extra");
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        const fs::path original = f.stick / "Contents" / "a.mp3";
        const fs::path onTarget = f.target / "Contents" / "a.mp3";
        fs::create_directories(onTarget.parent_path());
        fs::copy_file(original, onTarget, fs::copy_options::overwrite_existing);
        fs::last_write_time(onTarget, fs::last_write_time(original));
        const fs::path alias = f.target / "Contents" / "alias-of-a.mp3";
        std::error_code linkError;
        fs::create_hard_link(onTarget, alias, linkError);
        // "CONTENTS" here is meant to be a file of its own, distinct from
        // the real "Contents" folder above, colliding only in name -- the
        // whole point being that the restore must tell the two apart. On
        // a case-folding filesystem they are not distinct at all: "CONTENTS"
        // and "Contents" are the same directory entry, so there is no
        // separate file left to assert about. Confirmed directly on
        // Windows/NTFS: fs::exists(.../"CONTENTS") saw the real "Contents"
        // folder created a few lines up and never went false, in a scenario
        // this test cannot construct here rather than a real bug.
        const bool foldsCase = fs::exists(f.target / "cOnTeNtS");
        if (linkError) {
            std::cout << "case same-file-extra SKIPPED (no hard links here: " << linkError.message() << ")\n";
        } else if (foldsCase) {
            std::cout << "case same-file-extra SKIPPED (this filesystem folds case, so a file named like "
                         "the Contents folder is that folder)\n";
        } else {
            writeFile(f.target / "CONTENTS", "a file named like a backup folder", 1'600'000'000);
            RestoreOptions exact = f.restore;
            exact.exact = true;
            RestoreSummary summary = RestoreStickBackup::execute(exact);
            assert(summary.status == RestoreSummary::Status::Restored);
            assert(fs::exists(onTarget) && fs::exists(alias) && "a second name for a backup file is not removed");
            assert(fs::equivalent(onTarget, alias));
            assert(!fs::exists(f.target / "CONTENTS") && "a file named like a backup folder is an extra, not a match");
            std::cout << "case same-file-extra (an extra that is the same file as a backup file is kept) OK\n";
        }
    }


    // ---- A database that goes takes its -shm with it ----
    // The walk lists no -shm, so none is counted as an extra: it stayed, and
    // its folder with it, after every exact restore. One beside a database or
    // a log that stays is left alone.
    {
        Fixture f("exact-shm");
        const auto put = [&f](const char *folder, const char *name) {
            writeFile(f.target / folder / name, "not in the backup", 1'600'000'000);
        };
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        put("Extra Library", "s.db");
        put("Extra Library", "s.db-wal");
        put("Extra Library", "s.db-shm");
        // What an exact restore of an earlier version left.
        put("Emptied Library", "old.db-shm");
        put("Contents", "alone.db-shm");
        put("Engine Library/Database2", "m.db-shm");
        const RestorePreview preview = RestoreStickBackup::preview(f.restore);
        assert(preview.extras == 4 && "two folders, the database and its log");

        const RestoreSummary overlay = RestoreStickBackup::execute(f.restore);
        assert(overlay.status == RestoreSummary::Status::Restored);
        assert(fs::exists(f.target / "Extra Library" / "s.db-shm") && fs::exists(f.target / "Contents" / "alone.db-shm")
               && "an overlay removes none");

        put("Engine Library/Database2", "m.db-shm");
        RestoreOptions exact = f.restore;
        exact.exact = true;
        // A program makes its database again while the restore removes files.
        put("Used Library", "u.db");
        put("Used Library", "u.db-shm");
        seabass::application::restoreBeforeRemovingExtraHookForTesting = [&](const fs::path &path) {
            if (path.filename() == "u.db") {
                put("Used Library", "u.db-wal");
            }
        };
        const RestoreSummary busy = RestoreStickBackup::execute(exact);
        seabass::application::restoreBeforeRemovingExtraHookForTesting = nullptr;
        assert(!fs::exists(f.target / "Extra Library") && "the -shm went with its database, so the folder went");
        assert(!fs::exists(f.target / "Emptied Library") && !fs::exists(f.target / "Contents" / "alone.db-shm")
               && "one without a database goes as well");
        assert(fs::exists(f.target / "Engine Library" / "Database2" / "m.db-shm") && "the backup has its database");
        assert(fs::exists(f.target / "Used Library" / "u.db-wal") && fs::exists(f.target / "Used Library" / "u.db-shm")
               && "beside a log it stays");
        assert(busy.extrasRemoved == preview.extras + 1 && "no -shm is in the number");

        const RestoreSummary again = RestoreStickBackup::execute(exact);
        for (const std::string &warning : again.warnings) {
            std::cerr << "  " << warning << "\n";
        }
        assert(again.status == RestoreSummary::Status::Restored && again.warnings.empty());
        assert(!fs::exists(f.target / "Used Library"));

        // Nothing else to remove: it goes all the same.
        put("Contents", "alone.db-shm");
        const RestoreSummary last = RestoreStickBackup::execute(exact);
        assert(last.status == RestoreSummary::Status::Restored && last.extrasRemoved == 0);
        assert(!fs::exists(f.target / "Contents" / "alone.db-shm"));
        std::cout << "case exact-shm (a -shm goes with its database, or when that is gone already) OK\n";
    }

    // ---- An exact restore that could not write everything removes nothing ----
    // An extra can be the stick's own copy of a file whose backup copy failed
    // to write, under a spelling of its name the restore does not recognise.
    // Removing extras then would leave the stick with neither copy.
    {
        Fixture f("exact-with-write-error");
        fs::create_directories(f.archive.parent_path());
        std::vector<std::string> names;
        {
            PosixArchiveFile file(f.archive, PosixArchiveFile::OpenMode::ReadWrite);
            Zip64Writer writer(file, {});
            BackupManifest manifest;
            manifest.stickLabel = "ONE";
            manifest.createdAtUnix = 1'757'200'000;
            for (int i = 0; i < 6; ++i) {
                std::string name = "Contents/track" + std::to_string(i) + ".mp3";
                seabass::infrastructure::hashing::Sha256Digest sha;
                CentralEntry e = writer.addFileFromMemory(name, 1'700'000'000 + i, zip::bytesOf(pseudoRandom(2'000, static_cast<std::uint64_t>(i))), &sha);
                manifest.rows.push_back({ManifestRow::Kind::File, name, e.size, e.mtimeUnix, sha, "", e.crc32});
                names.push_back(name);
            }
            writer.finish(manifest.serialize(), std::string(ManifestEntryName), manifest.createdAtUnix);
            file.barrier();
        }
        {
            PosixArchiveFile file(f.archive, PosixArchiveFile::OpenMode::ReadWrite);
            Zip64Reader reader = Zip64Reader::open(file);
            std::string bytes = readFile(f.archive);
            std::uint64_t at = reader.entries()[*reader.findEntry(names[0])].localHeaderOffset;
            for (std::uint64_t b = at; b < at + 16; ++b) {
                bytes[static_cast<std::size_t>(b)] = '\0';
            }
            std::ofstream(f.archive, std::ios::binary) << bytes;
        }
        // The stick's own copy of the track that will fail, under a name the
        // restore does not match, and an ordinary stray.
        writeFile(f.target / "Contents" / "track0-older-spelling.mp3", pseudoRandom(1'500, 99), 1'600'000'000);
        writeFile(f.target / "stray.txt", "extra", 1'600'000'000);

        RestoreOptions exact = f.restore;
        exact.exact = true;
        RestoreSummary summary = RestoreStickBackup::execute(exact);
        assert(summary.status == RestoreSummary::Status::RestoredWithProblems);
        assert(summary.writeErrors.size() == 1);
        assert(summary.extrasRemoved == 0);
        assert(fs::exists(f.target / "Contents" / "track0-older-spelling.mp3") && "the stick's own copy survives");
        assert(fs::exists(f.target / "stray.txt") && "no extra is removed after a failed write");
        bool warned = false;
        for (const std::string &warning : summary.warnings) {
            warned = warned || warning.find("left in place") != std::string::npos;
        }
        assert(warned && "the restore says why the extras stayed");
        for (std::size_t i = 1; i < names.size(); ++i) {
            assert(fs::exists(f.target / pathFromUtf8(names[i])));
        }
        std::cout << "case exact-with-write-error (a restore that could not write everything removes nothing) OK\n";
    }

    // ---- A backup restored onto a stick with another label ----
    //
    // The backup was taken off STICK, whose Engine library carries a
    // player's links to /media/STICK/. Restored onto C, the links whose
    // image is on the stick become stored covers and the imageless one is
    // renamed to C; the summary says both.
    {
        Fixture f("labelproof");
        const std::vector<std::int64_t> tracks = plantPlayerCoverLinks(f.stick, "STICK", 3, 2);
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        RestoreOptions options = f.restore;
        options.targetLabel = "C";
        RestoreSummary summary = RestoreStickBackup::execute(options);
        for (const std::string &warning : summary.warnings) {
            std::cerr << "  " << warning << "\n";
        }
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(summary.coversCopied == 2);
        assert(summary.coverLinksRenamed == 1);
        assert(coverLinksSentence(summary) == "2 covers copied into the Engine DJ library, 1 renamed to C.");
        assert(isStoredCoverFile(f.target, coverOf(f.target, tracks[0])));
        assert(isStoredCoverFile(f.target, coverOf(f.target, tracks[1])));
        assert(coverOf(f.target, tracks[2]).hash == "image://fileart//media/C/PIONEER/Artwork/00001/cover2.jpg");

        // The database could not be placed, so the restore left the stick's
        // own as it is (another program may have written it, #511): the
        // covers are not made label-proof in it either, and its time is
        // not set to the backup's, which would make another program's newer
        // library look as old as the backup.
        {
            Fixture v("labelproof-not-placed");
            const std::vector<std::int64_t> links = plantPlayerCoverLinks(v.stick, "STICK", 3, 2);
            assert(BackupStick::execute(v.backup).status == BackupOutcomeStatus::Complete);
            assert(RestoreStickBackup::execute(v.restore).status == RestoreSummary::Status::Restored);
            const fs::path main = v.target / "Engine Library" / "Database2" / "m.db";
            {
                sqlite3 *db = nullptr;
                assert(sqlite3_open(seabass::pathToUtf8(main).c_str(), &db) == SQLITE_OK);
                assert(sqlite3_exec(db, "CREATE TABLE theirs(x); INSERT INTO theirs VALUES (1);", nullptr, nullptr,
                                    nullptr)
                       == SQLITE_OK);
                sqlite3_close(db);
            }
            for (const char *suffix : {"-wal", "-shm", "-journal"}) {
                assert(!fs::exists(seabass::pathToUtf8(main) + suffix));
            }
            fs::last_write_time(main, fs::last_write_time(main) + std::chrono::hours(24));
            const std::string theirs = readFile(main);
            const fs::file_time_type theirTime = fs::last_write_time(main);
            seabass::application::restoreBeforePlacingMainHookForTesting = [&](const fs::path &destination) {
                // What would be put in its place is gone: it cannot be placed.
                const fs::path temp(seabass::pathToUtf8(destination) + ".seabass-restore-tmp");
                fs::remove(temp);
            };
            RestoreOptions notPlaced = v.restore;
            notPlaced.targetLabel = "C";
            const RestoreSummary result = RestoreStickBackup::execute(notPlaced);
            seabass::application::restoreBeforePlacingMainHookForTesting = nullptr;
            assert(!result.writeErrors.empty());
            const bool untouched = readFile(main) == theirs;
            const bool sameTime = fs::last_write_time(main) == theirTime;
            const bool linksAsTheyWere =
                coverOf(v.target, links[2]).hash == "image://fileart//media/STICK/PIONEER/Artwork/00001/cover2.jpg";
            if (!untouched || !sameTime || !linksAsTheyWere) {
                std::cerr << "labelproof-not-placed: content untouched " << untouched << ", time untouched " << sameTime
                          << ", links as they were " << linksAsTheyWere << ", covers copied " << result.coversCopied
                          << ", renamed " << result.coverLinksRenamed << "\n";
            }
            // Nothing said about its covers: nobody looked at them, and the
            // database is the stick's own or another program's.
            const bool saidCovers = std::any_of(result.warnings.begin(), result.warnings.end(),
                                                [](const std::string &w) { return w.find("covers") != std::string::npos; });
            if (saidCovers) {
                std::cerr << "labelproof-not-placed: a warning about the covers of a database left as it is\n";
            }
            assert(untouched && sameTime && linksAsTheyWere && !saidCovers);
            std::cout << "case labelproof-not-placed (#511: a database the restore could not place gets no cover "
                         "rows and keeps its time) OK\n";
        }

        // A salvage backup: only part of m.db could be read off the
        // original stick. Restored onto a stick of another name, the part is
        // written but the set is not whole, so the covers are not made
        // label-proof: said as a possibility, with what helps (#511).
        {
            Fixture w("labelproof-salvaged");
            plantPlayerCoverLinks(w.stick, "STICK", 3, 2);
            const fs::path stickMain = w.stick / "Engine Library" / "Database2" / "m.db";
            const std::uint64_t part = fs::file_size(stickMain) - 4096;
            BackupStickOptions salvage = w.backup;
            salvage.sourceReadOnly = true;
            salvage.readLimitForTesting = [part](const std::string &path) -> std::optional<std::uint64_t> {
                if (path == "Engine Library/Database2/m.db") {
                    return part;
                }
                return std::nullopt;
            };
            const BackupStickOutcome backedUp = BackupStick::execute(salvage);
            assert(backedUp.status != BackupOutcomeStatus::Failed && backedUp.salvaged.size() == 1);
            RestoreOptions ontoC = w.restore;
            ontoC.targetLabel = "C";
            const RestoreSummary result = RestoreStickBackup::execute(ontoC);
            const fs::path main = w.target / "Engine Library" / "Database2" / "m.db";
            const bool written = fs::exists(main) && fs::file_size(main) == part;
            const std::string advice = "Some covers may not show on players, because only part of the Engine DJ "
                                       "library could be read from the original stick. If that stick can still be "
                                       "read, make a new backup of it and restore that";
            const bool said = std::any_of(result.warnings.begin(), result.warnings.end(),
                                          [&](const std::string &x) { return x.find(advice) != std::string::npos; });
            const bool restoreAgain = std::any_of(result.warnings.begin(), result.warnings.end(), [](const std::string &x) {
                return x.find("covers") != std::string::npos && x.find("Restore again") != std::string::npos;
            });
            if (!written || !said || restoreAgain) {
                std::cerr << "labelproof-salvaged: the part written " << written << ", said " << said
                          << ", told to restore again " << restoreAgain << "; warnings:";
                for (const std::string &x : result.warnings) {
                    std::cerr << "\n  " << x;
                }
                std::cerr << "\n";
            }
            assert(written && said && !restoreAgain);
            std::cout << "case labelproof-salvaged (#511: a salvaged part written: the covers may not show, and a new "
                         "backup of the original stick helps) OK\n";
        }

        // A restore onto a target whose library is already the backup's,
        // byte for byte (one restored before this was done, as WS_NEW
        // was): nothing to write, and the covers are still made
        // label-proof.
        Fixture g("labelproof-unchanged");
        const std::vector<std::int64_t> again = plantPlayerCoverLinks(g.stick, "STICK", 2, 2);
        assert(BackupStick::execute(g.backup).status == BackupOutcomeStatus::Complete);
        assert(RestoreStickBackup::execute(g.restore).status == RestoreSummary::Status::Restored);
        assert(coverOf(g.target, again[0]).hash == "image://fileart//media/STICK/PIONEER/Artwork/00001/cover0.jpg");
        options = g.restore;
        options.targetLabel = "C";
        summary = RestoreStickBackup::execute(options);
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(summary.filesWritten == 0);
        assert(summary.coversCopied == 2 && summary.coverLinksRenamed == 0);
        assert(coverLinksSentence(summary) == "2 covers copied into the Engine DJ library, 0 renamed to C.");
        assert(isStoredCoverFile(g.target, coverOf(g.target, again[0])));

        // No room for the images: nothing is copied, every link is renamed,
        // and the restore says so rather than call itself clean.
        Fixture h("labelproof-noroom");
        const std::vector<std::int64_t> full = plantPlayerCoverLinks(h.stick, "STICK", 2, 2);
        assert(BackupStick::execute(h.backup).status == BackupOutcomeStatus::Complete);
        // The files are put back first, so the run below has nothing to
        // write and only the covers to find room for: 2000 bytes free
        // passes the restore's own check (nothing to write, a 1000 byte
        // margin) and not theirs (4006 bytes of images and the margin).
        assert(RestoreStickBackup::execute(h.restore).status == RestoreSummary::Status::Restored);
        options = h.restore;
        options.targetLabel = "C";
        options.freeSpaceMarginBytes = 1000;
        options.freeBytesForTesting = [](const fs::path &) { return std::uint64_t(2000); };
        summary = RestoreStickBackup::execute(options);
        assert(summary.status == RestoreSummary::Status::RestoredWithProblems);
        assert(summary.coversCopied == 0 && summary.coverLinksRenamed == 2);
        assert(coverOf(h.target, full[0]).hash == "image://fileart//media/C/PIONEER/Artwork/00001/cover0.jpg");
        bool said = false;
        for (const std::string &warning : summary.warnings) {
            said = said || warning.find("not enough room") != std::string::npos;
        }
        assert(said && "the restore says why the covers were not copied");
        std::cout << "case label-proof (another label: covers stored, the rest renamed, no room refused) OK\n";
    }

    // ---- The covers a restore copies, compared with rekordbox's list (#641) ----
    //
    // The backed-up stick was exported again after the player imported it, so
    // one of its own links names a picture that is another song's by now.
    // Copied under a hash, nothing could find that out any more. The list is
    // the anonymized library's own export.pdb.
    // Then the same where the list can't be gone by: the drive kept one of
    // its own, the backup's does not read, the backup did not get it, or it
    // was not written; and where rekordbox's picture on the drive is not the
    // backup's.
    for (const std::string which : {"", "-own-list", "-unreadable-list", "-not-in-backup", "-not-written", "-foreign-picture"}) {
        Fixture f("labelproof-rekordbox" + which);
        const std::vector<std::int64_t> tracks = plantPlayerCoverLinks(f.stick, "STICK", 4, 0);
        const fs::path rekordbox = pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library" / "rekordbox";
        writeFile(f.stick / "PIONEER" / "rekordbox" / "export.pdb", readFile(rekordbox / "rekordbox" / "export.pdb"),
                  1'700'000'003);
        const auto picture = [](const std::string &name) { return std::string("\xFF\xD8\xFF", 3) + "picture " + name; };
        for (const char *name : {"00001/a2.jpg", "00001/a2_m.jpg", "00023/a451.jpg", "00023/a451_m.jpg", "00019/a365.jpg",
                                 "00019/a365_m.jpg", "00001/a5.jpg", "00001/a5_m.jpg", "00023/a452_m.jpg"}) {
            writeFile(f.stick / "PIONEER" / "Artwork" / pathFromUtf8(name), picture(name), 1'700'000'200);
        }
        struct Song
        {
            const char *path;
            const char *link;
            const char *copied;  // the picture the library ends up with; null: none
        };
        std::vector<Song> songs = {
            {"48601.mp3", "00001/a2_m.jpg", "00001/a2_m.jpg"},      // rekordbox names the same
            {"9b55b1.mp3", "00023/a451_m.jpg", "00019/a365_m.jpg"},  // rekordbox names another
            {"795079.mp3", "00001/a5_m.jpg", "00001/a5_m.jpg"},      // rekordbox does not have the song
            // rekordbox names another, 00019/a366.jpg, and that is not
            // there to compare with: the link stays one, for Cover Art.
            {"d2073c.mp3", "00023/a452_m.jpg", nullptr},
        };
        sqlite3 *db = nullptr;
        assert(sqlite3_open(seabass::pathToUtf8(f.stick / "Engine Library" / "Database2" / "m.db").c_str(), &db) == SQLITE_OK);
        for (std::size_t i = 0; i < songs.size(); ++i) {
            const std::string id = std::to_string(tracks[i]);
            const std::string sql = "UPDATE Track SET path = '../Contents/" + std::string(songs[i].path) + "' WHERE id = " + id
                + "; UPDATE AlbumArt SET hash = CAST('image://fileart//media/STICK/PIONEER/Artwork/" + songs[i].link
                + "' AS BLOB) WHERE id = (SELECT albumArtId FROM Track WHERE id = " + id + ");";
            assert(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
        }
        sqlite3_close(db);
        const fs::path list = fs::path("PIONEER") / "rekordbox" / "export.pdb";
        const std::string whole = readFile(f.stick / list);
        BackupStickOptions backup = f.backup;
        std::string says = "3 covers copied into the Engine DJ library, 1 renamed to C. 1 cover could not be compared with rekordbox's list. "
                           "Open Library Health > Cover Art: it looks for the right one.";
        if (which == "-own-list") {
            // Only part of the list could be read off the backed-up stick, so
            // the restore leaves the drive's own, which is larger.
            backup.sourceReadOnly = true;
            backup.readLimitForTesting = [part = whole.size() - 4096](const std::string &path) -> std::optional<std::uint64_t> {
                return path == "PIONEER/rekordbox/export.pdb" ? std::optional<std::uint64_t>(part) : std::nullopt;
            };
            writeFile(f.target / list, whole + std::string(4096, '\0'), 1'700'000'500);
            says = "0 covers copied into the Engine DJ library, 4 renamed to C. 4 covers could not be compared, because rekordbox's list on "
                   "this drive is not the one from the backup.";
        } else if (which == "-unreadable-list") {
            writeFile(f.stick / list, "no list", 1'700'000'003);
            says = "0 covers copied into the Engine DJ library, 4 renamed to C. 4 covers could not be compared, because rekordbox's list could "
                   "not be read whole. Open Library Health > Cover Art: it looks for the right ones.";
        } else if (which == "-not-in-backup") {
            // The stick had a list and it did not read to its end, so the
            // backup has none. That is not a stick without one.
            backup.readLimitForTesting = [](const std::string &path) -> std::optional<std::uint64_t> {
                return path == "PIONEER/rekordbox/export.pdb" ? std::optional<std::uint64_t>(4096) : std::nullopt;
            };
            says = "0 covers copied into the Engine DJ library, 4 renamed to C. 4 covers could not be compared, because the backup is "
                   "not complete and does not have rekordbox's list. If the original stick can still be read, make a new backup of it "
                   "and restore that. Or export the songs to this drive again in rekordbox.";
        } else if (which == "-not-written") {
            writeFile(f.target / list / "a file in a folder in the way", "x", 1'700'000'500);
            says = "0 covers copied into the Engine DJ library, 4 renamed to C. 4 covers could not be compared, because rekordbox's list "
                   "from the backup is not on this drive. Restore again.";
        } else if (which == "-foreign-picture") {
            for (const char *name : {"a365.jpg", "a365_m.jpg"}) {
                fs::remove(f.stick / "PIONEER" / "Artwork" / "00019" / name);
            }
            writeFile(f.target / "PIONEER" / "Artwork" / "00019" / "a365_m.jpg", picture("of another song"), 1'700'000'200);
            songs[1].copied = nullptr;
            says = "2 covers copied into the Engine DJ library, 2 renamed to C. 2 covers could not be compared with rekordbox's list. Open "
                   "Library Health > Cover Art: it looks for the right ones.";
        }
        if (!which.empty() && which != "-foreign-picture") {
            for (Song &song : songs) {
                song.copied = nullptr;
            }
        }
        const BackupOutcomeStatus backedUp = BackupStick::execute(backup).status;
        assert(which == "-own-list" || which == "-not-in-backup" ? backedUp != BackupOutcomeStatus::Failed : backedUp == BackupOutcomeStatus::Complete);
        RestoreOptions options = f.restore;
        options.targetLabel = "C";
        const RestoreSummary summary = RestoreStickBackup::execute(options);
        if (coverLinksSentence(summary) != says) {
            std::cerr << "labelproof-rekordbox" << which << ": " << coverLinksSentence(summary) << "\n";
        }
        if (which == "-own-list") {
            assert(readFile(f.target / list).size() == whole.size() + 4096 && "the drive's own list stays");
        }
        // Cover Art goes by the list on the drive. When that is not the
        // backup's, it would put other songs' pictures in for good.
        assert(warnsOfCoverArt(summary, "Export the songs to this drive again in rekordbox first.") == (which == "-own-list"));
        assert(warnsOfCoverArt(summary, "") == (which == "-own-list"));
        for (std::size_t i = 0; i < songs.size(); ++i) {
            const CoverRow cover = coverOf(f.target, tracks[i]);
            if (songs[i].copied == nullptr) {
                assert(cover.hash == std::string("image://fileart//media/C/PIONEER/Artwork/") + songs[i].link);
                continue;
            }
            // How the library names the image it keeps: SHA-256, cut to 20 bytes.
            const auto digest = Sha256::of(picture(songs[i].copied));
            const std::string expected(reinterpret_cast<const char *>(digest.data()), 20);
            if (cover.hash != expected) {
                std::cerr << "  " << songs[i].path << " did not get " << songs[i].copied << "\n";
            }
            assert(cover.hash == expected && isStoredCoverFile(f.target, cover));
        }
        assert(!which.empty() || summary.status == RestoreSummary::Status::Restored);
        assert(coverLinksSentence(summary) == says);
        // Once more: the link renamed to C is this restore's own work, not
        // one the backup had.
        assert(coverLinksSentence(RestoreStickBackup::execute(options)).find("named this stick before") == std::string::npos);
        // Clone Stick writes with the same code, and its person has no backup.
        const std::map<std::string, std::string> ofAClone{
            {"-own-list", "rekordbox's list on this drive is not the one from the source stick."},
            {"-not-in-backup", "rekordbox's list on the source stick could not be read. If the source stick can still be read, clone it "
                               "again. Or export the songs to this drive again in rekordbox."},
            {"-not-written", "rekordbox's list from the source stick is not on this drive. Clone again."}};
        RestoreSummary copy = summary;
        copy.isCopy = true;
        const auto other = ofAClone.find(which);
        const std::string ofTheCopy = other == ofAClone.end()
            ? says
            : "0 covers copied into the Engine DJ library, 4 renamed to C. 4 covers could not be compared, because " + other->second;
        if (coverLinksSentence(copy) != ofTheCopy) {
            std::cerr << "labelproof-rekordbox" << which << ", a clone: " << coverLinksSentence(copy) << "\n";
        }
        assert(coverLinksSentence(copy) == ofTheCopy);
        std::cout << "case label-proof-rekordbox" << which << " (#641: the same picture copied, another replaced by rekordbox's, a song only "
                     "in Engine as before, one that cannot be compared left a link) OK\n";
    }

    // The same warning under the backup's own name, where no link is looked at:
    // Cover Art judges those links too. "-kept": only part of the backup's list
    // is there, so the drive keeps its own. "-none": the backed-up stick had no
    // list at all, and the drive has one. "-same": the backup's was written.
    for (const std::string which : {"-kept", "-none", "-same"}) {
        Fixture f("labelproof-own-name" + which);
        plantPlayerCoverLinks(f.stick, "STICK", 2, 2);
        const fs::path list = fs::path("PIONEER") / "rekordbox" / "export.pdb";
        const std::string backups(20000, 'b');
        const std::string drives(30000, 'd');
        BackupStickOptions backup = f.backup;
        if (which != "-none") {
            writeFile(f.stick / list, backups, 1'700'000'003);
        }
        if (which == "-kept") {
            backup.sourceReadOnly = true;
            backup.readLimitForTesting = [](const std::string &path) -> std::optional<std::uint64_t> {
                return path == "PIONEER/rekordbox/export.pdb" ? std::optional<std::uint64_t>(10000) : std::nullopt;
            };
        }
        writeFile(f.target / list, drives, 1'700'000'500);
        assert(BackupStick::execute(backup).status != BackupOutcomeStatus::Failed);
        RestoreOptions options = f.restore;
        options.targetLabel = "STICK";
        options.targetIsStick = true;
        const RestoreSummary summary = RestoreStickBackup::execute(options);
        assert(readFile(f.target / list) == (which == "-same" ? backups : drives));
        assert(warnsOfCoverArt(summary, "Export the songs to this drive again in rekordbox first.") == (which != "-same"));
        assert(coverLinksSentence(summary).empty());
        std::cout << "case label-proof-own-name" << which << " (#641: no Cover Art while the drive's list is not the backup's) OK\n";
    }

    // ---- Links to a third name, a stick without a label, a folder, the backup's own stick ----
    //
    // The backup was taken off STICK, whose library still names ELSEWHERE,
    // the stick it came from, in every link.
    {
        // Onto C: the links name neither the backup's stick nor C, so
        // nobody knows whose picture their number is here (#641). They stay.
        Fixture f("labelproof-third");
        const std::vector<std::int64_t> tracks = plantPlayerCoverLinks(f.stick, "ELSEWHERE", 3, 2);
        assert(BackupStick::execute(f.backup).status == BackupOutcomeStatus::Complete);
        RestoreOptions options = f.restore;
        options.targetLabel = "C";
        RestoreSummary summary = RestoreStickBackup::execute(options);
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(summary.coversCopied == 0 && summary.coverLinksRenamed == 0);
        for (int i = 0; i < 3; ++i) {
            assert(coverOf(f.target, tracks[i]).hash
                   == "image://fileart//media/ELSEWHERE/PIONEER/Artwork/00001/cover" + std::to_string(i) + ".jpg");
        }

        // The backup's own links, and a picture with that number on the
        // drive that is not the backup's: the drive's own rekordbox library
        // has it. Not copied, and the link not renamed to it either.
        Fixture p("labelproof-other-picture");
        const std::vector<std::int64_t> own = plantPlayerCoverLinks(p.stick, "STICK", 3, 2);
        assert(BackupStick::execute(p.backup).status == BackupOutcomeStatus::Complete);
        writeFile(p.target / "PIONEER" / "Artwork" / "00001" / "cover2.jpg",
                  std::string("\xFF\xD8\xFF", 3) + "ANOTHER SONG", 1'700'000'200);
        options = p.restore;
        options.targetLabel = "C";
        summary = RestoreStickBackup::execute(options);
        assert(summary.coversCopied == 2 && summary.coverLinksRenamed == 0 && summary.coverLinksOtherPicture == 1);
        assert(coverLinksSentence(summary)
               == "2 covers copied into the Engine DJ library, 0 renamed to C. 1 cover still names another stick, because this "
                  "drive has another picture under its number. Open Library Health > Cover Art: it looks for the right one.");
        assert(isStoredCoverFile(p.target, coverOf(p.target, own[0])));
        assert(coverOf(p.target, own[2]).hash == "image://fileart//media/STICK/PIONEER/Artwork/00001/cover2.jpg");

        // The backed-up library has links to C as well, from a stick of that
        // name it was on before. On this C they look like its own, with the
        // backup's pictures under their numbers. Left, counted and said.
        Fixture n("labelproof-names-target");
        const std::vector<std::int64_t> ours = plantPlayerCoverLinks(n.stick, "C", 3, 2);
        assert(BackupStick::execute(n.backup).status == BackupOutcomeStatus::Complete);
        options = n.restore;
        options.targetLabel = "C";
        summary = RestoreStickBackup::execute(options);
        assert(summary.status == RestoreSummary::Status::Restored);
        assert(summary.coversCopied == 0 && summary.coverLinksRenamed == 0);
        assert(coverLinksSentence(summary)
               == "3 covers named this stick before it was restored, so players may show other pictures for them. Open "
                  "Library Health > Cover Art: it looks for the right ones.");
        summary.isCopy = true;
        assert(coverLinksSentence(summary)
               == "3 covers named this stick before they were copied, so players may show other pictures for them. Open "
                  "Library Health > Cover Art: it looks for the right ones.");
        summary.coverLinksNamedThis = 1;
        assert(coverLinksSentence(summary)
               == "1 cover named this stick before it was copied, so players may show another picture for it. Open "
                  "Library Health > Cover Art: it looks for the right one.");
        summary.rekordboxList = RestoreSummary::RekordboxList::NotCompared;
        assert(coverLinksSentence(summary).ends_with(
            " Clone again before you use Cover Art on this drive. If this happens again, the drive may be failing."));
        assert(coverOf(n.target, ours[0]).hash == "image://fileart//media/C/PIONEER/Artwork/00001/cover0.jpg");

        // Onto a stick with no label: copied, the imageless one left and said.
        Fixture g("labelproof-nolabel");
        const std::vector<std::int64_t> unnamed = plantPlayerCoverLinks(g.stick, "STICK", 3, 2);
        assert(BackupStick::execute(g.backup).status == BackupOutcomeStatus::Complete);
        options = g.restore;
        options.targetLabel.clear();
        options.targetIsStick = true;
        summary = RestoreStickBackup::execute(options);
        assert(summary.status == RestoreSummary::Status::RestoredWithProblems);
        assert(summary.coversCopied == 2 && summary.coverLinksRenamed == 0 && summary.coverLinksLeft == 1);
        assert(coverLinksSentence(summary) == "2 covers copied into the Engine DJ library, 1 left naming another drive.");
        assert(isStoredCoverFile(g.target, coverOf(g.target, unnamed[0])));
        assert(coverOf(g.target, unnamed[2]).hash == "image://fileart//media/STICK/PIONEER/Artwork/00001/cover2.jpg");

        // Into a folder (no label, not a stick), and back onto the
        // backup's own stick: the library exactly as backed up, the
        // links to the third name too.
        for (const bool ownStick : {false, true}) {
            Fixture h(ownStick ? "labelproof-own" : "labelproof-folder");
            const std::vector<std::int64_t> kept = plantPlayerCoverLinks(h.stick, "ELSEWHERE", 2, 2);
            assert(BackupStick::execute(h.backup).status == BackupOutcomeStatus::Complete);
            options = h.restore;
            options.targetLabel = ownStick ? h.backup.stickLabel : std::string();
            options.targetIsStick = ownStick;
            summary = RestoreStickBackup::execute(options);
            assert(summary.status == RestoreSummary::Status::Restored);
            assert(coverLinksSentence(summary).empty());
            assert(coverOf(h.target, kept[0]).hash
                   == "image://fileart//media/ELSEWHERE/PIONEER/Artwork/00001/cover0.jpg");
        }
        std::cout << "case label-proof-other-names (a third name, no label, a folder, the backup's own stick) OK\n";
    }

    return 0;
}
